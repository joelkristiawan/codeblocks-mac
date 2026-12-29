#!/bin/bash
# Builds Code::Blocks for Apple Silicon into build/app/CodeBlocks.app.
# Needs the Xcode Command Line Tools and: brew install wxwidgets@3.2 pkgconf
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
case "$ROOT" in *" "*) echo "Error: the folder path must not contain spaces." >&2; exit 1 ;; esac
command -v brew >/dev/null || { echo "Error: Homebrew is required (https://brew.sh)." >&2; exit 1; }
WX_CONFIG="$(brew --prefix wxwidgets@3.2)/bin/wx-config-3.2"
[ -x "$WX_CONFIG" ] || { echo "Error: run 'brew install wxwidgets@3.2 pkgconf' first." >&2; exit 1; }
export PATH="$(brew --prefix)/bin:$PATH"

# A git checkout does not keep file times, which would make "make" try to
# regenerate the shipped configure files. These overrides stop that.
NOREGEN=(ACLOCAL=true AUTOCONF=true AUTOHEADER=true AUTOMAKE=true)

mkdir -p "$BUILD/obj" "$BUILD/app"
cd "$BUILD/obj"
"$ROOT/source/configure" --prefix="$BUILD/install" --with-wx-config="$WX_CONFIG"
make -j"$(sysctl -n hw.ncpu)" "${NOREGEN[@]}"
make install "${NOREGEN[@]}"

# The LLDB debugger plugin is built separately from the main build
make -C "$ROOT/source/src/plugins/debugger_dap" -f Makefile.macos \
    PREFIX="$BUILD/install" WX_CONFIG="$WX_CONFIG" BUILDDIR="$BUILD/obj/debugger_dap" install

cd "$BUILD/app"
rm -rf CodeBlocks.app
bash "$BUILD/obj/bundle.sh"
echo "Done: $BUILD/app/CodeBlocks.app"
