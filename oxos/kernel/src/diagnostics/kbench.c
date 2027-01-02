// SPDX-License-Identifier: GPL-2.0-only
// Dev-only In-Kernel Microbenchmark Suite (Issue #9 Slice B).
// Runs real, non-stub, watchdog-safe microbenchmarks across all 5 categories:
//   0: bulk_mem       (memcpy/memset/memmove/memcmp across 64B..512KB + unaligned/overlap)
//   1: alloc_mm       (pool 64B/4KB, contig 4KB/64KB, virt_alloc 16KB, query/set protect)
//   2: sched_sync     (IRQL, critsec, event, semaphore, DPC drain, clean & FPU ctx switch)
//   3: storage_fs_cci (IDE ReadDiskSectors 4KB/64KB, FS open/read, CCI LZ4 64KB, SHA/RC4 4KB)
//   4: hw_loader      (H7MAP scan 64p, JMP hotpatch 16rec, SMBus temp read, QPC read)
// Compiles to 0 bytes (empty translation unit) when H720_KPROF == 0.
#include <diagnostics/kbench.h>

#if H720_KPROF

#include <arch/arch.h>
#include <core/core.h>
#include <crypto/crypto.h>
#include <hardware/chipset/chipset.h>
#include <hardware/ide/disk_stats.h>
#include <hardware/ide/ide.h>
#include <io/io.h>
#include <memory/memory.h>
#include <runtime/runtime.h>
#include <storage/storage.h>
#include <titles/titles.h>
#include <titles/xbe_compact_patch.h>

/* Static report in .bss (zero .data initializer cost); address exposed via H720KProf.BenchReportAddr. */
XK_KBENCH_REPORT H720KBenchReport;

static volatile LONG KBenchBusy;
static volatile ULONG KBenchSink;

/* --------------------------------------------------------------------------
 * Report helpers & timing harness
 * -------------------------------------------------------------------------- */

static void CopyItemName(char Dst[28], const char *Src) {
    uint32_t i = 0u;
    while (i < 27u && Src[i] != '\0') {
        Dst[i] = Src[i];
        i++;
    }
    while (i < 28u) {
        Dst[i] = '\0';
        i++;
    }
}

static XK_KBENCH_ITEM *AllocItem(uint8_t CatId, const char *Name, uint32_t BytesPerOp) {
    if (H720KBenchReport.Count >= XK_KBENCH_MAX_ITEMS)
        return NULL;
    XK_KBENCH_ITEM *it = &H720KBenchReport.Items[H720KBenchReport.Count++];
    memset(it, 0, sizeof(*it));
    it->CatId = CatId;
    CopyItemName(it->Name, Name);
    it->BytesPerOp = BytesPerOp;
    return it;
}

static void FinishItem(XK_KBENCH_ITEM *It, uint8_t Flags, uint32_t Iters,
                       uint64_t TotalCyc, uint32_t MinCyc, uint32_t MaxCyc,
                       uint64_t Pmc0, uint64_t Pmc1) {
    if (!It)
        return;
    It->Flags = Flags;
    It->Iters = Iters;
    It->TotalCyc = TotalCyc;
    It->MinCyc = (Iters != 0u) ? MinCyc : 0u;
    It->MaxCyc = MaxCyc;
    It->Pmc0 = Pmc0;
    It->Pmc1 = Pmc1;
    /* Yield briefly between benchmarks so DPCs/timers/watchdog breathe cleanly. */
    SleepMilliseconds(0);
}

static inline uint32_t ClampU32(uint64_t v) {
    return (v > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)v;
}

static inline void RecordSample(uint64_t Dt, uint32_t Iter, uint64_t *Total, uint32_t *MinCyc, uint32_t *MaxCyc) {
    uint32_t d = ClampU32(Dt);
    *Total += Dt;
    if (Iter == 0u || d < *MinCyc)
        *MinCyc = d;
    if (d > *MaxCyc)
        *MaxCyc = d;
}

/* Allocate a 4 KB-aligned cached buffer (contiguous preferred, system memory fallback). */
static void *AllocBenchBuf(ULONG Bytes, bool *IsContig) {
    *IsContig = false;
    void *p = MmAllocateContiguousMemoryEx(Bytes, 0u, 0xFFFFFFFFu, PAGE_SIZE, PAGE_READWRITE);
    if (p) {
        *IsContig = true;
        return p;
    }
    return MmAllocateSystemMemory(Bytes, PAGE_READWRITE);
}

static void FreeBenchBuf(void *Buf, ULONG Bytes, bool IsContig) {
    if (!Buf)
        return;
    if (IsContig)
        MmFreeContiguousMemory(Buf);
    else
        MmFreeSystemMemory(Buf, Bytes);
}

/* --------------------------------------------------------------------------
 * Category 0: bulk_mem (12 items)
 * -------------------------------------------------------------------------- */

