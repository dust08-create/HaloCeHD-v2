# Dev Module (`src/dev/`)

Owns the dev-only `xl` UDP 7721 PC<->Xbox debug link (`src/dev/xl/`), bounded 10 MB dev memory pool (`dv_mem.c`), FATX file helpers (`fsx.c`), crash breadcrumbs/recovery (`crumb.c`, `rl.c`, `ep_wd.c`), kernel profiler/microbenchmark bridge (`kprof_dev.c`), and pure-C virtual controller trampolines (`dev_hooks.c`, `src/dev/hooks.tsv`).

- **Flavour:** `dev` (**0 bytes in `release` and `playtest`**)
- **Delete-folder test:** Removing `src/dev/` leaves `release` and `playtest` compiling cleanly.

## Kernel Profiler & Microbenchmark Bridge (`kprof_dev.c`)
- Resolves OXOS dev-only exports from the kernel PE export table at `0x80010000` (failing gracefully to `0` on release/playtest or stock kernels):
  - Ordinal `453` (`oxos_kprof`): `XK_KPROF_BLOCK H720KProf` (`0x840` B, magic `'7KRP'`) exposed via `g_kprof_ptr` and `H720KProf.BenchReportAddr` via `g_kbench_ptr`.
  - Ordinal `454` (`oxos_kbench`): `XkKBenchRun(cat_mask, pmu_mode, out)` invoked from `kprof_dev_tick()` at `PASSIVE_LEVEL` (once per Present, never from an ISR) with watchdog load-window kicks before/after.
- Driven over `xl` peek/poke via `xbx kprof` and `xbx kbench` using globals `g_kprof_ptr`, `g_kbench_ptr`, `g_kbench_req`, `g_kbench_cat`, `g_kbench_pmu`, `g_kbench_seq`, and `g_kbench_rc`.
