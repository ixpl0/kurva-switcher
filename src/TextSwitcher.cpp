#include "TextSwitcher.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "Input.h"
#include "Log.h"
#include "MessagePump.h"

namespace kurva {

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr wchar_t kClassName[] = L"KurvaSwitcher.Clipboard";

// Ctrl+C: how long we wait for the application to put something on the clipboard.
constexpr auto kCopyTimeout = 1000ms;
// Ctrl+C: some applications write the clipboard in several steps; wait until it is quiet.
constexpr auto kCopySettle = 30ms;
constexpr auto kCopySettleLimit = 250ms;
// Ctrl+V: longest time the converted text stays on the clipboard if nobody reads it.
constexpr auto kPasteTimeout = 2000ms;
// Ctrl+V: quiet time after the target's last clipboard read before we restore the original.
// Some applications read the clipboard once to inspect it and once more to paste.
constexpr auto kPasteSettle = 300ms;
// Longest time to wait for another application to release the clipboard.
constexpr auto kClipboardOpenTimeout = 500ms;
// A clipboard held by another application when the original should go back: tried again this
// often, for this long; after that at the next hotkey.
constexpr UINT_PTR kRestoreTimerId = 1;
constexpr UINT kRestoreRetryIntervalMs = 250;
constexpr auto kRestoreRetryLimit = 30s;

struct BusyGuard {
    bool& flag;
    explicit BusyGuard(bool& target) : flag(target) { flag = true; }
    ~BusyGuard() { flag = false; }
};

struct QuitReposter {
    ~QuitReposter() { MessagePump::repostQuitIfPending(); }
};

DWORD processIdOf(HWND hwnd) {
    DWORD processId = 0;
    if (hwnd) {
        GetWindowThreadProcessId(hwnd, &processId);
    }
    return processId;
}

BOOL CALLBACK collectChildProcessIds(HWND child, LPARAM param) {
    auto* processIds = reinterpret_cast<std::set<DWORD>*>(param);
    if (const DWORD processId = processIdOf(child)) {
        processIds->insert(processId);
    }
    return TRUE;
}

long long millisecondsSince(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

}  // namespace

TextSwitcher::TextSwitcher(HINSTANCE instance) : instance_(instance) {
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &TextSwitcher::windowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kClassName;
    classRegistered_ = RegisterClassExW(&windowClass) != 0;
    if (!classRegistered_) {
        log::info(L"switcher: RegisterClassEx failed (error {})", GetLastError());
        return;
    }

    // A message-only window: it owns the clipboard while converted text is published and
    // answers WM_RENDERFORMAT, but never shows up anywhere.
    const HWND created = CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
    if (!created) {
        window_ = nullptr;
        log::info(L"switcher: CreateWindowEx failed (error {})", GetLastError());
        return;
    }
    window_ = created;
    // Wakes our waits up as soon as the clipboard changes; the decision itself is always
    // taken from the clipboard sequence number, never from this notification.
    AddClipboardFormatListener(window_);
    refreshLayouts();
    log::info(L"switcher: ready (UI Automation {})", selection_.available() ? L"available" : L"unavailable");
}

TextSwitcher::~TextSwitcher() {
    if (window_) {
        if (backup_.captured()) {
            // A single attempt that pumps no messages: the application is shutting down.
            log::info(L"restore: one last attempt before exiting");
            (void)restoreClipboard(0ms);
        }
        stopRestoreTimer();
        RemoveClipboardFormatListener(window_);
        DestroyWindow(window_);
        window_ = nullptr;
    }
    if (classRegistered_) {
        UnregisterClassW(kClassName, instance_);
    }
}

LRESULT CALLBACK TextSwitcher::windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<TextSwitcher*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->window_ = hwnd;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    auto* self = reinterpret_cast<TextSwitcher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->handleMessage(message, wParam, lParam);
}

LRESULT TextSwitcher::handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_RENDERFORMAT:
        onRenderFormat(static_cast<UINT>(wParam));
        return 0;
    case WM_RENDERALLFORMATS:
        onRenderAllFormats();
        return 0;
    case WM_DESTROYCLIPBOARD:
        onDestroyClipboard();
        return 0;
    case WM_CLIPBOARDUPDATE:
        return 0;
    case WM_TIMER:
        if (wParam == kRestoreTimerId) {
            onRestoreTimer();
        }
        return 0;
    default:
        return DefWindowProcW(window_, message, wParam, lParam);
    }
}

