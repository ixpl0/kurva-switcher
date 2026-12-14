#pragma once

#include <windows.h>

#include <chrono>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "Clipboard.h"
#include "KeyboardLayouts.h"
#include "LayoutConverter.h"
#include "Selection.h"

namespace kurva {

// Converts the selected text of the foreground application into the other keyboard layout.
//
// The fragile part is the clipboard round-trip. Sending Ctrl+C / Ctrl+V and sleeping for a
// fixed 50 ms works only when the target application happens to react faster than that;
// otherwise the conversion silently does nothing, or - worse - the *previous* clipboard
// content gets pasted because we restored it before the application had read ours.
//
// This class removes the guesswork:
//   * the selection is read through UI Automation whenever the control exposes it, so most
//     applications never see a Ctrl+C at all; with nothing selected, the word before the caret
//     is selected the same way and converted;
//   * otherwise the clipboard is emptied, Ctrl+C is sent and we wait for the clipboard
//     *sequence number* to change: the only reliable sign that the copy has happened;
//   * the converted text is published with *delayed rendering*: Windows calls us back
//     (WM_RENDERFORMAT) at the very moment the target reads the clipboard, so the original
//     clipboard is restored only after the paste has actually been served, and the keyboard
//     layout is switched at that moment too, before the user types on;
//   * the original goes back only over what the conversion left on the clipboard: never over
//     anything copied meanwhile. A clipboard held by another program is retried a little later;
//   * if the user moves to another window or control meanwhile, nothing is copied or pasted there.
//
// The characters to swap come from the keyboard layouts installed in Windows, read again
// whenever that set changes, so any pair of layouts converts and the keyboard layout of the
// target window is switched to the exact layout the text now belongs to.
class TextSwitcher {
public:
    explicit TextSwitcher(HINSTANCE instance);
    ~TextSwitcher();

    TextSwitcher(const TextSwitcher&) = delete;
    TextSwitcher& operator=(const TextSwitcher&) = delete;

    [[nodiscard]] bool isReady() const noexcept { return window_ != nullptr; }

    // A conversion is in progress (it waits for other applications, pumping messages).
    [[nodiscard]] bool busy() const noexcept { return busy_; }

    void setSwitchKeyboardLayout(bool enabled) noexcept { switchLayout_ = enabled; }

    // Performs one conversion. Calls made while a conversion is in flight are ignored.
    void run();

private:
    struct Target {
        HWND foreground = nullptr;
        HWND focus = nullptr;           // Where keyboard input goes; the layout is switched there.
        HWND focusedControl = nullptr;  // hwndFocus of the window's thread, when Windows knows it.
        HKL layout = nullptr;           // Keyboard layout of the focused window, if known.
        std::set<DWORD> processIds;     // Every process that may read the clipboard on Ctrl+V.
    };

    struct CopyResult {
        enum class Outcome {
            ClipboardUnavailable,  // Could not even open the clipboard; nothing was touched.
            FocusMoved,            // The user went elsewhere: the clipboard is empty, Ctrl+C not sent.
            NothingCopied,         // Ctrl+C changed nothing: the clipboard is empty now.
            Copied,                // The application put something on the clipboard.
        };
        Outcome outcome = Outcome::ClipboardUnavailable;
        std::wstring text;  // CF_UNICODETEXT of what was copied (may be empty).
    };

    // The keyboard layout to switch the target to, as soon as it reads the converted text.
    struct PendingLayout {
        HWND window = nullptr;
        LayoutIndex layout = 0;
    };

    enum class PublishResult { NotTouched, Emptied, Published };
    enum class RestoreOutcome { Done, Busy };

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void onRenderFormat(UINT format);
    void onRenderAllFormats();
    void onDestroyClipboard();
    void onRestoreTimer();

    [[nodiscard]] Target captureTarget() const;
    [[nodiscard]] bool targetHasFocus(const Target& target) const;
    [[nodiscard]] CopyResult copySelectionWithCtrlC(const Target& target);
    [[nodiscard]] PublishResult publish(const std::wstring& text);
    void waitForPaste();
    void switchLayoutNow(std::wstring_view moment);

    // The clipboard, once the conversion is done with it: the backup goes back over what the
    // conversion left there. A clipboard held by another program is retried on a timer.
    void finishClipboard();
    // A backup the previous conversion could not put back. False when it still cannot be.
    [[nodiscard]] bool restorePendingClipboard();
    [[nodiscard]] RestoreOutcome restoreClipboard(std::chrono::milliseconds timeout);
    void forgetBackup();
    void startRestoreTimer();
    void stopRestoreTimer();

    void refreshLayouts();
    [[nodiscard]] std::optional<LayoutIndex> indexOf(HKL layout) const;

    HINSTANCE instance_ = nullptr;
    HWND window_ = nullptr;
    bool classRegistered_ = false;

    SelectionReader selection_;
    std::vector<keyboard::InstalledLayout> layouts_;  // What converter_ was built from.
    bool layoutsRead_ = false;
    LayoutConverter converter_;

    bool busy_ = false;
    bool switchLayout_ = true;

    // State of the conversion in flight.
    std::wstring published_;      // Text we render on demand while we own the clipboard.
    bool ownsClipboard_ = false;  // We put published_ on the clipboard (delayed rendering).
    bool clipboardTaken_ = false; // Somebody else emptied the clipboard after we published.
    std::set<DWORD> targetProcessIds_;
    int targetRenders_ = 0;
    int unknownRenders_ = 0;
    int foreignRenders_ = 0;
    std::chrono::steady_clock::time_point lastRelevantRender_{};
    std::optional<PendingLayout> pendingLayout_;

    // The user's clipboard, and what the conversion has put on the clipboard over it: nothing
    // while the clipboard still holds the user's own content. Kept until it is put back, also
    // beyond the conversion when the clipboard was busy then.
    clipboard::Snapshot backup_;
    std::optional<clipboard::Content> content_;
    bool restoreTimer_ = false;
    std::chrono::steady_clock::time_point restoreDeadline_{};
};

}  // namespace kurva
