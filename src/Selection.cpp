#include "Selection.h"

#include <oleauto.h>

#include <string_view>

#include "LayoutConverter.h"
#include "Log.h"

namespace kurva {

namespace {

using Microsoft::WRL::ComPtr;

// How long a single UI Automation request may block us when an application hangs.
constexpr DWORD kUiaTimeoutMs = 1500;

// How much text before the caret is looked at for the word to convert. A word that does not
// fit is left alone rather than converted in part.
constexpr int kWordWindow = 100;

// A text box smaller than this is a hidden proxy, not something the user types in.
constexpr LONG kMinimumBoxWidth = 24;
constexpr LONG kMinimumBoxHeight = 10;

bool isWebEngine(IUIAutomationElement& element) {
    BSTR framework = nullptr;
    if (FAILED(element.get_CurrentFrameworkId(&framework)) || !framework) {
        return false;
    }
    const std::wstring_view id(framework, SysStringLen(framework));
    const bool web = id == L"Chrome" || id == L"Gecko" || id == L"MicrosoftEdge" || id == L"InternetExplorer";
    SysFreeString(framework);
    return web;
}

// An <input> or <textarea> of a web page that is really on screen. Its selection is the real
// one, unlike that of the hidden text boxes editors such as Google Docs or VS Code type through
// while they draw the selection themselves.
bool isVisibleTextBox(IUIAutomationElement& element) {
    CONTROLTYPEID type = 0;
    if (FAILED(element.get_CurrentControlType(&type)) || type != UIA_EditControlTypeId) {
        return false;
    }
    BOOL offscreen = TRUE;
    if (FAILED(element.get_CurrentIsOffscreen(&offscreen)) || offscreen) {
        return false;
    }
    RECT bounds{};
    if (FAILED(element.get_CurrentBoundingRectangle(&bounds))) {
        return false;
    }
    return bounds.right - bounds.left >= kMinimumBoxWidth && bounds.bottom - bounds.top >= kMinimumBoxHeight;
}

std::optional<std::wstring> textOf(IUIAutomationTextRange& range) {
    BSTR text = nullptr;
    if (FAILED(range.GetText(-1, &text)) || !text) {
        return std::nullopt;
    }
    std::wstring result(text, SysStringLen(text));
    SysFreeString(text);
    return result;
}

// Windows Terminal and the classic console: Ctrl+V types the text at the prompt there, it does
// not replace what is selected.
bool isConsole(IUIAutomationElement& element) {
    BSTR className = nullptr;
    bool console = false;
    if (SUCCEEDED(element.get_CurrentClassName(&className)) && className) {
        const std::wstring_view name(className, SysStringLen(className));
        console = name == L"TermControl" || name == L"ConsoleWindowClass";
        SysFreeString(className);
    }
    wchar_t windowClass[64]{};
    if (!console && GetClassNameW(GetForegroundWindow(), windowClass, ARRAYSIZE(windowClass)) > 0) {
        const std::wstring_view name(windowClass);
        console = name == L"ConsoleWindowClass" || name == L"CASCADIA_HOSTING_WINDOW_CLASS" ||
                  name == L"PseudoConsoleWindow";
    }
    return console;
}

// Why the word before the caret must not be converted in this control, or nullptr.
const wchar_t* whyNotEditable(IUIAutomationElement& element, IUIAutomationTextRange& caret) {
    BOOL password = FALSE;
    if (SUCCEEDED(element.get_CurrentIsPassword(&password)) && password) {
        return L"a password box";
    }
    if (isConsole(element)) {
        return L"a console";
    }
    ComPtr<IUIAutomationValuePattern> value;
    BOOL readOnly = FALSE;
    if (SUCCEEDED(element.GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(value.GetAddressOf()))) && value &&
        SUCCEEDED(value->get_CurrentIsReadOnly(&readOnly)) && readOnly) {
        return L"read-only text";
    }
    VARIANT attribute;
    VariantInit(&attribute);
    if (SUCCEEDED(caret.GetAttributeValue(UIA_IsReadOnlyAttributeId, &attribute))) {
        const bool readOnlyText = attribute.vt == VT_BOOL && attribute.boolVal == VARIANT_TRUE;
        VariantClear(&attribute);
        if (readOnlyText) {
            return L"read-only text";
        }
    }
    return nullptr;
}

}  // namespace

