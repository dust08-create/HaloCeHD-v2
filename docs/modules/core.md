# Core Module (`src/core/`)

Owns the pure-C cave entry (`h7_entry` at `0x3B5000`), XBE EntryPoint trampoline (`h7_xbe_entry`), extended 142-entry kernel thunk table (`h7_kthunk`), `H7BOOT` section loader (`ks_first`), OXOS/thermal/TSC boot probe (`kern_boot`), and weak optional lifecycle hooks (`h7_pt_boot`, `h7_dev_boot`, `h7_dev_on_present`, `h7_dev_set_img_bytes`).

- **Flavour:** `all` (release, playtest, dev)
- **Zero legacy ASM:** Compiled as individual `.c -> .o` units and linked directly with `ld -T cave.ld --gc-sections`.
- **Modularity contract:** Deleting any optional module folder (`src/playtest/`, `src/dev/`, or future feature folders) leaves `src/core/` building and running cleanly via weak stubs.
