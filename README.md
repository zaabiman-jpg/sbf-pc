<p align="center">
  <img src="docs/banner.jpg" alt="SBF-PC: Sega Bass Fishing as a native Windows game" width="100%">
</p>

<p align="center">
  <img alt="Platform: Windows x64" src="https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-0078D6">
  <img alt="Licence: GPL-2.0" src="https://img.shields.io/badge/licence-GPL--2.0-blue">
  <img alt="Release: v1.0.0" src="https://img.shields.io/badge/release-v1.0.0-2ea44f">
  <img alt="Bring your own disc" src="https://img.shields.io/badge/disc-bring%20your%20own-orange">
</p>

<p align="center"><b>The 1999 Dreamcast classic, running as a real Windows program: no emulator, sharp at any size, 60 fps.</b></p>

> [!IMPORTANT]
> Unofficial fan project, not affiliated with or endorsed by SEGA. **No SEGA code or data is included.** You need your own dump of the USA disc. Setup builds the game on your PC from it.

## Features

- 🎣 **The whole game**: Arcade, Original (Tournament with saves), Practice at all six areas in every weather and time of day, Options, rankings and the attract demo
- ⚡ **Native code**: the game's own code, translated to C and compiled for x64. It runs at a locked 60 fps
- 🔍 **Up to 4x resolution**: picks the sharpest picture for your window or screen, up to 2560x1920
- 🖥️ **Widescreen** 16:9 option for the 3D scene, with fullscreen on F11 or Alt+Enter
- 🎮 **Gamepad**: Xbox-style controllers with Dreamcast layout and hot-plug, plus keys you can change
- 💾 **Saves**: a virtual memory card, `vmu_a1.bin`
- 🔊 **Original sound**: the game's own sound driver runs unchanged, so music and effects match the Dreamcast
- ✅ **Checked against the original**: compared frame by frame with the disc running in an emulator

## Screenshots

<table>
  <tr>
    <td width="50%"><img src="docs/screenshots/lodge.jpg" alt="Choosing a lure at the Lodge"><br><sub>Choosing a lure at the Lodge</sub></td>
    <td width="50%"><img src="docs/screenshots/underwater.jpg" alt="A bass going for the lure"><br><sub>A bass going for the lure</sub></td>
  </tr>
  <tr>
    <td><img src="docs/screenshots/fight.jpg" alt="Fish on: the bass jumps"><br><sub>Fish on: the bass jumps</sub></td>
    <td><img src="docs/screenshots/tournament.jpg" alt="Tournament stage intro"><br><sub>Tournament stage intro</sub></td>
  </tr>
</table>

<sub>Screenshots of this port running at 1280x960.</sub>

## Quick start

**You need:** Windows 10 or 11 (64-bit) with an OpenGL 3.3 graphics card, about 1 GB free during setup, and a dump of **Sega Bass Fishing (USA)**, MK-51006, version 1.000. The dump can be a `.cue` + `.bin` (Redump) or a `.gdi` with its tracks.

1. Download **SBF-PC-Setup.zip** from [Releases](../../releases) and unzip the whole folder.
2. Double-click **Setup.cmd**.
3. Next to *Disc image*, press **Browse...** and pick your `.cue` or `.gdi`.
4. Choose an install folder, or keep the default.
5. Press **Build**. Setup checks every file on the disc, then translates and compiles the game. This takes about a minute.
6. Press **Play**. From then on, start `sbf.exe` in the install folder.

<p align="center"><img src="docs/screenshots/setup.png" alt="The setup window" width="480"></p>

Nothing to install and no internet connection needed: the compiler and Python come in the zip.

<details>
<summary><b>🎮 Controls</b></summary>

| Dreamcast | Controller (Xbox layout) | Keyboard |
|---|---|---|
| A: confirm, cast | A | Enter or Z |
| B: back | B | Backspace or X |
| X / Y | X / Y | A / S |
| Start: pause | Menu | Space or Esc (Enter also works on PRESS START screens) |
| D-pad | D-pad | Arrow keys |
| Analog stick: aim, lure action | Left stick | I / J / K / L |
| L / R triggers: R reels in, pull further to reel faster | LT / RT | Q / W |
| Fullscreen | | F11 or Alt+Enter |

Controllers can be plugged in or out at any time.
</details>

<details>
<summary><b>⚙️ settings.ini</b></summary>

