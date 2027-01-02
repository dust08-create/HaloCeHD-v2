/*
 * PROJECT:     Xbox Kernel (Roswell / HaloCeHD-v2)
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Halo720 kernel ID, in-RAM warm quick-reboot, CMOS breadcrumbs,
 *              and split dev/playtest watchdog (H720_WATCHDOG=0 => 0 WD bytes).
 */

#include <ntoskrnl.h>
#include "h7_wd.h"
#include "../../boot/nxldr/boot-layout.h"

/* Resident exports inside the PE image (positive RVA for fix-edata.py). */
ULONG H7KernelMarker = H7_KERNEL_MARKER; /* ord 445 */
UCHAR H7KernelId[48] = { 0 };            /* ord 447 */

/* Inline port I/O helpers (no external dependencies in fault/reboot context). */
static inline UCHAR h7_in8(USHORT port)
{
    UCHAR v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline USHORT h7_in16(USHORT port)
{
    USHORT v;
    __asm__ __volatile__("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline ULONG h7_in32(USHORT port)
{
    ULONG v;
    __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline VOID h7_out8(USHORT port, UCHAR v)
{
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(port));
}
static inline VOID h7_out16(USHORT port, USHORT v)
{
    __asm__ __volatile__("outw %0, %1" :: "a"(v), "Nd"(port));
}
static inline VOID h7_out32(USHORT port, ULONG v)
{
    __asm__ __volatile__("outl %0, %1" :: "a"(v), "Nd"(port));
}

static VOID h7_cmos_w(UCHAR reg, UCHAR val)
{
    h7_out8(0x70, reg);
    h7_out8(0x71, val);
}

/* Write bring-up milestone to CMOS 0x62 (outside RTC 0x00..0x0D & checksum 0x10..0x2E). */
VOID
H7CmosMark(UCHAR Stage)
{
    h7_cmos_w(0x62, Stage);
}

VOID
H7CmosFault(UCHAR Cause, ULONG Code, ULONG Eip)
{
    h7_cmos_w(0x63, Cause);
    h7_cmos_w(0x64, (UCHAR)(Code & 0xFF));
    h7_cmos_w(0x65, (UCHAR)((Code >> 8) & 0xFF));
    h7_cmos_w(0x66, (UCHAR)((Code >> 16) & 0xFF));
    h7_cmos_w(0x67, (UCHAR)((Code >> 24) & 0xFF));
    h7_cmos_w(0x68, (UCHAR)(Eip & 0xFF));
    h7_cmos_w(0x69, (UCHAR)((Eip >> 8) & 0xFF));
    h7_cmos_w(0x6A, (UCHAR)((Eip >> 16) & 0xFF));
    h7_cmos_w(0x6B, (UCHAR)((Eip >> 24) & 0xFF));
}

/* Polled SMC CPU reset (register 2 = 0x01): returns cleanly to TSOP BIOS -> default.xbe. */
DECLSPEC_NORETURN
VOID
H7SmcReset(VOID)
{
    ULONG n, t;

    __asm__ __volatile__("cli" ::: "memory");
    h7_cmos_w(0x61, 'R');
    for (t = 0; t < 20; t++)
    {
        for (n = 0x20000; n; n--)
            if (!(h7_in16(0xC000) & 0x0800))
                break;
        h7_out16(0xC000, 0xFFFF);
        h7_out8(0xC004, 0x20); /* SMC write address */
        h7_out8(0xC008, 0x02); /* SMC power/reset register */
        h7_out8(0xC006, 0x01); /* CPU reset */
        h7_out8(0xC002, 0x1A); /* SMBus byte write */
        for (n = 0x100000; n; n--)
            if (h7_in8(0xC000) & 0x36)
                break;
        if (!(h7_in8(0xC000) & 0x24))
            break;
    }
    for (;;)
        __asm__ __volatile__("cli; hlt");
}

VOID __cdecl
H7BugStatus(const char *Line1, const char *Line2)
{
    if (Line1 || Line2)
        DbgPrint("H7BugStatus: %s | %s\n", Line1 ? Line1 : "", Line2 ? Line2 : "");
}

/* ---- PM timer helper (3.375 MHz, 24-bit wrap) ---- */
static ULONG h7_pm_now(VOID) { return h7_in32(0x8008) & 0xFFFFFFUL; }
static VOID h7_pm_wait(ULONG ticks)
{
    ULONG t0 = h7_pm_now();
    ULONG guard = 0x2000000UL;
    while (((h7_pm_now() - t0) & 0xFFFFFFUL) < ticks && --guard)
        __asm__ __volatile__("pause");
}

/* ---- PCI config helpers ---- */
static ULONG h7_pci_r32(ULONG dev, ULONG off)
{
    h7_out32(0xCF8, 0x80000000UL | (dev << 11) | (off & ~3UL));
    return h7_in32(0xCFC);
}
static VOID h7_pci_w16(ULONG dev, ULONG off, USHORT v)
{
    h7_out32(0xCF8, 0x80000000UL | (dev << 11) | (off & ~3UL));
    h7_out16((USHORT)(0xCFC + (off & 2)), v);
}

/* Position-independent warm quick-reboot trampoline copied to PA 0x00008000.
 * Called as: void tramp(ULONG ImagePa, ULONG ImageLen, ULONG EntryVa)
 * with PA 0..4 MB identity-mapped, interrupts off.
 * Copies pristine Roswell image ImagePa -> PA 0x04000000, rebuilds Roswell's
 * 22 page tables at PA 0x07F00000 / PD at PA 0x0000F000 / PCR at PA 0x00030000
 * (leaving PA 0x0000D000 H7 persist and PA 0x0000E000 XB_PERSIST untouched!),
 * re-enables paging, and jumps to EntryVa (KiSystemStartup) with 0 args. */
extern const UCHAR h7_warm_tramp_start[], h7_warm_tramp_end[];
__asm__(
    ".text\n"
    ".intel_syntax noprefix\n"
    ".p2align 4\n"
    ".globl _h7_warm_tramp_start\n"
    "_h7_warm_tramp_start:\n"
    "    cli\n"
    "    cld\n"
    "    mov esi, [esp+4]\n"      /* ImagePa (0x04800000) */
    "    mov ecx, [esp+8]\n"      /* ImageLen */
    "    mov edx, [esp+12]\n"     /* EntryVa (0x84xxxxxx) */
    "    mov esp, 0x00009E00\n"
    "    mov [0x00009F00], esi\n"
    "    mov [0x00009F04], ecx\n"
    "    mov [0x00009F08], edx\n"
    /* Build flat 3-entry GDT at PA 0x00009F10 so overwriting 0x04000000 cannot touch live GDT. */
    "    xor eax, eax\n"
    "    mov [0x00009F10], eax\n"
    "    mov [0x00009F14], eax\n"
    "    mov dword ptr [0x00009F18], 0x0000FFFF\n"
    "    mov dword ptr [0x00009F1C], 0x00CF9A00\n"
    "    mov dword ptr [0x00009F20], 0x0000FFFF\n"
    "    mov dword ptr [0x00009F24], 0x00CF9200\n"
    "    mov word ptr  [0x00009F28], 23\n"
    "    mov dword ptr [0x00009F2A], 0x00009F10\n"
    "    lgdt [0x00009F28]\n"
    "    call .Lw_here\n"
    ".Lw_here:\n"
    "    pop eax\n"
    "    lea eax, [eax + (.Lw_cs - .Lw_here)]\n"
    "    push 0x08\n"
    "    push eax\n"
    "    retf\n"
    ".Lw_cs:\n"
    "    mov ax, 0x10\n"
    "    mov ds, ax\n"
    "    mov es, ax\n"
    "    mov ss, ax\n"
    "    mov fs, ax\n"
    "    mov gs, ax\n"
    /* Paging OFF */
    "    mov eax, cr0\n"
    "    and eax, 0x7FFFFFFF\n"
    "    mov cr0, eax\n"
    "    xor eax, eax\n"
    "    mov cr3, eax\n"
    "    wbinvd\n"
    /* Copy pristine Roswell image ImagePa -> PA 0x04000000 */
    "    mov esi, [0x00009F00]\n"
    "    mov edi, 0x04000000\n"
    "    mov ecx, [0x00009F04]\n"
    "    shr ecx, 2\n"
    "    rep movsd\n"
    "    wbinvd\n"
    /* Zero PD at PA 0x0000F000 (1024 dwords) */
    "    mov edi, 0x0000F000\n"
    "    mov ecx, 1024\n"
    "    xor eax, eax\n"
    "    rep stosd\n"
    /* 4 low identity PTs at PA 0x07F00000 -> Pd[0..3] (PA 0..16 MB) */
    "    mov edi, 0x07F00000\n"
    "    mov eax, 0x00000003\n"
    "    mov ecx, 4096\n"
    ".Lw_ptlow:\n"
    "    stosd\n"
    "    add eax, 0x1000\n"
    "    dec ecx\n"
    "    jnz .Lw_ptlow\n"
    "    mov dword ptr [0x0000F000], 0x07F00003\n"
    "    mov dword ptr [0x0000F004], 0x07F01003\n"
    "    mov dword ptr [0x0000F008], 0x07F02003\n"
    "    mov dword ptr [0x0000F00C], 0x07F03003\n"
    /* 17 KSEG0 PTs at PA 0x07F04000 -> Pd[0x200..0x210] (PA 0..68 MB) */
    "    mov edi, 0x07F04000\n"
    "    mov eax, 0x00000003\n"
    "    mov ecx, 17408\n"        /* 17 * 1024 */
    ".Lw_ptk:\n"
    "    stosd\n"
    "    add eax, 0x1000\n"
    "    dec ecx\n"
    "    jnz .Lw_ptk\n"
    "    mov edi, 0x0000F800\n"   /* Pd[0x200] */
    "    mov eax, 0x07F04003\n"
    "    mov ecx, 17\n"
    ".Lw_pdk:\n"
    "    stosd\n"
    "    add eax, 0x1000\n"
    "    dec ecx\n"
    "    jnz .Lw_pdk\n"
    /* Recursive self-map Pd[0x300] = 0x0000F003 */
    "    mov dword ptr [0x0000FC00], 0x0000F003\n"
    /* PCR PT at PA 0x07F15000: zero PT, map 16 pages at index 0x1DF -> PA 0x00030000 */
    "    mov edi, 0x07F15000\n"
    "    mov ecx, 1024\n"
    "    xor eax, eax\n"
    "    rep stosd\n"
    "    mov edi, 0x07F1577C\n"   /* 0x07F15000 + 0x1DF * 4 */
    "    mov eax, 0x00030003\n"
    "    mov ecx, 16\n"
    ".Lw_pcr:\n"
    "    stosd\n"
    "    add eax, 0x1000\n"
    "    dec ecx\n"
    "    jnz .Lw_pcr\n"
    "    mov dword ptr [0x0000FFFC], 0x07F15003\n"
    /* Zero 16 PCR backing pages at PA 0x00030000 */
    "    mov edi, 0x00030000\n"
    "    mov ecx, 16384\n"        /* 16 * 1024 dwords */
    "    xor eax, eax\n"
    "    rep stosd\n"
    "    wbinvd\n"
    /* Enable CR4.PSE|OSFXSR|OSXMMEXCPT, CR3=0xF000, CR0.PG|WP|NE|ET|MP|PE */
    "    mov eax, 0x00000610\n"
    "    mov cr4, eax\n"
    "    mov eax, 0x0000F000\n"
    "    mov cr3, eax\n"
    "    clts\n"
    "    fninit\n"
    "    mov eax, 0x80000033\n"
    "    mov cr0, eax\n"
    "    mov eax, [0x00009F08]\n"
    "    mov esp, 0x001FFFF0\n"
    "    call eax\n"
    ".globl _h7_warm_tramp_end\n"
    "_h7_warm_tramp_end:\n"
    ".att_syntax prefix\n"
);

static VOID
h7_quiesce_hw(BOOLEAN QuiesceGpu)
{
    static const UCHAR masters[6] = { 2, 3, 4, 5, 6, 9 };
    static const ULONG nv_en[5] = { 0x000140, 0x002140, 0x009140, 0x400140, 0x600140 };
    static const USHORT ac_cr[4] = { 0x10B, 0x11B, 0x12B, 0x17B };
    ULONG i, n, v, bm;

    __asm__ __volatile__("cli" ::: "memory");
    /* Mask both 8259 PICs */
    h7_out8(0x21, 0xFF);
    h7_out8(0xA1, 0xFF);

    /* NV2A interrupts off (0xFD000000 is mapped via NxkMmEnsureXboxWindows) */
    if (MmIsAddressValid((PVOID)0xFD000140UL))
    {
        for (i = 0; i < 5; i++)
            *(volatile ULONG *)(0xFD000000UL + nv_en[i]) = 0;
    }

    /* Stop OHCI USB0 / USB1 if mapped */
    if (MmIsAddressValid((PVOID)0xFED00000UL))
    {
        volatile ULONG *u0 = (volatile ULONG *)0xFED00000UL;
        u0[0x14 / 4] = 0xC0000000UL;
        u0[0x08 / 4] = 1;
        for (n = 0; n < 1000 && (u0[0x08 / 4] & 1); n++) h7_pm_wait(4);
        u0[0x04 / 4] = 0;
    }
    if (MmIsAddressValid((PVOID)0xFED08000UL))
    {
        volatile ULONG *u1 = (volatile ULONG *)0xFED08000UL;
        u1[0x14 / 4] = 0xC0000000UL;
        u1[0x08 / 4] = 1;
        for (n = 0; n < 1000 && (u1[0x08 / 4] & 1); n++) h7_pm_wait(4);
        u1[0x04 / 4] = 0;
    }

    /* Stop NVNet MAC if mapped */
    if (MmIsAddressValid((PVOID)0xFEF00000UL))
    {
        volatile ULONG *nic = (volatile ULONG *)0xFEF00000UL;
        nic[0x04 / 4] = 0;
        nic[0x84 / 4] = 0;
        nic[0x94 / 4] = 0;
    }

    /* Stop AC'97 DMA if mapped */
    if (MmIsAddressValid((PVOID)0xFEC00100UL))
    {
        volatile UCHAR *ac = (volatile UCHAR *)0xFEC00000UL;
        for (i = 0; i < 4; i++) ac[ac_cr[i]] = 0;
        for (i = 0; i < 4; i++) ac[ac_cr[i]] = 2;
    }

    /* Wait up to 50 ms for IDE idle, then stop bus master */
    bm = h7_pci_r32(9, 0x20) & 0xFFF0UL;
    if (bm >= 0xFF00 && bm <= 0xFFF0)
    {
        ULONG t0 = h7_pm_now();
        ULONG guard = 0x100000UL;
        while (((h7_pm_now() - t0) & 0xFFFFFFUL) < (50UL * 3375UL) && --guard)
        {
            if (!(h7_in8(0x3F6) & 0x88) && !(h7_in8((USHORT)(bm + 2)) & 1))
                break;
        }
        h7_out8((USHORT)bm, 0);
    }

    /* Disable PCI bus mastering */
    for (i = 0; i < 6; i++)
    {
        v = h7_pci_r32(masters[i], 4);
        if ((v & 0xFFFF) != 0xFFFF)
            h7_pci_w16(masters[i], 4, (USHORT)(v & 0xFFFB));
    }

    /* Cycle NV2A command fetch & drawing engine */
    if (QuiesceGpu && MmIsAddressValid((PVOID)0xFD000200UL))
    {
        volatile ULONG *en = (volatile ULONG *)0xFD000200UL;
        v = *en;
        *en = v & ~0x1100UL;
        h7_pm_wait(340);
        *en = v;
        h7_pm_wait(340);
    }
}

#if H720_WATCHDOG
/* Watchdog data exports (dev/playtest only; 0 B when H720_WATCHDOG=0). */
UCHAR H720WdRb[64]    = { 0 }; /* ord 448 */
UCHAR H720WdHb[64]    = { 0 }; /* ord 449 */
UCHAR H720H7Rb[1024]  = { 0 }; /* ord 450 */
UCHAR H720H7Pk[2048]  = { 0 }; /* ord 451 */

/* Inline minimal wd_rb / wd_hb constants matching src/core/wd_rb.h ABI. */
#define H7_RB_MAGIC      0x42523748UL /* 'H7RB' */
#define H7_HB_MAGIC      0x42483748UL /* 'H7HB' */
#define H7_HB_BUGCHECK   0x44573748UL /* 'H7WD' */
#define H7_HB_F_ARMED    0x01U
#define H7_HB_F_LATCHED  0x02U
#define H7_HB_F_ISR      0x10U
#define H7_HB_MODE_RECOV 0x01U
#define H7_HB_STAGE_LOAD 2U
#define H7_HB_GAME_MS    4000UL
#define H7_HB_LOAD_MS    12000UL
#define H7_BOOT_LIMIT_MS 30000UL      /* 30 s early-boot guard before first game beat */

static volatile ULONG H7WdBootTicks = 0;
static volatile ULONG H7WdInHandoff = 0;
static volatile ULONG H7WdFirstBeatSeen = 0;

static ULONG h7_crc32_rb(const UCHAR *p)
{
    ULONG crc = 0xFFFFFFFFUL, i, b;
    for (i = 0; i < 64; i++)
    {
        UCHAR v;
        if (i < 4)
            v = (UCHAR)((H7_RB_MAGIC >> (8 * i)) & 0xFF);
        else if (i >= 8 && i < 12)
            v = 0;
        else
            v = p[i];
        crc ^= v;
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1)));
    }
    return ~crc;
}

