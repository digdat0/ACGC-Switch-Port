# Building Animal Crossing gcNX

A Switch (libnx) build of the Animal Crossing PC port. Lineage:

- [ACreTeam/ac-decomp](https://github.com/ACreTeam/ac-decomp): the complete C decompilation (CC0)
- [flyngmt/ACGC-PC-Port](https://github.com/flyngmt/ACGC-PC-Port): PC port layer, GX → OpenGL (MIT)
- [zwaetschge/ACGC-Android-Port](https://github.com/zwaetschge/ACGC-Android-Port): 64-bit ARM + OpenGL ES 3 work this build is based on

No game assets are included. You need your own disc image of **Animal Crossing (USA), GAFE01 Rev 0**.

## How it fits in

The Switch is 64-bit ARM with OpenGL ES through mesa/nouveau, so it is very close to the Android build.
`switch/CMakeLists.txt` compiles the same sources with `TARGET_ANDROID` (ES 3 context, widescreen UI,
aspect handling) plus `TARGET_SWITCH`. `switch/switch_glue.c` implements the Android glue API:
SD card paths, the desktop-GLSL → GLSL ES rewrite, and empty touch-overlay inputs.
Shared code is changed only where Android behaviour is wrong for Switch (each spot is marked `TARGET_SWITCH`).

## Build (Windows)

Requirements: devkitPro with `switch-dev`, `switch-sdl2`, `switch-mesa`, `switch-libdrm_nouveau` and
`switch-libjpeg-turbo` installed. For the Mesa build with the persistent shader cache (recommended; without it
every start compiles all shaders), run `switch/mesa/build_mesa.sh` once first (about 8 minutes, see the script).

```bash
./switch/build.sh
```

The script uses devkitPro's msys2 `cmake` and `make`. A native Windows cmake is refused by the toolchain.

## Install

Copy `build-switch/sdcard/switch/` to the root of the SD card, then put the disc image (`.iso`, `.ciso` or
`.gcm`, any file name) next to the .nro: `sdmc:/switch/AnimalCrossing-gcNX/Animal Crossing.iso`. Keep only one
disc image there. The shaders are built into the .nro. Launch `AnimalCrossing-gcNX.nro` from the Homebrew Menu.
Use title takeover (hold R while opening a game), not applet mode, so the game gets the full memory.

Saves (Dolphin-compatible GCI files) go to `save/`, settings to `settings.ini`, and logs to
`stdout.log` / `stderr.log`, all in the same folder.
