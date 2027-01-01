# Dev Module (`src/dev/`)

Owns the dev-only `xl` UDP 7721 PC<->Xbox debug link (`src/dev/xl/`), bounded 10 MB dev memory pool (`dv_mem.c`), FATX file helpers (`fsx.c`), crash breadcrumbs/recovery (`crumb.c`, `rl.c`, `ep_wd.c`), and pure-C virtual controller trampolines (`dev_hooks.c`, `src/dev/hooks.tsv`).

- **Flavour:** `dev` (**0 bytes in `release` and `playtest`**)
- **Delete-folder test:** Removing `src/dev/` leaves `release` and `playtest` compiling cleanly.