static BOOLEAN h7_rb_valid(const UCHAR *p)
{
    if (*(const ULONG *)(p + 0) != H7_RB_MAGIC) return FALSE;
    if (*(const USHORT *)(p + 4) != 1 || *(const USHORT *)(p + 6) != 64) return FALSE;
    return *(const ULONG *)(p + 8) == h7_crc32_rb(p);
}

static VOID h7_rb_seal(UCHAR *p)
{
    volatile ULONG *vmagic = (volatile ULONG *)(p + 0);
    volatile ULONG *vcrc   = (volatile ULONG *)(p + 8);
    *vmagic = 0;
    *(USHORT *)(p + 4) = 1;
    *(USHORT *)(p + 6) = 64;
    *vcrc = 0;
    *vcrc = h7_crc32_rb(p);
    *vmagic = H7_RB_MAGIC;
}

static VOID h7_rb_record_fault(UCHAR cause, ULONG code, ULONG eip, ULONG esp, ULONG cr2, ULONG extra)
{
    UCHAR *p = H720WdRb;
    ULONG *ring = (ULONG *)(p + 0x30);
    if (!h7_rb_valid(p))
    {
        ULONG i;
        for (i = 0; i < 64; i++) p[i] = 0;
        *(ULONG *)(p + 0x28) = 1; /* boot_id */
    }
    ring[3] = ring[2];
    ring[2] = ring[1];
    ring[1] = ring[0];
    ring[0] = eip;
    p[0x0D] = cause;
    *(ULONG *)(p + 0x14) = code;
    *(ULONG *)(p + 0x18) = eip;
    *(ULONG *)(p + 0x1C) = esp;
    *(ULONG *)(p + 0x20) = cr2;
    *(ULONG *)(p + 0x2C) = extra;
    *(ULONG *)(p + 0x10) &= ~(1UL << 2); /* clear WD_FLAG_HEALTHY */
    if (p[0x0C] < 255) p[0x0C]++;        /* fails++ */
    if (p[0x0C] >= 3)  p[0x0F] = 1;      /* mode = recovery_shell */
    h7_rb_seal(p);
}

