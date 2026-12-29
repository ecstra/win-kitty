#!/bin/bash
# Build the kitty Windows installer: assembles the dist tree (make-dist.sh)
# and compiles it into dist/kitty-setup.exe with Inno Setup.
#
#   make-installer.sh [version]
#
# A release passes its full version, such as 0.51.1-win.3. Windows and winget
# tell two releases of one kitty version apart by it alone.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"

"$HERE/make-dist.sh"
"$HERE/make-shellext.sh"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$HERE/make-installer-art.ps1")"

ISCC=""
for c in "$LOCALAPPDATA/Programs/Inno Setup 6/ISCC.exe" \
         "/c/Program Files (x86)/Inno Setup 6/ISCC.exe" \
         "/c/Program Files/Inno Setup 6/ISCC.exe"; do
    [ -f "$c" ] && ISCC="$c" && break
done
[ -n "$ISCC" ] || { echo "Inno Setup not found; install it (winget install JRSoftware.InnoSetup)"; exit 1; }

KITTY_VERSION="$(cat "$ROOT/dist/VERSION" 2>/dev/null || echo 0.48.0)"
VERSION="${1:-$KITTY_VERSION}"
case "$VERSION" in
    "$KITTY_VERSION" | "$KITTY_VERSION"-win.[0-9]*) ;;
    *) echo "$VERSION is no release of kitty $KITTY_VERSION, which would be such as $KITTY_VERSION-win.1"; exit 1 ;;
esac
echo "==> compiling installer (version $VERSION)"
MSYS2_ARG_CONV_EXCL="/D" "$ISCC" "/DAppVersion=$VERSION" "$HERE/kitty.iss" | tail -3
ls -la "$ROOT"/dist/kitty-setup.exe