static void BenchMemcpy(const char *Name, UCHAR *Dst, const UCHAR *Src, ULONG Size, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_BULK_MEM, Name, Size);
    if (!it)
        return;
    void *(*volatile fn)(void *, const void *, size_t) = memcpy;
    /* Warm-up */
    fn(Dst, Src, Size);
    KBenchSink ^= Dst[Size - 1u];

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        uint64_t t0 = rdtsc();
        fn(Dst, Src, Size);
        uint64_t t1 = rdtsc();
        KBenchSink ^= Dst[(i * 67u) % Size];
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, XK_KBENCH_ITEM_OK, Iters, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchMemset(const char *Name, UCHAR *Dst, ULONG Size, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_BULK_MEM, Name, Size);
    if (!it)
        return;
    void *(*volatile fn)(void *, int, size_t) = memset;
    fn(Dst, 0x5A, Size);
    KBenchSink ^= Dst[Size - 1u];

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        int val = (int)((i + 1u) & 0xFFu);
        uint64_t t0 = rdtsc();
        fn(Dst, val, Size);
        uint64_t t1 = rdtsc();
        KBenchSink ^= Dst[(i * 53u) % Size];
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, XK_KBENCH_ITEM_OK, Iters, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchMemmoveOverlap(const char *Name, UCHAR *Buf, ULONG Size, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_BULK_MEM, Name, Size);
    if (!it)
        return;
    void *(*volatile fn)(void *, const void *, size_t) = memmove;
    /* Forward overlap (dst > src) triggers backwards rep movsl path in runtime/memory.c */
    fn(Buf + 17u, Buf, Size);
    KBenchSink ^= Buf[17u + Size - 1u];

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        UCHAR *dst = (i & 1u) ? Buf : (Buf + 17u);
        const UCHAR *src = (i & 1u) ? (Buf + 17u) : Buf;
        uint64_t t0 = rdtsc();
        fn(dst, src, Size);
        uint64_t t1 = rdtsc();
        KBenchSink ^= dst[(i * 41u) % Size];
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, XK_KBENCH_ITEM_OK, Iters, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchMemcmp(const char *Name, const UCHAR *A, const UCHAR *B, ULONG Size, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_BULK_MEM, Name, Size);
    if (!it)
        return;
    int (*volatile fn)(const void *, const void *, size_t) = memcmp;
    KBenchSink ^= (ULONG)fn(A, B, Size);

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        uint64_t t0 = rdtsc();
        int r = fn(A, B, Size);
        uint64_t t1 = rdtsc();
        KBenchSink ^= (ULONG)r;
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, XK_KBENCH_ITEM_OK, Iters, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void RunCatBulkMem(void) {
    const ULONG bufBytes = 512u * 1024u + 64u;
    bool cA = false, cB = false;
    UCHAR *bufA = (UCHAR *)AllocBenchBuf(bufBytes, &cA);
    UCHAR *bufB = (UCHAR *)AllocBenchBuf(bufBytes, &cB);
    if (!bufA || !bufB) {
        FreeBenchBuf(bufA, bufBytes, cA);
        FreeBenchBuf(bufB, bufBytes, cB);
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_BULK_MEM, "bulk_mem_alloc", 0u);
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }

    for (ULONG i = 0u; i < bufBytes; i++) {
        UCHAR v = (UCHAR)((i * 131u + 17u) & 0xFFu);
        bufA[i] = v;
        bufB[i] = v;
    }

    BenchMemcpy("memcpy_64B", bufA, bufB, 64u, 2048u);
    BenchMemcpy("memcpy_512B", bufA, bufB, 512u, 1024u);
    BenchMemcpy("memcpy_4KB", bufA, bufB, 4096u, 512u);
    BenchMemcpy("memcpy_64KB", bufA, bufB, 65536u, 64u);
    BenchMemcpy("memcpy_512KB", bufA, bufB, 524288u, 16u);
    BenchMemcpy("memcpy_4KB_unaligned", bufA + 1u, bufB + 3u, 4096u, 512u);

    BenchMemset("memset_4KB", bufA, 4096u, 512u);
    BenchMemset("memset_64KB", bufA, 65536u, 64u);
    BenchMemset("memset_512KB", bufA, 524288u, 16u);

    BenchMemmoveOverlap("memmove_64KB_overlap", bufA, 65536u, 64u);

    /* Restore identical buffers for full-length memcmp scans. */
    memcpy(bufA, bufB, 65536u);
    BenchMemcmp("memcmp_4KB", bufA, bufB, 4096u, 512u);
    BenchMemcmp("memcmp_64KB", bufA, bufB, 65536u, 64u);

    FreeBenchBuf(bufA, bufBytes, cA);
    FreeBenchBuf(bufB, bufBytes, cB);
}

/* --------------------------------------------------------------------------
 * Category 1: alloc_mm (6 items)
 * -------------------------------------------------------------------------- */