VOID
H7WdFlushPersist(VOID)
{
    PUCHAR base = (PUCHAR)H7_PERSIST_VA;
    RtlCopyMemory(base + H7_PERSIST_RB_OFF,   H720WdRb, sizeof(H720WdRb));
    RtlCopyMemory(base + H7_PERSIST_HB_OFF,   H720WdHb, sizeof(H720WdHb));
    RtlCopyMemory(base + H7_PERSIST_H7RB_OFF, H720H7Rb, sizeof(H720H7Rb));
    RtlCopyMemory(base + H7_PERSIST_H7PK_OFF, H720H7Pk, sizeof(H720H7Pk));
}

static VOID h7_hb_boot_init(VOID)
{
    UCHAR *h = H720WdHb;
    if (*(ULONG *)(h + 0) != H7_HB_MAGIC || h[4] != 1)
    {
        ULONG i;
        for (i = 0; i < 64; i++) h[i] = 0;
        h[4] = 1;
        *(ULONG *)(h + 0) = H7_HB_MAGIC;
        return;
    }
    h[7] &= (H7_HB_F_LATCHED | 0x08 | H7_HB_F_ISR);
    h[6] = 0; /* stage */
    *(ULONG *)(h + 0x0C) = 0; /* beat */
    *(ULONG *)(h + 0x10) = 0; /* thread */
    *(ULONG *)(h + 0x14) = 0; /* seen_beat */
    *(ULONG *)(h + 0x18) = 0; /* beat_tick */
}

