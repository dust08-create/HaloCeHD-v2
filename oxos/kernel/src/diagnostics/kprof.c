// SPDX-License-Identifier: GPL-2.0-only
// Dev-only Ring-0 Kernel Profiler implementation (Issue #9 Slice B).
// Compiles to 0 bytes (empty translation unit) when H720_KPROF == 0.
#include <diagnostics/kprof.h>

#if H720_KPROF

#include <arch/arch.h>
#include <diagnostics/kbench.h>

/* Pentium III Coppermine (P6) PMU MSR addresses (Intel SDM Vol. 3B). */
#define MSR_P6_PMC0       0x000000C1u
#define MSR_P6_PMC1       0x000000C2u
#define MSR_P6_EVNTSEL0   0x00000186u
#define MSR_P6_EVNTSEL1   0x00000187u

/* PERFEVTSEL control bits: USR(16) | OS(17) = 0x00030000; EN(22) = 0x00400000 (EVNTSEL0 only). */
#define P6_EVT_USROS      0x00030000u
#define P6_EVT_EN         0x00400000u

/* Exported via ordinal 453 (oxos_kprof) in H720_KPROF=1 builds. Kept in .bss (zero .data copy cost). */
XBAPI XK_KPROF_BLOCK H720KProf;

static const char *const KProfSlotNames[XK_KPROF_SLOT_COUNT] = {
    "memcpy",
    "memset",
    "memmove",
    "RtlCompareMemory",
    "memcmp",
    "MmAllocContigEx",
    "MmFreeContig",
    "ExAllocPoolTag",
    "ExFreePool",
    "NtAllocVirtMem",
    "MmLockUnlockBuf",
    "MmCommitCompacted",
    "KfRaiseIrql",
    "KfLowerIrql",
    "KeSetEvent",
    "KeWaitForSingleObj",
    "RtlEnterCritSec",
    "KeInsertQueueDpc",
    "KeSetTimer",
    "KiNpxNotAvailable",
    "NtReadFile",
    "NtCreateFile",
    "ReadDiskSectors",
    "DiskStartTransfer",
    "HDDFSFsdReadWrite",
    "CciLz4Decode",
    "Nv2aIrqIsr",
    "HalReadSMBus",
    "ThermalDpc",
    "ApplySectionPatches",
    "LoadXbeSecCompact",
    "KeQueryPerfCounter"
};

/* Detect Intel P6 family (Pentium Pro / II / III Coppermine / Tualatin) with MSR + TSC support. */
static uint32_t DetectP6Pmu(void) {
#ifdef XK_HOST_TEST
    return 0u;
#else
    ULONG eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0u));
    /* "GenuineIntel": EBX='Genu', EDX='ineI', ECX='ntel' */
    if (ebx != 0x756E6547u || edx != 0x49656E69u || ecx != 0x6C65746Eu)
        return 0u;
    if (eax < 1u)
        return 0u;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u));
    /* EDX bit 4 = TSC, bit 5 = MSR */
    if ((edx & ((1u << 4) | (1u << 5))) != ((1u << 4) | (1u << 5)))
        return 0u;
    ULONG family = (eax >> 8) & 0xFu;
    ULONG model = (eax >> 4) & 0xFu;
    /* P6 family 6 models 1..11 (Pentium Pro, PII, PIII Katmai/Coppermine/Tualatin). Xbox = 6/8. */
    if (family != 6u || model == 0u || model > 11u)
        return 0u;
    return 1u;
#endif
}

