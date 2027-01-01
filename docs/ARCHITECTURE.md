# HaloCeHD-v2 Architecture

Clean-slate modular C architecture for **Halo: Combat Evolved (Xbox, NTSC 1.0)**.

## 1. Module Isolation Contract
- **One folder = one module** under `src/<module>/` (e.g. `src/core/`, `src/boot/`, `src/playtest/`, `src/dev/`, and future release feature modules `src/memory/`, `src/gpu/`, `src/profiler/`, `src/video/`, `src/ui/`, `src/geaa/`, `src/culler/`).
- Each module owns:
  - `module.tsv` — build guard (`when`: `all`, `PLAYTEST`, `TELEM`, or `BOOT`) and per-file compilation flags (`int_only=1` for register-tight hook glue compiled with `-mgeneral-regs-only -mno-sse -mno-mmx`).
  - `hooks.tsv` (optional) — build-time stock XBE byte/rel32/d32/abs32 patches owned solely by this module.
  - Public header (`<module>.h`) + separate `.c` translation units.
- **Delete-folder test:** Deleting a non-core module folder (`src/<module>/`) removes all of its C code AND all of its XBE hooks atomically; the remaining mod must compile, link, and boot cleanly.

## 2. Pure-C Compilation & Automatic Dead-Code Elimination
- **Zero legacy `.asm` monolith, zero unity-build `#include` root.**
- Every `.c` file compiles to its own `.o` with `-ffunction-sections -fdata-sections`.
- All active module `.o` files link directly via `ld -m elf_i386 -T cave.ld --gc-sections` at `.cave` VA `0x3B5000`:
  - Entry `h7_entry` pinned at byte `0` (`0x3B5000`), `h7_xbe_entry` (XBE EntryPoint trampoline), `h7_kthunk` (extended kernel import table), and every symbol referenced by active `hooks.tsv` are linker roots.
  - Unreferenced functions and data are garbage-collected at link time (dead code cannot survive into the XBE).
- **Per-TU SIMD discipline:** Hot math modules compile with full Pentium III `-m32 -march=pentium3 -msse -mno-sse2 -mfpmath=sse -O2`. Only register-tight hook trampolines (`int_only=1` in `module.tsv`) compile with `-mgeneral-regs-only -mno-sse -mno-mmx` — no inline `#pragma` sprawl.

## 3. Split Flavours & Split OXOS Kernels
- **`release`:** Shipping XBE (`-watchdog 0` OXOS kernel, `0` dev/playtest bytes, `118 MB` physical RAM cap).
- **`playtest`:** Adds `src/playtest/` + `-watchdog 1` OXOS kernel (hardware watchdog + crash breadcrumbs).
- **`dev`:** Adds `src/dev/` (`xl` UDP 7721 console link, telemetry, peek/poke/cpoke, screenshots, scene/map loader, quick relaunch, register snapshots, fault injection).

## 4. Merge & Verification Process
- Work happens under an owning GitHub issue (`#N`) via `Parent: #N` slice PRs targeting `task/<N>-*` integration branches.
- Final closeout (`Closes #N` into `main`) requires: `h7` gate PASS, hardware verification (`xbx`), independent adversarial `REVIEW: OK <sha>`, and owner `playtest-ok <sha>` posted on `#N`, merged exclusively via `h7 merge <N>`.
