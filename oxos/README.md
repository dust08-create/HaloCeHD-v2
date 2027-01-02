# Lean Pure-C11 Xbox Kernel (`oxos/`, GPL-2.0 Derivative of OXOS)

This directory contains our **lean pure-C11 Xbox kernel fork**, derived from the open-source **OXOS** clean-room Xbox kernel (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full GPL-2.0 licensing and upstream attribution).

## License & Boundary
- **License:** GNU General Public License v2.0 only (`GPL-2.0-only`).
- **MIT separation:** Compiled independently by `tools/oxosbuild` (`clang -std=c11 -march=pentium3 -mno-sse -mno-mmx -mno-80387`) and embedded strictly inside the separate non-preloaded `H7KRNL` XBE data section (zero source-level or link-level mixing with MIT-licensed `src/`).

## Architecture Highlights
- **100% Pure C11 + minimal `.S` stubs:** Zero C++, zero `kernel_modules.exe`, zero non-game OS bloat (`apps`, `sdk`, `extensions`, `toasts`, `webserver`, `user_interface`, `boot_splash`, `graphics`, `debugger`, `gamepad` removed).
- **3-way split `-DH720_WATCHDOG=0|1` & `-DH720_KPROF=0|1` builds:**
  - `release` (`-watchdog 0 -kprof 0`): `37` kept pages (`217,088 B` flat image), zero watchdog/crash/profiler bytes, `-fomit-frame-pointer`.
  - `playtest` (`-watchdog 1 -kprof 0`): `42` kept pages (`237,568 B` flat image), 1 kHz hardware watchdog, strictly monotonic `WatchdogNowTicks()`, IF=0 SEH guard, immediate `#PF` `%cr2` capture, and crash-dump handoff (zero `kprof`/`kbench` bytes).
  - `dev` (`-watchdog 1 -kprof 1`): `49` kept pages (`266,240 B` flat image), adds Ring-0 profiler export `453` (`oxos_kprof` / `H720KProf`, 32 slots + P6 PMU presets `0..3` / `0xFF`) and in-kernel microbenchmark export `454` (`oxos_kbench` / `XkKBenchRun`, paired with `xbx kbench` across 6 canonical categories: `bulk_mem`, `alloc_mm`, `sched_sync`, `storage_fs_cci`, `hw_loader`, and `game_load` real Halo CE cold loading screen + live gameplay `kprof`).
- **Pentium III Ring-0 hot-path optimizations (`#14`):**
  - **Primary CPU target policy:** All kernel code and micro-optimizations target **stock retail Xbox Pentium III Coppermine-128 (`733 MHz`, `128 KB` 8-way L2, no hardware stream prefetcher, `i686 + SSE1` only, zero SSE2)** by default. Any cache-size-sensitive threshold MUST derive dynamically from cold-boot `CPUID` leaf 2 in `.xkb` (defaulting to Coppermine-128) rather than hardcoding Tualatin-512 assumptions, and explicit `prefetchnta` hints are kept so stock Coppermine hardware gets full streaming benefit.
  - `ThermalDpcRoutine` offloads SMBus/SMART polling to a low-priority `PASSIVE_LEVEL` `ThermalWorkerThread` (`2.03 ms -> 1.5 us` at `DISPATCH_LEVEL`).
  - Hand-rolled PIII i686 + guarded Ring-0 SSE1 (`memops_p3.S`, zero SSE2) `memcpy`/`memmove`/`memset`/`memcmp`: unrolled `0..31 B` copy, 8-byte aligned `rep movsl` medium path, and dynamic cold-boot `CPUID` leaf 2 `XK_PERSIST KiMemcpyNtThreshold = L2Bytes / 2` (`64 KB` on stock 733 MHz Coppermine-128, `128 KB` on Tualatin-256, `256 KB` on Tualatin-512; `.xkb` detection = 0 resident code bytes) for guarded `DISPATCH_LEVEL` SSE1 `movntps` streaming (slashing DRAM L2 misses by `99.6%` on `512 KB+` while keeping L2-resident copies in cache).
  - Single-source `always_inline` `Lz4DecodeCore` fast-path (inline short literals + dword wildcopy + RLE fill).
- **Isolated `kernel/bank` ratchet accounting:** Changes under `oxos/` (and release `src/recipe/kernel.tsv`) settle exclusively against `kernel/bank` via `xbx kbench --base ... --head ... --save-receipt` (`kernel_ab_<sha>.json`), scored on per-category geometric-mean speedup (`+1.00%` = `+100 pts`, `50 bps` or `2*MAD` noise floor) plus kept-page size (`4096 B` = `100 pts`), with zero cross-borrowing against `hw/bank` or `tools/bank/*`.
- **Modular reclaimable storage/media sections (`.xkf_*`):** Boot-time HDD filesystem detection (`FATX` vs `exFAT`) with symmetric reclaim — `.xkf_fat` (FATX, 1p), `.xkf_exf` (exFAT, 3p), `.xkf_dvd` (DVD XDVDFS, 3p), and `.xkf_vdv` (`.cci` `CCIM` LZ4 virtual disc, 2p) — freeing unused filesystem/media pages before title entry.
- **Warm-launch `.xkb` / `XK_PERSIST` split:** Cold-boot-only setup (partition table scan, RTC/CMOS init, PAT/APIC/thermal probe) lives in `.xkb` and is reclaimed before title entry; quick reboots restore cached partition geometry and wall clock from `XK_PERSIST`.
- **Game-agnostic XBE loader extensions:**
  - **`H7MAP` compacted XBE page loader (`xk_mm_commit_image_compacted`):** Maps live 4 KB XBE pages at fixed VAs without allocating physical RAM for dead pages (leaving dead VAs unmapped `P=0` for hardware `#PF` traps and zero physical fragmentation).
  - **In-memory `.jmp` hotpatch engine (`XK_PERSIST XkHotpatchTable`):** Applies Jay's `.jmp` raw-offset or VA patch records in memory per section during XBE load without modifying stock discs or `.cci` containers.
