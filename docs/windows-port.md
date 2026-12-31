# kitty on Windows

This is a native Windows build of kitty. It runs on Windows directly, with no WSL, no X server, and no Cygwin layer under the terminal itself. Windows console programs run through the pseudoconsole API (ConPTY), on Microsoft's standalone ConPTY that kitty ships, the same one Windows Terminal uses. MSYS2 and Cygwin shells run on a real Cygwin pty instead, which keeps conhost out of the way. Everything is drawn with OpenGL, the same rendering path kitty uses on every other platform.

For how the pieces work, read [windows-internals.md](windows-internals.md). For why they are built that way, read [decisions.md](decisions.md).

## Requirements

Windows 11. The acrylic and the rounded title bar are built on composition
features Windows 10 does not have. Nothing in the build or the installer checks
the version, so it will start on Windows 10, but it is neither targeted nor
tested there and the chrome will not look right.

## Status

This is a young port and it has plenty of bugs. Daily use works, and the parts listed under "What works" have been used enough to trust, but anything off that path is likely to be rough or broken. Expect to hit things nobody has hit yet.

Bug reports for the Windows build belong on the fork at https://github.com/ecstra/win-kitty and not on the upstream kitty tracker. None of this code is upstream, so upstream cannot act on it. See [CONTRIBUTING.md](../CONTRIBUTING.md).

## Installing

Run `dist/kitty-setup.exe`. It first asks whether to install for you only or for everyone.

- For me only, the default, needs no administrator rights. kitty goes into `%LOCALAPPDATA%\Programs\kitty`, and its Start menu entry, PATH entry, Run entry and Explorer menu are yours alone.
- For everyone asks for administrator rights and installs into `C:\Program Files\kitty` for every user of the machine.

An upgrade keeps the choice the earlier install made. The installer follows Windows' light or dark mode.

The installer offers four optional tasks.

- Add kitty to your PATH: puts `<install>\bin` on your PATH, or the machine's for everyone, so `kitty` and `kitten` work in any terminal.
- Add "Open in kitty" to the Explorer right click menu: appears under "Show more options". An install for everyone on Windows 11 offers one more option, off unless you tick it, that also puts it in the main Windows 11 menu of the account the installer ran as. That option adds the certificate of this kitty build to the computer's trusted certificates, which the installer warns of, see [windows-internals.md](windows-internals.md).
- Create a desktop shortcut: off by default.
- Start the quick access terminal hidden when you sign in: off by default. The quick access terminal holds the hotkey you set for it only while it runs, so this makes the hotkey work from the start.

A Start menu entry is always created. To install without any prompts, run it with the silent flags, and `/CURRENTUSER` or `/ALLUSERS` to pick the install.

```
dist\kitty-setup.exe /CURRENTUSER /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
```

Close any running kitty first. The source tree keeps its own development build at `kitty\launcher\kitty.exe`, which the installer never touches.

## What works

