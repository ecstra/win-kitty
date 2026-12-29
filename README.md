<p align="center">
  <img
    width="700"
    alt="win-kitty, the kitty terminal for Windows"
    src="logo/header.png" />
</p>

<h3 align="center">The kitty terminal for Windows, running natively on Windows 11</h3>

<p align="center">
  <br>
  <a href="https://github.com/ecstra/win-kitty/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/ecstra/win-kitty/actions/workflows/ci.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="GPLv3 licence" src="https://img.shields.io/badge/licence-GPLv3-yellow.svg"></a>
  <a href="https://github.com/ecstra/win-kitty/releases"><img alt="Windows 11" src="https://img.shields.io/badge/windows-11-0078D6.svg"></a>
  <a href="https://sw.kovidgoyal.net/kitty/"><img alt="kitty 0.51.1" src="https://img.shields.io/badge/kitty-0.51.1-brightgreen.svg"></a>
  <br><br>
</p>

## Overview

[kitty](https://github.com/kovidgoyal/kitty) is a fast terminal that draws everything on your graphics card. win-kitty is my unofficial port of it, so you can run the kitty terminal on Windows 11 natively. No WSL, no X server, nothing to set up first.

I built it so I could use kitty as my daily terminal on Windows, and it does that for me. It is still young and it has bugs. The things under What works are the ones I use every day, so they get the most testing.

> [!NOTE]
> I work on this in my free time, so progress might be slow. There is no roadmap and no promised dates.

> [!IMPORTANT]
> None of the Windows work is in upstream kitty. Report problems with this build [here](https://github.com/ecstra/win-kitty/issues), not on the upstream tracker.

<img alt="A kitty window on Windows 11 in the Dimmed Monokai theme over a desert wallpaper, showing split panes, a picture drawn with kitten icat, a side by side diff, PowerShell beside bash, and nano" src="site/img/tour.webp" />

## What works

* **Acrylic:** the same frosted glass background Windows Terminal has, and it stays frosted when the window loses focus.
* **Title bar:** kitty draws its own in the terminal's colours, so the whole window looks like one piece.
* **Shells:** pwsh, Windows PowerShell, cmd, and MSYS2 or Cygwin shells like zsh and bash, with shell integration for each.
* **No flicker in zsh:** MSYS2 and Cygwin shells get a real terminal of their own, so zsh stays still while you type.
* **Images:** `kitten icat`, the kitty graphics protocol, and a picture behind your terminal with `background_image`.
* **Kittens:** icat, hints, unicode_input, diff, themes, choose-files, ask and dnd.
* **Remote control:** `kitty @` over `listen_on unix:` or `listen_on tcp:`.
* **Notifications:** real Windows notifications from kitty.
* **Explorer:** an Open in kitty entry when you right click a folder.
* **Low input lag:** typing feels instant, and kitty draws at your monitor's real refresh rate.
* **Custom shaders:** the installer includes the shader compiler they need.
* **Session restore:** kitty brings back your windows, tabs and scrollback after you sign out or restart.
* **Panels:** kitty as a bar on a screen edge, behind your desktop icons, or as a drop-down terminal you show and hide with a hotkey you pick.
* **The rest of kitty:** tabs, OS windows, scrollback, mouse selection, the clipboard, ligatures, per monitor scaling, live config reload, themes that follow Windows' light or dark mode, tab titles that show the running program, launch wrappers, `kitty +` commands from any terminal, dragging files and text in and out of a window, and dragging tabs along the tab bar, into another window or out into a new one.

## What is missing

* Kittens outside kitty. Run them from a kitty window.
* The ssh kitten, `kitten ssh`. Use plain `ssh` instead.
* Drag and drop with a program running over ssh, such as the dnd kitten on another machine.
* Emoji typed at an MSYS2 zsh prompt show up in pieces like `<d83d>`. That is zsh on Cygwin and it happens in Windows Terminal too. Emoji in output are fine.

The full list, with what is still untested, is in [docs/windows-port.md](docs/windows-port.md).

## Install

1. Download `kitty-setup.exe` from the [latest release](https://github.com/ecstra/win-kitty/releases/latest).
2. Run it. My releases are not signed yet, so if Windows says the publisher is unknown, choose More info and then Run anyway.
3. Pick Install for me only, which needs no administrator prompt, or Install for all users.
4. Pick whether you want kitty on your PATH, Open in kitty in Explorer's right click menu, a desktop shortcut, and the quick access terminal started when you sign in.

An install for all users on Windows 11 also offers Open in kitty in the main right click menu, off unless you tick it, since it adds a certificate to your computer's trusted certificates.

Everything kitty needs comes with it. For a silent install, run

```
kitty-setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
```

## Configuration

kitty reads `%USERPROFILE%\.config\kitty\kitty.conf`, the same place it uses on Linux. It does not look in `%APPDATA%`.

1. Make the folder `%USERPROFILE%\.config\kitty`, since the installer does not.
2. For the theme, font and glass in the animation at the top, copy `kitty.conf` and the `kitty-themes` folder from [example/.config/kitty](example/.config/kitty) into it.

Save the file and kitty picks up the change without a restart. To keep your config somewhere else, set `KITTY_CONFIG_DIRECTORY`.

## Problems

Open an [issue](https://github.com/ecstra/win-kitty/issues) and say what you did, what you saw, your Windows version and which shell you were in. [CONTRIBUTING.md](CONTRIBUTING.md) has the rest. If it also happens on Linux or macOS, it belongs on the [upstream tracker](https://github.com/kovidgoyal/kitty/issues).

## Build

1. Install [MSYS2](https://www.msys2.org/) and open its UCRT64 shell with `C:\msys64\msys2_shell.cmd -ucrt64`.
2. Install the toolchain.

   ```bash
   pacman -S --needed \
       base-devel \
       unzip \
       mingw-w64-ucrt-x86_64-gcc \
       mingw-w64-ucrt-x86_64-pkgconf \
       mingw-w64-ucrt-x86_64-python \
       mingw-w64-ucrt-x86_64-go \
       mingw-w64-ucrt-x86_64-harfbuzz \
       mingw-w64-ucrt-x86_64-freetype \
       mingw-w64-ucrt-x86_64-fontconfig \
       mingw-w64-ucrt-x86_64-cairo \
       mingw-w64-ucrt-x86_64-libpng \
       mingw-w64-ucrt-x86_64-xxhash \
       mingw-w64-ucrt-x86_64-openssl \
       mingw-w64-ucrt-x86_64-ncurses \
       mingw-w64-ucrt-x86_64-lcms2 \
       mingw-w64-ucrt-x86_64-ruff \
       mingw-w64-ucrt-x86_64-glslang
   ```

3. Install [Inno Setup](https://jrsoftware.org/isinfo.php) and the Windows SDK, which the installer step needs.

   ```powershell
   winget install JRSoftware.InnoSetup
   ```

4. Put Symbols Nerd Font Mono in `fonts/`, unless you have it installed already.

   ```bash
   mkdir -p /tmp/nerd fonts
   curl -fsSL -o /tmp/nerd.tar.xz https://github.com/ryanoasis/nerd-fonts/releases/latest/download/NerdFontsSymbolsOnly.tar.xz
   tar -xf /tmp/nerd.tar.xz -C /tmp/nerd
   cp /tmp/nerd/SymbolsNerdFontMono-Regular.ttf fonts/
   ```

5. Get the Slang shader compiler at the version in `bypy/sources.json`, and point `SLANGC` at it. An older one, such as the Vulkan SDK's, writes shaders the build rejects.

   ```bash
   mkdir -p /tmp/slang
   curl -fsSL -o /tmp/slang.tar.gz https://github.com/shader-slang/slang/releases/download/v2026.14.1/slang-2026.14.1-windows-x86_64.tar.gz
   tar -xzf /tmp/slang.tar.gz -C /tmp/slang
   export SLANGC="$(cygpath -m /tmp/slang/bin/slangc.exe)"
   ```

6. Build the installer. It lands in `dist/kitty-setup.exe`.

   ```bash
   ./packaging/windows/make-installer.sh
   ```

Outside a UCRT64 shell, run `export GOROOT=/ucrt64/lib/go` first, or Go cannot find its own standard library.

## Documentation

* [example/.config/kitty](example/.config/kitty): a working config with notes on what behaves differently on Windows.
* [docs/windows-port.md](docs/windows-port.md): installing, building, the Windows defaults, and what is not there yet.
* [docs/windows-changelog.md](docs/windows-changelog.md): what changed in each release.
* [docs/windows-internals.md](docs/windows-internals.md): how each Windows piece works.
* [docs/decisions.md](docs/decisions.md): why things were done the way they were.
* [Code signing policy](docs/code-signing-policy.md): how releases are built and signed, and who approves them.

## Credits

kitty is made by [Kovid Goyal](https://github.com/kovidgoyal), and everything that makes it good is his work. This fork adds the Windows port, by **ecstra**. The [upstream documentation](https://sw.kovidgoyal.net/kitty/) applies here too.

If win-kitty is useful to you, you can [sponsor me](https://github.com/sponsors/ecstra). That supports my work, not kitty itself, which you can support on [Kovid's page](https://sw.kovidgoyal.net/kitty/support/).

Licensed under GPLv3, the same as upstream.
