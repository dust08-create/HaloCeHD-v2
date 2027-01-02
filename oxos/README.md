# Lean Pure-C11 Xbox Kernel (`oxos/`, GPL-2.0 Derivative of OXOS)

This directory contains our **lean pure-C11 Xbox kernel fork**, derived from the open-source **OXOS** clean-room Xbox kernel (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full GPL-2.0 licensing and upstream attribution).

## License & Boundary
- **License:** GNU General Public License v2.0 only (`GPL-2.0-only`).
- **MIT separation:** Compiled independently by `tools/oxosbuild` (`clang -std=c11 -march=pentium3 -mno-sse -mno-mmx -mno-80387`) and embedded strictly inside the separate non-preloaded `H7KRNL` XBE data section (zero source-level or link-level mixing with MIT-licensed `src/`).

## Architecture Highlights
- **100% Pure C11 + minimal `.S` stubs:** Zero C++, zero `kernel_modules.exe`, zero non-game OS bloat (`apps`, `sdk`, `extensions`, `toasts`, `webserver`, `user_interface`, `boot_splash`, `graphics`, `debugger`, `gamepad` removed).
- **First-class split `-DH720_WATCHDOG=0|1` builds:**
  - `release` (`-watchdog 0`): zero watchdog/crash bytes, `-fomit-frame-pointer`.
  - `dev` / `playtest` (`-watchdog 1`): 1 kHz hardware watchdog, strictly monotonic `WatchdogNowTicks()`, IF=0 SEH guard, immediate `#PF` `%cr2` capture, and crash-dump handoff.
- **Modular reclaimable storage/media sections (`.xkf_*`):** Boot-time HDD filesystem detection (`FATX` vs `exFAT`), plus reclaimable on-demand `.xkf_dvd` (DVD XDVDFS/UDF), `.xkf_exf` (exFAT), and `.xkf_vdv` (`.cci` `CCIM` LZ4 virtual disc).
- **Game-agnostic XBE loader extensions:**
  - **`H7MAP` compacted XBE page loader (`xk_mm_commit_image_compacted`):** Maps live 4 KB XBE pages at fixed VAs without allocating physical RAM for dead pages (leaving dead VAs unmapped `P=0` for hardware `#PF` traps and zero physical fragmentation).
  - **In-memory `.jmp` hotpatch engine (`XK_PERSIST XkHotpatchTable`):** Applies Jay's `.jmp` raw-offset or VA patch records in memory per section during XBE load without modifying stock discs or `.cci` containers.
