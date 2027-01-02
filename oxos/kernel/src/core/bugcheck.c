// SPDX-License-Identifier: GPL-2.0-only
// Bug checks: record the code (in memory, in CMOS for the next boot, and on the serial port) and halt. The reference also reports through the fatal-error path
// (spec/stock/05 §6); OXOS's bug check does not.
#include <core/core.h>
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <titles/titles.h>
#include <hardware/chipset/chipset.h>

XBAPI ULONG KiBugCheckData[5] = {0}; // exported: code and the four parameters

volatile ULONG LastBugCheckCode;           // the last bug check, for the boot tests and a debugger
volatile bool BugCheckInProgress;
volatile ULONG BugCheckParameters[4];

#ifdef XK_HOST_TEST
// Host unit tests: a test can expect a bug check (the harness returns to it); any other one ends the run.
extern void HostBugCheck(ULONG Code, ULONG_PTR P1, ULONG_PTR P2, ULONG_PTR P3, ULONG_PTR P4);
#endif

XBAPI void NTAPI KeBugCheckEx(ULONG BugCheckCode, ULONG_PTR P1, ULONG_PTR P2, ULONG_PTR P3, ULONG_PTR P4) {
#ifdef XK_HOST_TEST
    HostBugCheck(BugCheckCode, P1, P2, P3, P4);
#endif
    cli(); /* cli-bounded: terminal KeBugCheckEx halts via infinite halt loop */
    BugCheckInProgress = true;
    // CMOS first (needs no log; reported at the next boot): a release build otherwise halts without a trace. An unhandled exception (0x1E) is always raised
    // from the dispatcher: record where it happened instead, the faulting instruction (P2) and, for an access violation, the address it touched (P4).
    if (BugCheckCode == 0x1E)
        SaveBugCheckLastWords(BugCheckCode, P4, P2); /* cli-bounded: O(1) CMOS last-words write */
    else
        SaveBugCheckLastWords(BugCheckCode, P1, (ULONG)__builtin_return_address(0)); /* cli-bounded: O(1) CMOS last-words write */
    XK_SERIAL("*** bug check %#lx (%#lx, %#lx, %#lx, %#lx)\n", BugCheckCode, P1, P2, P3, P4); /* cli-bounded: bounded serial/mark log */
#if XK_TRACE_IMPORTS
    // Trace builds: the title's last kernel calls (ordinal, return value, caller, arguments), oldest first.
    XK_SERIAL("    trace ring %p, %lu calls\n", (void *)XkTraceRing, XkTraceCount); /* cli-bounded: bounded serial/mark log */
    if (XkTraceRing) {
        ULONG count = XkTraceCount;
        for (ULONG k = count > 30 ? count - 30 : 0; k < count; k++) {
            volatile ULONG *e = XkTraceRing[k % XK_TRACE_RING];
            XK_SERIAL("    call %lu: ordinal %lu -> %#lx, from %#lx args %#lx %#lx %#lx\n", k, e[0], e[6], e[1], e[3], e[4], e[5]); /* cli-bounded: <=30 trace entries */
        }
    }
#endif
    BugCheckParameters[0] = P1;
    BugCheckParameters[1] = P2;
    BugCheckParameters[2] = P3;
    BugCheckParameters[3] = P4;
    LastBugCheckCode = BugCheckCode;
    KiBugCheckData[0] = BugCheckCode;
    for (int i = 0; i < 4; i++)
        KiBugCheckData[i + 1] = BugCheckParameters[i];
    post(0xBC);
#if H720_PROBE1 && H720_WATCHDOG && !defined(XK_HOST_TEST)
    if (WdIsArmed()) { /* cli-bounded: O(1) 64B RB CRC check */
        ULONG esp;
        __asm__ volatile("mov %%esp, %0" : "=r"(esp));
        if (BugCheckCode == 0x1E && LastExceptionHasFrame) {
            WdFaultRegs r = {0};
            const KTRAP_FRAME_XK *f = &LastExceptionFrame;
            r.Eax = f->Eax; r.Ebx = f->Ebx; r.Ecx = f->Ecx; r.Edx = f->Edx;
            r.Esi = f->Esi; r.Edi = f->Edi; r.Ebp = f->Ebp;
            r.Esp = LastExceptionEsp ? LastExceptionEsp : esp;
            r.Eip = f->Eip; r.EFlags = f->EFlags;
            r.Cs = (USHORT)f->SegCs; r.Ss = 0x10; r.Ds = 0x10; r.Es = 0x10; r.Fs = 0x20;
            r.Vector = f->Vector; r.ErrCode = f->ErrorCode;
            LastExceptionHasFrame = 0;
            WdHandoffRegs(WD_CAUSE_EXC, P1, &r, P4, P3); /* cli-bounded: noreturn watchdog handoff */
        } else if (BugCheckCode == 0x1E) {
            WdHandoff(WD_CAUSE_EXC, P1, P2, LastExceptionEsp ? LastExceptionEsp : esp, P4, P3); /* cli-bounded: noreturn watchdog handoff */
        } else {
            WdHandoff(WD_CAUSE_BUGCHECK, BugCheckCode, (ULONG)__builtin_return_address(0), esp, P1, P2); /* cli-bounded: noreturn watchdog handoff */
        }
    }
#endif
    HalWriteSMBusValue(0x20, 0x08, FALSE, 0xE1); /* cli-bounded: bounded SMBus LED write (no wait under BugCheckInProgress) */
    HalWriteSMBusValue(0x20, 0x07, FALSE, 1); /* cli-bounded: bounded SMBus LED write (no wait under BugCheckInProgress) */
    for (;;) { /* cli-bounded: terminal bugcheck halt loop */
        cli(); /* cli-bounded: terminal bugcheck halt */
        halt(); /* cli-bounded: single hlt instruction */
    }
}

void ShowBugCheckStatus(const char *Line1, const char *Line2) {}

XK_NORETURN void FatalErrorHalt(ULONG Code) {
    LastBugCheckCode = Code;
    HalWriteSMBusValue(0x20, 0x08, FALSE, 0xE1);
    HalWriteSMBusValue(0x20, 0x07, FALSE, 1);
    for (;;) {
        cli(); /* cli-bounded: terminal fatal error halt */
        halt(); /* cli-bounded: single hlt instruction */
    }
}

XBAPI void NTAPI KeBugCheck(ULONG BugCheckCode) {
    KeBugCheckEx(BugCheckCode, 0, 0, 0, 0);
}

// A thread's system routine returned instead of terminating the thread (reference: bugcheck 0x0E).
XBAPI void KiThreadReturned(void) {
    KeBugCheck(0x0E);
}