static void PmuSelectForMode(uint32_t Mode, uint32_t *Sel0, uint32_t *Sel1) {
    switch (Mode) {
    case XK_KPROF_PMU_INST_L2MISS:
        /* INST_RETIRED (0xC0, umask 0x00) + L2_LINES_IN (0x24, umask 0x00 = true L2 misses) */
        *Sel0 = P6_EVT_EN | P6_EVT_USROS | 0x00C0u;
        *Sel1 = P6_EVT_USROS | 0x0024u;
        break;
    case XK_KPROF_PMU_L1D_BRMISS:
        /* DCU_LINES_IN (0x45, umask 0x00 = L1D misses) + BR_MISS_PRED_RETIRED (0xC5, umask 0x00) */
        *Sel0 = P6_EVT_EN | P6_EVT_USROS | 0x0045u;
        *Sel1 = P6_EVT_USROS | 0x00C5u;
        break;
    case XK_KPROF_PMU_MEM_BUS:
        /* DATA_MEM_REFS (0x43, umask 0x00) + BUS_TRAN_BURST (0x65, umask 0x00 = self bursts) */
        *Sel0 = P6_EVT_EN | P6_EVT_USROS | 0x0043u;
        *Sel1 = P6_EVT_USROS | 0x0065u;
        break;
    case XK_KPROF_PMU_INST_L2REQ:
        /* INST_RETIRED (0xC0, umask 0x00) + L2_RQSTS (0x2E, umask 0x0F = all MESI states) */
        *Sel0 = P6_EVT_EN | P6_EVT_USROS | 0x00C0u;
        *Sel1 = P6_EVT_USROS | 0x0F2Eu;
        break;
    default:
        *Sel0 = 0u;
        *Sel1 = 0u;
        break;
    }
}

void KProfConfigurePmu(uint32_t Mode) {
    if (!H720KProf.PmuPresent) {
        H720KProf.ActivePmuMode = XK_KPROF_PMU_DISABLED;
        return;
    }
    uint32_t sel0 = 0u, sel1 = 0u;
    PmuSelectForMode(Mode, &sel0, &sel1);
#ifndef XK_HOST_TEST
    ULONG flags = save_flags_cli();
    /* Intel SDM P6 sequence: disable EN first, zero PMC0/PMC1, write EVNTSEL1 then EVNTSEL0. */
    wrmsr(MSR_P6_EVNTSEL0, 0ULL);
    wrmsr(MSR_P6_EVNTSEL1, 0ULL);
    wrmsr(MSR_P6_PMC0, 0ULL);
    wrmsr(MSR_P6_PMC1, 0ULL);
    if (sel0 != 0u) {
        wrmsr(MSR_P6_EVNTSEL1, (ULONGLONG)sel1);
        wrmsr(MSR_P6_EVNTSEL0, (ULONGLONG)sel0);
    }
    restore_flags(flags);
#endif
    H720KProf.ActivePmuMode = (sel0 != 0u) ? Mode : XK_KPROF_PMU_DISABLED;
}

void KProfReadPmc(uint64_t *Pmc0, uint64_t *Pmc1) {
#ifdef XK_HOST_TEST
    *Pmc0 = 0ULL;
    *Pmc1 = 0ULL;
#else
    if (H720KProf.PmuPresent && H720KProf.ActivePmuMode != XK_KPROF_PMU_DISABLED) {
        *Pmc0 = rdmsr(MSR_P6_PMC0) & XK_KPROF_PMC_MASK;
        *Pmc1 = rdmsr(MSR_P6_PMC1) & XK_KPROF_PMC_MASK;
    } else {
        *Pmc0 = 0ULL;
        *Pmc1 = 0ULL;
    }
#endif
}

void KProfSyncControl(void) {
    uint32_t reqReset = ((volatile const XK_KPROF_BLOCK *)&H720KProf)->ResetSeq;
    uint32_t reqMode = ((volatile const XK_KPROF_BLOCK *)&H720KProf)->PmuMode;
    if (reqReset != H720KProf.AppliedResetSeq) {
        ULONG flags = save_flags_cli();
        for (uint32_t i = 0u; i < XK_KPROF_SLOT_COUNT; i++) {
            XK_KPROF_SLOT *s = &H720KProf.Slots[i];
            s->Calls = 0u;
            s->Reserved = 0u;
            s->TotalCyc = 0ULL;
            s->MinCyc = 0u;
            s->MaxCyc = 0u;
            s->Pmc0Sum = 0ULL;
            s->Pmc1Sum = 0ULL;
        }
        H720KProf.AppliedResetSeq = reqReset;
        restore_flags(flags);
    }
    if (reqMode != H720KProf.ActivePmuMode) {
        KProfConfigurePmu(reqMode);
    }
}