- Window creation, OpenGL rendering, live resizing, and per monitor DPI scaling.
- Any Windows console program as the shell. cmd.exe, Windows PowerShell, and pwsh all run. Pick one with the `shell` option in kitty.conf. A shell or program that is missing or cannot start opens a window that says why and waits for a key.
- MSYS2 and Cygwin shells such as zsh and bash, on a real pty, with shell integration.
- Keyboard input, including the ctrl and alt shortcuts, the function keys, and the arrow keys. With Alt or Ctrl, a key on a layout other than US goes out as that layout's own character, with the US key at that place for programs and kitty's shortcuts to fall back on, as on Linux. So Ctrl+С on Russian still sends Ctrl+C, and Alt+ß on German sends ESC - where it sent ESC [. Shortcuts follow the layout's characters as they do on Linux, so on French AZERTY kitty_mod+1 to kitty_mod+0 do not fire from the number row, whose keys type &, é and the rest. On a layout with AltGr, the left Ctrl and Alt together run a kitty shortcut when one is set on that key, and otherwise type the AltGr character, as in Windows Terminal. The AltGr key always types.
- `kitty --single-instance`, which hands a second start to the kitty already running, with `--wait-for-single-instance-window-close` waiting until that window closes.
- `remap_modifiers`, for keys, mouse clicks and scrolling.
- Automatic color themes, which follow Windows as you switch it between light and dark.
- Custom shaders, `custom_shaders`. The installer ships the part of the Slang compiler kitty builds them with.
- `restore_session_after_logout`. When you sign out, restart or shut down, kitty saves its windows, tabs and scrollback, and the next kitty you start brings them back.
- `{tab.active_exe}`, `{tab.active_oldest_exe}` and `{tab.children_mem_usage}` in tab titles, and the `count-background` part of `confirm_os_window_close`. The program in front is the shell while it waits at its prompt, which needs shell integration, and otherwise the newest program the window started.
- A launch wrapper, `launch_wrapper.py`, and `launch --hold`. A wrapper that reads its command line again, such as `cmd /c`, can split the command it is handed, so pass it one that needs no quoting.
- `.cmd` and `.bat` files, such as VS Code's `code`, as your editor, in `launch`, as a launch wrapper, in options such as `open_url_with` and `command_on_bell`, and as the programs the diff and choose-files kittens run for you. A file name with `&`, `%` or a space reaches them whole, and nothing in it runs as a command. A script of your own that takes the quotes off, as `%~1` does, has to put them back, as in `"%~1"`, or cmd.exe reads the name as commands again. These files cannot take an argument with a line break or a command line over 8191 characters, where each `%` counts as eight, so kitty refuses those with an error. `notify_on_cmd_finish` gives them a command of many lines with spaces for the line breaks. In `open_url_with`, `command_on_bell` and `notify_on_cmd_finish`, kitty looks for such a file on PATH only, so one that is elsewhere needs its path.
- Tabs and OS windows. Closing one OS window leaves the others alone.
- Bells, with a sound, a taskbar flash while kitty is in the background, a mark on the tab and `command_on_bell`.
- Scrollback, mouse selection, and the real Windows clipboard for copy and paste.
- Dropping files and text onto a window, which pastes the paths or the text, and dragging a selection or a link out of a window into another program. A link to a file, such as one `ls --hyperlink` prints, drops as the file itself, which Explorer copies and never moves. That holds for the paths MSYS2, Cygwin and WSL shells print too, such as `/home/me` or `/mnt/c/Users`, but not for a WSL path outside `/mnt`, which drops as a link.
- `kitty +list-fonts`, `kitty +runpy` and the other `kitty +` commands, `kitty --help` and `kitty --version`, from any terminal, cmd and pwsh alike.
- `kitty +open` with a file's path as Windows writes it, a relative one or a share among them, and your own `launch-actions.conf` and `open-actions.conf`. `$FILE_PATH` there is the path as Windows writes it. A `path` rule takes forward slashes and names the drive as `c:/folder/*` or `/c:/folder/*`. One written for the links MSYS2 and Cygwin programs print, as `/c/folder/*`, matches those links too.
- Transparency. With `background_blur` on you get the real Windows 11 acrylic material, matched to what Windows Terminal shows, and it stays put when the window loses focus.
- A custom title bar that matches the terminal background, with rounded corners and minimize, maximize, and close buttons.
- Kittens, run from inside kitty. icat, hints, unicode_input, themes, ask, diff, choose-files, and the confirmation prompts all work.
- Panels, `kitten panel` and `launch --type=os-panel`. A panel on a screen edge holds its strip of the screen, so maximised windows leave it free, takes it again when Explorer restarts, and gives it back when it closes or hides. The top and overlay layers stay above other windows, the default bottom layer stays under them, and the background layer sits behind the desktop icons like a live wallpaper. Where Windows does not allow that, the background panel falls back to a window kept at the very bottom, over the icons. A panel that takes no focus, the panel kitten's default, never takes the keyboard, neither when it shows nor when you click it. Panels keep out of the taskbar and Alt+Tab.
- The quick access terminal, `kitten quick-access-terminal`, a kitty that drops down from the top of the screen. Running it again shows or hides it. A global hotkey can do the same, such as `hotkey ctrl+alt+grave` in quick-access-terminal.conf, which kitty registers itself while the quick access terminal runs. None is set unless you set one. Its modifiers can be ctrl, alt, shift and super, and kitty refuses any other, kitty_mod, hyper and meta among them, as an invalid hotkey. When you change the hotkey, or set it back to `none`, the next run of the kitten registers the new one or gives the old one up, with no restart.
- Desktop notifications, shown as real Windows toasts.
- Config reloading, including a theme applied from the themes kitten showing up without a restart.
- Windows specific defaults, so an empty kitty.conf already looks right. See below.

## What is not there yet

Known missing, and confirmed so.

- A panel above the Start menu, the taskbar's pop ups and the rest of the Windows shell. Even the overlay layer stays under those, since going above them needs a signed program installed with special Windows rights.
- A background panel behind the desktop icons that lives through a restart of Explorer. Explorer takes the window behind the icons along when it restarts, so kitty closes the panel, and you start it again.
- Drag and drop with a program behind ssh, such as the dnd kitten run on another machine. Windows' console drops kitty's drag and drop messages from what that program reads, so it never hears of a drop, and a drag it starts is never asked for its data, which leaves the program you drop it on with nothing.
- Abstract Unix sockets, `listen_on unix:@name`, which Windows does not have. Use a path, such as `unix:kitty.sock`.
- The kitty shell, the `kitty_shell` action on kitty_mod+escape. Its window opens blank and takes no keys.
- The ssh kitten, `kitten ssh`. It stops with an error before it connects, since it hands its data to kitty in shared memory, which this port does not have. Use plain `ssh` instead.

kitty.conf options that do nothing or only part of their job on Windows yet.

- `bell_path` plays WAV files only. A file Windows cannot play, such as an MP3 or a WAV in a format it does not know, gives the default Windows sound. A bell that rings while the file still plays adds no sound.
- The scrollback pager, `scrollback_pager` and the actions that open it, such as ctrl+shift+h. The pager gets no scrollback, and the default `less` is not on a stock Windows PATH.
- Fullscreen, the `toggle_fullscreen` action.
- A size in cells, such as `initial_window_width 100c`, for a window placed across the border of two screens with different scaling, by `remember_window_position`, a session or `--position`. When the window, sized for either screen, would sit mostly on the other, it opens with the columns and lines that other screen's scaling gives, such as about 50 of 100 columns with a 200% screen left of a 100% one.
- `hide_window_decorations`. With `yes` the window cannot be resized or moved with the mouse, and `titlebar-only` does nothing.
- `env read_from_shell`, which imports nothing.
- `notify_on_cmd_finish`. The toast shows, but clicking it does not focus the window, and `clear_on` does not remove it.
- The 6 pixel resize band along the window's edges takes clicks meant for a tab bar at the bottom and for the scrollbar of the rightmost window. A maximized window has no band.
- Custom pointer images. Every shape name maps to the nearest cursor Windows has.
- `touch_scroll_multiplier` and `pixel_scroll`. A touchpad scrolls smoothly, by the wheel settings, but not by the pixel.
- Remote control from a background process, `remote_control_script`, `launch --type=background --allow-remote-control` and `kitten @ run --allow-remote-control`. The process runs, without a way back to kitty, and has to be something Windows starts by itself, such as an `.exe` or a `.bat`, so a Python or shell script is given with its interpreter.
- `update_check_interval`.
- `close_on_child_death`. A window always closes when its shell exits.
- `forward_stdio` and `menu_map`, which have nothing on Windows to attach to yet.

Deliberate, not missing.

- Kittens refuse to start outside kitty. On Windows a kitten needs kitty's own input and output path, and in another terminal it misbehaves in ways that look like bugs, so it exits with a message. Inside kitty every ported kitten works.
- The desktop-ui kitten, marked `(Linux only)` in the `kitten` command list. It is a backend for the desktop portals of Linux, which Windows does not have.
- kitty refuses an edit or clone request, such as `kitten edit-in-kitty` and `clone-in-kitty` send, that names a path starting with two backslashes, such as a share at `\\server\share`, a WSL folder under `\\wsl.localhost` or a device at `\\.\COM1`, also when a variable such as `%LOGONSERVER%` stands for it. Any program in a window can send these requests, and kitty touching such a path would have Windows sign in there with your login hash. Files on a mapped network drive, such as `Z:`, open as before.

Not tested, so treat as unknown rather than working.

- The file transfer kitten, and anything else that expects a Unix host environment.
- Sessions, watchers, and startup scripts.
- Typing with an input method, such as Japanese, Chinese or Korean. kitty should draw the text being composed at its cursor and open the list of words to pick from beside it, but nobody with such a keyboard has tried it yet.
- The dnd kitten, and other programs inside kitty that take drops or start drags of their own through kitty's drag and drop protocol. A drop hands them every format the drag offers under a mime type name, and the dnd kitten copies or moves files and folders dropped from this machine, leaving out a junction inside a dropped folder, as it leaves out other special files. A drag of theirs supplies its data once the program it is dropped on asks, another kitty window among them, where a shell gets the text or the list of files pasted.

## Remote control

`kitty @` works on Windows over a Unix socket or a TCP address. Put this in kitty.conf:

    allow_remote_control yes
    listen_on unix:kitty

A relative path lands in the temp folder, with kitty's process id added when
it comes from kitty.conf, as on Linux. A path under `/tmp`, such as
`unix:/tmp/mykitty` from kitty's own docs, lands in your own temp folder,
`AppData\Local\Temp`, for kitty and `kitten @` alike, whatever temp folder an
MSYS2 shell sets. The socket file goes away when kitty
exits. The address goes into `KITTY_LISTEN_ON` for every child, so `kitten @ ls`
inside a kitty window needs no `--to`. From outside, pass it with
`--to unix:PATH`. Abstract sockets, `unix:@name`, exist only on Linux.

CPython does not build Unix sockets on Windows
([python/cpython#77589](https://github.com/python/cpython/issues/77589)),
though Windows has had them since build 17063, so kitty's C code makes the
socket and hands it to the same accept loop the TCP one uses. As on Linux,
kitty lets in only a client running as the same Windows user, which it learns
from the client's process id through `SIO_AF_UNIX_GETPEERPID`. A kitty run as
administrator also turns away that user's ordinary, unelevated programs, the
line Linux draws between root and the user.

A TCP address works too:

    listen_on tcp:127.0.0.1:0

A port of 0 asks the OS for a free one, which is what kitty does with a `tcp:`
address from the config file anyway.

Most of this was already in place. `parse_address_spec` and `expand_listen_on`
have always handled `tcp:` and `tcp6:`, the client in `remote_control.py` is
written against whatever family it is handed, the Go side resolves `tcp:`
through `utils.ParseSocketAddress`, and the accept loop lives in C in
`talk_loop`, where wincompat's `poll()` already routes socket descriptors to
`WSAPoll` rather than treating them as pipes. Two things were in the way.

The first stopped the listener existing at all: `boss.listen_on` tested
`socket.AF_UNIX` for every address family rather than only for `unix:`, so a
`tcp:` address raised `AttributeError` on Windows before it could bind, and the
caller reported that as a vague "Invalid listen_on, ignoring".

The second stopped any command being understood, and was visible only as a bare
`MemoryError` on stderr. `peer_message_received` is called with a `y#` format,
whose length argument is a `Py_ssize_t`, and the length was being cast to `int`.
On the SysV ABI that argument still lands in a register and writing its low half
zeroes the top, so the bug is invisible on Linux and macOS. Win64 passes only
four arguments in registers, which puts this one first on the stack, where four
bytes of stale stack were read as the top half of the length. Every remote
control command therefore arrived with a nonsense size.

One difference worth knowing. A Unix socket is a filesystem object and carries
its permissions, and kitty also checks that the client runs as the same user. A
loopback TCP port has neither, so any process on the machine that can reach the
port can drive kitty. Prefer `unix:`, or set `remote_control_password` if you
use TCP.

## Kittens run as kitten.exe, not through Python

Most kittens exist twice in this tree: an older Python implementation under
`kittens/`, and the Go one that `kitten.exe` provides. kitty chooses between them
with `wrapped_kitten_names()`, whose contents are baked into the build as the
`WRAPPED_KITTENS` define.

That define was being dropped on Windows, so the list arrived empty and every
kitten went down the Python path. The result was confusing rather than obviously
broken: kittens whose Python version still works here, such as `ask` behind tab
renaming and the paste confirmation, ran but in a reduced form, missing things
like arrow key navigation. Kittens whose Python version needs more terminal
machinery than exists here, `hints` and `unicode_input`, did nothing at all, so
`ctrl+shift+e` and `ctrl+shift+u` appeared dead.

The cause was in `setup.py`. `get_source_specific_defines` compares the source
path against literals written with forward slashes, while `find_c_files` builds
those paths with `os.path.join`, so on Windows they arrive as
`kitty\data-types.c` and match nothing. Every define it hands out was lost:
`WRAPPED_KITTENS` and `KITTY_VCS_REV` from `data-types.c`, the version numbers
from `screen.c`, `HAS_COPY_FILE_RANGE` from `fast-file-copy.c`, and the whole
`library_paths` lookup. It went unnoticed because `wincompat/win_prelude.h`
carries an `#ifndef WRAPPED_KITTENS` fallback of `""`, which turned a missing
define into an empty list rather than a compile error.

Only `vt-parser-dump.c` escaped, because it is appended as a hardcoded forward
slash literal rather than through `os.path.join`, which is why `--dump-commands`
worked while everything around it did not.

## Configuration

kitty reads `%USERPROFILE%\.config\kitty\kitty.conf`, which expands to
`C:\Users\<user>\.config\kitty\kitty.conf`. That is `.config` in the
home folder, the same place kitty uses on Linux, rather than `%APPDATA%`. The
launcher resolves it in `get_config_dir` in `kitty/launcher/utils.h`, which
checks `XDG_CONFIG_HOME` first and then `~/.config`. Setting
`KITTY_CONFIG_DIRECTORY` overrides both.

The folder is not created for you. A working config, commented for the options
where Windows differs, is in `example/.config/kitty`. Copy `kitty.conf` and the
`kitty-themes` folder next to it into your own `.config\kitty`.

Config reloading works, so edits show up without a restart, and with
`auto_reload_config` on, the default, saving kitty.conf is enough.

Write paths in commands, such as `shell`, `editor` or `scrollback_pager`, with
forward slashes, as in `shell C:/msys64/usr/bin/zsh.exe`, or inside single
quotes. kitty splits these values the way a POSIX shell does, where a bare
backslash escapes the character after it and is dropped.

`KITTY_OS` is `windows`, so `include ${KITTY_OS}.conf` picks up a
`windows.conf` beside kitty.conf. With no editor configured and none found,
kitty opens files to edit in Notepad.

## Shells

Windows console programs get a pseudoconsole, which is how a Windows terminal normally talks to a shell. kitty ships Microsoft's standalone ConPTY for it, the one Windows Terminal uses, which passes a program's escapes through untouched, so images from Windows programs such as Neovim reach kitty. If its two files are missing beside `kitty.exe`, or cannot start, kitty falls back to the ConPTY inside Windows, which drops those images. That one can also ring bells no program rang, so in a window on it a bell makes no sound and no taskbar flash, and marks the tab and runs `command_on_bell` only while kitty is in the background.

MSYS2 and Cygwin shells are detected from their own directory and started through the pty bridge instead, so they run on a genuine Cygwin pty. This is what stops the cursor bouncing and the flicker you otherwise get from conhost redrawing on its own cadence. kitty also copies its terminfo entry into the MSYS2 tree the first time, because the MSYS2 runtime only turns on console support for native Windows programs when it can find the terminfo for `$TERM`.

To turn the bridge off and use a pseudoconsole for these shells too, set `KITTY_NO_CYGWIN_PTY=1` in the environment.

## What this port adds that other platforms do not have

Things here that exist only because the platform needed them. The internals doc explains each one.

- ConPTY spawning: Windows console programs run on a pseudoconsole, created at the real window size, from Microsoft's standalone ConPTY, `conpty.dll` and `OpenConsole.exe`, shipped beside `kitty.exe`.
- The Cygwin pty bridge: MSYS2 and Cygwin shells run on a genuine Cygwin pty, which is what removes the cursor bouncing and flicker conhost causes. `KITTY_NO_CYGWIN_PTY=1` turns it off.
- terminfo installed into the MSYS2 tree, so native Windows programs run from those shells get keyboard input and the right size.
- A title bar drawn by kitty, with caption buttons, matching the terminal background.
- Windows 11 acrylic built as a Windows.UI.Composition effect graph, the same recipe WinUI's AcrylicBrush uses, so it matches Windows Terminal and keeps the material and the transparency when the window loses focus.
- `background_opacity` scaled by the factor WinUI applies, so the same number means the same thing here as in Windows Terminal.
- Desktop notifications as real Windows toasts.
- An "Open in kitty" entry in both the modern and the classic Explorer menus.
- An installer that adds a Start menu entry, a PATH entry through small forwarding shims, and an optional desktop shortcut.
- A 1 ms timer resolution request in kitty and in the bridge, which is where most of the typing latency went.
- The real monitor refresh rate, rather than an assumed 60 Hz.
- A side channel pipe that carries kitten output and the graphics protocol around conhost.
- Config reloading over a named Windows event, since there is no SIGUSR1.
- A default shell of pwsh, then powershell.exe, then cmd.
- Shell integration for pwsh and for cmd, alongside the usual zsh and bash through MSYS2.

## Windows defaults

An empty config gets these built in. An explicit setting in kitty.conf still wins.

- `window_padding_width 1 10 10 10`: a small top padding, because the title bar strip already spaces the top, and normal padding on the other three sides.
- `placement_strategy top-left`: the grid sits just under the title bar instead of floating in the centre.
- `confirm_os_window_close 0`: closing a window does not prompt, which is how Windows terminals behave. A window that does not show, such as the quick access terminal while hidden, closes without the prompt even when you set it, since kitty would ask inside that window.
- `mouse_map ctrl+left` opens the link under the cursor, matching Windows Terminal and the GNOME terminals. Upstream's `ctrl+shift+left` and plain click still work.

## Building from source

You need the MSYS2 UCRT64 toolchain, the UCRT64 build of Python 3, and Go on PATH. Install the packages from an MSYS2 UCRT64 shell (`C:\msys64\msys2_shell.cmd -ucrt64`); the README lists the full `pacman -S` command. Run the build from git-bash or an MSYS2 shell.

```
PATH="/c/msys64/ucrt64/bin:$PATH" PYTHONUTF8=1 /c/msys64/ucrt64/bin/python.exe setup.py build
```

Putting the ucrt64 bin directory first matters. The compiler loads its own DLLs through PATH, and without it the build fails while working out the target architecture.

The build also compiles kitty's Slang shaders to GLSL and checks them, so it needs `glslangValidator` on PATH, from the `mingw-w64-ucrt-x86_64-glslang` package, and `slangc` at the version `bypy/sources.json` names, found through the `SLANGC` variable or PATH. An older `slangc`, such as the one in the Vulkan SDK, writes GLSL the check rejects. The README shows how to fetch the right one.

Run `./packaging/windows/fetch-conpty.sh` once to put Microsoft's standalone ConPTY beside the launcher, where kitty looks for it. It needs `unzip`. A build without it runs programs on the ConPTY inside Windows, and the tests that need the standalone one skip.

The build emits `.so` names and Windows imports `.pyd`, so copy both extensions afterwards. A stale `.pyd` is imported silently in preference to the `.so` you just built, which is a good way to test a binary that has none of your changes in it.

```
cp -f kitty/fast_data_types.so kitty/fast_data_types.pyd
cp -f kitty/glfw-win32.so kitty/glfw-win32.pyd
```

Run the result with `kitty\launcher\kitty.exe`.

That build is tuned to the CPU it was compiled on. Pass `--portable` for one
that runs anywhere, which is what the packaging scripts do, since a native
build crashes on an older CPU with an illegal instruction and no message.

## Building the installer

One command does everything. It builds kitty including the `.pyd` copy, builds both launchers and the Go `kitten` binary, assembles the self contained tree at `dist/kitty` with the Python standard library and every MinGW DLL the binaries need, smoke tests that tree with a clean PATH, builds and signs the Explorer shell extension, draws the installer's art, and compiles `dist/kitty-setup.exe` with Inno Setup 6.7 or newer.

```
./packaging/windows/make-installer.sh
```

There is no need to build separately first. For a release, pass its full version, as in `make-installer.sh 0.51.1-win.4`, which Windows then shows in its list of installed apps. `dist/install.log` records what the installer did.

## Where the Windows code lives

- `kitty/child.c` and `kitty/child.py`: spawning children, the pseudoconsole, resizing, and choosing the pty bridge for MSYS2 and Cygwin shells.
- `shell-integration/msys2/pty-bridge.py`: the bridge that runs those shells on a real Cygwin pty.
- `kitty/wincompat/`: small shims for the POSIX calls the rest of the code assumes, such as `pipe2` and `poll`.
- `glfw/win32_window.c`: the window, the custom frame, the caption buttons, keyboard translation, and transparency.
- `glfw/win32_acrylic.c`: the acrylic material, its composition tree, and the swapchain that carries the OpenGL output.
- `glfw/win32_init.c`: the main loop, timers, and the timer resolution request.
- `glfw/caption_icons.h`: the caption button icons as embedded pixels.
- `kitty/state.c`: reserves the title bar strip at the top of the OS window.
- `packaging/windows/`: the installer, the Explorer shell extension, and the PATH shims.
