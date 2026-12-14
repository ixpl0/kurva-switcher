#pragma once

#include <windows.h>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kurva::clipboard {

// Opens the clipboard, retrying (and pumping messages meanwhile) until it succeeds or
// the timeout expires; closes it on destruction. Pumping matters: while we own the
// clipboard with delayed rendering, another application may be holding it open and
// waiting for *our* WM_RENDERFORMAT answer. A zero timeout makes one attempt and pumps
// nothing, for callers that must not dispatch messages (a timer handler, say).
class Lock {
public:
    Lock(HWND owner, std::chrono::milliseconds timeout);
    ~Lock();

    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

    [[nodiscard]] bool isOpen() const noexcept { return open_; }

private:
    bool open_ = false;
};

// Copies bytes into a new movable HGLOBAL suitable for SetClipboardData. nullptr on failure.
[[nodiscard]] HGLOBAL makeGlobal(const void* bytes, size_t size);

// Text in the representation of a clipboard text format (CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT).
[[nodiscard]] HGLOBAL makeTextGlobal(std::wstring_view text, UINT format);

// Marks the current clipboard content as "do not record in the clipboard history (Win+V)
// and do not sync to other devices". The clipboard must be open.
void addHistoryOptOut();

struct Text {
    std::wstring text;   // CF_UNICODETEXT; empty when the clipboard holds no text.
    DWORD sequence = 0;  // The clipboard sequence number of the content the text was read from.
};

// Reads CF_UNICODETEXT. nullopt if the clipboard could not be opened. The sequence number is
// taken while the clipboard is open: whoever wrote the content has closed the clipboard by then,
// and closing it after a write changes the number once more.
[[nodiscard]] std::optional<Text> readUnicodeText(HWND owner, std::chrono::milliseconds timeout);

// The clipboard content a snapshot may be put back over: what a conversion left there, never
// what somebody copied since.
struct Content {
    // Content our own window put there. It is ours until somebody empties the clipboard, which
    // makes them the owner; formats added without emptying it (the late part of a copy we asked
    // for, say) do not make it anybody else's.
    HWND owner = nullptr;
    // Content of somebody else (owner null), such as the copy Ctrl+C made: the clipboard
    // sequence number it had. Any change since counts as new content.
    DWORD sequence = 0;

    // Whether the clipboard still holds this content. Ask while the clipboard is open: then
    // nobody can change it before the answer is used.
    [[nodiscard]] bool isCurrent() const;
};

enum class RestoreResult {
    Restored,  // The clipboard holds the snapshot again.
    Busy,      // The clipboard could not be opened or emptied; nothing was touched.
    Replaced,  // The clipboard holds new content now; it was left alone.
};

// A private copy of everything on the clipboard that can be put back later.
class Snapshot {
public:
    Snapshot() = default;
    ~Snapshot();

    Snapshot(Snapshot&& other) noexcept;
    Snapshot& operator=(Snapshot&& other) noexcept;
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

    // Copies the current clipboard contents. Returns false if the clipboard could not be opened.
    bool capture(HWND owner, std::chrono::milliseconds timeout);

    [[nodiscard]] bool captured() const noexcept { return captured_; }
    [[nodiscard]] size_t formatCount() const noexcept { return entries_.size(); }

    // Puts the copy back, but only over `content`: if the clipboard holds anything else by now,
    // somebody copied it after the snapshot was taken and it stays. The snapshot is used up
    // once it is restored; after Busy or Replaced it is still there.
    RestoreResult restore(HWND owner, const Content& content, std::chrono::milliseconds timeout);

private:
    struct Entry {
        UINT format = 0;
        HANDLE handle = nullptr;
        bool isEnhMetafile = false;
    };

    static void freeHandle(Entry& entry) noexcept;
    void release() noexcept;

    std::vector<Entry> entries_;
    bool captured_ = false;
};

}  // namespace kurva::clipboard
