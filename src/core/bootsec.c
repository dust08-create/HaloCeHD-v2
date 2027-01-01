/* SPDX-License-Identifier: MIT
 * bootsec.c - H7BOOT non-preloaded boot section loader and extended kernel thunk table. */
#include "core/core.h"

#define H7_TK_MMSTATS    29u   /* MmQueryStatistics (181) */
#define H7_TK_TOFIRMWARE 48u   /* HalReturnToFirmware (49) */
#define H7_TK_XELOAD     97u   /* XeLoadSection (327) */
#define H7_TK_XEUNLOAD   98u   /* XeUnloadSection (328) */

u32 ks_state, ks_why;
u32 ks_id, ks_idw;
volatile u32 __attribute__((used, section(".data.h7_kthunk"))) h7_kthunk[142] = { 1u };
static u32 bs_done;

#ifndef BOOT_VA
#error "H7BOOT requires BOOT_VA passed by h7 build"
#endif

#ifdef TELEM
u32 bs_state, bs_rc, bs_va, bs_vs, bs_pg[3];

static u32 bs_pages(void)
{
    u32 mm[9], i, fn = h7_kthunk[H7_TK_MMSTATS];
    if (!fn) return 0u;
    for (i = 0; i < 9u; i++) mm[i] = 0u;
    mm[0] = 36u;
    if (((s32 (__attribute__((stdcall)) *)(u32 *))fn)(mm) < 0) return 0u;
    return mm[2];
}
#else
static void __attribute__((noreturn)) bs_refuse(void)
{
    u32 fn = h7_kthunk[H7_TK_TOFIRMWARE];
    if (fn) ((void (__attribute__((stdcall)) *)(u32))fn)(2u);
    for (;;) __asm__ volatile("hlt");
}
#endif

static u32 *bs_find(void)
{
    const u8 *hd = (const u8 *)0x10000u;
    u32 n = *(const u32 *)(hd + 0x11Cu);
    u32 tab = *(const u32 *)(hd + 0x120u);
    u32 hs = *(const u32 *)(hd + 0x108u);
    u32 i, k;
    static const char nm[7] = "H7BOOT";
    if (n == 0u || n > 64u || hs < 0x200u || hs > 0x4000u ||
        tab < 0x10000u || tab + 0x38u * n > 0x10000u + hs)
        return 0;
    for (i = 0u; i < n; i++) {
        u32 *s = (u32 *)(tab + 0x38u * i);
        const char *c = (const char *)s[5];
        if ((u32)c < 0x10000u || (u32)c + 7u > 0x10000u + hs) continue;
        for (k = 0u; k < 7u && c[k] == nm[k]; k++) ;
        if (k == 7u) return s;
    }
    return 0;
}

void ks_first(void)
{
    u32 *s;
    u32 fn_load, fn_unload;
    s32 rc;
    if (bs_done) return;
    bs_done = 1u;
    s = bs_find();
    fn_load = h7_kthunk[H7_TK_XELOAD];
    fn_unload = h7_kthunk[H7_TK_XEUNLOAD];
#ifdef TELEM
    if (!s) { bs_state = 1u; return; }
    if (!fn_load || !fn_unload) { bs_state = 2u; return; }
    bs_va = s[1]; bs_vs = s[2];
    bs_pg[0] = bs_pages();
    rc = ((s32 (__attribute__((stdcall)) *)(u32 *))fn_load)(s);
    if (rc < 0) { bs_state = 3u; bs_rc = (u32)rc; return; }
    bs_pg[1] = bs_pages();
    ((void (*)(void))BOOT_VA)();
    bs_rc = (u32)((s32 (__attribute__((stdcall)) *)(u32 *))fn_unload)(s);
    bs_pg[2] = bs_pages();
    bs_state = 4u;
#else
    if (!s || !fn_load || !fn_unload) bs_refuse();
    rc = ((s32 (__attribute__((stdcall)) *)(u32 *))fn_load)(s);
    if (rc < 0) bs_refuse();
    ((void (*)(void))BOOT_VA)();
    ((s32 (__attribute__((stdcall)) *)(u32 *))fn_unload)(s);
#endif
}