// Windows sends this from inside the reader's GetClipboardData call, so the reader is
// blocked until we return and the clipboard is still open by its window.
void TextSwitcher::onRenderFormat(UINT format) {
    if (!ownsClipboard_) {
        log::info(L"paste: render request for format {} arrived after we stopped publishing", format);
        return;
    }

    if (const HGLOBAL handle = clipboard::makeTextGlobal(published_, format)) {
        if (!SetClipboardData(format, handle)) {
            GlobalFree(handle);
            log::info(L"paste: SetClipboardData({}) failed while rendering (error {})", format, GetLastError());
        }
    } else {
        log::info(L"paste: cannot render format {}", format);
    }

    const HWND reader = GetOpenClipboardWindow();
    const DWORD readerProcessId = processIdOf(reader);
    const long long sinceLastRelevant = millisecondsSince(lastRelevantRender_);
    if (readerProcessId != 0 && targetProcessIds_.contains(readerProcessId)) {
        ++targetRenders_;
        lastRelevantRender_ = Clock::now();
        log::info(L"paste: target process {} read format {}", readerProcessId, format);
        switchLayoutNow(L"as it reads the converted text");
    } else if (readerProcessId == 0) {
        // Opened with OpenClipboard(NULL): could be anybody, including the target.
        ++unknownRenders_;
        lastRelevantRender_ = Clock::now();
        log::info(L"paste: unidentified reader read format {}", format);
        switchLayoutNow(L"as the converted text is read");
    } else {
        // Clipboard managers, remote desktop, sync services: not the paste we wait for.
        ++foreignRenders_;
        log::info(L"paste: process {} read format {} (not the target; {} ms since the last relevant read)",
                  readerProcessId, format, sinceLastRelevant);
    }
}

// Our window is being destroyed while it still owns delayed-rendered data.
void TextSwitcher::onRenderAllFormats() {
    if (!ownsClipboard_ || !OpenClipboard(window_)) {
        return;
    }
    if (GetClipboardOwner() == window_) {
        if (const HGLOBAL handle = clipboard::makeTextGlobal(published_, CF_UNICODETEXT)) {
            if (!SetClipboardData(CF_UNICODETEXT, handle)) {
                GlobalFree(handle);
            }
        }
    }
    CloseClipboard();
}

void TextSwitcher::onDestroyClipboard() {
    if (!ownsClipboard_) {
        return;
    }
    const HWND opener = GetOpenClipboardWindow();
    if (opener == window_) {
        return;  // Our own EmptyClipboard while restoring the snapshot.
    }
    ownsClipboard_ = false;
    clipboardTaken_ = true;
    log::info(L"paste: clipboard taken over by process {}", processIdOf(opener));
    if (!busy_ && backup_.captured()) {
        // A restore was waiting for a busy clipboard; the user has copied something new since.
        log::info(L"restore: dropped, the clipboard holds somebody else's new content");
        forgetBackup();
    }
}

void TextSwitcher::onRestoreTimer() {
    if (busy_) {
        return;  // The conversion in progress puts the backup back before anything else.
    }
    // One attempt that pumps no messages: a hotkey must not start a conversion inside this one.
    if (restoreClipboard(0ms) == RestoreOutcome::Done) {
        return;
    }
    if (Clock::now() >= restoreDeadline_) {
        stopRestoreTimer();
        log::info(L"restore: the clipboard is still busy; trying again at the next hotkey");
    }
}