SelectionReader::SelectionReader() {
    // CUIAutomation8 (Windows 8+) lets us bound how long a hung application can stall us.
    ComPtr<IUIAutomation2> automation2;
    HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(automation2.GetAddressOf()));
    if (SUCCEEDED(hr) && automation2) {
        automation2->put_ConnectionTimeout(kUiaTimeoutMs);
        automation2->put_TransactionTimeout(kUiaTimeoutMs);
        automation_ = automation2;
        return;
    }

    hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(automation_.GetAddressOf()));
    if (FAILED(hr)) {
        automation_.Reset();
        log::info(L"uia: CoCreateInstance failed (hr={:#x}); selection will always go through Ctrl+C",
                  static_cast<unsigned long>(hr));
    }
}

void SelectionReader::forget() {
    caret_.Reset();
    textPattern_.Reset();
    element_.Reset();
}

Selection SelectionReader::read() {
    forget();
    Selection result;
    if (!automation_) {
        return result;
    }

    ComPtr<IUIAutomationElement> focused;
    HRESULT hr = automation_->GetFocusedElement(focused.GetAddressOf());
    if (FAILED(hr) || !focused) {
        log::info(L"uia: no focused element (hr={:#x})", static_cast<unsigned long>(hr));
        return result;
    }

    int processId = 0;
    if (SUCCEEDED(focused->get_CurrentProcessId(&processId)) && processId > 0) {
        result.processId = static_cast<DWORD>(processId);
    }
    const bool web = isWebEngine(*focused.Get());
    result.emptyIsTrusted = !web || isVisibleTextBox(*focused.Get());

    ComPtr<IUIAutomationTextPattern> textPattern;
    hr = focused->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(textPattern.GetAddressOf()));
    if (FAILED(hr) || !textPattern) {
        log::info(L"uia: focused element of process {} has no TextPattern", result.processId);
        return result;
    }

    ComPtr<IUIAutomationTextRangeArray> ranges;
    hr = textPattern->GetSelection(ranges.GetAddressOf());
    if (FAILED(hr) || !ranges) {
        log::info(L"uia: GetSelection failed (hr={:#x})", static_cast<unsigned long>(hr));
        return result;
    }

    int count = 0;
    if (FAILED(ranges->get_Length(&count))) {
        count = 0;
    }
    ComPtr<IUIAutomationTextRange> first;
    for (int index = 0; index < count; ++index) {
        ComPtr<IUIAutomationTextRange> range;
        if (FAILED(ranges->GetElement(index, range.GetAddressOf())) || !range) {
            continue;
        }
        if (index == 0) {
            first = range;
        }
        BSTR text = nullptr;
        if (FAILED(range->GetText(-1, &text)) || !text) {
            continue;
        }
        const std::wstring_view piece(text, SysStringLen(text));
        if (!piece.empty()) {
            // Several ranges = multiple carets in a code editor; one line per caret is what
            // such editors expect to paste back.
            if (!result.text.empty()) {
                result.text += L"\r\n";
            }
            result.text.append(piece);
        }
        SysFreeString(text);
    }

    result.status = result.text.empty() ? Selection::Status::Empty : Selection::Status::Text;
    if (result.status == Selection::Status::Empty) {
        // One empty range is the caret. Some controls report no range at all, but tell where
        // the caret is through the newer TextPattern2.
        ComPtr<IUIAutomationTextRange> caret;
        if (count == 1) {
            caret = first;
        }
        ComPtr<IUIAutomationTextPattern2> textPattern2;
        if (!caret && count == 0 &&
            SUCCEEDED(focused->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(textPattern2.GetAddressOf()))) &&
            textPattern2) {
            BOOL active = FALSE;
            if (FAILED(textPattern2->GetCaretRange(&active, caret.GetAddressOf())) || !active) {
                caret.Reset();
            }
        }
        if (caret) {
            element_ = focused;
            textPattern_ = textPattern;
            caret_ = caret;
        }
    }
    log::info(L"uia: process {} reports {} selected character(s) in {} range(s){}", result.processId,
              result.text.size(), count, web ? (result.emptyIsTrusted ? L" (web text box)" : L" (web engine)") : L"");
    return result;
}

