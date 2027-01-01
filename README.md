# HaloCeHD v2

Clean-slate v2 architecture for **Halo: Combat Evolved (Original Xbox, NTSC 1.0)** HD rendering, performance, and hardware tooling.

## Core Principles
- **True modular compilation:** Separate translation units per subsystem with explicit headers and zero unity-build `#include` sprawl.
- **Clean ABI boundaries:** Explicit assembly/C trampoline contracts instead of `#pragma` sprawl.
- **Hardware-first verification:** Pentium III (MMX + SSE1) and NV2A target invariants enforced at compile time and verified on retail Xbox hardware.
- **Clean-room porting:** Features from v1 are ported one subsystem at a time only after architectural sign-off.
