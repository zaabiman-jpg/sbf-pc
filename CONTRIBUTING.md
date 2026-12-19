# Contributing

Thanks for helping. The goal is a port that plays **exactly like the Dreamcast original**: fixes that bring it closer are welcome; new features that change the game are not.

- **Bugs:** open an issue with the bug report template. Say which mode, lake, weather and time of day, and attach `sbf.log` (and `setup.log` for Setup problems). A screenshot or a short clip helps a lot. If you can, check whether the original does the same in an emulator.
- **Pull requests:** keep them small and focused, and explain how you checked the result against the original.
- **Never** add files made from the game: no disc images, no `1ST_READ.BIN`, no translated C, no textures, sounds or screenshots taken from the disc's data. `python tools/scan_package.py . <your .cue>` must print `CLEAN`. Screenshots of the port running belong in `docs/screenshots` only.
- Code is under GPL-2.0, and contributions are accepted under the same licence.