TextSwitcher::Target TextSwitcher::captureTarget() const {
    Target target;
    target.foreground = GetForegroundWindow();
    if (target.foreground) {
        DWORD foregroundProcessId = 0;
        const DWORD threadId = GetWindowThreadProcessId(target.foreground, &foregroundProcessId);
        if (foregroundProcessId != 0) {
            target.processIds.insert(foregroundProcessId);
        }
        GUITHREADINFO threadInfo{};
        threadInfo.cbSize = sizeof(threadInfo);
        if (GetGUIThreadInfo(threadId, &threadInfo) && threadInfo.hwndFocus) {
            target.focus = threadInfo.hwndFocus;
            target.focusedControl = threadInfo.hwndFocus;
            if (const DWORD focusProcessId = processIdOf(threadInfo.hwndFocus)) {
                target.processIds.insert(focusProcessId);
            }
        }
        // Store apps live in a child window of ApplicationFrameHost's frame; collect them too.
        EnumChildWindows(target.foreground, &collectChildProcessIds, reinterpret_cast<LPARAM>(&target.processIds));
        if (!target.focus) {
            target.focus = FindWindowExW(target.foreground, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        }
    }
    if (const HWND layoutWindow = target.focus ? target.focus : target.foreground) {
        target.layout = GetKeyboardLayout(GetWindowThreadProcessId(layoutWindow, nullptr));
    }
    target.processIds.erase(GetCurrentProcessId());
    return target;
}

// Whether keyboard input still goes where it went when the hotkey was pressed: the same
// foreground window and, as far as Windows tells, the same control in it. (Browsers and Store
// apps keep the focus of their fields to themselves; there the window has to do.)
bool TextSwitcher::targetHasFocus(const Target& target) const {
    const HWND foreground = GetForegroundWindow();
    if (!foreground || foreground != target.foreground) {
        log::info(L"focus: another window is in front now");
        return false;
    }
    GUITHREADINFO threadInfo{};
    threadInfo.cbSize = sizeof(threadInfo);
    if (target.focusedControl && GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &threadInfo) &&
        threadInfo.hwndFocus && threadInfo.hwndFocus != target.focusedControl) {
        log::info(L"focus: another control of the window has the focus now");
        return false;
    }
    return true;
}