std::optional<std::wstring> SelectionReader::selectWordBeforeCaret() {
    if (!caret_ || !element_ || !textPattern_) {
        log::info(L"uia: the control does not tell where its caret is");
        return std::nullopt;
    }
    if (const wchar_t* why = whyNotEditable(*element_.Get(), *caret_.Get())) {
        log::info(L"uia: no word is converted in {}", why);
        return std::nullopt;
    }

    // The text from up to kWordWindow characters before the caret to the caret.
    ComPtr<IUIAutomationTextRange> before;
    int moved = 0;
    if (FAILED(caret_->Clone(before.GetAddressOf())) || !before ||
        FAILED(before->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, -kWordWindow, &moved))) {
        log::info(L"uia: the text before the caret cannot be read");
        return std::nullopt;
    }
    const std::optional<std::wstring> text = textOf(*before.Get());
    if (!text) {
        log::info(L"uia: the text before the caret cannot be read");
        return std::nullopt;
    }
    // A start that moved less than asked has reached the beginning of the text.
    const size_t length = lastWordLength(*text, moved > -kWordWindow);
    if (length == 0) {
        log::info(L"uia: there is no word right before the caret");
        return std::nullopt;
    }
    const std::wstring word = text->substr(text->size() - length);

    const ComPtr<IUIAutomationTextRange> range = rangeBeforeCaret(*before.Get(), word);
    if (!range) {
        log::info(L"uia: the word before the caret cannot be told apart");
        return std::nullopt;
    }
    if (FAILED(range->Select())) {
        log::info(L"uia: the control does not let the word be selected");
        return std::nullopt;
    }
    if (selectedText() != word) {
        log::info(L"uia: the control did not select the word");
        restoreCaret();
        return std::nullopt;
    }
    log::info(L"uia: selected the word before the caret, {} character(s)", word.size());
    return word;
}

// The range from the start of `word` to the caret; `before` ends at the caret with `word`. UI
// Automation counts characters its own way (a pair of surrogates may be one), so the range is
// checked against the text, and failing that the word is searched for.
ComPtr<IUIAutomationTextRange> SelectionReader::rangeBeforeCaret(IUIAutomationTextRange& before,
                                                                 const std::wstring& word) {
    ComPtr<IUIAutomationTextRange> range;
    int moved = 0;
    if (SUCCEEDED(caret_->Clone(range.GetAddressOf())) && range &&
        SUCCEEDED(range->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character,
                                            -static_cast<int>(word.size()), &moved)) &&
        textOf(*range.Get()) == word) {
        return range;
    }

    // Searched backwards, the last occurrence comes first: the one that ends at the caret.
    BSTR wanted = SysAllocStringLen(word.data(), static_cast<UINT>(word.size()));
    if (!wanted) {
        return nullptr;
    }
    ComPtr<IUIAutomationTextRange> found;
    const HRESULT hr = before.FindText(wanted, TRUE, FALSE, found.GetAddressOf());
    SysFreeString(wanted);
    int endToCaret = -1;
    if (SUCCEEDED(hr) && found &&
        SUCCEEDED(found->CompareEndpoints(TextPatternRangeEndpoint_End, caret_.Get(), TextPatternRangeEndpoint_Start,
                                          &endToCaret)) &&
        endToCaret == 0) {
        return found;
    }
    return nullptr;
}

std::optional<std::wstring> SelectionReader::selectedText() {
    ComPtr<IUIAutomationTextRangeArray> ranges;
    int count = 0;
    if (FAILED(textPattern_->GetSelection(ranges.GetAddressOf())) || !ranges || FAILED(ranges->get_Length(&count)) ||
        count != 1) {
        return std::nullopt;
    }
    ComPtr<IUIAutomationTextRange> range;
    if (FAILED(ranges->GetElement(0, range.GetAddressOf())) || !range) {
        return std::nullopt;
    }
    return textOf(*range.Get());
}

void SelectionReader::restoreCaret() {
    if (caret_ && FAILED(caret_->Select())) {
        log::info(L"uia: the caret cannot be put back");
    }
}

}  // namespace kurva
