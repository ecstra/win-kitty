#!/bin/bash
# Assemble a relocatable, self-contained Windows install tree for kitty at
# dist/kitty, suitable for packaging with the Inno Setup script next to this
# file. Run from git-bash/MSYS2; it builds everything it needs (the C
# extensions, both launchers and the Go kitten), so no separate build step.
#
# The tree mirrors the source layout (the launcher resolves everything
# relative to itself), bundles the python stdlib at pylib/lib/pythonX.Y (the
# windows-dist launcher sets its python home there) and every MinGW DLL the
# binaries and python extensions link against, so nothing outside the install
# directory is needed at runtime.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MINGW="${MINGW_ROOT:-/c/msys64/ucrt64}"
PYVER="${PYVER:-3.14}"
DIST="$ROOT/dist/kitty"
PY="$MINGW/bin/python.exe"

cd "$ROOT"
[ -x "$PY" ] || { echo "ucrt64 python not found at $PY (set MINGW_ROOT)"; exit 1; }
# The Slang compiler at the version bypy/sources.json names, which the build
# compiles kitty's shaders with and which ships for custom shaders
export SLANGC="${SLANGC:-$(cygpath -m "$LOCALAPPDATA")/slang/2026.14.1/bin/slangc.exe}"
[ -x "$SLANGC" ] || { echo "slangc not found at $SLANGC (set SLANGC)"; exit 1; }

echo "==> building kitty"
# --portable drops -march=native. Everything this script produces is meant to
# run on someone else's machine, and a native build crashes on any CPU older
# than the one that compiled it, with an illegal instruction and no message.
PYTHONUTF8=1 PATH="$MINGW/bin:$PATH" "$PY" setup.py build --portable
# The build emits .so names; Windows imports .pyd. Copy every time -- a stale
# .pyd is used silently in preference to the .so that was just built, which
# ships a package with none of the current changes in it.
cp -f kitty/fast_data_types.so kitty/fast_data_types.pyd
cp -f kitty/glfw-win32.so kitty/glfw-win32.pyd

echo "==> building windows-dist launcher"
rm -f kitty/launcher/kitty.exe kitty/launcher/kitty-console.exe
PYTHONUTF8=1 PATH="$MINGW/bin:$PATH" "$PY" setup.py build-windows-dist-launcher >/dev/null

echo "==> staging tree"
rm -rf "$DIST"
mkdir -p "$DIST"
cp __main__.py "$DIST/"
# shaders holds the GLSL the build compiles from the Slang sources, which kitty
# loads at startup, so a tree without it cannot draw anything.
cp -r kitty kittens shell-integration terminfo logo fonts shaders "$DIST/"
# Prune what the runtime does not need. Keep .py/.pyd/.so/.glsl/.conf/.json,
# the launcher exes and kitty.ico; drop sources, build litter and caches.
find "$DIST" -type d -name __pycache__ -prune -exec rm -rf {} +
find "$DIST" \( -name '*.c' -o -name '*.h' -o -name '*.go' -o -name '*.m' -o -name '*.o' \
    -o -name '*.old' -o -name '*.rc' -o -name '*.pyi' -o -name 'go.mod' -o -name 'go.sum' \) -delete

echo "==> restoring dev launcher"
DIST_LAUNCHER_BUILT=1
rm -f kitty/launcher/kitty.exe kitty/launcher/kitty-console.exe
PYTHONUTF8=1 PATH="$MINGW/bin:$PATH" "$PY" setup.py build-launcher >/dev/null

echo "==> bundling python stdlib"
mkdir -p "$DIST/pylib/lib"
cp -r "$MINGW/lib/python$PYVER" "$DIST/pylib/lib/"
for d in test idlelib tkinter turtledemo ensurepip venv pydoc_data site-packages; do
    rm -rf "$DIST/pylib/lib/python$PYVER/$d"
done
mkdir -p "$DIST/pylib/lib/python$PYVER/site-packages"
find "$DIST/pylib" -type d -name __pycache__ -prune -exec rm -rf {} +

VERSION=$("$PY" -c "import re; print(re.search(r'version: Version = Version\((\d+), (\d+), (\d+)\)', open('kitty/constants.py', encoding='utf-8').read()).expand(r'\1.\2.\3'))")

echo "==> building PATH shims"
# The bin directory is what goes on PATH: tiny static shims that forward to
# the real binaries, so the DLL-laden launcher directory never pollutes PATH.
# Each carries the version details code signing asks of a signed file.
mkdir -p "$DIST/bin" "$ROOT/build"
SHIM_VERSION=(-DKITTY_VERSION_NUMS="${VERSION//./,},0" -DKITTY_VERSION_DOTTED="$VERSION" --include-dir "$ROOT/kitty/launcher")
PATH="$MINGW/bin:$PATH" "$MINGW/bin/windres" "${SHIM_VERSION[@]}" "$ROOT/packaging/windows/shim.rc" -O coff -o "$ROOT/build/shim-kitty-rc.o"
PATH="$MINGW/bin:$PATH" "$MINGW/bin/windres" "${SHIM_VERSION[@]}" -DSHIM_KITTEN "$ROOT/packaging/windows/shim.rc" -O coff -o "$ROOT/build/shim-kitten-rc.o"
PATH="$MINGW/bin:$PATH" "$MINGW/bin/gcc" -municode -static -Os -o "$DIST/bin/kitty.exe" "$ROOT/packaging/windows/shim.c" "$ROOT/build/shim-kitty-rc.o"
PATH="$MINGW/bin:$PATH" "$MINGW/bin/gcc" -municode -static -Os -DSHIM_KITTEN -o "$DIST/bin/kitten.exe" "$ROOT/packaging/windows/shim.c" "$ROOT/build/shim-kitten-rc.o"

