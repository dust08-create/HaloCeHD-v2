# HaloCeHD-v2 Architecture

Clean-slate modular C architecture for **Halo: Combat Evolved (Xbox, NTSC 1.0)**.

## 1. Module Isolation Contract
- **One folder = one module** under `src/<module>/` (core-paired: `src/core/`, `src/boot/`; optional: `src/playtest/`, `src/dev/`, and future release feature modules `src/memory/`, `src/gpu/`, `src/profiler/`, `src/video/`, `src/ui/`, `src/geaa/`, `src/culler/`).
- Each module owns:
  - `module.tsv` — build guard (`when`: `all`, `PLAYTEST`, `TELEM`, or `BOOT`) and per-file compilation overrides (`file <rel> int_only=1`).
  - `hooks.tsv` (optional) — build-time stock XBE byte/rel32/d32/abs32 patches owned solely by this module.
  - Public header (`<module>.h`) + `.c` translation units.
- **Delete-folder contract:** Deleting any optional module folder (`src/playtest/`, `src/dev/`, or future feature folders) removes all of its C code AND all of its XBE hooks atomically; the remaining mod compiles, links, and boots cleanly (deleting `src/playtest/` + `src/dev/` produces a bit-for-bit identical `release` XBE). `src/boot/` (`H7BOOT`) is core-paired with `src/core/` so release builds always enforce the pinned `H7KRNL` kernel switch.

## 2. Pure-C Compilation & Automatic Dead-Code Elimination
- **Zero legacy `.asm` monolith.** Every new v2 module compiles each `.c` file to its own `.o` with `-ffunction-sections -fdata-sections` (legacy ported dev-only `src/dev/dev_link.c` keeps transitional `#include`s for `xl/` and `rl.c`, with `0` bytes in `release`/`playtest`).
- All active module `.o` files link directly via `ld -m elf_i386 -T cave.ld --gc-sections` at `.cave` VA `0x3B5000`:
  - Entry `h7_entry` pinned at byte `0` (`0x3B5000`), `h7_xbe_entry` (XBE EntryPoint trampoline), `h7_kthunk` (extended kernel import table), and every symbol referenced by active `hooks.tsv` are linker roots.
  - Unreferenced functions and data are garbage-collected at link time.
- **Per-TU SIMD discipline (no `#pragma` sprawl):** Modules default to full Pentium III `-m32 -march=pentium3 -msse -mno-sse2 -mfpmath=sse -O2`. Per-file `file <rel> int_only=1` in `module.tsv` applies `-mgeneral-regs-only -mno-sse -mno-mmx` strictly to boot, DPC, and hook-trampoline TUs that execute without `fxsave`/`fxrstor` (where x86-32 caller-saved `xmm0..7` cannot be clobbered).

## 3. Split Flavours & Split GPL-2.0 Kernels (`H7KRNL`)
- **`release`:** Shipping XBE (`-watchdog 0` kernel in separate `H7KRNL` section, `0` dev/playtest bytes, `118 MB` physical RAM cap).
- **`playtest`:** Adds `src/playtest/` + `-watchdog 1` kernel (1 kHz hardware heartbeat watchdog).
- **`dev`:** Adds `src/dev/` (`xl` UDP 7721 console link, peek/poke/cpoke, screenshots, scene/map loader, quick relaunch, crash recovery).

## 4. Merge & Verification Process
- Work happens under an owning GitHub issue (`#N`) via `Parent: #N` slice PRs targeting `task/<N>-*` integration branches.
- Final closeout (`Closes #N` into `main`) requires: `h7` gate PASS, hardware verification (`xbx`), independent adversarial `REVIEW: OK <sha>`, and owner `playtest-ok <sha>` posted on `#N`, merged exclusively via `h7 merge <N>`.