void TextSwitcher::run() {
    if (!window_) {
        return;
    }
    if (busy_) {
        log::info(L"hotkey ignored: a conversion is still in progress");
        return;
    }
    const BusyGuard busy(busy_);
    const QuitReposter quitReposter;
    const auto started = Clock::now();
    log::info(L"---- hotkey ----");

    // The window the hotkey was pressed in, taken before anything that can wait: if the user
    // moves elsewhere meanwhile, the conversion stops instead of following them there.
    Target target = captureTarget();

    // The original clipboard of the previous conversion, if that one could not put it back.
    if (!restorePendingClipboard()) {
        log::info(L"giving up: the clipboard of the previous conversion is still not restored");
        return;
    }

    refreshLayouts();
    if (converter_.layoutCount() < 2) {
        log::info(L"giving up: there is no second keyboard layout to convert to");
        return;
    }

    published_.clear();
    ownsClipboard_ = false;
    clipboardTaken_ = false;
    targetRenders_ = unknownRenders_ = foreignRenders_ = 0;
    pendingLayout_.reset();

    // 1. Find out what is selected, preferably without touching the clipboard.
    Selection selection = selection_.read();
    if (selection.processId != 0 && selection.processId != GetCurrentProcessId()) {
        target.processIds.insert(selection.processId);
    }
    targetProcessIds_ = target.processIds;
    const std::optional<LayoutIndex> activeLayout = indexOf(target.layout);
    if (activeLayout) {
        log::info(L"target layout: {}", layouts_[*activeLayout].name);
    } else {
        log::info(L"target layout: {}", target.layout ? keyboard::name(target.layout) + L", not in the list"
                                                      : std::wstring(L"unknown"));
    }

    bool modifiersReleased = false;
    const auto releaseModifiersOnce = [&modifiersReleased] {
        if (!modifiersReleased) {
            modifiersReleased = true;
            if (const int released = input::releaseModifiers()) {
                log::info(L"input: released {} modifier key(s)", released);
            }
        }
    };

    std::wstring text;
    bool wordSelected = false;  // Nothing was selected; we selected the word before the caret.
    if (selection.status == Selection::Status::Text) {
        text = std::move(selection.text);
    } else if (selection.status == Selection::Status::Empty && selection.emptyIsTrusted) {
        // 2. Nothing is selected: the word just typed before the caret, as if it were selected.
        if (!targetHasFocus(target)) {
            log::info(L"giving up: the focus moved elsewhere");
            return;
        }
        std::optional<std::wstring> word = selection_.selectWordBeforeCaret();
        if (!word) {
            log::info(L"nothing to convert: no selection and no word before the caret; done in {} ms",
                      millisecondsSince(started));
            return;
        }
        text = std::move(*word);
        wordSelected = true;
    } else {
        // 3. Fall back to Ctrl+C. Back the clipboard up first: the copy will overwrite it.
        if (!backup_.capture(window_, kClipboardOpenTimeout)) {
            log::info(L"giving up: the clipboard is not available");
            return;
        }
        releaseModifiersOnce();
        CopyResult copied = copySelectionWithCtrlC(target);
        switch (copied.outcome) {
        case CopyResult::Outcome::ClipboardUnavailable:
            forgetBackup();
            log::info(L"giving up: the clipboard is not available");
            return;
        case CopyResult::Outcome::FocusMoved:
            log::info(L"giving up: the focus moved elsewhere; restoring the clipboard");
            finishClipboard();
            return;
        case CopyResult::Outcome::NothingCopied:
            log::info(L"Ctrl+C changed nothing: nothing is selected; restoring the clipboard");
            finishClipboard();
            return;
        case CopyResult::Outcome::Copied:
            break;
        }
        if (copied.text.empty()) {
            log::info(L"Ctrl+C put no text on the clipboard; restoring it");
            finishClipboard();
            return;
        }
        text = std::move(copied.text);
        log::info(L"selection via Ctrl+C: {} character(s)", text.size());
    }

    // 4. Convert.
    const Conversion conversion = converter_.convert(text, activeLayout);
    if (!conversion.changed) {
        log::info(L"the selection has nothing to convert");
        if (wordSelected) {
            selection_.restoreCaret();
        }
        finishClipboard();
        return;
    }

    // 5. Publish the converted text and paste it.
    if (!backup_.captured() && !backup_.capture(window_, kClipboardOpenTimeout)) {
        log::info(L"giving up: the clipboard is not available");
        if (wordSelected) {
            selection_.restoreCaret();
        }
        return;
    }
    const PublishResult published = publish(conversion.text);
    if (published != PublishResult::Published) {
        if (wordSelected) {
            selection_.restoreCaret();
        }
        finishClipboard();
        return;
    }
    releaseModifiersOnce();
    if (!targetHasFocus(target)) {
        log::info(L"giving up: the focus moved elsewhere; nothing is pasted");
        if (wordSelected) {
            selection_.restoreCaret();
        }
        finishClipboard();
        return;
    }
    if (switchLayout_ && conversion.lastTarget) {
        // 6. Continue typing in the layout the text now belongs to: switched the moment the
        // target reads the text, so the keys pressed right after the paste are typed in it.
        pendingLayout_ = PendingLayout{.window = target.focus ? target.focus : target.foreground,
                                       .layout = *conversion.lastTarget};
    }
    if (!input::sendCtrlChord('V')) {
        log::info(L"cannot send Ctrl+V");
    }
    waitForPaste();
    if (targetRenders_ + unknownRenders_ + foreignRenders_ > 0) {
        // The target may have read it after another program did, which Windows does not tell.
        switchLayoutNow(L"after waiting for the paste");
    } else {
        // Nothing was pasted: the text and the layout stay as they were.
        pendingLayout_.reset();
        if (wordSelected) {
            log::info(L"paste: nobody read the converted text; the caret goes back");
            selection_.restoreCaret();
        }
    }

    // 7. Give the user's clipboard back.
    finishClipboard();
    log::info(L"done in {} ms", millisecondsSince(started));
}

