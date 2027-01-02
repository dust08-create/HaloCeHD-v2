// SPDX-License-Identifier: GPL-2.0-only
// Dev-only In-Kernel Microbenchmark Suite (Issue #9 Slice B).
// Strictly gated on H720_KPROF: compiles to 0 bytes in release and playtest builds.
#pragma once

#include <stdint.h>
#include <diagnostics/kprof.h>

#define XK_KBENCH_MAGIC     0x424B3748u /* "H7KB" little-endian */
#define XK_KBENCH_VERSION   1u
#define XK_KBENCH_MAX_ITEMS 40u

/* Benchmark category IDs (CatMask bit i enables category i; CatMask == 0 runs all 5). */
#define XK_KBENCH_CAT_BULK_MEM       0u
#define XK_KBENCH_CAT_ALLOC_MM       1u
#define XK_KBENCH_CAT_SCHED_SYNC     2u
#define XK_KBENCH_CAT_STORAGE_FS_CCI 3u
#define XK_KBENCH_CAT_HW_LOADER      4u
#define XK_KBENCH_CAT_ALL_MASK       0x1Fu

/* Per-item status flags */
#define XK_KBENCH_ITEM_OK      0x01u
#define XK_KBENCH_ITEM_SKIPPED 0x02u
#define XK_KBENCH_ITEM_FAILED  0x04u

/* Overall report status */
#define XK_KBENCH_STATUS_IDLE     0u
#define XK_KBENCH_STATUS_RUNNING  1u
#define XK_KBENCH_STATUS_COMPLETE 2u
#define XK_KBENCH_STATUS_ERROR    3u

typedef struct _XK_KBENCH_ITEM {
    uint8_t  CatId;       /* +0x00 XK_KBENCH_CAT_* */
    uint8_t  Flags;       /* +0x01 XK_KBENCH_ITEM_* */
    uint8_t  Reserved[2]; /* +0x02..0x03 pad */
    char     Name[28];    /* +0x04..0x1F NUL-terminated benchmark name */
    uint32_t Iters;       /* +0x20 timed iterations completed */
    uint32_t BytesPerOp;  /* +0x24 bytes processed per iteration (0 if N/A) */
    uint64_t TotalCyc;    /* +0x28 cumulative RDTSC cycles across Iters */
    uint32_t MinCyc;      /* +0x30 minimum single-iteration cycles */
    uint32_t MaxCyc;      /* +0x34 maximum single-iteration cycles */
    uint64_t Pmc0;        /* +0x38 total PMC0 events across Iters */
    uint64_t Pmc1;        /* +0x40 total PMC1 events across Iters */
} XK_KBENCH_ITEM;

_Static_assert(sizeof(XK_KBENCH_ITEM) == 0x48, "XK_KBENCH_ITEM must be 72 bytes");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, Name) == 0x04, "XK_KBENCH_ITEM.Name offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, Iters) == 0x20, "XK_KBENCH_ITEM.Iters offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, BytesPerOp) == 0x24, "XK_KBENCH_ITEM.BytesPerOp offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, TotalCyc) == 0x28, "XK_KBENCH_ITEM.TotalCyc offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, MinCyc) == 0x30, "XK_KBENCH_ITEM.MinCyc offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, MaxCyc) == 0x34, "XK_KBENCH_ITEM.MaxCyc offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, Pmc0) == 0x38, "XK_KBENCH_ITEM.Pmc0 offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_ITEM, Pmc1) == 0x40, "XK_KBENCH_ITEM.Pmc1 offset");

typedef struct _XK_KBENCH_REPORT {
    uint32_t       Magic;      /* +0x00 XK_KBENCH_MAGIC ('H7KB') */
    uint32_t       Version;    /* +0x04 XK_KBENCH_VERSION (1) */
    uint32_t       Size;       /* +0x08 sizeof(XK_KBENCH_REPORT) = 0xB60 */
    uint32_t       PmuMode;    /* +0x0C XK_KPROF_PMU_* active during run */
    uint32_t       Count;      /* +0x10 populated items (<= 40) */
    uint32_t       Status;     /* +0x14 XK_KBENCH_STATUS_* */
    uint32_t       CpuKhz;     /* +0x18 calibrated CPU kHz (fallback 733333) */
    uint32_t       PmuPresent; /* +0x1C 1 if hardware PMU active, 0 if RDTSC-only */
    XK_KBENCH_ITEM Items[XK_KBENCH_MAX_ITEMS]; /* +0x20..0xB5F */
} XK_KBENCH_REPORT;

_Static_assert(sizeof(XK_KBENCH_REPORT) == 0xB60, "XK_KBENCH_REPORT must be 2912 bytes");
_Static_assert(__builtin_offsetof(XK_KBENCH_REPORT, Count) == 0x10, "XK_KBENCH_REPORT.Count offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_REPORT, Status) == 0x14, "XK_KBENCH_REPORT.Status offset");
_Static_assert(__builtin_offsetof(XK_KBENCH_REPORT, Items) == 0x20, "XK_KBENCH_REPORT.Items offset");

#if H720_KPROF

extern XK_KBENCH_REPORT H720KBenchReport;

/* Exported via ordinal 454 (oxos_kbench, cdecl) in H720_KPROF=1 builds.
 * Runs requested benchmark categories at PASSIVE_LEVEL, populates H720KBenchReport
 * (address published in H720KProf.BenchReportAddr), and copies to OutReport if non-NULL.
 * Returns STATUS_SUCCESS (0) on completion, or negative NTSTATUS on error.
 */
long __cdecl XkKBenchRun(uint32_t CatMask, uint32_t PmuMode, XK_KBENCH_REPORT *OutReport);

/* Resident -O2 CCI LZ4 block decoder entry in storage/virtual_disc.c (H720_KPROF only). */
int XkLz4DecodeBench(const uint8_t *Src, uint32_t SrcLen, uint8_t *Dst, uint32_t DstLen);

#endif /* H720_KPROF */
