# Boot Module (`src/boot/`)

Owns the non-preloaded `H7BOOT` section (`boot_main.c`, `swap.c`, `swap_core.c`, `swap_hw.c`, `kread.c`) loaded once at startup by `src/core/bootsec.c`, switching the Xbox from the host BIOS kernel to the pinned split GPL-2.0 kernel embedded in section `H7KRNL`, then immediately unloaded before Halo CE initializes.

- **Flavour:** `all`
- **License boundary:** `H7BOOT` is MIT-licensed; the kernel payload in `H7KRNL` is built separately under GPL-2.0.