VOID
H7WdArmEarly(ULONG NowTicks)
{
    UCHAR *h = H720WdHb;
    if (*(ULONG *)(h + 0) != H7_HB_MAGIC || h[4] != 1) return;
    if (h[7] & H7_HB_F_LATCHED) return;
    h[8] |= H7_HB_MODE_RECOV;
    h[6] = H7_HB_STAGE_LOAD;
    *(ULONG *)(h + 0x14) = *(ULONG *)(h + 0x0C); /* seen_beat = beat */
    *(ULONG *)(h + 0x18) = NowTicks;             /* beat_tick = now */
    h[7] = (UCHAR)((h[7] | H7_HB_F_ARMED) & ~0x04);
}

/* External helper in xbe.c: stash relaunch-current (or default.xbe fallback). */
extern VOID XeStashWatchdogRecovery(BOOLEAN ForceDefault);

static DECLSPEC_NORETURN VOID
h7_wd_handoff(UCHAR Cause, ULONG Code, ULONG Eip, ULONG Esp, ULONG Cr2, ULONG Extra)
{
    volatile PH7_WARM_HDR warm = (PH7_WARM_HDR)(H7_PERSIST_VA + H7_PERSIST_WARM_OFF);

    __asm__ __volatile__("cli" ::: "memory");
    H7CmosFault(Cause, Code, Eip);

    if (H7WdInHandoff)
        H7SmcReset();
    H7WdInHandoff = 1;

    h7_rb_record_fault(Cause, Code, Eip, Esp, Cr2, Extra);
    H7WdFlushPersist();

    /* Overnight bring-up safety: if Roswell has never yet reached a live title
     * heartbeat on this session, SMC-reset back to TSOP Cerbios -> default.xbe
     * so the console is always 100% recoverable! */
    if (warm->Magic != H7_WARM_MAGIC || !warm->HealthyOnce)
        H7SmcReset();

    /* Once proven healthy, stay warm inside Roswell and fall back to default.xbe
     * if a scratch XBE crashed/hung. */
    XeStashWatchdogRecovery(TRUE);
    H7WarmQuickReboot(TRUE);
}