static void BenchPool(const char *Name, SIZE_T Bytes, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_ALLOC_MM, Name, (uint32_t)Bytes);
    if (!it)
        return;
    PVOID warm = ExAllocatePoolWithTag(Bytes, 'nbk7');
    if (!warm) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    ExFreePool(warm);

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0, done = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        uint64_t t0 = rdtsc();
        PVOID p = ExAllocatePoolWithTag(Bytes, 'nbk7');
        if (p) {
            *(volatile UCHAR *)p = (UCHAR)i;
            ExFreePool(p);
        }
        uint64_t t1 = rdtsc();
        if (!p)
            break;
        RecordSample(t1 - t0, done, &tot, &mn, &mx);
        done++;
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, done == Iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
               done, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchContig(const char *Name, ULONG Bytes, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_ALLOC_MM, Name, Bytes);
    if (!it)
        return;
    PVOID warm = MmAllocateContiguousMemory(Bytes);
    if (!warm) {
        FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    MmFreeContiguousMemory(warm);

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0, done = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        uint64_t t0 = rdtsc();
        PVOID p = MmAllocateContiguousMemory(Bytes);
        if (p) {
            *(volatile UCHAR *)p = (UCHAR)i;
            MmFreeContiguousMemory(p);
        }
        uint64_t t1 = rdtsc();
        if (!p)
            break;
        RecordSample(t1 - t0, done, &tot, &mn, &mx);
        done++;
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, done == Iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
               done, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchVirtAlloc16KB(void) {
    const uint32_t iters = 32u;
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_ALLOC_MM, "virt_alloc_16KB", 16384u);
    if (!it)
        return;
    PVOID base = NULL;
    SIZE_T sz = 16384u;
    NTSTATUS st = NtAllocateVirtualMemory(&base, 0u, &sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(st)) {
        FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    SIZE_T freeSz = 0u;
    NtFreeVirtualMemory(&base, &freeSz, MEM_RELEASE);

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0, done = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < iters; i++) {
        base = NULL;
        sz = 16384u;
        uint64_t t0 = rdtsc();
        st = NtAllocateVirtualMemory(&base, 0u, &sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (NT_SUCCESS(st)) {
            *(volatile UCHAR *)base = (UCHAR)i;
            freeSz = 0u;
            NtFreeVirtualMemory(&base, &freeSz, MEM_RELEASE);
        }
        uint64_t t1 = rdtsc();
        if (!NT_SUCCESS(st))
            break;
        RecordSample(t1 - t0, done, &tot, &mn, &mx);
        done++;
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, done == iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
               done, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchMmQueryProtect(void) {
    const uint32_t iters = 256u;
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_ALLOC_MM, "mm_query_protect", PAGE_SIZE);
    if (!it)
        return;
    PVOID page = MmAllocateSystemMemory(PAGE_SIZE, PAGE_READWRITE);
    if (!page) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    KBenchSink ^= MmQueryAddressProtect(page);
    MmSetAddressProtect(page, PAGE_SIZE, PAGE_READONLY);
    MmSetAddressProtect(page, PAGE_SIZE, PAGE_READWRITE);

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < iters; i++) {
        uint64_t t0 = rdtsc();
        ULONG prot = MmQueryAddressProtect(page);
        MmSetAddressProtect(page, PAGE_SIZE, PAGE_READONLY);
        MmSetAddressProtect(page, PAGE_SIZE, PAGE_READWRITE);
        uint64_t t1 = rdtsc();
        KBenchSink ^= prot;
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    MmFreeSystemMemory(page, PAGE_SIZE);
    FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void RunCatAllocMm(void) {
    BenchPool("pool_64B", 64u, 512u);
    BenchPool("pool_4KB", 4096u, 128u);
    BenchContig("contig_4KB", 4096u, 64u);
    BenchContig("contig_64KB", 65536u, 32u);
    BenchVirtAlloc16KB();
    BenchMmQueryProtect();
}

/* --------------------------------------------------------------------------
 * Category 2: sched_sync (7 items)
 * -------------------------------------------------------------------------- */

static void NTAPI BenchDpcRoutine(PKDPC Dpc, PVOID DeferredContext, PVOID Arg1, PVOID Arg2) {
    (void)Dpc;
    (void)Arg1;
    (void)Arg2;
    volatile ULONG *ctr = (volatile ULONG *)DeferredContext;
    (*ctr)++;
}

typedef struct _KBENCH_PING_CTX {
    KEVENT            Ping;
    KEVENT            Pong;
    KEVENT            DoneA;
    KEVENT            DoneB;
    volatile uint32_t Abort;
    uint32_t          WarmIters;
    uint32_t          TimedIters;
    uint32_t          UseFpu;
    uint64_t          TotalCyc;
    uint32_t          MinCyc;
    uint32_t          MaxCyc;
    uint64_t          Pmc0;
    uint64_t          Pmc1;
} KBENCH_PING_CTX;

static inline void TouchFpuSafe(void) {
#ifndef XK_HOST_TEST
    /* Triggers #NM (CR0.TS -> KiNpxNotAvailable -> fxsave/fxrstor) while keeping x87 stack empty. */
    __asm__ volatile("fldz\n\tfstp %%st(0)" ::: "memory");
#endif
}

static void NTAPI BenchPingWorkerB(PVOID Context) {
    KBENCH_PING_CTX *c = (KBENCH_PING_CTX *)Context;
    uint32_t total = c->WarmIters + c->TimedIters;
    for (uint32_t i = 0u; i < total; i++) {
        KeWaitForSingleObject(&c->Ping, Executive, KernelMode, FALSE, NULL);
        if (c->Abort)
            break;
        if (c->UseFpu)
            TouchFpuSafe();
        KeSetEvent(&c->Pong, 1, FALSE);
    }
    KeSetEvent(&c->DoneB, 0, FALSE);
    TerminateThread();
}

static void NTAPI BenchPingWorkerA(PVOID Context) {
    KBENCH_PING_CTX *c = (KBENCH_PING_CTX *)Context;
    for (uint32_t i = 0u; i < c->WarmIters; i++) {
        if (c->UseFpu)
            TouchFpuSafe();
        KeSetEvent(&c->Ping, 1, FALSE);
        KeWaitForSingleObject(&c->Pong, Executive, KernelMode, FALSE, NULL);
    }

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < c->TimedIters; i++) {
        uint64_t t0 = rdtsc();
        if (c->UseFpu)
            TouchFpuSafe();
        KeSetEvent(&c->Ping, 1, FALSE);
        KeWaitForSingleObject(&c->Pong, Executive, KernelMode, FALSE, NULL);
        uint64_t t1 = rdtsc();
        RecordSample(t1 - t0, i, &tot, &mn, &mx);
    }
    KProfReadPmc(&p0b, &p1b);
    c->TotalCyc = tot;
    c->MinCyc = mn;
    c->MaxCyc = mx;
    c->Pmc0 = (p0b - p0a) & XK_KPROF_PMC_MASK;
    c->Pmc1 = (p1b - p1a) & XK_KPROF_PMC_MASK;
    KeSetEvent(&c->DoneA, 0, FALSE);
    TerminateThread();
}

static void BenchCtxSwitch(const char *Name, uint32_t UseFpu, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, Name, 0u);
    if (!it)
        return;
    KBENCH_PING_CTX *c = (KBENCH_PING_CTX *)ExAllocatePoolWithTag(sizeof(KBENCH_PING_CTX), 'xck7');
    if (!c) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    memset(c, 0, sizeof(*c));
    KeInitializeEvent(&c->Ping, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->Pong, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->DoneA, NotificationEvent, FALSE);
    KeInitializeEvent(&c->DoneB, NotificationEvent, FALSE);
    c->WarmIters = 8u;
    c->TimedIters = Iters;
    c->UseFpu = UseFpu;

    LONG prio = KeGetCurrentThread()->Priority;
    if (prio < 4)
        prio = 8;
    PKTHREAD tB = CreateSystemThread(BenchPingWorkerB, c, 0u, prio);
    if (!tB) {
        ExFreePool(c);
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    PKTHREAD tA = CreateSystemThread(BenchPingWorkerA, c, 0u, prio);
    if (!tA) {
        /* Unblock tB gracefully so it terminates cleanly with zero leak. */
        c->Abort = 1u;
        KeSetEvent(&c->Ping, 1, FALSE);
        KeWaitForSingleObject(&c->DoneB, Executive, KernelMode, FALSE, NULL);
        ExFreePool(c);
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }

    KeWaitForSingleObject(&c->DoneA, Executive, KernelMode, FALSE, NULL);
    KeWaitForSingleObject(&c->DoneB, Executive, KernelMode, FALSE, NULL);
    /* Let scheduler reap terminated worker stacks cleanly. */
    SleepMilliseconds(1);

    FinishItem(it, XK_KBENCH_ITEM_OK, Iters, c->TotalCyc, c->MinCyc, c->MaxCyc, c->Pmc0, c->Pmc1);
    ExFreePool(c);
}

static void RunCatSchedSync(void) {
    /* 1. irql_raise_lower */
    {
        const uint32_t iters = 1024u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, "irql_raise_lower", 0u);
        KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
        KfLowerIrql(old);
        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            old = KfRaiseIrql(DISPATCH_LEVEL);
            KfLowerIrql(old);
            uint64_t t1 = rdtsc();
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 2. critsec_uncontended */
    {
        const uint32_t iters = 1024u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, "critsec_uncontended", 0u);
        RTL_CRITICAL_SECTION cs;
        RtlInitializeCriticalSection(&cs);
        RtlEnterCriticalSection(&cs);
        RtlLeaveCriticalSection(&cs);
        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            RtlEnterCriticalSection(&cs);
            RtlLeaveCriticalSection(&cs);
            uint64_t t1 = rdtsc();
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 3. event_set_wait */
    {
        const uint32_t iters = 512u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, "event_set_wait", 0u);
        KEVENT ev;
        KeInitializeEvent(&ev, SynchronizationEvent, FALSE);
        KeSetEvent(&ev, 0, FALSE);
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            KeSetEvent(&ev, 0, FALSE);
            KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            uint64_t t1 = rdtsc();
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 4. sema_rel_wait */
    {
        const uint32_t iters = 512u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, "sema_rel_wait", 0u);
        KSEMAPHORE sem;
        KeInitializeSemaphore(&sem, 0, 16);
        KeReleaseSemaphore(&sem, 0, 1, FALSE);
        KeWaitForSingleObject(&sem, Executive, KernelMode, FALSE, NULL);
        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            KeReleaseSemaphore(&sem, 0, 1, FALSE);
            KeWaitForSingleObject(&sem, Executive, KernelMode, FALSE, NULL);
            uint64_t t1 = rdtsc();
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 5. dpc_queue_drain */
    {
        const uint32_t iters = 256u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_SCHED_SYNC, "dpc_queue_drain", 0u);
        volatile ULONG dpcHits = 0u;
        KDPC dpc;
        KeInitializeDpc(&dpc, BenchDpcRoutine, (PVOID)&dpcHits);
        KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
        KeInsertQueueDpc(&dpc, NULL, NULL);
        KfLowerIrql(old);
        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            old = KfRaiseIrql(DISPATCH_LEVEL);
            KeInsertQueueDpc(&dpc, NULL, NULL);
            KfLowerIrql(old);
            uint64_t t1 = rdtsc();
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        KBenchSink ^= dpcHits;
        FinishItem(it, dpcHits == iters + 1u ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
                   iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 6 & 7. ctx_switch_clean and ctx_switch_fpu (two-thread ping-pong) */
    BenchCtxSwitch("ctx_switch_clean", 0u, 128u);
    BenchCtxSwitch("ctx_switch_fpu", 1u, 128u);
}

/* --------------------------------------------------------------------------
 * Category 3: storage_fs_cci (8 items)
 * -------------------------------------------------------------------------- */

static void BenchIdeRead(const char *Name, UCHAR *Buf, ULONG Bytes, uint32_t Iters) {
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, Name, Bytes);
    if (!it)
        return;
    if (DiskLengthInSectors < (ULONGLONG)(Bytes >> 9)) {
        FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    NTSTATUS st = ReadDiskSectors(0u, Buf, Bytes);
    if (!NT_SUCCESS(st)) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    KBenchSink ^= Buf[0];

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0, done = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < Iters; i++) {
        uint64_t t0 = rdtsc();
        st = ReadDiskSectors(0u, Buf, Bytes);
        uint64_t t1 = rdtsc();
        if (!NT_SUCCESS(st))
            break;
        KBenchSink ^= Buf[(i * 512u) % Bytes];
        RecordSample(t1 - t0, done, &tot, &mn, &mx);
        done++;
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, done == Iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
               done, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static bool OpenBenchReadFile(HANDLE *OutHandle, OBJECT_STRING *OutPath, CHAR PathBuf[160]) {
    /* Prefer the currently running title XBE (XeImageFileName), else well-known existing files. */
    if (XeImageFileName.Buffer && XeImageFileName.Length > 0u && XeImageFileName.Length < 159u) {
        memcpy(PathBuf, XeImageFileName.Buffer, XeImageFileName.Length);
        PathBuf[XeImageFileName.Length] = '\0';
        OutPath->Buffer = PathBuf;
        OutPath->Length = XeImageFileName.Length;
        OutPath->MaximumLength = (USHORT)(XeImageFileName.Length + 1u);
        OBJECT_ATTRIBUTES oa = {NULL, OutPath, OBJ_CASE_INSENSITIVE};
        IO_STATUS_BLOCK iosb;
        if (NT_SUCCESS(NtOpenFile(OutHandle, GENERIC_READ | SYNCHRONIZE, &oa, &iosb,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
            return true;
    }
    static const char *const fallbacks[3] = {
        "\\Device\\Harddisk0\\Partition2\\xboxdash.xbe",
        "\\Device\\Harddisk0\\Partition1\\default.xbe",
        "\\Device\\Harddisk0\\Partition2\\evoxdash.xbe"
    };
    for (uint32_t i = 0u; i < 3u; i++) {
        size_t len = strlen(fallbacks[i]);
        memcpy(PathBuf, fallbacks[i], len + 1u);
        OutPath->Buffer = PathBuf;
        OutPath->Length = (USHORT)len;
        OutPath->MaximumLength = (USHORT)(len + 1u);
        OBJECT_ATTRIBUTES oa = {NULL, OutPath, OBJ_CASE_INSENSITIVE};
        IO_STATUS_BLOCK iosb;
        if (NT_SUCCESS(NtOpenFile(OutHandle, GENERIC_READ | SYNCHRONIZE, &oa, &iosb,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
            return true;
    }
    return false;
}

static void BenchFsOpenAndRead(UCHAR *Buf) {
    CHAR pathBuf[160];
    OBJECT_STRING pathStr;
    HANDLE h = NULL;
    bool haveFile = OpenBenchReadFile(&h, &pathStr, pathBuf);

    /* fs_open_read_4KB */
    {
        const uint32_t iters = 8u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, "fs_open_read_4KB", 4096u);
        if (!haveFile) {
            FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        } else {
            NtClose(h);
            h = NULL;
            OBJECT_ATTRIBUTES oa = {NULL, &pathStr, OBJ_CASE_INSENSITIVE};
            IO_STATUS_BLOCK iosb;
            LARGE_INTEGER off;
            off.QuadPart = 0;

            uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
            uint32_t mn = 0, mx = 0, done = 0;
            KProfReadPmc(&p0a, &p1a);
            for (uint32_t i = 0u; i < iters; i++) {
                HANDLE fh = NULL;
                uint64_t t0 = rdtsc();
                NTSTATUS st = NtOpenFile(&fh, GENERIC_READ | SYNCHRONIZE, &oa, &iosb,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
                if (NT_SUCCESS(st)) {
                    st = NtReadFile(fh, NULL, NULL, NULL, &iosb, Buf, 4096u, &off);
                    NtClose(fh);
                }
                uint64_t t1 = rdtsc();
                if (!NT_SUCCESS(st))
                    break;
                KBenchSink ^= Buf[0];
                RecordSample(t1 - t0, done, &tot, &mn, &mx);
                done++;
            }
            KProfReadPmc(&p0b, &p1b);
            FinishItem(it, done == iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
                       done, tot, mn, mx,
                       (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
        }
    }

    /* fs_read_64KB */
    {
        const uint32_t iters = 8u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, "fs_read_64KB", 65536u);
        if (!haveFile) {
            FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        } else {
            OBJECT_ATTRIBUTES oa = {NULL, &pathStr, OBJ_CASE_INSENSITIVE};
            IO_STATUS_BLOCK iosb;
            NTSTATUS st = NtOpenFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
            if (!NT_SUCCESS(st)) {
                FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
            } else {
                LARGE_INTEGER off;
                off.QuadPart = 0;
                st = NtReadFile(h, NULL, NULL, NULL, &iosb, Buf, 65536u, &off);
                ULONG actualBytes = NT_SUCCESS(st) ? (ULONG)iosb.Information : 0u;
                if (!NT_SUCCESS(st) || actualBytes == 0u) {
                    NtClose(h);
                    FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
                } else {
                    it->BytesPerOp = actualBytes;
                    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
                    uint32_t mn = 0, mx = 0, done = 0;
                    KProfReadPmc(&p0a, &p1a);
                    for (uint32_t i = 0u; i < iters; i++) {
                        uint64_t t0 = rdtsc();
                        st = NtReadFile(h, NULL, NULL, NULL, &iosb, Buf, actualBytes, &off);
                        uint64_t t1 = rdtsc();
                        if (!NT_SUCCESS(st))
                            break;
                        KBenchSink ^= Buf[(i * 1024u) % actualBytes];
                        RecordSample(t1 - t0, done, &tot, &mn, &mx);
                        done++;
                    }
                    KProfReadPmc(&p0b, &p1b);
                    NtClose(h);
                    FinishItem(it, done == iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
                               done, tot, mn, mx,
                               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
                }
            }
        }
    }
}

/* Minimal standard LZ4 raw block compressor (spec-compliant, used only to generate verified
 * compressed inputs at runtime for benchmarking virtual_disc.c's real LZ4 decoder). */
#define KB_LZ4_HASH_BITS 11u
#define KB_LZ4_HASH_SIZE (1u << KB_LZ4_HASH_BITS)

static inline uint32_t Lz4Hash4(const UCHAR *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (v * 2654435761u) >> (32u - KB_LZ4_HASH_BITS);
}

static ULONG Lz4EncodeBlock(const UCHAR *Src, ULONG SrcLen, UCHAR *Dst, ULONG DstCap, USHORT *HashTab) {
    memset(HashTab, 0, KB_LZ4_HASH_SIZE * sizeof(USHORT));
    ULONG ip = 0u, anchor = 0u, op = 0u;
    ULONG mflimit = (SrcLen > 12u) ? (SrcLen - 12u) : 0u;
    ULONG matchLimit = (SrcLen > 5u) ? (SrcLen - 5u) : 0u;

    while (ip < mflimit) {
        uint32_t h = Lz4Hash4(Src + ip);
        ULONG ref = HashTab[h];
        HashTab[h] = (USHORT)ip;

        if (ref < ip && ip - ref <= 65535u &&
            Src[ref] == Src[ip] && Src[ref + 1u] == Src[ip + 1u] &&
            Src[ref + 2u] == Src[ip + 2u] && Src[ref + 3u] == Src[ip + 3u]) {
            ULONG litLen = ip - anchor;
            ULONG matchLen = 4u;
            while (ip + matchLen < matchLimit && Src[ref + matchLen] == Src[ip + matchLen])
                matchLen++;

            ULONG tokPos = op++;
            if (op >= DstCap)
                return 0u;
            UCHAR litCode = (litLen >= 15u) ? 15u : (UCHAR)litLen;
            ULONG mExtra = matchLen - 4u;
            UCHAR mCode = (mExtra >= 15u) ? 15u : (UCHAR)mExtra;
            Dst[tokPos] = (UCHAR)((litCode << 4) | mCode);

            if (litLen >= 15u) {
                ULONG rem = litLen - 15u;
                while (rem >= 255u) {
                    if (op >= DstCap) return 0u;
                    Dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= DstCap) return 0u;
                Dst[op++] = (UCHAR)rem;
            }
            if (op + litLen + 2u > DstCap)
                return 0u;
            memcpy(Dst + op, Src + anchor, litLen);
            op += litLen;

            ULONG dist = ip - ref;
            Dst[op++] = (UCHAR)(dist & 0xFFu);
            Dst[op++] = (UCHAR)((dist >> 8) & 0xFFu);

            if (mExtra >= 15u) {
                ULONG rem = mExtra - 15u;
                while (rem >= 255u) {
                    if (op >= DstCap) return 0u;
                    Dst[op++] = 255u;
                    rem -= 255u;
                }
                if (op >= DstCap) return 0u;
                Dst[op++] = (UCHAR)rem;
            }
            ip += matchLen;
            anchor = ip;
        } else {
            ip++;
        }
    }

    /* Final literal-only sequence */
    ULONG lastLit = SrcLen - anchor;
    if (op + 1u + (lastLit / 255u) + 1u + lastLit > DstCap)
        return 0u;
    UCHAR tok = (UCHAR)((lastLit >= 15u ? 15u : lastLit) << 4);
    Dst[op++] = tok;
    if (lastLit >= 15u) {
        ULONG rem = lastLit - 15u;
        while (rem >= 255u) {
            Dst[op++] = 255u;
            rem -= 255u;
        }
        Dst[op++] = (UCHAR)rem;
    }
    memcpy(Dst + op, Src + anchor, lastLit);
    op += lastLit;
    return op;
}

static void BenchCciLz4(const char *Name, bool Mixed, UCHAR *Src, UCHAR *Comp, ULONG CompCap, UCHAR *Dst, USHORT *HashTab) {
    const ULONG rawLen = 65536u;
    const uint32_t iters = 16u;
    XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, Name, rawLen);
    if (!it)
        return;

    if (!Mixed) {
        /* Structured text-like repeating corpus (high compression ratio, long matches) */
        static const char phrase[] = "OXOS_HALO720_SECTOR_STREAM_BLOCK_HEADER_DATA_OK_";
        const ULONG plen = (ULONG)(sizeof(phrase) - 1u);
        for (ULONG i = 0u; i < rawLen; i++) {
            UCHAR c = (UCHAR)phrase[i % plen];
            if ((i & 63u) == 63u)
                c = (UCHAR)('0' + ((i >> 6) & 7u));
            Src[i] = c;
        }
    } else {
        /* Mixed game-asset-like corpus: RLE runs (dist 1..3), table matches (dist >= 4), and LCG noise */
        uint32_t rng = 0x12345678u;
        for (ULONG pos = 0u; pos < rawLen; ) {
            ULONG mode = (pos >> 8) & 3u;
            ULONG chunk = (rawLen - pos < 256u) ? (rawLen - pos) : 256u;
            if (mode == 0u) {
                /* Repeating 3-byte pattern (exercises distance < 4 bytewise copy) */
                for (ULONG j = 0u; j < chunk; j++)
                    Src[pos + j] = (UCHAR)(0x40u + (j % 3u) + ((pos >> 10) & 0x0Fu));
            } else if (mode == 1u && pos >= 256u) {
                /* Back-referenced table block with sparse mutations */
                memcpy(Src + pos, Src + pos - 256u, chunk);
                Src[pos + 13u] ^= (UCHAR)(pos >> 8);
                Src[pos + 97u] ^= (UCHAR)(pos >> 4);
            } else if (mode == 2u) {
                /* Structured 16-byte vertex-like records */
                for (ULONG j = 0u; j < chunk; j++)
                    Src[pos + j] = (UCHAR)(((j & 15u) < 12u) ? (j & 15u) * 11u : (pos >> 8));
            } else {
                /* Pseudo-random incompressible island */
                for (ULONG j = 0u; j < chunk; j++) {
                    rng = rng * 1664525u + 1013904223u;
                    Src[pos + j] = (UCHAR)(rng >> 24);
                }
            }
            pos += chunk;
        }
    }

    ULONG compLen = Lz4EncodeBlock(Src, rawLen, Comp, CompCap, HashTab);
    if (compLen == 0u) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }

    /* Functional self-check before timing */
    memset(Dst, 0xCC, rawLen);
    if (!XkLz4DecodeBench(Comp, compLen, Dst, rawLen) || memcmp(Dst, Src, rawLen) != 0) {
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }
    KBenchSink ^= Dst[rawLen - 1u];

    uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
    uint32_t mn = 0, mx = 0, done = 0;
    KProfReadPmc(&p0a, &p1a);
    for (uint32_t i = 0u; i < iters; i++) {
        uint64_t t0 = rdtsc();
        int ok = XkLz4DecodeBench(Comp, compLen, Dst, rawLen);
        uint64_t t1 = rdtsc();
        if (!ok)
            break;
        KBenchSink ^= Dst[(i * 257u) % rawLen];
        RecordSample(t1 - t0, done, &tot, &mn, &mx);
        done++;
    }
    KProfReadPmc(&p0b, &p1b);
    FinishItem(it, done == iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
               done, tot, mn, mx,
               (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
}

static void BenchCrypto(UCHAR *Buf) {
    /* xc_sha_4KB */
    {
        const uint32_t iters = 64u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, "xc_sha_4KB", 4096u);
        ULONG shaCtx[32];
        UCHAR digest[20];
        XcSHAInit((PUCHAR)shaCtx);
        XcSHAUpdate((PUCHAR)shaCtx, Buf, 4096u);
        XcSHAFinal((PUCHAR)shaCtx, digest);
        KBenchSink ^= digest[0];

        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            XcSHAInit((PUCHAR)shaCtx);
            XcSHAUpdate((PUCHAR)shaCtx, Buf, 4096u);
            XcSHAFinal((PUCHAR)shaCtx, digest);
            uint64_t t1 = rdtsc();
            KBenchSink ^= digest[i % 20u];
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* xc_rc4_4KB */
    {
        const uint32_t iters = 64u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, "xc_rc4_4KB", 4096u);
        UCHAR rc4Ctx[260];
        static const UCHAR key[16] = {'H','7','2','0','K','B','E','N','C','H','R','C','4','K','E','Y'};
        XcRC4Key(rc4Ctx, sizeof(key), key);
        XcRC4Crypt(rc4Ctx, 4096u, Buf);
        KBenchSink ^= Buf[0];

        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            XcRC4Key(rc4Ctx, sizeof(key), key);
            XcRC4Crypt(rc4Ctx, 4096u, Buf);
            uint64_t t1 = rdtsc();
            KBenchSink ^= Buf[(i * 31u) & 4095u];
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }
}

static void RunCatStorageFsCci(void) {
    const ULONG ioBytes = 65536u;
    const ULONG compCap = 65536u + 4096u;
    bool cIo = false, cDst = false, cComp = false;
    UCHAR *ioBuf = (UCHAR *)AllocBenchBuf(ioBytes, &cIo);
    UCHAR *dstBuf = (UCHAR *)AllocBenchBuf(ioBytes, &cDst);
    UCHAR *compBuf = (UCHAR *)AllocBenchBuf(compCap, &cComp);
    USHORT *hashTab = (USHORT *)ExAllocatePoolWithTag(KB_LZ4_HASH_SIZE * sizeof(USHORT), 'zlk7');

    if (!ioBuf || !dstBuf || !compBuf || !hashTab) {
        if (hashTab) ExFreePool(hashTab);
        FreeBenchBuf(compBuf, compCap, cComp);
        FreeBenchBuf(dstBuf, ioBytes, cDst);
        FreeBenchBuf(ioBuf, ioBytes, cIo);
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_STORAGE_FS_CCI, "storage_alloc", 0u);
        FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        return;
    }

    BenchIdeRead("ide_read_4KB", ioBuf, 4096u, 16u);
    BenchIdeRead("ide_read_64KB", ioBuf, 65536u, 8u);
    BenchFsOpenAndRead(ioBuf);
    BenchCciLz4("cci_lz4_64KB_text", false, ioBuf, compBuf, compCap, dstBuf, hashTab);
    BenchCciLz4("cci_lz4_64KB_mixed", true, ioBuf, compBuf, compCap, dstBuf, hashTab);
    BenchCrypto(ioBuf);

    ExFreePool(hashTab);
    FreeBenchBuf(compBuf, compCap, cComp);
    FreeBenchBuf(dstBuf, ioBytes, cDst);
    FreeBenchBuf(ioBuf, ioBytes, cIo);
}

/* --------------------------------------------------------------------------
 * Category 4: hw_loader (4 items)
 * -------------------------------------------------------------------------- */

static void BenchProtectCb(uint32_t StartVa, uint32_t Size, void *Ctx) {
    ULONG *acc = (ULONG *)Ctx;
    *acc += StartVa ^ Size;
}

typedef struct _KBENCH_PATCH_CTX {
    uint32_t BaseVa;
    UCHAR   *Buf;
    uint32_t BufLen;
} KBENCH_PATCH_CTX;

static void BenchPatchWriteCb(uint32_t DstVa, const uint8_t *Src, uint32_t Len, void *Ctx) {
    KBENCH_PATCH_CTX *pc = (KBENCH_PATCH_CTX *)Ctx;
    uint32_t off = DstVa - pc->BaseVa;
    if (off <= pc->BufLen && Len <= pc->BufLen - off)
        memcpy(pc->Buf + off, Src, Len);
}

static void RunCatHwLoader(void) {
    /* 1. h7map_scan_64p */
    {
        const uint32_t iters = 512u;
        const uint32_t pages = 64u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_HW_LOADER, "h7map_scan_64p", pages * PAGE_SIZE);
        /* Alternating runs of live/dead pages in 64-page bitmap (8 bytes) */
        const uint8_t bm[8] = {0x5Au, 0xA5u, 0x3Cu, 0xC3u, 0x0Fu, 0xF0u, 0x66u, 0x99u};
        ULONG acc = 0u;
        bool hasDead = XkH7MapRangeHasDead(bm, pages, XK_H7MAP_XBE_BASE, pages * PAGE_SIZE);
        XkProtectCompactedRange(XK_H7MAP_XBE_BASE, XK_H7MAP_XBE_BASE + pages * PAGE_SIZE, bm, pages, BenchProtectCb, &acc);
        KBenchSink ^= acc ^ (ULONG)hasDead;

        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            ULONG localAcc = 0u;
            uint64_t t0 = rdtsc();
            bool d = XkH7MapRangeHasDead(bm, pages, XK_H7MAP_XBE_BASE, pages * PAGE_SIZE);
            XkProtectCompactedRange(XK_H7MAP_XBE_BASE, XK_H7MAP_XBE_BASE + pages * PAGE_SIZE, bm, pages, BenchProtectCb, &localAcc);
            uint64_t t1 = rdtsc();
            KBenchSink ^= localAcc ^ (ULONG)d;
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }

    /* 2. jmp_apply_16rec */
    {
        const uint32_t iters = 256u;
        const uint32_t secBytes = 65536u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_HW_LOADER, "jmp_apply_16rec", 16u * 16u);
        bool isContig = false;
        UCHAR *secBuf = (UCHAR *)AllocBenchBuf(secBytes, &isContig);
        if (!secBuf) {
            FinishItem(it, XK_KBENCH_ITEM_FAILED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        } else {
            memset(secBuf, 0x90, secBytes);
            XK_COMPACT_PATCH_REC recs[16];
            uint8_t payload[16u * 16u];
            for (uint32_t r = 0u; r < 16u; r++) {
                recs[r].Offset = XK_H7MAP_XBE_BASE + r * PAGE_SIZE + 0x100u;
                recs[r].Length = 16u;
                recs[r].Flags = XK_H7MAP_REC_VA;
                recs[r].Reserved = 0u;
                recs[r].DataOffset = r * 16u;
                for (uint32_t b = 0u; b < 16u; b++)
                    payload[r * 16u + b] = (uint8_t)(0xE9u ^ r ^ b);
            }
            /* Mark 2 of 16 pages dead to exercise dead-page skipping as well */
            const uint8_t bm[2] = {0x14u, 0x00u};
            KBENCH_PATCH_CTX pctx = {XK_H7MAP_XBE_BASE, secBuf, secBytes};
            uint32_t applied = XkApplySectionPatches(XK_H7MAP_XBE_BASE, secBytes, 0x1000u, secBytes,
                                                     recs, 16u, payload, sizeof(payload), bm, 16u,
                                                     BenchPatchWriteCb, &pctx);
            KBenchSink ^= applied ^ secBuf[0x100u];

            uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
            uint32_t mn = 0, mx = 0;
            KProfReadPmc(&p0a, &p1a);
            for (uint32_t i = 0u; i < iters; i++) {
                uint64_t t0 = rdtsc();
                uint32_t a = XkApplySectionPatches(XK_H7MAP_XBE_BASE, secBytes, 0x1000u, secBytes,
                                                   recs, 16u, payload, sizeof(payload), bm, 16u,
                                                   BenchPatchWriteCb, &pctx);
                uint64_t t1 = rdtsc();
                KBenchSink ^= a;
                RecordSample(t1 - t0, i, &tot, &mn, &mx);
            }
            KProfReadPmc(&p0b, &p1b);
            FreeBenchBuf(secBuf, secBytes, isContig);
            FinishItem(it, applied == 14u ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
                       iters, tot, mn, mx,
                       (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
        }
    }

    /* 3. smbus_read_temp */
    {
        const uint32_t iters = 4u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_HW_LOADER, "smbus_read_temp", 1u);
        ULONG v = 0u;
        NTSTATUS st = HalReadSMBusValue(0x20u, 0x09u, FALSE, &v);
        if (!NT_SUCCESS(st)) {
            FinishItem(it, XK_KBENCH_ITEM_SKIPPED, 0u, 0ULL, 0u, 0u, 0ULL, 0ULL);
        } else {
            KBenchSink ^= v;
            uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
            uint32_t mn = 0, mx = 0, done = 0;
            KProfReadPmc(&p0a, &p1a);
            for (uint32_t i = 0u; i < iters; i++) {
                uint64_t t0 = rdtsc();
                st = HalReadSMBusValue(0x20u, 0x09u, FALSE, &v);
                uint64_t t1 = rdtsc();
                if (!NT_SUCCESS(st))
                    break;
                KBenchSink ^= v;
                RecordSample(t1 - t0, done, &tot, &mn, &mx);
                done++;
            }
            KProfReadPmc(&p0b, &p1b);
            FinishItem(it, done == iters ? XK_KBENCH_ITEM_OK : XK_KBENCH_ITEM_FAILED,
                       done, tot, mn, mx,
                       (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
        }
    }

    /* 4. qpc_read */
    {
        const uint32_t iters = 1024u;
        XK_KBENCH_ITEM *it = AllocItem(XK_KBENCH_CAT_HW_LOADER, "qpc_read", 0u);
        LARGE_INTEGER q = KeQueryPerformanceCounter();
        KBenchSink ^= q.LowPart;

        uint64_t p0a = 0, p1a = 0, p0b = 0, p1b = 0, tot = 0;
        uint32_t mn = 0, mx = 0;
        KProfReadPmc(&p0a, &p1a);
        for (uint32_t i = 0u; i < iters; i++) {
            uint64_t t0 = rdtsc();
            q = KeQueryPerformanceCounter();
            uint64_t t1 = rdtsc();
            KBenchSink ^= q.LowPart;
            RecordSample(t1 - t0, i, &tot, &mn, &mx);
        }
        KProfReadPmc(&p0b, &p1b);
        FinishItem(it, XK_KBENCH_ITEM_OK, iters, tot, mn, mx,
                   (p0b - p0a) & XK_KPROF_PMC_MASK, (p1b - p1a) & XK_KPROF_PMC_MASK);
    }
}

/* --------------------------------------------------------------------------
 * Public cdecl export: XkKBenchRun (ordinal 454 oxos_kbench)
 * -------------------------------------------------------------------------- */

XBAPI long __cdecl XkKBenchRun(uint32_t CatMask, uint32_t PmuMode, XK_KBENCH_REPORT *OutReport) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return (long)STATUS_INVALID_DEVICE_REQUEST;
    if (__atomic_exchange_n(&KBenchBusy, 1, __ATOMIC_SEQ_CST) != 0)
        return (long)0x80000011L; /* STATUS_DEVICE_BUSY */

    /* Pause live profiler hooks while benchmarking so timings reflect pure kernel paths. */
    uint32_t savedEnabled = H720KProf.Enabled;
    uint32_t savedPmuMode = H720KProf.ActivePmuMode;
    H720KProf.Enabled = 0u;

    if (H720KProf.Magic != XK_KPROF_MAGIC)
        KProfInit();

    if (CatMask == 0u)
        CatMask = XK_KBENCH_CAT_ALL_MASK;

    KProfConfigurePmu(PmuMode);

    memset(&H720KBenchReport, 0, sizeof(H720KBenchReport));
    H720KBenchReport.Version = XK_KBENCH_VERSION;
    H720KBenchReport.Size = (uint32_t)sizeof(XK_KBENCH_REPORT);
    H720KBenchReport.PmuMode = H720KProf.ActivePmuMode;
    H720KBenchReport.Status = XK_KBENCH_STATUS_RUNNING;
    H720KBenchReport.CpuKhz = H720Stats.CpuKhz ? H720Stats.CpuKhz : 733333u;
    H720KBenchReport.PmuPresent = H720KProf.PmuPresent;
    H720KProf.BenchReportAddr = (uint32_t)(ULONG_PTR)&H720KBenchReport;
    __asm__ volatile("" ::: "memory");
    H720KBenchReport.Magic = XK_KBENCH_MAGIC;

    if (CatMask & (1u << XK_KBENCH_CAT_BULK_MEM))
        RunCatBulkMem();
    if (CatMask & (1u << XK_KBENCH_CAT_ALLOC_MM))
        RunCatAllocMm();
    if (CatMask & (1u << XK_KBENCH_CAT_SCHED_SYNC))
        RunCatSchedSync();
    if (CatMask & (1u << XK_KBENCH_CAT_STORAGE_FS_CCI))
        RunCatStorageFsCci();
    if (CatMask & (1u << XK_KBENCH_CAT_HW_LOADER))
        RunCatHwLoader();

    H720KBenchReport.Status = XK_KBENCH_STATUS_COMPLETE;

    if (OutReport)
        memcpy(OutReport, &H720KBenchReport, sizeof(XK_KBENCH_REPORT));

    if (savedPmuMode != H720KProf.ActivePmuMode)
        KProfConfigurePmu(savedPmuMode);
    H720KProf.Enabled = savedEnabled;

    __atomic_store_n(&KBenchBusy, 0, __ATOMIC_SEQ_CST);
    return (long)STATUS_SUCCESS;
}

#else /* !H720_KPROF */

typedef int xk_kbench_empty_tu_;

#endif /* H720_KPROF */
