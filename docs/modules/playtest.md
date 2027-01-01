# Playtest Module (`src/playtest/`)

Owns the playtest/dev D3D Present hook (`h7_present_hook`, `src/playtest/hooks.tsv`) and the 1 kHz OXOS hardware heartbeat watchdog client (`wd_beat`, `wd_rb_mark_healthy`).

- **Flavour:** `playtest` (included in `playtest` and `dev`; **0 bytes in `release`**)
- **Delete-folder test:** Removing `src/playtest/` leaves `release` compiling bit-for-bit identically.
