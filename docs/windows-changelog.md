# Changelog

What changed in each release of kitty for Windows, newest first. What upstream kitty changed is in [its own changelog](https://sw.kovidgoyal.net/kitty/changelog/).

## 0.51.1-win.4 (2026-12-31)

Based on kitty 0.51.1.

### Fixed

- Ctrl+Shift+F6 shows kitty's debug report and copies it. It only showed an error before.
- A program that asks kitty which system it runs on gets `Windows` as the answer. It got none before.

### Changed

- Windows' list of installed apps shows the full version, such as `0.51.1-win.4`, and names me as the publisher.

## 0.51.1-win.3 (2026-12-22)

Based on kitty 0.51.1.

### Fixed

- Security: a file name can no longer run a command when your editor, or another program you set in kitty or a kitten, is a `.cmd` or `.bat` file, as VS Code's `code` is. Windows read a character such as `&` in the name as its own, and a program in a kitty window, on a server too, can ask kitty to open the editor on a file it names. Names with `&`, `%` or a space now reach such a program whole. An argument with a line break, or one too long for these files, is refused with an error, and `notify_on_cmd_finish` gives them a command of many lines as one line.
- `open_url_with`, `command_on_bell` and `notify_on_cmd_finish` can name a `.cmd` or `.bat` file without its extension, as in `code`, which was not found before. One named without its folder is looked for on your PATH only, so a file of the same name in the folder you are in no longer runs in its place.
- Bells work, in PowerShell and cmd as in MSYS2 and Cygwin shells. They sound, flash the taskbar while kitty is in the background, mark the tab, and run `command_on_bell` even while kitty has focus. `enable_audio_bell`, `bell_path` with a WAV file and `window_alert_on_bell` do their job.
- kitty no longer types a space and a Backspace into PowerShell, cmd or another Windows program after a full screen program closes, which could reach a program that had opened an editor.
- kitty started from a terminal no longer prints an error there each time a window opens with PowerShell, cmd or another Windows program.
- A window with an MSYS2 or Cygwin shell, such as zsh, no longer closes now and then right as it opens.
- Letters outside ASCII work on kitty's command line, so Open in kitty opens a folder such as `Données` instead of doing nothing. kitty also finds its config folder when the name of your Windows account folder has such a letter.
- A program that does not exist or cannot start, from the command line, `launch` or a session, opens a window that says why, as on Linux. kitty no longer quits or fails the launch over it. A missing MSYS2 or Cygwin shell says so too, where its window closed without a word.
- kitty's error windows no longer show each line further to the right than the last.
- `kitty +open` opens a file named by a Windows path, such as `C:\folder\notes.txt`, where it took the drive letter for a protocol before. A relative path and a share work too, a `#`, `?` or `%` in the name stays part of it, and Notepad opens the file instead of looking for one with `--` in its name.
- In your own launch and open actions, `$FILE_PATH` is a path Windows programs open, such as `C:\folder\notes.txt`, for a `file:///C:/folder/notes.txt` link too, and for one MSYS2 programs print as `file:///c/folder/notes.txt`. A `path` rule such as `c:/folder/*` matches all of them.

## 0.51.1-win.2 (2026-12-17)

Based on kitty 0.51.1.

### Fixed

- `set_background_opacity +0.1` and `-0.1` step the opacity up and down again, with blur on or off, instead of setting the same value on every press. `kitten @ set-background-opacity --toggle` toggles back, and `kitten @ ls` reports the opacity you set.
- Images from Windows programs such as Neovim with snacks.image show up, instead of empty boxes. kitty now ships Microsoft's standalone ConPTY, the one Windows Terminal uses, which passes them through where the ConPTY inside Windows dropped them.
- A program can no longer make kitty send your Windows login hash to another machine by asking it to edit a file or clone a window in a folder on a network share, even one hidden behind a variable. Such requests are refused, as are ones that name a device.

### Changed

- Building from source needs `unzip`, for Microsoft's standalone ConPTY, which the installer build fetches itself and `./packaging/windows/fetch-conpty.sh` puts beside a plain build.

## 0.51.1-win.1 (2026-12-01)

Based on kitty 0.51.1.

### Fixed

- With the acrylic background on, the window could show only the background, with no text and no cursor.
- Completing a path that starts with a backslash, such as `\Windows`, now looks in the root of the current drive.
- Files the ssh kitten copies from inside your home folder no longer arrive on the remote with backslashes in their names.
- The ssh kitten asks for `--dest` when you copy a file from outside your home folder, instead of putting it in a folder named after the drive on the remote.
- `kitten run-shell` goes back to the shell that ran it, zsh, pwsh or cmd, instead of opening cmd. Kittens now find programs on your PATH by their name alone, without the `.exe`.
- Pressing Ctrl+C no longer leaves the shell or program a kitten started running in the background, where it read your typing alongside the next shell.
- With `cursor_trail` on, resizing or maximizing the window no longer sends the cursor flying in from the side. It stays in its cell.
- Kittens such as choose-files no longer go blank when you resize the window while one is open.
- The cursor no longer flashes off and on while you type in PowerShell.
- Many kitty.conf settings that did nothing on Windows now work. The pointer hides while you type (`mouse_hide_wait`), `focus_follows_mouse` moves between kitty windows, `confirm_os_window_close` asks when you set it, saving kitty.conf reloads it, `resize_in_steps` snaps to whole cells, and `clear_selection_on_clipboard_loss` notices other programs copying.
- `command_on_bell` and background launches, such as `launch --type=background`, run instead of failing with an error.
- The window keeps its size and place across restarts instead of growing and drifting a little each time.
- Changing the background opacity while kitty runs works with blur on, and an opacity of 1 is fully opaque.
- Keypad keys, the modifier keys on their own, and the mouse back and forward buttons can be bound. More pointer shapes show their own cursor.
- A tab bar on the left or right starts below the title bar, and a precision touchpad scrolls smoothly instead of a line at a time.
- `KITTY_OS` is `windows`, and kitty opens files to edit in Notepad when no other editor is found.
- A program can no longer make kitty send your Windows login hash to another machine by naming an image file on a network share. Such paths are refused before kitty touches them.
- The pipe kittens use to draw no longer accepts connections from other machines.
- The installed kitty no longer prints "Fontconfig error: Cannot load default config file", and keeps a font cache, so it finds fonts faster.
- Windows opened after the first one, a dragged out tab among them, no longer draw their window borders and the edges of the tab bar in random colours, often black.
- With a see-through background, the space beside the tabs no longer shows as a solid dark strip.
- Characters typed with AltGr, such as @ on a German layout, no longer arrive with an escape code in front of them.
- Alt with a letter, such as Alt+B in a shell, no longer types the letter as well, which also left stray text like `5;4uS` behind after Shift+Alt+S.
- Shortcuts with the left Ctrl and Alt work on layouts that have AltGr, instead of typing the AltGr character. Where no shortcut is set, they still type it.
- A background process reports its real exit code, including codes above 255 and crash codes.
- `launch --hold` keeps the window open after its program exits.
- New windows and tabs opened from an MSYS2 or Cygwin shell start in the folder the shell is in, rather than the one it started in.
- A session saved with `save_as_session` reopens an MSYS2 or Cygwin shell's window in the folder the shell was in, instead of your home folder.
- A window kitty puts back on a screen with different scaling from the main one, from a saved session or a remembered position, keeps its size instead of growing by that scaling.
- Alt or Ctrl with a key on a keyboard layout other than US goes out as that layout's character, with the US key at that place for programs to fall back on, as on Linux, so Alt+ß on German sends `ESC -` rather than `ESC [`.
- A window's program reports its real exit code, which `kitten @ launch --wait-for-child-to-exit` gives back, instead of always 0.
- `kitten @ run` runs its program and returns its output, instead of timing out, and a background process reports its exit while kitty sits idle.
- `kitty --single-instance` starts, and a second start opens its window in the kitty already running, its folder, arguments and environment whole when they hold letters outside ASCII. With `--wait-for-single-instance-window-close` it returns once that window closes.
- Images named by a path with accented letters, such as `café.png`, load.
- Uninstalling kitty installed for everyone removes the certificate its Explorer menu added, and the menu entry of every account. The shortcuts of such an install start in the home folder of whoever opens them, and Open in kitty on a drive opens its root.
- A hidden kitty window closes when another program asks it to, even with `confirm_os_window_close` set, instead of waiting on a question in a window no one can see.
- The themes kitten refreshes its list of themes once its saved copy is old, where Windows refused to replace a file it still held open.
- `background_image` and `window_logo_path` show their picture. Loading it failed on Windows for every picture.

### Added

- Dragging tabs. Drag one along the tab bar to move it, onto another kitty window to move it there, or out of kitty to open it in a new window where you drop it. Escape cancels.
- Dragging selected text or a link out of kitty into other programs. A link to a file drops as the file, which Explorer copies.
- Remote control over a Unix socket, `listen_on unix:PATH`.
- `kitty +list-fonts` and the other `kitty +` commands, and the full `kitty --help`, print in any terminal, PowerShell included.
- The installer can install kitty for you only, with no administrator prompt, which is now the default, or for everyone as before. It follows Windows' light or dark mode, with kitty's cat on its pages.
- Custom shaders, `custom_shaders`. The installer now includes the shader compiler they need.
- `restore_session_after_logout`. kitty saves its windows, tabs and scrollback when you sign out, restart or shut down, and brings them back the next time it starts.
- Tab titles can show the program running in a window, `{tab.active_exe}`, and how much memory a tab's programs use, `{tab.children_mem_usage}`. `confirm_os_window_close` with `count-background` counts programs left running in the background.
- Launch wrappers, `launch_wrapper.py`.
- Typing with an input method, such as Japanese, Chinese or Korean. The text you are composing shows at the cursor, and the list of words opens beside it.
- `remap_modifiers`.
- Automatic color themes switch as soon as you change Windows between light and dark.
- Panels, `kitten panel`. kitty can sit as a bar on a screen edge that maximised windows leave free, above other windows, or behind your desktop icons like a live wallpaper.
- The quick access terminal, `kitten quick-access-terminal`, a kitty that drops down from the top of the screen and hides again when you run it again, or on a hotkey you set with `hotkey` in quick-access-terminal.conf, which the next run picks up when you change it. The installer can start it hidden when you sign in.
- The dnd kitten, and drag and drop for programs inside kitty, which can take every format a drop offers, copy or move files and folders from this machine, and drag their own data out to other programs and other kitty windows.

### Changed

- Updated from kitty 0.48.0 to 0.51.1.
- The desktop-ui kitten is marked Linux only, since it serves Linux's desktop portals.
- Open in kitty in the main Windows 11 right click menu is an installer option, off unless you tick it, since it adds a certificate to the computer's trusted certificates. Open in kitty under Show more options stays on as before.
- kitty's programs and its installer show win-kitty and their version in their file details.
- Building from source now uses the MSYS2 UCRT64 toolchain instead of MINGW64, which MSYS2 is retiring, and needs the Slang shader compiler.

## 0.48.0-win.1 (2026-07-24)

The first release, kitty 0.48.0 running natively on Windows 11.

### Added

- Acrylic background, the same one Windows Terminal has.
- A title bar in the terminal's colours, so the window looks like one piece.
- pwsh, cmd and MSYS2 shells, each on the right kind of terminal.
- Kittens, the real Go ones.
- Images through icat and the graphics protocol.
- Remote control over TCP.
- Windows notifications.
- Open in kitty in the Explorer menu.
- Low input lag.
- Config lives in `%USERPROFILE%\.config\kitty\`, the same place as on Linux.
