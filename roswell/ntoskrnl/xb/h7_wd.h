/*
 * PROJECT:     Xbox Kernel (Roswell / HaloCeHD-v2)
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Halo720 kernel ID, in-RAM warm quick-reboot, CMOS boot
 *              breadcrumbs, and split dev/playtest watchdog (H720_WATCHDOG).
 */

#ifndef H7_ROSWELL_WD_H
#define H7_ROSWELL_WD_H

#include <ntdef.h>

#ifndef H720_WATCHDOG
#define H720_WATCHDOG 0
#endif

/* Fixed 4 KiB low-PA persist page reserved out of Mm descriptors in
 * NxldrBuildLoaderBlock (PA 0x0000D000, right below XB_PERSIST_PA = 0xE000).
 * Survives in-RAM warm quick-reboots untouched. */
#define H7_PERSIST_PA       0x0000D000UL
#define H7_PERSIST_VA       (H7_PERSIST_PA | 0x80000000UL)

#define H7_PERSIST_ID_OFF   0x000UL /* 48 B: H7KernelId ('OXKI', 48, 1, flags, sha[32]) */
#define H7_PERSIST_RB_OFF   0x080UL /* 64 B: H720WdRb ('H7RB') */
#define H7_PERSIST_HB_OFF   0x0C0UL /* 64 B: H720WdHb ('H7HB') */
#define H7_PERSIST_H7RB_OFF 0x100UL /* 1024 B: H720H7Rb ('H7CR') */
#define H7_PERSIST_H7PK_OFF 0x500UL /* 2048 B: H720H7Pk ('H7PK' + WD_GAME_CTX at +0x700) */
#define H7_PERSIST_WARM_OFF 0xD00UL /* 64 B: H7_WARM_HDR ('H7WM') */

/* Pristine read-only copy of the flat Roswell PE image placed by the hot-loader
 * in high 128 MiB RAM (PA 0x04800000), reserved as LoaderFirmwarePermanent. */
#define H7_WARM_IMAGE_PA    0x04800000UL
#define H7_WARM_MAGIC       0x4D573748UL /* 'H7WM' little-endian */
#define H7_KERNEL_ID_MAGIC  0x494B584FUL /* 'OXKI' little-endian (ks_idcheck ABI) */
#define H7_KERNEL_MARKER    0x57534F52UL /* 'ROSW' */

typedef struct _H7_WARM_HDR
{
    ULONG Magic;        /* H7_WARM_MAGIC */
    ULONG ImagePa;      /* H7_WARM_IMAGE_PA (0x04800000) */
    ULONG ImageLen;     /* SizeOfImage (page-aligned) */
    ULONG EntryVa;      /* 0x84000000 + AddressOfEntryPoint */
    ULONG BootCount;    /* monotonic warm boot counter */
    ULONG HealthyOnce;  /* 1 once title sent a live heartbeat; 0 => fatal faults SMC-reset */
    ULONG Reserved[10];
} H7_WARM_HDR, *PH7_WARM_HDR;

/* Always-present boot / warm-reboot / CMOS breadcrumb primitives. */
VOID H7CmosMark(UCHAR Stage);
VOID H7CmosFault(UCHAR Cause, ULONG Code, ULONG Eip);
VOID H7BootEarlyInit(VOID);
VOID __cdecl H7BugStatus(const char *Line1, const char *Line2);
DECLSPEC_NORETURN VOID H7SmcReset(VOID);
DECLSPEC_NORETURN VOID H7WarmQuickReboot(BOOLEAN QuiesceGpu);

/* Always-present exports (ordinals 445, 447). */
extern ULONG H7KernelMarker;
extern UCHAR H7KernelId[48];

#if H720_WATCHDOG
/* Watchdog data exports (ordinals 448..451, dev/playtest only; 0 B release). */
extern UCHAR H720WdRb[64];
extern UCHAR H720WdHb[64];
extern UCHAR H720H7Rb[1024];
extern UCHAR H720H7Pk[2048];

VOID H7WdFlushPersist(VOID);
VOID H7WdArmEarly(ULONG NowTicks);
VOID H7WdTick(ULONG Eip, ULONG Esp, ULONG NowTicks);
VOID H7WdBugCheck(ULONG Code, ULONG P1, ULONG P2, ULONG P3, ULONG P4, ULONG Eip, ULONG Esp);
VOID H7WdDoubleFault(ULONG Eip, ULONG Esp, ULONG Cr2);
#endif /* H720_WATCHDOG */

#endif /* H7_ROSWELL_WD_H */
