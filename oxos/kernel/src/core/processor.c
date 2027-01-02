// SPDX-License-Identifier: GPL-2.0-only
// Processor bring-up: GDT, TSSs, IDT and the processor control region (spec/stock/01_boot.md §2). Selector layout matches the reference kernel:
//   0x08 code, 0x10 data, 0x18 main TSS, 0x20 FS -> KPCR, 0x28 double-fault TSS, 0x30 NMI TSS.
#include <core/core.h>
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <runtime/runtime.h>

XBAPI KPCR KiPcr = {0}; // the processor control region (FS:0): outside any namespace, the unit tests' assembly uses it

typedef struct __attribute__((packed)) _SegmentDescriptor {
    USHORT LimitLow;
    USHORT BaseLow;
    UCHAR BaseMid;
    UCHAR Access;
    UCHAR LimitHighFlags; // limit[19:16] | flags << 4
    UCHAR BaseHigh;
} SegmentDescriptor;
XK_SIZE(SegmentDescriptor, 8);

typedef struct __attribute__((packed)) _GateDescriptor {
    USHORT OffsetLow;
    USHORT Selector;
    UCHAR Reserved;
    UCHAR Type;
    USHORT OffsetHigh;
} GateDescriptor;
XK_SIZE(GateDescriptor, 8);

typedef struct __attribute__((packed)) _DescriptorTableRegister {
    USHORT Limit;
    ULONG Base;
} DescriptorTableRegister;

typedef struct _KTSS {
    ULONG Link, Esp0, Ss0, Esp1, Ss1, Esp2, Ss2, Cr3, Eip, EFlags;
    ULONG Eax, Ecx, Edx, Ebx, Esp, Ebp, Esi, Edi;
    ULONG Es, Cs, Ss, Ds, Fs, Gs, LdtSelector;
    USHORT Trap, IoMapBase;
} KTSS;
XK_SIZE(KTSS, 0x68);

#define KGDT_R0_CODE ((USHORT)0x08)
#define KGDT_R0_DATA ((USHORT)0x10)
#define KGDT_TSS ((USHORT)0x18)
#define KGDT_R0_PCR ((USHORT)0x20)
#define KGDT_DF_TSS ((USHORT)0x28)
#define KGDT_NMI_TSS ((USHORT)0x30)
#define GDT_ENTRIES 7U
#define IDT_ENTRIES 64U

static _Alignas(8) SegmentDescriptor KiGdt[GDT_ENTRIES];
static _Alignas(8) GateDescriptor KiIdt[IDT_ENTRIES];
static KTSS KiTss, KiDoubleFaultTss, KiNmiTss;

// Double-fault and NMI stacks: 2 KB under H720_WATCHDOG (WdHandoffRegs + WdBuildFullPacket + SettleDisk uses < 400 B before
// KiQuickReboot switches to _KiQuickRebootStack); 256 B in release (only pushes POST bytes and halts).
#if H720_PROBE1 && H720_WATCHDOG
#define FAULT_STACK_SIZE 0x800U
#else
#define FAULT_STACK_SIZE 0x100U
#endif
static _Alignas(16) UCHAR KiDoubleFaultStack[FAULT_STACK_SIZE];
static _Alignas(16) UCHAR KiNmiStack[FAULT_STACK_SIZE];

static SegmentDescriptor MakeSegment(ULONG base, ULONG limit, UCHAR access, UCHAR flags) {
    SegmentDescriptor s = {
        (USHORT)(limit & 0xFFFF),
        (USHORT)(base & 0xFFFF),
        (UCHAR)(base >> 16),
        access,
        (UCHAR)(((limit >> 16) & 0x0F) | (flags << 4)),
        (UCHAR)(base >> 24),
    };
    return s;
}

static GateDescriptor MakeInterruptGate(PVOID handler) {
    ULONG off = (ULONG)handler;
    GateDescriptor g = {(USHORT)(off & 0xFFFF), KGDT_R0_CODE, 0, 0x8E, (USHORT)(off >> 16)};
    return g;
}

