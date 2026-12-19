# Sega Bass Fishing PC port v1.0.0

First release. A native Windows build of Sega Bass Fishing (Dreamcast, USA, MK-51006 v1.000), made on your PC from your own disc image.

## What's in it

- **Setup** (`Setup.cmd`): pick your `.cue` or `.gdi`. It checks the disc file by file against the original release, translates the game's code to C and compiles it with the bundled compiler. No Visual Studio, no Python install and no internet are needed.
- **The whole game**: Arcade, Original (Tournament, with saves on a virtual memory card), Practice at all six areas in every weather and time of day, Options (sound test, stereo/mono, controls), rankings and the attract demo.
- **Matches the Dreamcast**: compared side by side with Flycast. Scenery, water, fog, sky, HUD, menus, culling, transparency sorting, colours, music and sound effects (the original sound driver runs unchanged on an emulated ARM7). It holds 60 fps.
- **PC options**: sharp rendering at any window size (`render_scale = auto`), fullscreen (F11 / Alt+Enter), vsync, optional 16:9 widescreen for the 3D scene, rebindable keys, Xbox-style controllers with hot-plug.

## Requirements

Windows 10/11 x64, OpenGL 3.3, and your own dump of the USA disc (MK-51006 v1.000) as .cue/.bin or .gdi. CHD images need converting to .cue first.

## Known limits

- Only the USA v1.000 disc is supported. Other regions and versions are refused by Setup.
- SE TEST 002 and 004 in the sound test are silent. They are like that on the disc too: they are the stop commands for looped sounds.

## Legal

Contains no Sega code or data. You must own the game. The port is free software under the GNU GPL v2. It is built on dcrecomp (GPL-2.0), SDL2 (zlib) and GLEW (BSD/MIT), and bundles Zig (MIT) and Python (PSF).
