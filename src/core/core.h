/* SPDX-License-Identifier: MIT
 * core.h - HaloCeHD-v2 minimal shared freestanding types, kernel export lookup,
 * TSC clock, and weak module lifecycle hooks. */
#ifndef H7V2_CORE_H
#define H7V2_CORE_H

#include <stddef.h>
#include <stdint.h>

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef short              s16;
typedef int                s32;

#define H7_WEAK __attribute__((weak))

/* Low 32 bits of CPU TSC (Pentium III RDTSC). */
static inline u32 pf_now(void)
{
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    (void)hi;
    return lo;
}
#define rdtsc32 pf_now

/* Kernel PE base: 0x80010000 (stock/Cerbios/64MB) or 0x84000000 (Roswell 128MB,
 * where 0x80010000 carries a stub PE with export_dir == 0). */
static inline u8 *kx_base(void)
{
    u8 *b = (u8 *)0x80010000u;
    u32 nt = *(u32 *)(b + 0x3Cu);
    if (nt >= 0x40u && nt <= 0x1000u && *(u32 *)(b + nt) == 0x4550u && *(u32 *)(b + nt + 0x78u) != 0u)
        return b;
    return (u8 *)0x84000000u;
}

/* Kernel export table lookup. */
static inline void *kx_export(u32 ord)
{
    u8 *b = kx_base();
    u32 nt = *(u32 *)(b + 0x3Cu);
    u32 ed = *(u32 *)(b + nt + 0x78u);
    u32 *fn = (u32 *)(b + *(u32 *)(b + ed + 0x1Cu));
    return b + fn[ord - *(u32 *)(b + ed + 0x10u)];
}

static inline u32 kx_has(u32 ord)
{
    u8 *b = kx_base();
    u32 nt = *(u32 *)(b + 0x3Cu);
    u32 ed = *(u32 *)(b + nt + 0x78u);
    u32 base = *(u32 *)(b + ed + 0x10u);
    u32 nfn = *(u32 *)(b + ed + 0x14u);
    if (ord < base) return 0u;
    u32 i = ord - base;
    return i < nfn && *(u32 *)(b + *(u32 *)(b + ed + 0x1Cu) + 4u * i) != 0u;
}

/* Memory primitives (implemented in src/core/entry.c). */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

/* Core globals & boot primitives. */
extern volatile u32 h7_kthunk[142];
extern u32 g_oxos;
extern u32 g_thermal_ptr;
extern u32 pf_tsc_us;
extern u32 pf_cal_ok;
#ifdef TELEM
extern u32 pf_cal_tsc, pf_cal_pm;
#endif

static inline u32 pf_k(void) { return pf_tsc_us ? pf_tsc_us : 1u; }
static inline u32 pf_to_us(u32 cyc) { return pf_tsc_us ? cyc / pf_tsc_us : 0u; }

void ks_first(void);
void pf_cal_boot(void);
void kern_boot(void);
void __attribute__((noreturn)) kern_stop(const char *l1, const char *l2, u32 code, u32 p1, u32 p2, u32 p3, u32 p4);
void __attribute__((noreturn)) smc_reset_polled(void);

/* Weak module lifecycle hooks: deleting src/dev/ or src/playtest/ requires zero edits here. */
void h7_dev_set_img_bytes(u32 n);
void h7_dev_boot(void);
void h7_pt_boot(void);
void h7_dev_on_present(void);
void h7_pt_on_present(void);

#endif /* H7V2_CORE_H */