static GateDescriptor MakeTaskGate(USHORT tssSelector) {
    GateDescriptor g = {0, tssSelector, 0, 0x85, 0};
    return g;
}

static void InitFaultTss(KTSS *tss, void (*entry)(void), UCHAR *stack) {
    memset(tss, 0, sizeof(*tss));
    tss->Cr3 = read_cr3();
    tss->Eip = (ULONG)entry;
    tss->EFlags = 0x2;
    tss->Esp = tss->Esp0 = (ULONG)(stack + FAULT_STACK_SIZE);
    tss->Ss = tss->Ss0 = tss->Ds = tss->Es = KGDT_R0_DATA;
    tss->Cs = KGDT_R0_CODE;
    tss->Fs = KGDT_R0_PCR;
    tss->IoMapBase = sizeof(KTSS);
}

KTHREAD IdleThreadObject; // the boot thread, which becomes the idle loop

// The entry points the IDT and the fault TSSs point at (arch/entry.S, arch/interrupt_stubs.S).
extern void KiDoubleFaultTask(void);
extern void KiNmiTask(void);
extern void KiIgnoreInterrupt(void);
extern PVOID KiTrapStubs[32];
extern void KiTrap45(void);
extern PVOID KiIrqStubs[16];

// --- Double-fault and NMI tasks

// The double-fault and NMI tasks (entry.S): the task switch saved the interrupted state in KiTss; record where it was in CMOS (reported at the next boot), so a
// fault cascade does not just stop the console without a trace. After the task's POST code (0xDF or 0xD2), the interrupted eip (4 bytes, low first) and esp
// (bytes 1-3) go to port 0x80 too: a POST display or the Modxo's bus log then shows where it stopped on every build, not only a serial one.
XBAPI void KiFaultTaskReport(ULONG Kind) {
    SaveExceptionLastWords(Kind, KiTss.Eip);
    for (int i = 0; i < 4; i++)
        post((UCHAR)(KiTss.Eip >> (8 * i)));
    for (int i = 1; i < 4; i++)
        post((UCHAR)(KiTss.Esp >> (8 * i)));
#if H720_PROBE1 && H720_WATCHDOG && !defined(XK_HOST_TEST)
    if ((Kind == 8 || Kind == 2) && WdIsArmed()) {
        WdFaultRegs r = {0};
        r.Eax = KiTss.Eax; r.Ebx = KiTss.Ebx; r.Ecx = KiTss.Ecx; r.Edx = KiTss.Edx;
        r.Esi = KiTss.Esi; r.Edi = KiTss.Edi; r.Ebp = KiTss.Ebp; r.Esp = KiTss.Esp;
        r.Eip = KiTss.Eip; r.EFlags = KiTss.EFlags;
        r.Cs = (USHORT)KiTss.Cs; r.Ss = (USHORT)KiTss.Ss; r.Ds = (USHORT)KiTss.Ds;
        r.Es = (USHORT)KiTss.Es; r.Fs = (USHORT)KiTss.Fs; r.Gs = (USHORT)KiTss.Gs;
        r.Vector = Kind;
        WdHandoffRegs(Kind == 8 ? WD_CAUSE_DF : WD_CAUSE_EXC, Kind, &r, read_cr2(), 0);
    }
#endif
}

// --- Descriptor tables and the PCR