void KProfInit(void) {
    /* Zero entire block without calling memcpy/memset (which themselves have KPROF hooks). */
    volatile uint32_t *p = (volatile uint32_t *)&H720KProf;
    for (uint32_t i = 0u; i < sizeof(H720KProf) / sizeof(uint32_t); i++)
        p[i] = 0u;

    for (uint32_t i = 0u; i < XK_KPROF_SLOT_COUNT; i++) {
        const char *src = KProfSlotNames[i];
        char *dst = H720KProf.Slots[i].Name;
        uint32_t j = 0u;
        while (j < sizeof(H720KProf.Slots[i].Name) - 1u && src[j] != '\0') {
            dst[j] = src[j];
            j++;
        }
        dst[j] = '\0';
    }

    H720KProf.Version = XK_KPROF_VERSION;
    H720KProf.Size = (uint32_t)sizeof(XK_KPROF_BLOCK);
    H720KProf.SlotCount = XK_KPROF_SLOT_COUNT;
    H720KProf.Enabled = 0u;
    H720KProf.PmuMode = XK_KPROF_PMU_INST_L2MISS;
    H720KProf.ResetSeq = 0u;
    H720KProf.AppliedResetSeq = 0u;
    H720KProf.PmuPresent = DetectP6Pmu();
    H720KProf.BenchReportAddr = (uint32_t)(ULONG_PTR)&H720KBenchReport;
    KProfConfigurePmu(H720KProf.PmuMode);
    __asm__ volatile("" ::: "memory");
    H720KProf.Magic = XK_KPROF_MAGIC;
}

uint32_t KProfEnter(uint64_t *T0, uint64_t *P0, uint64_t *P1) {
    volatile const XK_KPROF_BLOCK *b = &H720KProf;
    if (!b->Enabled)
        return 0u;
    if (__builtin_expect(b->ResetSeq != b->AppliedResetSeq || b->PmuMode != b->ActivePmuMode, 0))
        KProfSyncControl();
#ifndef XK_HOST_TEST
    if (H720KProf.PmuPresent && H720KProf.ActivePmuMode != XK_KPROF_PMU_DISABLED) {
        *P0 = rdmsr(MSR_P6_PMC0) & XK_KPROF_PMC_MASK;
        *P1 = rdmsr(MSR_P6_PMC1) & XK_KPROF_PMC_MASK;
    } else {
        *P0 = 0ULL;
        *P1 = 0ULL;
    }
    *T0 = rdtsc();
#else
    *P0 = 0ULL;
    *P1 = 0ULL;
    *T0 = 0ULL;
#endif
    return 1u;
}

void KProfExit(uint32_t Slot, uint64_t T0, uint64_t P0, uint64_t P1) {
    if (Slot >= XK_KPROF_SLOT_COUNT)
        return;
    uint64_t t1 = 0ULL, p0_1 = 0ULL, p1_1 = 0ULL;
#ifndef XK_HOST_TEST
    t1 = rdtsc();
    if (H720KProf.PmuPresent && H720KProf.ActivePmuMode != XK_KPROF_PMU_DISABLED) {
        p0_1 = rdmsr(MSR_P6_PMC0) & XK_KPROF_PMC_MASK;
        p1_1 = rdmsr(MSR_P6_PMC1) & XK_KPROF_PMC_MASK;
    }
#endif
    uint64_t dt = t1 - T0;
    uint32_t dt32 = (dt > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)dt;
    uint64_t dp0 = (p0_1 - P0) & XK_KPROF_PMC_MASK;
    uint64_t dp1 = (p1_1 - P1) & XK_KPROF_PMC_MASK;

    ULONG flags = save_flags_cli();
    XK_KPROF_SLOT *s = &H720KProf.Slots[Slot];
    if (s->Calls == 0u || dt32 < s->MinCyc)
        s->MinCyc = dt32;
    if (dt32 > s->MaxCyc)
        s->MaxCyc = dt32;
    s->Calls++;
    s->TotalCyc += dt;
    s->Pmc0Sum += dp0;
    s->Pmc1Sum += dp1;
    restore_flags(flags);
}

#else /* !H720_KPROF */

typedef int xk_kprof_empty_tu_;

#endif /* H720_KPROF */