TextSwitcher::CopyResult TextSwitcher::copySelectionWithCtrlC(const Target& target) {
    CopyResult result;

    // Start from an empty clipboard that we own. Then the only way the sequence number can
    // change is a real write by the application - even when it copies exactly the text that
    // was on the clipboard before - and "nothing copied" is unambiguous.
    {
        const clipboard::Lock lock(window_, kClipboardOpenTimeout);
        if (!lock.isOpen()) {
            log::info(L"copy: cannot open the clipboard");
            return result;
        }
        if (!EmptyClipboard()) {
            log::info(L"copy: EmptyClipboard failed (error {})", GetLastError());
            return result;
        }
        content_ = clipboard::Content{.owner = window_};
    }
    result.outcome = CopyResult::Outcome::NothingCopied;

    // The last moment to notice that the user went elsewhere: Ctrl+C would copy there.
    if (!targetHasFocus(target)) {
        result.outcome = CopyResult::Outcome::FocusMoved;
        return result;
    }

    const DWORD sequenceBefore = GetClipboardSequenceNumber();
    const auto sent = Clock::now();
    if (!input::sendCtrlChord('C')) {
        log::info(L"copy: cannot send Ctrl+C");
        return result;
    }

    const auto changed = [sequenceBefore] { return GetClipboardSequenceNumber() != sequenceBefore; };
    if (!MessagePump::waitUntil(changed, kCopyTimeout)) {
        return result;
    }
    const long long reactionTime = millisecondsSince(sent);

    // Let applications that write several formats in separate steps finish.
    DWORD lastSequence = GetClipboardSequenceNumber();
    auto quietSince = Clock::now();
    const auto settleDeadline = Clock::now() + kCopySettleLimit;
    while (Clock::now() < settleDeadline) {
        MessagePump::pumpFor(10ms);
        const DWORD sequence = GetClipboardSequenceNumber();
        if (sequence != lastSequence) {
            lastSequence = sequence;
            quietSince = Clock::now();
        } else if (Clock::now() - quietSince >= kCopySettle) {
            break;
        }
    }
    log::info(L"copy: the clipboard changed {} ms after Ctrl+C", reactionTime);

    // The copy is the application's content now. The original goes back over exactly this
    // version of it; a copy the user makes after this one is left alone.
    result.outcome = CopyResult::Outcome::Copied;
    if (std::optional<clipboard::Text> copied = clipboard::readUnicodeText(window_, kClipboardOpenTimeout)) {
        content_ = clipboard::Content{.sequence = copied->sequence};
        result.text = std::move(copied->text);
    } else {
        content_ = clipboard::Content{.sequence = GetClipboardSequenceNumber()};
    }
    return result;
}

TextSwitcher::PublishResult TextSwitcher::publish(const std::wstring& text) {
    const clipboard::Lock lock(window_, kClipboardOpenTimeout);
    if (!lock.isOpen()) {
        log::info(L"paste: cannot open the clipboard to publish the converted text");
        return PublishResult::NotTouched;
    }
    if (!EmptyClipboard()) {
        log::info(L"paste: EmptyClipboard failed (error {})", GetLastError());
        return PublishResult::NotTouched;
    }
    content_ = clipboard::Content{.owner = window_};

    published_ = text;
    ownsClipboard_ = true;
    clipboardTaken_ = false;
    targetRenders_ = unknownRenders_ = foreignRenders_ = 0;
    lastRelevantRender_ = Clock::now();

    // Delayed rendering: the data is produced in onRenderFormat when somebody reads it.
    // SetClipboardData returns NULL for a NULL handle whether it succeeded or not, so the
    // format's availability is checked instead.
    SetClipboardData(CF_UNICODETEXT, nullptr);
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        log::info(L"paste: SetClipboardData(CF_UNICODETEXT, delayed) failed (error {})", GetLastError());
        published_.clear();
        ownsClipboard_ = false;
        return PublishResult::Emptied;
    }
    // The converted text is a transient; keep it out of Win+V and the cloud clipboard.
    clipboard::addHistoryOptOut();
    log::info(L"paste: published {} character(s) with delayed rendering", text.size());
    return PublishResult::Published;
}

void TextSwitcher::waitForPaste() {
    const auto started = Clock::now();
    const auto done = [this] {
        if (clipboardTaken_) {
            return true;
        }
        return (targetRenders_ + unknownRenders_) > 0 && Clock::now() - lastRelevantRender_ >= kPasteSettle;
    };
    MessagePump::waitUntil(done, kPasteTimeout, 10ms);
    log::info(L"paste: waited {} ms; reads by the target {}, unidentified {}, others {}{}",
              millisecondsSince(started), targetRenders_, unknownRenders_, foreignRenders_,
              clipboardTaken_ ? L"; clipboard taken over" : L"");
}