static void InitializeGdt(void) {
    const UCHAR TSS_AVAILABLE = 0x89;
    memset(&KiGdt[0], 0, sizeof(KiGdt[0]));
#if XK_TRACE_IMPORTS
    // 4 GB: the import-trace stubs run from pool (0xD0000000+).
    KiGdt[KGDT_R0_CODE / 8] = MakeSegment(0, 0xFFFFF, 0x9B, 0xC);
#else
    // The reference's code-segment limit (spec/stock/23 §6.4): 0xBFFFFFFF, so a jump into the page tables, pool, the MMIO and AGP windows or the flash is an
    // immediate #GP instead of running whatever is there.
    KiGdt[KGDT_R0_CODE / 8] = MakeSegment(0, 0xBFFFF, 0x9B, 0xC);
#endif
    KiGdt[KGDT_R0_DATA / 8] = MakeSegment(0, 0xFFFFF, 0x93, 0xC);
    KiGdt[KGDT_TSS / 8] = MakeSegment((ULONG)&KiTss, sizeof(KTSS), TSS_AVAILABLE, 0);
    KiGdt[KGDT_R0_PCR / 8] = MakeSegment((ULONG)&KiPcr, 0x27C, 0x93, 0xC);
    KiGdt[KGDT_DF_TSS / 8] = MakeSegment((ULONG)&KiDoubleFaultTss, sizeof(KTSS), TSS_AVAILABLE, 0);
    KiGdt[KGDT_NMI_TSS / 8] = MakeSegment((ULONG)&KiNmiTss, sizeof(KTSS), TSS_AVAILABLE, 0);

    memset(&KiTss, 0, sizeof(KiTss));
    KiTss.Ss0 = KGDT_R0_DATA;
    KiTss.Cr3 = read_cr3();
    KiTss.IoMapBase = sizeof(KTSS);
    InitFaultTss(&KiDoubleFaultTss, KiDoubleFaultTask, KiDoubleFaultStack);
    InitFaultTss(&KiNmiTss, KiNmiTask, KiNmiStack);

#ifdef XK_HOST_TEST
    return; // host unit tests run in user mode: no segment reload (the TSS fields above are still filled)
#endif
    DescriptorTableRegister gdtr = {(USHORT)(sizeof(KiGdt) - 1), (ULONG)KiGdt};
    __asm__ volatile("lgdt %0\n\t"
                     "ljmp $0x08, $1f\n"
                     "1:\n\t"
                     "movw $0x10, %%ax\n\t"
                     "movw %%ax, %%ds\n\t"
                     "movw %%ax, %%es\n\t"
                     "movw %%ax, %%ss\n\t"
                     "movw $0x20, %%ax\n\t"
                     "movw %%ax, %%fs\n\t"
                     "xorw %%ax, %%ax\n\t"
                     "movw %%ax, %%gs\n\t"
                     "movw $0x18, %%ax\n\t"
                     "ltr %%ax"
                     :
                     : "m"(gdtr)
                     : "eax", "memory");
}

static void KiInitializeIdt(void) {
    for (ULONG v = 0; v < 32; v++)
        KiIdt[v] = MakeInterruptGate(KiTrapStubs[v]);
    KiIdt[2] = MakeTaskGate(KGDT_NMI_TSS);
    KiIdt[8] = MakeTaskGate(KGDT_DF_TSS);
    for (ULONG v = 32; v < 48; v++)
        KiIdt[v] = MakeInterruptGate((PVOID)KiIgnoreInterrupt);
    for (ULONG irq = 0; irq < 16; irq++)
        KiIdt[0x30 + irq] = MakeInterruptGate(KiIrqStubs[irq]);
    KiIdt[0x2D] = MakeInterruptGate((PVOID)KiTrap45); // debug service (spec/stock/14)

    DescriptorTableRegister idtr = {(USHORT)(sizeof(KiIdt) - 1), (ULONG)KiIdt};
    __asm__ volatile("lidt %0" ::"m"(idtr) : "memory");
}

static void InitializePcr(void) {
    memset(&KiPcr, 0, sizeof(KiPcr));
    KiPcr.NtTib.ExceptionList = (PVOID)0xFFFFFFFF;
    KiPcr.NtTib.StackBase = KiBootStack + KI_BOOT_STACK_SIZE - NPX_FRAME_LENGTH;
    KiPcr.NtTib.StackLimit = KiBootStack;
    KiPcr.NtTib.Self = &KiPcr.NtTib;
    KiPcr.SelfPcr = &KiPcr;
    KiPcr.Prcb = &KiPcr.PrcbData;
    KiPcr.Irql = HIGH_LEVEL;
    KiPcr.PrcbData.CurrentThread = &IdleThreadObject;
    KiPcr.PrcbData.IdleThread = &IdleThreadObject;
}