echo "==> collecting DLL closure"
LAUNCHER="$DIST/kitty/launcher"
OBJDUMP="$MINGW/bin/objdump.exe"
declare -A seen
queue=("$LAUNCHER/kitty.exe" "$LAUNCHER/kitty-console.exe" "$LAUNCHER/kitten.exe")
while IFS= read -r -d '' f; do queue+=("$f"); done < <(find "$DIST/kitty" "$DIST/kittens" "$DIST/pylib" \( -name '*.pyd' -o -name '*.so' \) -print0)
i=0
while [ $i -lt ${#queue[@]} ]; do
    f="${queue[$i]}"; i=$((i+1))
    while IFS= read -r dll; do
        key="${dll,,}"
        [ -n "${seen[$key]:-}" ] && continue
        seen[$key]=1
        if [ -f "$MINGW/bin/$dll" ]; then
            cp -n "$MINGW/bin/$dll" "$LAUNCHER/" 2>/dev/null || true
            queue+=("$LAUNCHER/$dll")
        fi
    done < <("$OBJDUMP" -p "$f" 2>/dev/null | awk '/DLL Name/{print $3}')
done
echo "    $(ls "$LAUNCHER"/*.dll 2>/dev/null | wc -l) DLLs bundled"

echo "==> bundling fontconfig's configuration"
# The fontconfig DLL reads its configuration from etc\fonts beside itself, and
# without it prints "Cannot load default config file" and keeps no font cache.
mkdir -p "$LAUNCHER/etc"
cp -r "$MINGW/etc/fonts" "$LAUNCHER/etc/"

echo "==> bundling the Slang compiler"
# What kitty compiles at runtime, Slang modules and GLSL, needs only slangc.exe
# and slang-compiler.dll out of the 121 MB install. kitty looks for it beside
# the launcher, which is not on PATH.
SLANG_BIN="$(dirname "$SLANGC")"
cp "$SLANG_BIN/slangc.exe" "$SLANG_BIN/slang-compiler.dll" "$LAUNCHER/"
mkdir -p "$DIST/licenses/slang"
cp -r "$SLANG_BIN/../LICENSE" "$SLANG_BIN/../LICENSES" "$DIST/licenses/slang/"

echo "==> bundling the standalone ConPTY"
# Console programs run on it when it sits beside the launcher, since the ConPTY
# inside Windows drops the escapes it does not know, kitty's graphics among them
"$ROOT/packaging/windows/fetch-conpty.sh" "$LAUNCHER"
mkdir -p "$DIST/licenses/conpty"
cp "$ROOT/packaging/windows/conpty-LICENSE" "$DIST/licenses/conpty/LICENSE"

echo "==> smoke test (clean PATH)"
SMOKE_PATH="/c/Windows/System32:/c/Windows"
if PATH="$SMOKE_PATH" "$LAUNCHER/kitten.exe" --version >/dev/null 2>&1; then
    echo "    kitten.exe OK"
else
    echo "    WARNING: kitten.exe failed with clean PATH"; exit 1
fi
if PATH="$SMOKE_PATH" PYTHONHOME= PYTHONPATH= "$LAUNCHER/kitty-console.exe" --version 2>&1 | grep -q kitty; then
    echo "    kitty-console.exe OK: $(PATH="$SMOKE_PATH" "$LAUNCHER/kitty-console.exe" --version 2>&1 | head -1)"
else
    echo "    WARNING: kitty-console.exe failed with clean PATH:"
    PATH="$SMOKE_PATH" "$LAUNCHER/kitty-console.exe" --version 2>&1 | head -5
    exit 1
fi
# The output is read whole before it is searched, since under pipefail a grep
# that stops at its first match makes the writer fail, and the pipeline with it
FONTS_RC=0
FONTS_OUT="$(PATH="$SMOKE_PATH" "$LAUNCHER/kitty-console.exe" +list-fonts </dev/null 2>&1)" || FONTS_RC=$?
if [ "$FONTS_RC" -ne 0 ] || [[ "$FONTS_OUT" == *'Fontconfig error'* ]]; then
    echo "    WARNING: kitty +list-fonts failed with clean PATH, exit $FONTS_RC:"
    echo "$FONTS_OUT" | head -5
    exit 1
else
    echo "    fontconfig OK"
fi
# kitty has to pick the bundled compiler with no SLANGC set, as a user's has none
SLANG_CHECK='import os, subprocess, sys
from kitty.constants import kitty_run_data, slangc
exe = slangc()[0]
print(exe)
bundled = os.path.dirname(os.path.abspath(exe)) == os.path.abspath(kitty_run_data["bundle_exe_dir"])
sys.exit(0 if bundled and subprocess.call([exe, "-version"]) == 0 else 1)'
SLANG_RC=0
SLANG_OUT="$(env -u SLANGC PATH="$SMOKE_PATH" "$LAUNCHER/kitty-console.exe" +runpy "$SLANG_CHECK" </dev/null 2>&1)" || SLANG_RC=$?
if [ "$SLANG_RC" -ne 0 ]; then
    echo "    WARNING: kitty does not run the bundled slangc, exit $SLANG_RC:"
    echo "$SLANG_OUT" | head -5
    exit 1
else
    echo "    slangc OK"
fi

echo "$VERSION" > "$ROOT/dist/VERSION"
echo "==> done: $DIST (version $VERSION)"