VOID
H7WdTick(ULONG Eip, ULONG Esp, ULONG NowTicks)
{
    UCHAR *h = H720WdHb;
    ULONG beat, seen, stale, limit;
    UCHAR f, c;
    volatile PH7_WARM_HDR warm = (PH7_WARM_HDR)(H7_PERSIST_VA + H7_PERSIST_WARM_OFF);

    H7WdBootTicks++;

    if (*(ULONG *)(h + 0) != H7_HB_MAGIC)
        goto early_guard;

    f = h[7];
    beat = *(volatile ULONG *)(h + 0x0C);
    seen = *(ULONG *)(h + 0x14);
    if (beat != seen)
    {
        *(ULONG *)(h + 0x14) = beat;
        *(ULONG *)(h + 0x18) = NowTicks;
        f = (UCHAR)((f | H7_HB_F_ARMED) & ~0x04);
        h[7] = f;
        if (!H7WdFirstBeatSeen)
        {
            H7WdFirstBeatSeen = 1;
            if (warm->Magic == H7_WARM_MAGIC)
                warm->HealthyOnce = 1;
            H7CmosMark(0x80); /* title heartbeat live! */
        }
    }

    if (!(f & H7_HB_F_LATCHED) && (f & H7_HB_F_ARMED))
    {
        c = h[9];
        ((ULONG *)(h + 0x20))[c & 7] = Eip;
        h[9] = (UCHAR)(c + 1);
        stale = NowTicks - *(ULONG *)(h + 0x18);
        limit = (h[6] == H7_HB_STAGE_LOAD) ? H7_HB_LOAD_MS : H7_HB_GAME_MS;
        if (stale >= limit)
        {
            USHORT fails = *(USHORT *)(h + 0x0A);
            *(ULONG *)(h + 0x1C) = stale;
            h[5] = 3; /* WD_CAUSE_HANG */
            if (fails != 0xFFFF) *(USHORT *)(h + 0x0A) = (USHORT)(fails + 1);
            h[7] = (UCHAR)(f | H7_HB_F_LATCHED | H7_HB_F_ISR);
            if (h[8] & H7_HB_MODE_RECOV)
                h7_wd_handoff(3, H7_HB_BUGCHECK, Eip, Esp, stale, h[6]);
        }
    }

early_guard:
    /* If Roswell never reaches a live title heartbeat within 30 s, SMC-reset back
     * to TSOP Cerbios -> default.xbe with CMOS breadcrumbs intact! */
    if (!H7WdFirstBeatSeen && H7WdBootTicks >= H7_BOOT_LIMIT_MS)
        h7_wd_handoff(0xE1, H7_HB_BUGCHECK, Eip, Esp, H7WdBootTicks, 0);
}

