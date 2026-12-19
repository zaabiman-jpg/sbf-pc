# Testing: v1.0.0 final checks

The build was tested on 19 Dec 2026 on Windows 11 x64, with the source as it is in this repository, built with MSVC (the regression pass) and with the bundled Zig toolchain (the player build below).

Every run was a muted test copy started like a double-click (working folder = install folder), with its own memory-card file. Inputs were scripted and every frame or every 15th frame was saved. Results were checked by eye from the frames and from the game's log. Reference: the original disc in Flycast, with the same inputs.

| Area | What was done | Result |
|---|---|---|
| Boot | Start → SEGA logo → attract demo → Enter at PRESS START → title menu | Pass |
| Title keys | Enter acts as Start only on PRESS START screens; Space/Esc = Start | Pass |
| Practice | All 6 areas, each with a different weather and time of day: load, lure select, aim, cast, reel | Pass (no hang, watchdog quiet) |
| Arcade | Full loop: area select, casts, fights, bites, MISS, TIME IS UP, CONTINUE countdown, Big Bass ranking, back to attract | Pass |
| Original / Tournament | New game, player select, name entry, tournament menu (Personal data, Ranking, Rules), stage 1 briefing and start | Pass |
| Save | Tournament → SAVE/LOAD → memory select (card A1) → SAVE → overwrite YES → "Finished saving data"; card file written | Pass |
| Load | New session: Original → Continue → card A1 → LOAD → YES → "Finished loading data" → stage 1 | Pass |
| Options: Set Up | Difficulty, First norm, Time, Rod control sliders move and are kept | Pass |
| Options: Sound | BGM level 6 → 3, Output STEREO → MONO; BGM/SE/voice test rows | Pass |
| Pause | Start while fishing pauses; resume and area change from the pause menu | Pass (in the soak) |
| Close button | WM_CLOSE in attract, menu, loading, fishing, pause: exits in 47-127 ms, card intact | Pass |
| Alt+F4 | While fishing: exits in 47 ms, card intact | Pass |
| Widescreen | `widescreen = 1`: 3D scene 16:9 (picture 1707x960), HUD and menus 4:3 | Pass |
| Render scale auto | 2x window → 1280x960 picture; resizing changes the scale | Pass |
| Controller | Hot-plug (SDL device added/removed); unplugging mid-press releases all buttons and triggers | Pass (code path; virtual pad attaches) |
| Soak | 21.6 min in one session: 29 casts and reels, 8 area changes via pause, weather changes | Pass: no hang; memory steady (117-183 MB working set) |
| Water after a cast | Every frame from cast to underwater, compared with Flycast | Same as the original (the surface flashes on a 30-frame cycle in both) |
| Picture vs Flycast | All 6 lakes, menus, name entry, area map, Tournament screens at 1280x960 | Match |
| Sound vs Flycast | Menus → fishing loudness, Arcade runs; no clipping or clicks | Match |

## Setup (patcher)

| Check | Result |
|---|---|
| Clean USA v1.000 dump (.cue, Redump) | Accepted: 279/279 files match |
| Same disc as .gdi | Accepted |
| One byte changed in AREA1.BIN | Refused, names AREA1.BIN |
| Version in the header changed to V1.001 | Refused: only USA v1.000 is supported |
| .chd | Refused, with the chdman command to convert it |
| Setup window | Opens; disc and folder pickers, Build/Play, progress bar, log |
| Package scan (`tools/scan_package.py`) | CLEAN: no disc bytes, no game code, no game text, no generated C. Proven to catch each kind when planted |
| Full build with the bundled Zig 0.17.1 + Python 3.12.10, fresh folder, PATH = Windows folders only (no Visual Studio or other compiler) | Pass: disc check, translate, compile 29 files, link in **38 s** (30 s through the setup window's unattended mode), 16-thread PC |
| Built game, started like a double-click (own folder, no arguments) | Pass: 59.9 fps, Practice at the Lodge (cast, reel), full Arcade loop to the ranking, sound at the usual level with no clipping, watchdog quiet |
| Refusals with the bundled Python | Pass: modified file (AREA1.BIN), version V1.001, .chd |
| Player zip `SBF-PC-Setup.zip` | 109.7 MB; package scan CLEAN |