// Switches the keyboard layout of the target once per conversion: at the target's first read
// of the converted text or, when it never reads it, after the wait for the paste.
void TextSwitcher::switchLayoutNow(std::wstring_view moment) {
    if (!pendingLayout_) {
        return;
    }
    const PendingLayout pending = *pendingLayout_;
    pendingLayout_.reset();
    if (!pending.window || pending.layout >= layouts_.size()) {
        return;
    }
    const keyboard::InstalledLayout& wanted = layouts_[pending.layout];
    if (GetKeyboardLayout(GetWindowThreadProcessId(pending.window, nullptr)) == wanted.handle) {
        return;
    }
    // A posted message: the target handles it before the keys typed meanwhile, which wait in
    // its input queue, so those come out in the new layout already.
    PostMessageW(pending.window, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(wanted.handle));
    log::info(L"layout: asked the target to switch to {} {}", wanted.name, moment);
}

void TextSwitcher::finishClipboard() {
    if (restoreClipboard(kClipboardOpenTimeout) == RestoreOutcome::Done) {
        return;
    }
    log::info(L"restore: the clipboard is busy; trying again every {} ms{}", kRestoreRetryIntervalMs,
              ownsClipboard_ ? L" (meanwhile it holds the converted text)" : L"");
    startRestoreTimer();
}

bool TextSwitcher::restorePendingClipboard() {
    if (!backup_.captured()) {
        return true;
    }
    log::info(L"restore: first the clipboard the previous conversion could not give back");
    if (restoreClipboard(kClipboardOpenTimeout) == RestoreOutcome::Done) {
        return true;
    }
    startRestoreTimer();
    return false;
}

TextSwitcher::RestoreOutcome TextSwitcher::restoreClipboard(std::chrono::milliseconds timeout) {
    if (!backup_.captured() || !content_) {
        // Nothing was backed up, or the conversion never touched the clipboard: it still holds
        // the user's own content.
        forgetBackup();
        return RestoreOutcome::Done;
    }
    switch (backup_.restore(window_, *content_, timeout)) {
    case clipboard::RestoreResult::Restored:
        forgetBackup();
        return RestoreOutcome::Done;
    case clipboard::RestoreResult::Replaced:
        log::info(L"restore: skipped, the clipboard holds somebody else's new content");
        forgetBackup();
        return RestoreOutcome::Done;
    case clipboard::RestoreResult::Busy:
        break;
    }
    return RestoreOutcome::Busy;
}

void TextSwitcher::forgetBackup() {
    backup_ = clipboard::Snapshot();
    content_.reset();
    published_.clear();
    ownsClipboard_ = false;
    stopRestoreTimer();
}

void TextSwitcher::startRestoreTimer() {
    restoreDeadline_ = Clock::now() + kRestoreRetryLimit;
    if (!restoreTimer_) {
        restoreTimer_ = SetTimer(window_, kRestoreTimerId, kRestoreRetryIntervalMs, nullptr) != 0;
    }
}

void TextSwitcher::stopRestoreTimer() {
    if (restoreTimer_) {
        KillTimer(window_, kRestoreTimerId);
        restoreTimer_ = false;
    }
}

// Reads the installed keyboard layouts again when the user added or removed one. Cheap when
// nothing changed, so it runs on every hotkey.
void TextSwitcher::refreshLayouts() {
    const std::vector<HKL> installed = keyboard::installedLayouts();
    const bool unchanged =
        layoutsRead_ && installed.size() == layouts_.size() &&
        std::equal(installed.begin(), installed.end(), layouts_.begin(),
                   [](HKL handle, const keyboard::InstalledLayout& layout) { return handle == layout.handle; });
    if (unchanged) {
        return;
    }
    layoutsRead_ = true;
    layouts_ = keyboard::describe(installed);
    std::vector<LayoutChars> chars;
    chars.reserve(layouts_.size());
    for (const keyboard::InstalledLayout& layout : layouts_) {
        chars.push_back(layout.chars);
    }
    converter_ = LayoutConverter(std::move(chars));

    std::wstring names;
    for (const keyboard::InstalledLayout& layout : layouts_) {
        names += (names.empty() ? L"" : L", ") + layout.name;
    }
    log::info(L"layouts: {}", names.empty() ? std::wstring(L"none found") : names);
    if (layouts_.size() < 2) {
        log::info(L"layouts: nothing to convert to; add a second keyboard layout in Windows");
    }
}

std::optional<LayoutIndex> TextSwitcher::indexOf(HKL layout) const {
    for (size_t index = 0; index < layouts_.size(); ++index) {
        if (layouts_[index].handle == layout) {
            return index;
        }
    }
    return std::nullopt;
}

}  // namespace kurva
