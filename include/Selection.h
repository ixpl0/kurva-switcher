#pragma once

#include <windows.h>

#include <objbase.h>  // Must precede the UI Automation headers when WIN32_LEAN_AND_MEAN is defined.
#include <uiautomation.h>
#include <wrl/client.h>

#include <optional>
#include <string>

namespace kurva {

struct Selection {
    enum class Status {
        Unsupported,  // The focused control does not expose its selection; use Ctrl+C.
        Empty,        // The control says nothing is selected.
        Text,         // Selected text was read without touching the clipboard.
    };

    Status status = Status::Unsupported;
    std::wstring text;
    // Process that owns the focused control (0 if unknown). It is the process that will
    // read the clipboard when we send Ctrl+V.
    DWORD processId = 0;
    // Web engines put focus on hidden proxy inputs (Google Docs, code editors, ...), so
    // "nothing selected" from them is not to be trusted; other frameworks, and the text boxes
    // of a web page that are really on screen, report the real selection, and their "Empty"
    // means we can safely skip Ctrl+C.
    bool emptyIsTrusted = true;
};

// Reads the selected text of the focused control through UI Automation.
// COM must be initialized on the calling thread before the reader is created.
class SelectionReader {
public:
    SelectionReader();

    SelectionReader(const SelectionReader&) = delete;
    SelectionReader& operator=(const SelectionReader&) = delete;

    [[nodiscard]] bool available() const noexcept { return automation_ != nullptr; }

    // When nothing is selected, the reader keeps the control and its caret for
    // selectWordBeforeCaret().
    [[nodiscard]] Selection read();

    // After read() found nothing selected: selects the word that ends at the caret, with the
    // spaces between it and the caret, and returns that text. Nothing when there is no word on
    // the caret's line, when the control is a password box, read-only text or a console, or
    // when it does not let its selection be set.
    [[nodiscard]] std::optional<std::wstring> selectWordBeforeCaret();

    // Takes selectWordBeforeCaret() back: the caret where it was, nothing selected.
    void restoreCaret();

private:
    void forget();
    [[nodiscard]] Microsoft::WRL::ComPtr<IUIAutomationTextRange> rangeBeforeCaret(IUIAutomationTextRange& before,
                                                                                  const std::wstring& word);
    [[nodiscard]] std::optional<std::wstring> selectedText();

    Microsoft::WRL::ComPtr<IUIAutomation> automation_;
    // From the last read() that found nothing selected.
    Microsoft::WRL::ComPtr<IUIAutomationElement> element_;
    Microsoft::WRL::ComPtr<IUIAutomationTextPattern> textPattern_;
    Microsoft::WRL::ComPtr<IUIAutomationTextRange> caret_;
};

}  // namespace kurva
