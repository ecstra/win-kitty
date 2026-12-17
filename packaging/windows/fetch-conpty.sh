#!/bin/bash
# Put Microsoft's standalone ConPTY, conpty.dll and the OpenConsole.exe it
# starts, beside kitty.exe, where kitty looks for it. The ConPTY inside Windows
# renders a screen of its own and drops the escapes it does not know, kitty's
# graphics protocol among them, while this one passes them through.
#
#   packaging/windows/fetch-conpty.sh [DEST]   DEST defaults to kitty/launcher
#
# The two files come from one NuGet package at a pinned version, checked
# against its hash, since a conpty.dll and an OpenConsole.exe from different
# versions crash the program they host. make-dist.sh ships Microsoft's MIT
# licence with them, from conpty-LICENSE beside this script, as the package
# names its licence without carrying the text.
set -euo pipefail

VERSION=1.25.261109001
SHA256=3d77f535df848e44225c2a8912ac844fecb23f3057732b639f3034b587496f09
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DEST="${1:-$ROOT/kitty/launcher}"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
pkg="microsoft.windows.console.conpty"
curl -fsSL -o "$work/conpty.nupkg" "https://api.nuget.org/v3-flatcontainer/$pkg/$VERSION/$pkg.$VERSION.nupkg"
echo "$SHA256  $work/conpty.nupkg" | sha256sum -c --quiet -
unzip -q "$work/conpty.nupkg" runtimes/win-x64/native/conpty.dll build/native/runtimes/x64/OpenConsole.exe -d "$work/pkg"
mkdir -p "$DEST"
cp -f "$work/pkg/runtimes/win-x64/native/conpty.dll" "$work/pkg/build/native/runtimes/x64/OpenConsole.exe" "$DEST/"
echo "ConPTY $VERSION is in $DEST"