`settings.ini` is in the install folder.

| Setting | Default | What it does |
|---|---|---|
| `render_scale` | `auto` | Internal resolution. `auto` matches the window, so a big window or fullscreen stays sharp. `1` is the original 640x480, `2` is 1280x960, up to `4` |
| `window_scale` | `2` | Starting window size, as a multiple of 640x480 |
| `fullscreen` | `0` | `1` starts fullscreen |
| `vsync` | `1` | Waits for the display's refresh (no tearing) |
| `widescreen` | `0` | `1` makes the 3D scene 16:9; menus and HUD stay 4:3 |
| `key_a = Return, Z` ... | | Keyboard keys for each Dreamcast control (SDL key names) |
| `disc_track` | set by Setup | Where your disc image's data track is |

Saves are in `vmu_a1.bin` next to `sbf.exe`. Keep it if you reinstall.
</details>

<details>
<summary><b>❓ FAQ and troubleshooting</b></summary>

**Setup says my disc doesn't match.**
Only an unmodified dump of the USA release, version 1.000, works. Other regions, other versions, and patched or damaged images are refused, and the message names the files that differ. Redump-verified dumps work.

**I have a .chd.**
Convert it with `chdman extractcd -i game.chd -o game.cue` (chdman comes with MAME), then pick the `.cue`.

**I moved my disc image.**
Run Setup again and pick the new location. Settings and saves are kept.

**Does it need the disc after setup?**
Yes. The game streams the lakes, fish and music from your disc image while it plays, as the Dreamcast does from the GD-ROM. Leave the image where Setup found it.

**The game won't start or shows an error.**
Look in `sbf.log` in the install folder; Setup writes `setup.log` there too. Update your graphics driver (OpenGL 3.3 is needed).

**The water surface flashes when I'm underwater.**
That's the original game: the surface seen from below pulses on a half-second cycle on the Dreamcast too.
</details>

<details>
<summary><b>🛠️ Building from source</b></summary>

Setup *is* the build: `setup/sbf_setup.py` runs dcrecomp's translator on the disc's `1ST_READ.BIN` and `BUPPGM.BIN`, then compiles `source/` with Zig (`zig cc`, target `x86_64-windows-gnu`) and links SDL2 and GLEW from `deps/`. To run it without the window:

```powershell
tools\python\python.exe -I setup\sbf_setup.py --disc "D:\path\to\Sega Bass Fishing (USA).cue" --out "D:\Games\Sega Bass Fishing"
```

Add `--check-only` to check a disc image and do nothing else. `tools/make_package.ps1` assembles the player zip, and `tools/scan_package.py` proves that a folder contains no disc code, data or text.
</details>

## How it works

Sega Bass Fishing's program is SH-4 machine code. [dcrecomp](https://github.com/sp00nznet/dcrecomp)'s static recompiler translates it, function by function, into C. The C is compiled into a normal Windows executable, so nothing is emulated instruction by instruction while you play.

Around the game code, a runtime does the Dreamcast hardware's jobs:
- **PowerVR2** graphics are drawn with OpenGL, with the PVR's sorting, fog and blending.
- The **AICA** sound chip has its ARM7 running the game's own sound driver.
- The **GD-ROM** drive reads your disc image.
- The **Maple** bus provides the controller and memory card.
- The timers and interrupts are reproduced too.

Setup's disc check uses only file names, sizes and SHA-1 hashes (`setup/disc_manifest.txt`). Everything game-specific is made on your PC.

## Credits

- **[dcrecomp](https://github.com/sp00nznet/dcrecomp)**, the Dreamcast static recompilation framework (GPL-2.0). It is included with this port's changes in `source/dcrecomp`.
- **[SDL2](https://libsdl.org)** (zlib) and **[GLEW](https://glew.sourceforge.net)** (Modified BSD / MIT). Their licences are in `deps/licenses`.
- **[Zig](https://ziglang.org)** (MIT) and **[Python](https://python.org)** (PSF) are bundled unmodified to build on your PC.
- **[Flycast](https://github.com/flyinghead/flycast)** was the reference the port was compared against. None of its code is included.

## Licence and legal

This port's code is free software under the **GNU General Public License v2**. See [LICENSE](LICENSE).

*Sega Bass Fishing* is © SEGA. This is an unofficial fan project, not affiliated with or endorsed by SEGA. It contains no SEGA code or data. You must own the game.
