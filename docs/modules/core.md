# Core Module (`src/core/`)

Owns the pure-C cave entry (`h7_entry` at `0x3B5000`), XBE EntryPoint trampoline (`h7_xbe_entry`), extended 142-entry kernel thunk table (`h7_kthunk`), `H7BOOT` section loader (`ks_first`), OXOS/thermal/TSC boot probe (`kern_boot`), and weak optional lifecycle hooks (`h7_pt_boot`, `h7_dev_boot`, `h7_dev_on_present`, `h7_dev_set_img_bytes`).

- **Flavour:** `all` (release, playtest, dev)
- **Zero legacy ASM:** Compiled as individual `.c -> .o` units and linked directly with `ld -T cave.ld --gc-sections`.
- **Stock kernel-compatibility patches (`src/core/hooks.tsv`):**
  - `0x15674` (`h7_phys_alloc_cap`): caps stock `XPhysicalAlloc` to the lower 64 MB (`0x03FFB000`) on 128 MB consoles so Halo CE's D3D8 push buffer and surfaces stay within NV2A's lower-64MB expectations when `LIMIT_64MB` is cleared.
  - `0x2DB8A`, `0x2DE4A`, `0x2E2F7`, `0x2FB03`, `0x30B23`, `0x2F8E2`, `0x30706`: NOPs Halo CE's 7 save/profile/playlist HMAC-SHA1 signature-mismatch `jne` branches so existing stock `E:\UDATA\4d530004\` saves and profiles load cleanly under key-free OXOS.
- **Modularity contract:** Deleting any optional module folder (`src/playtest/`, `src/dev/`, or future feature folders) leaves `src/core/` building and running cleanly via weak stubs.
