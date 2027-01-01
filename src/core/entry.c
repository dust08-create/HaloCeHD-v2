/* SPDX-License-Identifier: MIT
 * entry.c - HaloCeHD-v2 pure-C cave entry (0x3B5000), XBE EntryPoint trampoline,
 * and freestanding memory primitives. Zero legacy NASM. */
#include "core/core.h"

extern u8 _cave_bss_start[], _cave_bss_end[];

/* Weak default stubs for optional modules (overridden when src/dev/ or src/playtest/ is present). */
H7_WEAK void h7_dev_set_img_bytes(u32 n) { (void)n; }
H7_WEAK void h7_dev_boot(void) {}
H7_WEAK void h7_pt_boot(void) {}
H7_WEAK void h7_dev_on_present(void) {}
H7_WEAK void h7_pt_on_present(void) {}

void *memset(void *d, int c, size_t n)
{
    void *p = d;
    u32 w = (u32)(u8)c * 0x01010101u, q = (u32)n >> 2;
    __asm__ volatile("cld; rep stosl" : "+D"(p), "+c"(q) : "a"(w) : "memory");
    u32 r = (u32)n & 3u;
    __asm__ volatile("rep stosb" : "+D"(p), "+c"(r) : "a"(w) : "memory");
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    void *p = d;
    const void *src = s;
    u32 q = (u32)n >> 2;
    __asm__ volatile("cld; rep movsl" : "+D"(p), "+S"(src), "+c"(q) :: "memory");
    u32 r = (u32)n & 3u;
    __asm__ volatile("rep movsb" : "+D"(p), "+S"(src), "+c"(r) :: "memory");
    return d;
}

void __attribute__((used)) h7_boot_main(void)
{
#if defined(CAVE_SIZE) && defined(CAVE_SIZE_REL)
    h7_dev_set_img_bytes((u32)(CAVE_SIZE - CAVE_SIZE_REL));
#endif
    /* Run boot-only H7BOOT kernel switch first (StellarOS / host kernel safe). */
    ks_first();
    /* Calibrate TSC, detect OXOS + thermal block, widen 128 MB limit on non-OXOS. */
    kern_boot();
    /* Optional modules (no-ops if deleted or excluded by flavour). */
    h7_dev_boot();
    h7_pt_boot();
}

/* Cap stock XPhysicalAlloc (0x15674) to lower 64 MB (0x03FFB000) on 128 MB consoles
 * where InitFlags LIMIT_64MB is cleared so Halo's D3D8 push buffer & surfaces stay < 64 MB. */
void __attribute__((naked, used, section(".h7_hooks"))) h7_phys_alloc_cap(void)
{
    __asm__ volatile(
        "xorl %edx, %edx\n\t"
        "movl $0x03FFB000, %eax\n\t"
        "jmp 0x00015679\n\t"
    );
}

/* Pinned at byte 0 of .cave (VA 0x3B5000). Replaces stock `CALL 0x056960` at 0x15CB1. */
void __attribute__((naked, used, section(".text.h7_entry"))) h7_entry(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "cld\n\t"
        "call h7_boot_main\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp 0x00056960\n\t"
    );
}

/* XBE EntryPoint trampoline (XBE header 0x128 -> here).
 * Copies 134 resolved Halo CE thunks from h7_kthunk back to 0x001D6620,
 * zeroes NOLOAD .bss, and jumps to Halo CE's original EntryPoint (0x00015CC9). */
void __attribute__((naked, used, section(".h7_hooks"))) h7_xbe_entry(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "cli\n\t"
        "movl %%cr0, %%eax\n\t"
        "pushl %%eax\n\t"
        "andl $0xFFFEFFFF, %%eax\n\t"
        "movl %%eax, %%cr0\n\t"
        "movl $h7_kthunk, %%esi\n\t"
        "movl $0x001D6620, %%edi\n\t"
        "movl $134, %%ecx\n\t"
        "cld\n\t"
        "rep movsl\n\t"
        "xorl %%eax, %%eax\n\t"
        "movl $_cave_bss_start, %%edi\n\t"
        "movl $_cave_bss_end, %%ecx\n\t"
        "subl %%edi, %%ecx\n\t"
        "rep stosb\n\t"
        "popl %%eax\n\t"
        "movl %%eax, %%cr0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp 0x00015CC9\n\t"
        ::: "memory"
    );
}