// Non-temporal (SSE1 movntps) streaming threshold for XkMemcpyFast (runtime/memops_p3.S):
// L2Bytes / 2, detected once at cold boot via CPUID leaf 2 so stock 733 MHz Coppermine-128
// (128 KB L2 -> 64 KB), Tualatin-256 (256 KB L2 -> 128 KB), and Tualatin-512 (512 KB L2 ->
// 256 KB) each keep L2-resident copies in cache while streaming DRAM-bound bulk copies with
// movntps. Defaults to 64 KB (stock Xbox Coppermine-128).
XK_PERSIST ULONG KiMemcpyNtThreshold = 65536u;

// --- The page attribute table & CPU cache sizing (cold-boot only: PAT MSR 0x277 and
// KiMemcpyNtThreshold in .persist survive quick reboots; .xkb is reclaimed before title launch)
#pragma code_seg(".xkb")
static ULONG DecodeCpuidLeaf2L2Bytes(UCHAR d) {
    if (d == 0x39u || d == 0x3Bu || d == 0x41u || d == 0x79u || d == 0x81u)
        return 128u * 1024u;
    if (d == 0x3Cu || d == 0x42u || d == 0x7Au || d == 0x82u)
        return 256u * 1024u;
    if (d == 0x3Eu || d == 0x43u || d == 0x7Bu || d == 0x7Fu || d == 0x83u || d == 0x86u)
        return 512u * 1024u;
    if (d == 0x44u || d == 0x7Cu || d == 0x84u || d == 0x87u)
        return 1024u * 1024u;
    return 0u;
}

static __attribute__((noinline)) void DetectL2CacheThreshold(void) {
    ULONG a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    if (a < 2u)
        return;
    ULONG l2 = 0u;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(2));
    ULONG reps = a & 0xFFu;
    if (reps == 0u)
        reps = 1u;
    for (ULONG r = 0u; r < reps; r++) {
        if (r != 0u)
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(2));
        ULONG regs[4] = {a, b, c, d};
        for (int i = 0; i < 4; i++) {
            if (regs[i] & 0x80000000u)
                continue;
            int startByte = (i == 0) ? 1 : 0;
            for (int j = startByte; j < 4; j++) {
                ULONG sz = DecodeCpuidLeaf2L2Bytes((UCHAR)(regs[i] >> (j * 8)));
                if (sz > l2)
                    l2 = sz;
            }
        }
    }
    if (l2 >= 128u * 1024u) {
        ULONG thr = l2 >> 1;
        if (thr > 512u * 1024u)
            thr = 512u * 1024u;
        KiMemcpyNtThreshold = thr;
    }
}

static __attribute__((noinline)) void InitializePat(void) {
    const ULONGLONG RETAIL_PAT = 0x0007010600070106ULL;
    ULONG a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    if (!(d & (1u << 16)) || rdmsr(0x277) == RETAIL_PAT)
        return;
    ULONG flags = save_flags_cli();
    ULONG cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0\n\twbinvd" ::"r"(cr0 | 0x40000000) : "memory"); // CD
    wrmsr(0x277, RETAIL_PAT);
    __asm__ volatile("wbinvd\n\tmov %%cr3, %%eax\n\tmov %%eax, %%cr3" ::: "eax", "memory");
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0) : "memory");
    restore_flags(flags);
}
#pragma code_seg()

// --- Bring-up (spec/stock/01 §2): PAT & L2 sizing first (microcode already loaded by host TSOP BIOS before warm launch), then PCR, GDT, IDT

void InitializeProcessor(void) {
    if (!KiQuickRebootFlag) {
        InitializePat();
        DetectL2CacheThreshold();
    }
    // The PCR must be filled before FS is loaded with a descriptor pointing at it.
    InitializePcr();
    post(POST_PCR);
    InitializeGdt();
    post(POST_GDT);
    KiInitializeIdt();
    post(POST_IDT);
}
