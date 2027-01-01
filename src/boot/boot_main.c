/* SPDX-License-Identifier: MIT
 * boot_main.c - H7BOOT boot-only section entry (swaps host kernel -> pinned OXOS kernel).
 * Unloaded via XeUnloadSection before Halo allocates anything. */
#include "core/core.h"

#define GS_HIGHEST 0x07FFAFFFu
#if !defined(TELEM) && !defined(KS_SIZE)
#error "release/playtest builds require KS_SIZE/KS_H0..KS_H7 from src/recipe/kernel.tsv"
#endif

struct fx_astr { u16 len, max; char *buf; };
#ifdef TELEM
u32 __attribute__((stdcall)) dv_contig_alloc(u32 n, u32 lo, u32 hi, u32 align, u32 prot);
void __attribute__((stdcall)) dv_contig_free(u32 va, u32 n);
#endif

#include "swap.c"

#if defined(TELEM) || defined(PLAYTEST)
static u32 bs_skip(void)
{
    static const char nm[] = "kswap.skip";
    static char p[272];
    const struct fx_astr *img = (const struct fx_astr *)kthunk[K_IMAGENAME];
    u32 n, i;
    void *h;
    s32 st;
    if (!img || !img->buf || !img->len) return 0u;
    for (n = img->len; n && img->buf[n - 1u] != '\\'; n--) ;
    if (!n || n + sizeof nm > sizeof p) return 0u;
    for (i = 0u; i < n; i++) p[i] = img->buf[i];
    for (i = 0u; i < sizeof nm; i++) p[n + i] = nm[i];
    st = sw_open(p, n + sizeof nm - 1u, 1u, 0x60u, &h);
    if (st < 0 || !h) return 0u;
    sw_close(h);
    return 1u;
}
#endif

#ifdef TELEM
#include "kread.c"
void __attribute__((section(".text.boot_entry"), used)) boot_main(void)
{
    ks_boot();
}
#else
void __attribute__((section(".text.boot_entry"), used)) boot_main(void)
{
    u32 mode = 1u;
    swap_bind();
#ifdef PLAYTEST
    if (bs_skip()) mode = 0u;
#endif
    if (ks_front(mode) == KA_GO) ksw_run();
}
#endif
