// SPDX-License-Identifier: GPL-2.0-only
// Dev-only Ring-0 Kernel Profiler (Issue #9 Slice B).
// Strictly gated on H720_KPROF: compiles to 0 bytes in release and playtest builds.
#pragma once

#include <stdint.h>

#ifndef H720_KPROF
#define H720_KPROF 0
#endif

#define XK_KPROF_MAGIC      0x50524B37u /* "7KRP" little-endian */
#define XK_KPROF_VERSION    1u
#define XK_KPROF_SLOT_COUNT 32u

/* Pentium III Coppermine (P6 Family 6) PMU counter pair presets.
 * Intel SDM Vol. 3B Table 19-28:
 *   PERFEVTSEL0 (0x186): USR(16) | OS(17) | EN(22) = 0x00430000 | (umask<<8) | evt
 *   PERFEVTSEL1 (0x187): USR(16) | OS(17)          = 0x00030000 | (umask<<8) | evt
 *   (On P6, EN bit 22 exists only in PERFEVTSEL0 and enables both PMC0 and PMC1.)
 */
#define XK_KPROF_PMU_INST_L2MISS 0u    /* PMC0=0xC0 INST_RETIRED,   PMC1=0x24 L2_LINES_IN (L2 misses) */
#define XK_KPROF_PMU_L1D_BRMISS  1u    /* PMC0=0x45 DCU_LINES_IN,   PMC1=0xC5 BR_MISS_PRED_RETIRED    */
#define XK_KPROF_PMU_MEM_BUS     2u    /* PMC0=0x43 DATA_MEM_REFS,  PMC1=0x65 BUS_TRAN_BURST          */
#define XK_KPROF_PMU_INST_L2REQ  3u    /* PMC0=0xC0 INST_RETIRED,   PMC1=0x0F2E L2_RQSTS (all MESI)   */
#define XK_KPROF_PMU_DISABLED    0xFFu /* RDTSC only; PMU MSRs disabled */

#define XK_KPROF_PMC_MASK 0x000000FFFFFFFFFFULL /* P6 PMC0/PMC1 are 40-bit counters */

enum XK_KPROF_SLOT_ID {
    /* Bulk memory */
    KPROF_SLOT_MEMCPY          = 0,
    KPROF_SLOT_MEMSET          = 1,
    KPROF_SLOT_MEMMOVE         = 2,
    KPROF_SLOT_RTL_COMPARE_MEM = 3,
    KPROF_SLOT_MEMCMP          = 4,
    /* Memory / paging */
    KPROF_SLOT_MM_ALLOC_CONTIG = 5,
    KPROF_SLOT_MM_FREE_CONTIG  = 6,
    KPROF_SLOT_EX_ALLOC_POOL   = 7,
    KPROF_SLOT_EX_FREE_POOL    = 8,
    KPROF_SLOT_NT_ALLOC_VM     = 9,
    KPROF_SLOT_MM_LOCK_BUF     = 10,
    KPROF_SLOT_MM_COMPACT      = 11,
    /* Scheduler / sync */
    KPROF_SLOT_KF_RAISE_IRQL   = 12,
    KPROF_SLOT_KF_LOWER_IRQL   = 13,
    KPROF_SLOT_KE_SET_EVENT    = 14,
    KPROF_SLOT_KE_WAIT_SINGLE  = 15,
    KPROF_SLOT_RTL_ENTER_CS    = 16,
    KPROF_SLOT_KE_QUEUE_DPC    = 17,
    KPROF_SLOT_KE_SET_TIMER    = 18,
    KPROF_SLOT_NPX_TRAP        = 19,
    /* Storage / FS / CCI */
    KPROF_SLOT_NT_READ_FILE    = 20,
    KPROF_SLOT_NT_CREATE_FILE  = 21,
    KPROF_SLOT_IDE_READ_SEC    = 22,
    KPROF_SLOT_IDE_START_XFER  = 23,
    KPROF_SLOT_HDDFS_RW        = 24,
    KPROF_SLOT_CCI_LZ4         = 25,
    /* Hardware / loader */
    KPROF_SLOT_NV2A_ISR        = 26,
    KPROF_SLOT_SMBUS_READ      = 27,
    KPROF_SLOT_THERMAL_DPC     = 28,
    KPROF_SLOT_APPLY_PATCHES   = 29,
    KPROF_SLOT_LOAD_XBE_SEC    = 30,
    KPROF_SLOT_QPC             = 31
};

typedef struct _XK_KPROF_SLOT {
    char     Name[24]; /* +0x00 NUL-terminated slot label */
    uint32_t Calls;    /* +0x18 invocation count */
    uint32_t Reserved; /* +0x1C explicit 8-byte alignment pad */
    uint64_t TotalCyc; /* +0x20 cumulative RDTSC cycles */
    uint32_t MinCyc;   /* +0x28 minimum single-call cycles (0 when Calls == 0) */
    uint32_t MaxCyc;   /* +0x2C maximum single-call cycles */
    uint64_t Pmc0Sum;  /* +0x30 cumulative PMC0 events */
    uint64_t Pmc1Sum;  /* +0x38 cumulative PMC1 events */
} XK_KPROF_SLOT;

_Static_assert(sizeof(XK_KPROF_SLOT) == 0x40, "XK_KPROF_SLOT must be 64 bytes");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, Calls) == 0x18, "XK_KPROF_SLOT.Calls offset");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, TotalCyc) == 0x20, "XK_KPROF_SLOT.TotalCyc offset");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, MinCyc) == 0x28, "XK_KPROF_SLOT.MinCyc offset");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, MaxCyc) == 0x2C, "XK_KPROF_SLOT.MaxCyc offset");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, Pmc0Sum) == 0x30, "XK_KPROF_SLOT.Pmc0Sum offset");
_Static_assert(__builtin_offsetof(XK_KPROF_SLOT, Pmc1Sum) == 0x38, "XK_KPROF_SLOT.Pmc1Sum offset");

