#!/bin/bash
# CMAKE_CXX_COMPILER_LAUNCHER for the Switch build: compile, then rename the global operator new/delete
# symbols in the object (switch/game_new.syms).
#
# The game replaces ::operator new/delete with JKRHeap allocators (src/static/JSystem/JKernel/JKRHeap.cpp),
# which return NULL until the game has created its heaps. On PC and Android the GL driver is a separate
# library with its own allocator; on Switch Mesa is linked statically into the same .nro, so it would get
# the game's allocator and crash in eglCreateContext (nv50_ir target library: new -> NULL). Renaming the
# symbols in every object we compile keeps the game on JKRHeap and leaves Mesa and libstdc++ on malloc.
"$@" || exit $?
out=
while [ $# -gt 0 ]; do
    [ "$1" = "-o" ] && out="$2"
    shift
done
[ -n "$out" ] && aarch64-none-elf-objcopy --redefine-syms="$(dirname "$0")/game_new.syms" "$out"
