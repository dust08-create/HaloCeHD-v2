/* SPDX-License-Identifier: MIT
 * kern.c - OXOS detection, boot TSC calibration, readable halt, and polled SMC reset. */
#include "core/core.h"
#include "core/kio.h"

#define KERN_ORD_BUGCHECKEX  96u
#define KERN_ORD_BUGSTATUS   414u
#define KERN_ORD_OXOS        445u
#define KERN_ORD_THERMAL     452u
#define SMB_IO               0xC000u

u32 g_oxos;
u32 g_thermal_ptr;
u32 pf_tsc_us = 733u;
u32 pf_cal_ok;
#ifdef TELEM
u32 pf_cal_tsc, pf_cal_pm;
#endif

static inline u32 cal_irq_off(void)
{
    u32 f;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void cal_irq_on(u32 f)
{
    if (f & 0x200u) __asm__ volatile("sti" ::: "memory");
}

#define CAL_PM()      kio_in32(0x8008u)
#define CAL_TSC()     pf_now()
#define CAL_IRQ_OFF() cal_irq_off()
#define CAL_IRQ_ON(f) cal_irq_on(f)

/* 2 ms ACPI PM-timer (3.375 MHz) calibration of CPU TSC/us (300..4000 MHz). */
void pf_cal_boot(void)
{
    u32 p0, p, d = 0u, t0 = 0u, t1 = 0u, n, r, f;
    f = CAL_IRQ_OFF(); p0 = CAL_PM() & 0xFFFFFFu; CAL_IRQ_ON(f);
    for (n = 0u; n < (1u << 14); n++) {
        f = CAL_IRQ_OFF(); p = CAL_PM() & 0xFFFFFFu; t0 = CAL_TSC(); CAL_IRQ_ON(f);
        if (p != p0) break;
    }
    if (n == (1u << 14)) return;
    p0 = p;
    for (; n < (1u << 14); n++) {
        f = CAL_IRQ_OFF(); p = CAL_PM() & 0xFFFFFFu; t1 = CAL_TSC(); CAL_IRQ_ON(f);
        d = (p - p0) & 0xFFFFFFu;
        if (d >= 6750u) break;
    }
    t1 -= t0;
#ifdef TELEM
    pf_cal_tsc = t1;
    pf_cal_pm = d;
#endif
    if (n == (1u << 14) || t1 > 150000000u || d == 0u) return;
    r = (t1 * 27u + d * 4u) / (d * 8u);
    if (r >= 300u && r <= 4000u) {
        pf_tsc_us = r;
        pf_cal_ok = 1u;
    }
}

typedef u32 __attribute__((aligned(1))) kern_u32u;

static void kern_widen_stock(void)
{
    u8 *fn = (u8 *)kx_export(166u); /* MmAllocateContiguousMemoryEx */
    u8 *p;
    for (p = fn; p < fn + 0x80; p++) {
        u32 fl, cr0;
        if (*(kern_u32u *)p != 0x00003FDFu) continue;
        __asm__ volatile("pushfl; popl %0; cli; movl %%cr0, %1" : "=r"(fl), "=r"(cr0) :: "memory");
        __asm__ volatile("movl %0, %%cr0" :: "r"(cr0 & ~0x10000u) : "memory");
        *(volatile kern_u32u *)p = 0x00007FCFu;
        __asm__ volatile("movl %0, %%cr0; pushl %1; popfl" :: "r"(cr0), "r"(fl) : "memory", "cc");
        return;
    }
}

void kern_boot(void)
{
    pf_cal_boot();
    g_oxos = kx_has(KERN_ORD_OXOS);
    if (!g_oxos) kern_widen_stock();
    g_thermal_ptr = kx_has(KERN_ORD_THERMAL) ? (u32)kx_export(KERN_ORD_THERMAL) : 0u;
}

void __attribute__((noreturn)) kern_stop(const char *l1, const char *l2, u32 code, u32 p1, u32 p2, u32 p3, u32 p4)
{
    if (g_oxos)
        ((void (__attribute__((cdecl)) *)(const char *, const char *))kx_export(KERN_ORD_BUGSTATUS))(l1, l2);
    ((void (__attribute__((stdcall)) *)(u32, u32, u32, u32, u32))kx_export(KERN_ORD_BUGCHECKEX))(code, p1, p2, p3, p4);
    for (;;) __asm__ volatile("cli; hlt");
}

void __attribute__((noreturn)) smc_reset_polled(void)
{
    u32 n;
    u8 s;
    __asm__ volatile("cli");
#if defined(TELEM) || defined(PLAYTEST)
    kio_out8(0x70u, 0x61u);
    kio_out8(0x71u, 'E');
#endif
    n = 0x20000u;
    do {
        if (!(kio_in16(SMB_IO) & 0x0800u)) break;
    } while (--n);
    kio_out16(SMB_IO, 0x00FFu);
    kio_out8(SMB_IO + 4u, 0x20u); /* SMC write addr */
    kio_out8(SMB_IO + 8u, 0x02u); /* SMC power cmd */
    kio_out8(SMB_IO + 6u, 0x01u); /* reset */
    kio_out16(SMB_IO + 2u, 0x001Au);
    n = 0x20000u;
    do {
        s = kio_in8(SMB_IO);
        if (s & 0x3Eu) break;
    } while (--n);
    /* Wait briefly for SMC reset; fallback to 0xCF9 full reset if ignored. */
    n = 0x4000000u;
    while (--n) __asm__ volatile("pause");
    kio_out8(0xCF9u, 0x0Eu);
    for (;;) __asm__ volatile("cli; hlt");
}