VOID
H7WdBugCheck(ULONG Code, ULONG P1, ULONG P2, ULONG P3, ULONG P4, ULONG Eip, ULONG Esp)
{
    (void)P2;
    (void)P4;
    h7_wd_handoff(2, Code, Eip, Esp, P1, P3);
}

VOID
H7WdDoubleFault(ULONG Eip, ULONG Esp, ULONG Cr2)
{
    h7_wd_handoff(4, 0x0000007F, Eip, Esp, Cr2, 8);
}
#endif /* H720_WATCHDOG */

/* Called once at very early boot from NxldrBuildLoaderBlock (KSEG0 live). */
VOID
H7BootEarlyInit(VOID)
{
    PUCHAR base = (PUCHAR)H7_PERSIST_VA;
    volatile PH7_WARM_HDR warm = (PH7_WARM_HDR)(base + H7_PERSIST_WARM_OFF);

    /* Copy pinned kernel SHA-256 ID from low-PA persist page if hot-loaded. */
    if (*(const ULONG *)(base + H7_PERSIST_ID_OFF) == H7_KERNEL_ID_MAGIC)
        RtlCopyMemory(H7KernelId, base + H7_PERSIST_ID_OFF, sizeof(H7KernelId));

    if (warm->Magic == H7_WARM_MAGIC)
        warm->BootCount++;

#if H720_WATCHDOG
    RtlCopyMemory(H720WdRb, base + H7_PERSIST_RB_OFF,   sizeof(H720WdRb));
    RtlCopyMemory(H720WdHb, base + H7_PERSIST_HB_OFF,   sizeof(H720WdHb));
    RtlCopyMemory(H720H7Rb, base + H7_PERSIST_H7RB_OFF, sizeof(H720H7Rb));
    RtlCopyMemory(H720H7Pk, base + H7_PERSIST_H7PK_OFF, sizeof(H720H7Pk));
    h7_hb_boot_init();
#endif
}

