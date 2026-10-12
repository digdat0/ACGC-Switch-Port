#!/bin/bash
# Build the Switch port:  ./switch/build.sh [extra make args]
# Needs devkitPro (devkitA64, libnx, switch-sdl2, switch-mesa, switch-tools, and its msys2 cmake + make).
# Output: build-switch/sdcard/switch/AnimalCrossing-gcNX/ -> copy to the SD card root, put the disc image next to the .nro.
set -e
cd "$(dirname "$0")/.."

DKP="${DEVKITPRO:-/opt/devkitpro}"
RUN=()
if [ -d /c/devkitPro ]; then
    # Windows. devkitPro's cmake must run from its own msys2 (it refuses a native Windows cmake), and
    # variables exported here do not survive the hop from Git Bash into that msys2, so they are passed
    # with its env.exe. gcc needs a Windows temp dir (it falls back to C:\Windows otherwise).
    mkdir -p build-switch/tmp
    T="$(cygpath -m "$PWD/build-switch/tmp")"
    RUN=(/c/devkitPro/msys2/usr/bin/env.exe
         "PATH=/opt/devkitpro/msys2/usr/bin:/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:/usr/bin"
         DEVKITPRO=/opt/devkitpro TMPDIR="$T" TMP="$T" TEMP="$T")
    DKP=/opt/devkitpro
else
    export DEVKITPRO="$DKP"
fi

[ -f build-switch/Makefile ] || "${RUN[@]}" cmake -S switch -B build-switch -G "Unix Makefiles" \
    -DCMAKE_TOOLCHAIN_FILE="$DKP/cmake/Switch.cmake"
"${RUN[@]}" cmake --build build-switch -j"$(nproc)" -- "$@"