typedef struct _XK_KPROF_BLOCK {
    uint32_t      Magic;           /* +0x00 XK_KPROF_MAGIC ('7KRP') */
    uint32_t      Version;         /* +0x04 XK_KPROF_VERSION (1) */
    uint32_t      Size;            /* +0x08 sizeof(XK_KPROF_BLOCK) = 0x840 */
    uint32_t      SlotCount;       /* +0x0C XK_KPROF_SLOT_COUNT (32) */
    uint32_t      Enabled;         /* +0x10 0 = paused, 1 = recording (pokeable) */
    uint32_t      PmuMode;         /* +0x14 XK_KPROF_PMU_* requested (pokeable) */
    uint32_t      ResetSeq;        /* +0x18 bump != AppliedResetSeq to zero slots & re-apply PmuMode */
    uint32_t      AppliedResetSeq; /* +0x1C last ResetSeq applied by kernel */
    uint32_t      ActivePmuMode;   /* +0x20 PMU mode currently programmed in MSRs */
    uint32_t      PmuPresent;      /* +0x24 1 if P6 PMU MSRs detected & enabled, 0 = RDTSC-only */
    uint32_t      BenchReportAddr; /* +0x28 VA of static H720KBenchReport */
    uint32_t      Reserved[5];     /* +0x2C..0x3F reserved (zero) */
    XK_KPROF_SLOT Slots[XK_KPROF_SLOT_COUNT]; /* +0x40..0x83F */
} XK_KPROF_BLOCK;

_Static_assert(sizeof(XK_KPROF_BLOCK) == 0x840, "XK_KPROF_BLOCK must be 2112 bytes");
_Static_assert(__builtin_offsetof(XK_KPROF_BLOCK, Enabled) == 0x10, "XK_KPROF_BLOCK.Enabled offset");
_Static_assert(__builtin_offsetof(XK_KPROF_BLOCK, PmuMode) == 0x14, "XK_KPROF_BLOCK.PmuMode offset");
_Static_assert(__builtin_offsetof(XK_KPROF_BLOCK, ResetSeq) == 0x18, "XK_KPROF_BLOCK.ResetSeq offset");
_Static_assert(__builtin_offsetof(XK_KPROF_BLOCK, BenchReportAddr) == 0x28, "XK_KPROF_BLOCK.BenchReportAddr offset");
_Static_assert(__builtin_offsetof(XK_KPROF_BLOCK, Slots) == 0x40, "XK_KPROF_BLOCK.Slots offset");

#if H720_KPROF

extern XK_KPROF_BLOCK H720KProf;

void KProfInit(void);
void KProfConfigurePmu(uint32_t Mode);
void KProfReadPmc(uint64_t *Pmc0, uint64_t *Pmc1);
void KProfSyncControl(void);
uint32_t KProfEnter(uint64_t *T0, uint64_t *P0, uint64_t *P1);
void KProfExit(uint32_t Slot, uint64_t T0, uint64_t P0, uint64_t P1);

#define KPROF_INIT() KProfInit()

#define KPROF_ENTER(slot) \
    uint64_t _kp_t0 = 0, _kp_p0 = 0, _kp_p1 = 0; \
    uint32_t _kp_on = (__builtin_expect(((volatile const XK_KPROF_BLOCK *)&H720KProf)->Enabled != 0u, 0)) \
                          ? KProfEnter(&_kp_t0, &_kp_p0, &_kp_p1) \
                          : 0u; \
    (void)(slot)

#define KPROF_EXIT(slot) \
    do { \
        if (__builtin_expect(_kp_on != 0u, 0)) \
            KProfExit((uint32_t)(slot), _kp_t0, _kp_p0, _kp_p1); \
    } while (0)

#define KPROF_RETURN(slot, expr) \
    do { \
        __typeof__(expr) _kp_ret = (expr); \
        if (__builtin_expect(_kp_on != 0u, 0)) \
            KProfExit((uint32_t)(slot), _kp_t0, _kp_p0, _kp_p1); \
        return _kp_ret; \
    } while (0)

#define KPROF_RETURN_VOID(slot) \
    do { \
        if (__builtin_expect(_kp_on != 0u, 0)) \
            KProfExit((uint32_t)(slot), _kp_t0, _kp_p0, _kp_p1); \
        return; \
    } while (0)

#define KPROF_ENTER_IF(cond) \
    uint64_t _kp_t0 = 0, _kp_p0 = 0, _kp_p1 = 0; \
    uint32_t _kp_on = ((cond) && __builtin_expect(((volatile const XK_KPROF_BLOCK *)&H720KProf)->Enabled != 0u, 0)) \
                          ? KProfEnter(&_kp_t0, &_kp_p0, &_kp_p1) \
                          : 0u

#define KPROF_EXIT_IF(cond, slot) \
    do { \
        if (__builtin_expect((cond) && _kp_on != 0u, 0)) \
            KProfExit((uint32_t)(slot), _kp_t0, _kp_p0, _kp_p1); \
    } while (0)

#else /* !H720_KPROF */

#define KPROF_INIT()              ((void)0)
#define KPROF_ENTER(slot)         ((void)0)
#define KPROF_EXIT(slot)          ((void)0)
#define KPROF_RETURN(slot, expr)  return (expr)
#define KPROF_RETURN_VOID(slot)   return
#define KPROF_ENTER_IF(cond)      ((void)0)
#define KPROF_EXIT_IF(cond, slot) ((void)0)

#endif /* H720_KPROF */