DECLSPEC_NORETURN
VOID
H7WarmQuickReboot(BOOLEAN QuiesceGpu)
{
    volatile PH7_WARM_HDR warm = (PH7_WARM_HDR)(H7_PERSIST_VA + H7_PERSIST_WARM_OFF);
    ULONG imagePa, imageLen, entryVa, trampLen, cr3;

    __asm__ __volatile__("cli" ::: "memory");

#if H720_WATCHDOG
    H7WdFlushPersist();
#endif

    if (warm->Magic != H7_WARM_MAGIC ||
        warm->ImagePa != H7_WARM_IMAGE_PA ||
        warm->ImageLen < 0x1000UL ||
        warm->ImageLen > 0x400000UL ||
        warm->EntryVa < NXBL_IMAGE_BASE)
    {
        H7SmcReset();
    }

    imagePa  = warm->ImagePa;
    imageLen = (warm->ImageLen + 0xFFFUL) & ~0xFFFUL;
    entryVa  = warm->EntryVa;

    h7_quiesce_hw(QuiesceGpu);

    /* Copy warm trampoline to PA 0x00008000 (via KSEG0 VA 0x80008000). */
    trampLen = (ULONG)(h7_warm_tramp_end - h7_warm_tramp_start);
    RtlCopyMemory((PVOID)0x80008000UL, h7_warm_tramp_start, trampLen);

    /* Identity-map PA 0..4 MB via recursive PD self-map Pd[0] (VA 0xC0300000),
     * flush TLB + cache, and jump to PA 0x00008000! */
    *(volatile ULONG *)0xC0300000UL = 0x000000E3UL;
    __asm__ __volatile__(
        "movl %%cr3, %0\n\t"
        "movl %0, %%cr3\n\t"
        "wbinvd\n\t"
        : "=r"(cr3) :: "memory");

    ((VOID (*)(ULONG, ULONG, ULONG))0x00008000UL)(imagePa, imageLen, entryVa);
    for (;;)
        __asm__ __volatile__("cli; hlt");
}
