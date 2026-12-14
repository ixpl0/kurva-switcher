[<img src="kurva.ico" alt="kurva-bober face logo" height="120">](https://github.com/ixpl0/kurva-switcher/releases)

# kurva-switcher

`kurva-switcher` is a **utility for switching keyboard layouts**, positioned as an alternative to Punto Switcher.

Typed `ghbdtn` instead of `привет`? Press `Pause` right away, and it becomes `привет`. Select any text first to convert just that. It works the other way round too.

Currently, the application only works on Windows. You can [download](https://github.com/ixpl0/kurva-switcher/releases) it if you trust the author. Alternatively, you can build it yourself using Visual Studio (see [Building](#building)). AI can assist you in this process, just as it helped the author during development in the unfamiliar language C++.

Originally, the author developed it for personal use. This was due to a lack of trust in the few existing alternatives to Punto Switcher.

## Functionality

- **Hotkey**  
  Select text and press `Pause` to retype it in the other layout. `Shift + Pause` does the same, so text selected with `Shift` and the arrow keys converts without letting go of `Shift`. Both combinations can be changed in the tray menu: *Hotkey: Pause...* and *Second hotkey: Shift+Pause...* open a dialog with a field where you simply press the new one, `Ctrl + Alt + K` or `F9` for example; `Backspace` clears the second one if a single hotkey is enough. `Ctrl + C` and `Ctrl + V` cannot be chosen: `kurva-switcher` presses them itself. When another program holds a combination (Punto Switcher, say), a notification names it, and `kurva-switcher` keeps trying every few seconds, so the hotkey becomes yours as soon as that program quits.

- **Nothing selected? The last word**  
  With nothing selected, the hotkey converts the word right before the cursor, together with the spaces after it: type `ghbdtn`, press `Pause`, get `привет`. A word is everything after the last space or line break, so punctuation typed on letter keys belongs to it (`k.,jdm` becomes `любовь`). This needs an application that tells where its cursor is through UI Automation: Notepad, Office, most Windows applications and the text fields of web pages in Chrome, Edge or Firefox do. Password boxes, read-only text and consoles are left alone.

- **Layout switching**  
  After a conversion the keyboard layout of the window switches to the one the text now belongs to, so you can just keep typing. It switches the moment the application takes the converted text, so even the keys you press right after the hotkey come out in the new layout. Can be turned off in the tray menu.

- **Any keyboard layouts**  
  The characters to swap are not a built-in Russian/English table: `kurva-switcher` asks Windows what every key produces in each of the layouts you have installed, so Ukrainian, Belarusian, German, Dvorak or a typewriter variant of Russian work the same way, and so does the `₽` on `AltGr + 8`. With three or more layouts a word goes to the layout that is active in the window when the word was not typed in it (you have already switched to the one you meant), otherwise to the layout that changes it the most: a Cyrillic word becomes Latin rather than Ukrainian.

- **Clipboard-friendly**  
  Whatever you had on the clipboard - text, images, files, formatted content - is still there after a conversion, and the converted text does not show up in the clipboard history (`Win + V`). Whatever you copy while a conversion is under way stays on the clipboard instead. When another program holds the clipboard just as the original should go back, `kurva-switcher` tries again a moment later.

- **Tray menu**  
  Right-click the kurva-switcher icon in the system tray to change the hotkeys, toggle layout switching, enable *Run at Windows startup*, open the log or the About box, or exit. Uncheck *Enabled* to switch the hotkeys off for a while, for a game or a virtual machine that wants `Pause` for itself: the icon shows inverted colors until you check it again. The menu and the dialogs follow the light or dark app mode of Windows and stay sharp on every monitor, whatever its scaling. Autostart records the full path of the executable you are running (per-user `Run` registry key, no administrator rights needed); if you later move or replace the file, the entry is repointed the next time you start the new copy.

- **Portable**  
  Settings live in `kurva-switcher.ini` next to the executable: copy the folder and they come along, delete it and nothing is left behind. If that folder cannot be written (`Program Files`, say), the file goes to `%LOCALAPPDATA%\kurva-switcher` instead; *About kurva-switcher...* in the tray menu shows which file is in use and opens it. The registry is touched only by the autostart entry, and only while it is enabled. Settings of older builds are moved out of the registry on the first start. System libraries are loaded from the Windows folder only, so a stray DLL lying next to the executable (in `Downloads`, say) is never picked up.

- **Open source**  
  Build the application from source without relying on external binaries.

- **Offline operation**  
  The application doesn't use the network.

- **Languages**  
  Toggle between English and Russian.

## How it works

Punto-style utilities have to get the selected text out of another application and put the converted text back. Most of them press `Ctrl + C`, wait a few milliseconds, press `Ctrl + V`, wait a few milliseconds more, and hope for the best. When the application is slower than the wait, the conversion does nothing - or pastes the *previous* clipboard content. `kurva-switcher` does not guess:

1. **Reading the selection.** The selected text is read through [UI Automation](https://learn.microsoft.com/windows/win32/winauto/entry-uiauto-win32) whenever the focused control exposes it (Win32, WPF, UWP, Office, Chromium and Firefox based apps, Windows Terminal, Qt...). No `Ctrl + C` is involved.
2. **The last word.** If the control says nothing is selected, the text before the cursor is read the same way and the last word of it is selected through UI Automation, as if you had selected it with the mouse. If nobody takes the converted text in the end, the cursor goes back where it was.
3. **Fallback to `Ctrl + C`.** If the control does not expose its selection, the clipboard is backed up (all formats), emptied, and `Ctrl + C` is sent. The application's copy is detected through the clipboard *sequence number*, not through a timer, so it works no matter how slow the application is - and even if the selected text is exactly what was on the clipboard before.
4. **Pasting.** The converted text is put on the clipboard with *delayed rendering*: Windows asks `kurva-switcher` for the data at the very moment the target application reads the clipboard for `Ctrl + V`. At that moment the keyboard layout of the window is switched too. Only after that read (plus a short quiet period) is the original clipboard restored. If nobody reads it, the original is restored after two seconds.
5. **Playing nice.** The original clipboard goes back only over what the conversion itself put there: a copy made meanwhile, by you or by another program, is never overwritten. If you switch to another window or field before the text is pasted, the conversion stops instead of pasting there. Modifier keys held down for the hotkey are released before `Ctrl + C` / `Ctrl + V` is sent, so the application never sees `Ctrl + Shift + V`, and releasing `Alt` or `Win` opens neither the menu bar nor the Start menu.

What every key produces in every installed layout is asked from Windows itself ([ToUnicodeEx](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-tounicodeex)) when the program starts and again whenever the set of layouts changes; keys that produce the same character everywhere (digits, say) are ignored. Each word of the selection is attributed to the layout that produces most of its characters and retyped in the other one, so mixed text such as `hello ghbdtn` becomes `руддщ привет`. Punctuation that sits on different keys (`,` / `б`, `?` / `,`, `@` / `"`...) is converted along with the letters; a character the other layout cannot produce at all stays as it is.

### Troubleshooting

*Log...* in the tray menu opens a window with a short log of every conversion: which application had focus, whether UI Automation or `Ctrl + C` was used, when the target read the clipboard, and so on. The window updates live, so reproduce the problem while it is open, then press *Copy* to paste the lines into a bug report. The same lines go to the debugger output stream, where [DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview) from Sysinternals shows them. The log never contains the text itself.

Known limitations:

- Windows does not let a normal program send keystrokes to a program running **as administrator**. Run `kurva-switcher` as administrator too if you need conversions in such windows.
- In applications that neither expose their selection nor use `Ctrl + C` for copying (some terminals, games), the hotkey sends a `Ctrl + C` that the application interprets its own way.
- Applications that read the clipboard with more than a two second delay after `Ctrl + V` get the original clipboard content back.
- Code editors such as VS Code and the JetBrains IDEs copy the whole line when nothing is selected, and they do not tell UI Automation where their cursor is. Pressing the hotkey there with nothing selected pastes the converted line at the cursor; select the text first in such editors.

## Building

Open `kurva-switcher.sln` in Visual Studio 2022 (Desktop development with C++ workload) and build the `Release | x64` configuration. The executable lands in `x64\Release\kurva-switcher.exe`; it is portable, needs no installation and no Visual C++ Redistributable (the runtime is linked in). The `.pdb` next to it is for debugging only and need not be shipped. The version number comes from `include/Version.h`; it ends up in the file properties of the executable and in the About box.

Every push is also built by [GitHub Actions](.github/workflows/build.yml); the workflow runs the unit tests for the conversion logic (`tests\LayoutConverterTest.cpp`) and for the reading of keyboard layouts from Windows (`tests\KeyboardLayoutsTest.cpp`), and publishes the executable as a build artifact.

## Future plans

- **macOS support**  
  Upcoming releases will include support for macOS.

- **Installer**  
  Currently, only the portable version is available; autostart can be enabled from the tray menu.

> **Important Notice:**  
> The author is an experienced front-end developer and not a C++ expert. That's why contributions are highly appreciated!
