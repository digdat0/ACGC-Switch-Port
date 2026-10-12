<p align="center">
  <img src="switch/art/gcnx_logo.png" alt="Animal Crossing gcNX" width="420">
</p>

# Animal Crossing gcNX

**The GameCube Animal Crossing, running natively on Nintendo Switch: 60 fps in handheld mode at stock clocks.**

gcNX is a homebrew port of Animal Crossing (GameCube, 2002) for Switch consoles running custom firmware. It is not
emulation. The game's own code comes from the community's complete decompilation and is compiled for the Switch's
ARM CPU. Its graphics are translated to OpenGL ES and run on the Switch GPU.

> **This release contains no game assets. Requires a USA disc image (GAFE01, ISO/GCM/CISO). Always keep a backup
> of your save files.**
>
> Unofficial fan project, not affiliated with, endorsed or sponsored by Nintendo. *Animal Crossing* is a trademark
> of Nintendo. Everything here is open source; the game's textures, models, sound, music and text are read from
> your own disc image at run time and are never part of this repository or its releases.

> **Made with AI assistance.** The Switch port was developed with Claude (Anthropic's AI coding assistant), under
> human direction and tested on real Switch hardware. The decompilation and the PC and Android
> ports it builds on are the work of their own authors (see [Credits](#credits)).

**Status: v1.0 beta.** The game is fully playable. See [Known issues](#known-issues) before you start, and back up
your save regularly.

## What you need

| | |
|---|---|
| Console | A Nintendo Switch running [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) custom firmware |
| Game | Your own disc image of **Animal Crossing (USA)**, game ID **GAFE01**, as `.iso`, `.gcm` or `.ciso`. Dolphin's compressed formats (RVZ, WIA, GCZ) and NKit images are not supported: convert them to a plain ISO in Dolphin first (right-click the game, *Convert File…*, format ISO) |
| SD card | About 1.6 GB free (the disc image is 1.4 GB) |
| Launch mode | **Title takeover**: hold **R** while starting any game, then open the Homebrew Menu. Album (applet) mode is refused: it gets too little memory |

## Install

1. Download `AnimalCrossing-gcNX.nro` from the [Releases](../../releases) page. A release contains the `.nro` and
   this README, nothing else.
2. On the SD card, create a folder for it under `switch/` (for example `switch/AnimalCrossing-gcNX/`) and put
   `AnimalCrossing-gcNX.nro` in it. The folder name doesn't matter: gcNX keeps everything in the folder the
   `.nro` is in.
3. Put your disc image in the same folder. Any file name works, but keep only one disc image there.
   ```
   sdmc:/switch/AnimalCrossing-gcNX/
   ├── AnimalCrossing-gcNX.nro
   └── Animal Crossing.iso
   ```
4. Hold **R** while starting any game, then open **Animal Crossing gcNX** in the Homebrew Menu.

The **first start** compiles the game's shaders and takes about a minute. Later starts take a few seconds.

If something is wrong (no game file, an unreadable or unsupported file, a different game or region, or Album mode), the game
shows a message explaining what to fix and exits. It never starts half-way.

## Updating

Replace `AnimalCrossing-gcNX.nro` and keep everything else. The folder holds your data:

| Folder or file | What it is | Keep it? |
|---|---|---|
| `save/` | Your town: Dolphin-compatible GCI memory card files | **Always.** Back it up before updating |
| your disc image | The game | Yes |
| `cache/` | Compiled shaders | Yes. Deleting it only makes the next start slow again |
| `settings.ini` | Settings | Optional |
| `stdout.log`, `stderr.log` | Logs, only written while [logging](#logging-and-reporting-a-problem) is on (`*.prev.log` from the run before) | No |
| `crash.log` | Written if the game crashes, even with logging off | No |

gcNX writes nothing outside the folder its `.nro` is in.

## Controls

The GameCube controller maps onto the Switch's buttons by label.

| GameCube | Switch |
|---|---|
| Control stick, C-stick | Left stick, right stick |
| A, B, X, Y | A, B, X, Y |
| Z | R |
| L, R | ZL, ZR |
| Start | + |
| D-pad | D-pad |
| *Port menu (settings, controls)* | − |

Handheld, docked and tabletop modes all work, and you can switch between them while playing.

## Settings

Press − for the settings menu. Changes apply immediately and are saved to `settings.ini`. The **Video** tab:

| Option | Default | Meaning | `settings.ini` key |
|---|---|---|---|
| Frame rate | 60 | 60, or 30 for the GameCube's own frame rate, locked and very even | `switch_fps` |
| Dynamic res | On | Lowers the render resolution in busy scenes to hold the frame rate. Off = always at the max resolution | `switch_dynamic_res` |
| Max resolution | 720p | Highest render height (480p–720p). The picture is always 16:9 and fills the screen | `switch_resolution` |
| Texture filter | On | Off = sharp, blocky textures (nearest-pixel) | `texture_filtering` |

The other tabs hold audio, controls, and gameplay options from the PC port, such as Resetti, Nook's job and the clock.
The **Gameplay** tab also has **Enable logging** (off by default), see
[Logging and reporting a problem](#logging-and-reporting-a-problem).

## Not supported

- **HD texture packs.** The PC port's `texture_pack/` folder (Dolphin-format HD packs) is not supported on the
  Switch: a full pack added about 30 s to every start and drew some areas black. gcNX ignores the folder.
- **Album (applet) mode.** Start gcNX with title takeover (hold **R** while starting a game).
- **Other regions and versions.** Only the USA release (GAFE01) works. Not the European or Japanese releases, *Dōbutsu
  no Mori+/e+*, or the Deluxe mod.
- **Compressed or trimmed disc images** (RVZ, WIA, GCZ, NKit): convert them to ISO in Dolphin first.

## Performance

In handheld mode at stock clocks the game targets 60 fps. Dynamic resolution renders busy scenes at 432p–540p
and quiet ones up to 720p, upscaled to the screen. Docked, the GPU is faster and the resolution climbs higher.
gcNX asks the system for the GPU speed retail games use in handheld mode (460 MHz), the official profile, not an
overclock. It restores the previous setting when you exit.

## Known issues

- **Invisible but solid spots from earlier versions are repaired automatically.** Builds before v1.0 could leave
  the marker of a house-plot sign behind without its sign (a memory overrun in the 64-bit build), which felt like
  bumping into an invisible rock. gcNX fixes the cause and turns any such leftover back into a sign at start-up,
  so you may notice a few new signs in your town. If you still bump into something invisible, record it with the
  [ground dump](#reporting-an-invisible-object).
- In busy areas the picture is softer (432p–480p), the trade-off for a steady 60 fps.
- The first start takes about a minute while the shaders compile.

## Logging and reporting a problem

Logging is **off by default**, so the game never writes to the SD card while you play. To turn it on:

1. Press **−** to open the settings menu and go to the **Gameplay** tab.
2. Set **Enable logging** to **On** and choose **Apply**. It takes effect at once and is remembered
   (`enable_logging = 1` in `settings.ini`).

While it is on, gcNX writes `stdout.log` and `stderr.log` into its folder. Turn it off again when you are done; it
costs a little performance.

### Reporting an invisible object

If you bump into something you can't see (it blocks you like a rock, but you can walk around it):

1. Make sure **Enable logging** is on.
2. Stand right next to the spot, hold **ZL + ZR** and click the **left stick** (L3). Do it once or twice at each
   spot; the combination does nothing while logging is off.
3. Each press writes a map of the ground around you (item ids, collision, holes) to `stdout.log`.
4. Open an issue and attach `stdout.log`, with a note of roughly where in town each spot was.

### What to attach

Turn on logging, reproduce the problem, then open an [issue](../../issues) and attach, from the gcNX folder:

- `stdout.log` and `stderr.log`, and `crash.log` if there is one. Copy them **before** starting the game again;
  the next start moves them to `*.prev.log`.
- For a crash with an Atmosphère error screen: the newest file in `sdmc:/atmosphere/crash_reports/` or
  `sdmc:/atmosphere/fatal_reports/`.
- What you were doing, and whether you were in handheld or docked mode.

## Building from source

See [switch/BUILDING.md](switch/BUILDING.md). In short: devkitPro (`switch-dev`, `switch-sdl2`, `switch-mesa`,
`switch-libjpeg-turbo`), then optionally `switch/mesa/build_mesa.sh` for the shader cache build of Mesa, then
`./switch/build.sh`. The `.nro` lands in `build-switch/sdcard/switch/AnimalCrossing-gcNX/`.

## How it works

- The game code is the [ac-decomp](https://github.com/ACreTeam/ac-decomp) decompilation, compiled as-is.
- [ACGC-PC-Port](https://github.com/flyngmt/ACGC-PC-Port) supplies the platform layer: GameCube graphics (GX) to
  OpenGL, audio, input, disc and save handling. [ACGC-Android-Port](https://github.com/zwaetschge/ACGC-Android-Port)
  added the 64-bit ARM and OpenGL ES 3 support this build starts from.
- gcNX adds the Switch layer in `switch/`: libnx/SDL2 start-up, SD card layout, crash reporting, the loading screen
  and launch checks, and a performance pass for the Switch's GPU. That pass covers dynamic resolution, a ring
  buffer for vertices, compact texture formats and mipmaps, per-vertex lighting, texture decoding on a spare CPU
  core, GPU-side screen copies, refresh-locked frame pacing, and a persistent Mesa shader cache.

## Credits

gcNX stands on a lot of other people's work. Thank you all.

- **[ACreTeam](https://github.com/ACreTeam/ac-decomp)** and the ac-decomp contributors: the complete decompilation
  of Animal Crossing, which everything here is built on (CC0 1.0).
- **[FlyingMeta](https://github.com/flyngmt/ACGC-PC-Port)** and the ACGC-PC-Port contributors, including oprel,
  chasem-dev, Marco Andronaco, Cuyler36 and Jakob Edgeworth: the PC port layer (MIT).
- **[Zwaetschge](https://github.com/zwaetschge/ACGC-Android-Port)**: the Android port, the 64-bit ARM / OpenGL ES 3
  base of this build.
- **[FIX94](https://github.com/FIX94/fixNES)**: fixNES, which runs the in-game NES games (MIT).
- **birabittoh**: the l10n branch's EUR message loader, carried in from the PC/Android ports.
- **[centollOS](https://github.com/centollOS)**: [SwitchWaker](https://github.com/centollOS/SwitchWaker)'s Switch
  GPU performance study, the source of several of the performance techniques here (MIT), and
  [SwitchWakerHD](https://github.com/centollOS/SwitchWakerHD)'s Mesa shader cache patches, used unchanged as
  `switch/mesa/patches/0001`–`0004` (MPL-2.0).
- **[devkitPro](https://devkitpro.org)**: devkitA64, libnx and the Switch ports of SDL2, Mesa and
  libjpeg-turbo, plus **[Mesa](https://mesa3d.org)**, **[SDL](https://libsdl.org)** and
  **[libjpeg-turbo](https://libjpeg-turbo.org)** themselves.
- **[Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)**: the custom firmware that makes homebrew possible.
- The gcNX logo and icon are original fan art made for this project.

Built with Claude (Anthropic's AI coding assistant) under human direction and testing on real hardware.

Full third-party notices: [THIRD_PARTY.md](THIRD_PARTY.md).

## License

- The decompiled game code (from ac-decomp) is **CC0 1.0** (public domain).
- The PC port layer (`pc/`) and the gcNX Switch layer (`switch/`) are **MIT**. See [LICENSE](LICENSE).
- `switch/mesa/patches/0001`–`0004` are **MPL-2.0** (from SwitchWakerHD). The binary links Mesa built with
  them; their source is in this repository.
- The artwork in `switch/art/` and `switch/icon.jpg` is original fan art by the gcNX author, also **MIT**.
- None of this grants any rights to Nintendo's game, characters or trademarks. You must own the game you play.
