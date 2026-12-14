#pragma once

#include <windows.h>

// What the dialogs of the tray menu have in common.
namespace kurva::dialogs {

// The program shows one modal dialog at a time. Each dialog reports itself here, so that a
// click on the tray icon brings it back instead of opening the menu underneath it.
void registerOpen(HWND dialog);
void registerClosed(HWND dialog);

// Brings the open dialog to the front. False when none is open.
bool focusOpen();

// Moves the dialog to the middle of the monitor with the mouse pointer: the user has just
// clicked the tray menu there, not necessarily on the primary monitor where DS_CENTER puts it.
// A monitor with another scale lays the dialog out anew on the way (WM_DPICHANGED).
void centerOnMouseMonitor(HWND dialog);

// The DPI of the monitor the window is on: 96 at 100 % scaling, 168 at 175 %. The system DPI
// on a Windows too old to tell (before Windows 10 1607).
[[nodiscard]] UINT dpiOf(HWND window);

// GetSystemMetrics at the given DPI: the size of an icon on that monitor, say.
[[nodiscard]] int systemMetricFor(int index, UINT dpi);

// Posted by a dialog to itself on WM_DPICHANGED. By the time it arrives Windows has laid the
// dialog out for the new DPI (per-monitor v2 does that for dialogs), and the fonts and sizes the
// dialog made itself can be made again to match.
inline constexpr UINT kAfterDpiChange = WM_APP + 100;

// The dialog's font at `percent` of its size, optionally bold and in another face (nullptr
// keeps the face). nullptr on failure. The caller deletes it (DeleteObject) once no control
// uses it any more.
[[nodiscard]] HFONT deriveFont(HWND dialog, int percent, bool bold, const wchar_t* face);

}  // namespace kurva::dialogs
