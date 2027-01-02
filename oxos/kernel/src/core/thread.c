// SPDX-License-Identifier: GPL-2.0-only
// Thread and process objects (spec/stock/07 "Thread creation").
#include <core/core.h>
#include <core/scheduler.h>
#include <core/priority_floor.h>
#include <arch/arch.h>
#include <hardware/chipset/chipset.h>
#include <memory/memory.h>
#include <objects/objects.h>
#include <runtime/runtime.h>
#include <titles/titles.h>

#define Prcb (KiPcr.PrcbData)

extern void KiThreadStartup(void);

KPROCESS IdleProcess, SystemProcess;

// #790: the floors under the file system lock's holders (priority_floor.h): one slot per holder, as many as the lock admits at once (one writer, or the readers).
// Every call is at DISPATCH_LEVEL.
#define FLOOR_SLOTS 6U
static struct {
    PRIORITY_FLOOR Slot[FLOOR_SLOTS];
    unsigned long Busy;
} Floor;

static void FloorSetPriorityCb(void *Thread, signed char Priority) {
    SetPriorityThread((PKTHREAD)Thread, (SCHAR)Priority);
}

static inline void FloorSuspendThread(PKTHREAD T) {
    PRIORITY_FLOOR *f = PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, T);
    if (f)
        PriorityFloorSuspendC(f, T, (signed char *)&T->BasePriority, (signed char *)&T->PriorityDecrement, FloorSetPriorityCb);
}

static inline void FloorResumeThread(PKTHREAD T) {
    PRIORITY_FLOOR *f = PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, T);
    if (f)
        PriorityFloorResumeC(f, T, (signed char *)&T->Priority, (signed char *)&T->BasePriority, FloorSetPriorityCb);
}

static inline void FloorEndedThread(PKTHREAD T) {
    PRIORITY_FLOOR *f = PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, T);
    if (f)
        PriorityFloorEndedC(f, T);
}

ULONG FloorEnter(PKTHREAD Thread, SCHAR Level) {
    unsigned long busy = Floor.Busy;
    PRIORITY_FLOOR *f = PriorityFloorTakeArr(Floor.Slot, FLOOR_SLOTS, &Floor.Busy, Thread);
    if (!f)
        return FLOOR_BUSY; // more holders than slots: the thread runs without a floor
    PriorityFloorEnterC(f, Thread, (signed char)Level, (signed char *)&Thread->Priority, (signed char *)&Thread->BasePriority, FloorSetPriorityCb);
    return (f->Thread == Thread && f->Raised ? FLOOR_RAISED : 0) | (Floor.Busy != busy ? FLOOR_BUSY : 0);
}

ULONG FloorEnsure(PKTHREAD Thread, SCHAR Level) {
    if (PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, Thread))
        return 0; // the hand-over put it on already
    return FloorEnter(Thread, Level);
}

void FloorLeave(PKTHREAD Thread) {
    PRIORITY_FLOOR *f = PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, Thread);
    if (f)
        PriorityFloorLeaveC(f, Thread, (signed char *)&Thread->BasePriority, (signed char *)&Thread->PriorityDecrement, FloorSetPriorityCb);
}

SCHAR FloorRealBase(PKTHREAD Thread) {
    PRIORITY_FLOOR *f = PriorityFloorFindArr(Floor.Slot, FLOOR_SLOTS, Thread);
    return f ? (SCHAR)PriorityFloorRealBaseC(f, Thread, (signed char)Thread->BasePriority) : Thread->BasePriority;
}

static void InitializeProcess(PKPROCESS p, SCHAR basePriority, LONG quantum);

// Reference values (spec/stock/01 §2.8): idle process base 0 / quantum 0x7F; system process base 8 / 0x3C.
void InitializeProcesses(void) {
    InitializeProcess(&IdleProcess, 0, 0x7F);
    InitializeProcess(&SystemProcess, 8, 0x3C);
}

static void InitializeProcess(PKPROCESS p, SCHAR basePriority, LONG quantum) {
    InitializeListHead(&p->ReadyListHead);
    InitializeListHead(&p->ThreadListHead);
    p->StackCount = 0;
    p->ThreadQuantum = quantum;
    p->BasePriority = basePriority;
    p->DisableBoost = FALSE;
    p->DisableQuantum = FALSE;
}

// Stack below StackBase: NPX area, TLS, then the switch frame KiSwapContext pops
// (ExceptionList, EFLAGS, edi, esi, ebx, ebp, return) followed by KiThreadStartup's arguments.
static void KiInitializeContextThread(PKTHREAD t, ULONG tlsDataSize, PKSYSTEM_ROUTINE systemRoutine, PVOID startRoutine, PVOID startContext) {
    InitializeNpxArea(t);
    ULONG tlsSize = (tlsDataSize + 3) & ~3u;
    ULONG *sp = (ULONG *)((UCHAR *)t->StackBase - NPX_FRAME_LENGTH - tlsSize);
    t->TlsData = tlsSize ? sp : NULL;
    memset(sp, 0, tlsSize);

    *--sp = (ULONG)startContext;
    *--sp = (ULONG)startRoutine;
    *--sp = (ULONG)systemRoutine;
    *--sp = (ULONG)KiThreadStartup;
    *--sp = 0;     // ebp
    *--sp = 0;     // ebx
    *--sp = 0;     // esi
    *--sp = 0;     // edi
    *--sp = 0x202; // EFLAGS: IF set
    *--sp = 0xFFFFFFFF;
    t->KernelStack = sp;
}

void InitializeThread(PKTHREAD Thread, PVOID KernelStack, ULONG KernelStackSize, ULONG TlsDataSize, PKSYSTEM_ROUTINE SystemRoutine, PVOID StartRoutine,
                      PVOID StartContext, PKPROCESS Process) {
    Thread->Header.Type = ThreadObject;
    Thread->Header.Size = sizeof(KTHREAD) / sizeof(ULONG);
    Thread->Header.SignalState = 0;
    InitializeListHead(&Thread->Header.WaitListHead);
    InitializeListHead(&Thread->MutantListHead);
    InitializeListHead(&Thread->ApcState.ApcListHead[0]);
    InitializeListHead(&Thread->ApcState.ApcListHead[1]);
    Thread->ApcState.Process = Process;
    Thread->ApcState.ApcQueueable = TRUE;

    KeInitializeApc(&Thread->SuspendApc, Thread, SuspendNop, NULL, SuspendThread, KernelMode, NULL);
    KeInitializeSemaphore(&Thread->SuspendSemaphore, 0, 2);

    KeInitializeTimerEx(&Thread->Timer, NotificationTimer);
    Thread->TimerWaitBlock.Thread = Thread;
    Thread->TimerWaitBlock.Object = &Thread->Timer;
    Thread->TimerWaitBlock.WaitKey = (SHORT)STATUS_TIMEOUT;
    Thread->TimerWaitBlock.WaitType = WaitAny;

    Thread->StackBase = KernelStack;
    Thread->StackLimit = (UCHAR *)KernelStack - KernelStackSize;
    if (SystemRoutine)
        KiInitializeContextThread(Thread, TlsDataSize, SystemRoutine, StartRoutine, StartContext);

    Thread->Priority = Thread->BasePriority = Process->BasePriority;
    Thread->Quantum = Process->ThreadQuantum;
    Thread->DisableBoost = Process->DisableBoost;
    Thread->State = Initialized;

    KIRQL old = KeRaiseIrqlToDpcLevel();
    ULONG flags = save_flags_cli(); // protect ThreadListHead against IRQ0 WatchdogThreadSuspended walk
    InsertTailList(&Process->ThreadListHead, &Thread->ThreadListEntry); /* cli-bounded: O(1) inline list insert */
    Process->StackCount++;
    restore_flags(flags);
    KfLowerIrql(old);
}

XBAPI PKTHREAD NTAPI KeGetCurrentThread(void) {
    return Prcb.CurrentThread;
}

// Terminated threads: the next thread to run frees the stack and drops the thread object's "running" reference (spec/stock/10 §5); the object lives on while
// handles or references remain. The next thread is either one coming back from a switch (scheduler.c, SwapToThread) or a new one at its first instruction
// (arch/context_switch.S, KiThreadStartup): a thread that ends by starting another (a title's entry thread starting its main thread) would otherwise keep
// its stack until an older thread runs again, 3 pages titles do not get (2026-11-30, test_memory with an XODK title).
static LIST_ENTRY DeadThreadListHead = {&DeadThreadListHead, &DeadThreadListHead};

void ReapDeadThreads(void) {
    while (!IsListEmpty(&DeadThreadListHead)) {
        PKTHREAD t = CONTAINING_RECORD(RemoveHeadList(&DeadThreadListHead), KTHREAD, ThreadListEntry);
        MmDeleteKernelStack(t->StackBase, t->StackLimit);
        t->StackBase = t->StackLimit = t->KernelStack = NULL;
        if (t != &IdleThreadObject)
            ObfDereferenceObject(t);
    }
}

// A new thread's first code, at DISPATCH_LEVEL before it lowers it (arch/context_switch.S): the stacks of the threads that ended before it ran.
XBAPI void KiReapDeadThreads(void) {
    ReapDeadThreads();
}

// Terminate the current thread: signal its object, wake joiners, switch away for good.
void TerminateThread(void) {
    KeRaiseIrqlToDpcLevel();
    PKTHREAD t = Prcb.CurrentThread;
#if XK_TRACE_IMPORTS
    XkTraceThreadExit(t); // it may have ended inside a traced call that will never return
#endif
    t->HasTerminated = TRUE;
    FloorEndedThread(t);
    // Leave its queue (spec/stock/07): release the concurrency slot, and do not stay on the queue's thread list after the thread object is freed.
    PKQUEUE q = t->Queue;
    if (q) {
        RemoveEntryList(&t->QueueListEntry);
        t->Queue = NULL;
        ActivateWaiterQueue(q);
    }
    t->State = Terminated;
    t->Header.SignalState = 1;
    if (!IsListEmpty(&t->Header.WaitListHead))
        WaitTest(&t->Header, 0);
    {
        ULONG flags = save_flags_cli(); // protect ThreadListHead against IRQ0 WatchdogThreadSuspended walk
        RemoveEntryList(&t->ThreadListEntry); /* cli-bounded: O(1) inline list unlink */
        t->ApcState.Process->StackCount--;
        restore_flags(flags);
    }
    NpxRelease(t);
    InsertTailList(&DeadThreadListHead, &t->ThreadListEntry);
    SwapThread();
    KeBugCheck(0x12345678); // a terminated thread was resumed
    for (;;) {
        // Not reached: KeBugCheck does not return.
    }
}

XBAPI LONG NTAPI KeSetPriorityThread(PKTHREAD Thread, LONG Priority) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    FloorSuspendThread(Thread);
    LONG previous = Thread->Priority;
    Thread->Saturation = 0;
    Thread->PriorityDecrement = 0;
    Thread->Quantum = Thread->ApcState.Process->ThreadQuantum;
    SetPriorityThread(Thread, (SCHAR)Priority);
    FloorResumeThread(Thread);
    KiUnlockDispatcherDatabase(old);
    return previous;
}

XBAPI LONG NTAPI KeQueryBasePriorityThread(PKTHREAD Thread) {
    return FloorRealBase(Thread) - Thread->ApcState.Process->BasePriority;
}

// Base priority = process base + increment; +/-16 saturates to the top/bottom of the thread's class.
XBAPI LONG NTAPI KeSetBasePriorityThread(PKTHREAD Thread, LONG Increment) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    FloorSuspendThread(Thread);
    LONG previous = Thread->BasePriority - Thread->ApcState.Process->BasePriority;
    if (Thread->Saturation)
        previous = (16 / 2) * Thread->Saturation;
    LONG processBase = Thread->ApcState.Process->BasePriority;
    LONG base = processBase + Increment;
    Thread->Saturation = 0;
    if (Increment >= 16 / 2 || Increment <= -(16 / 2)) {
        Thread->Saturation = (CHAR)(Increment > 0 ? 1 : -1);
        base = processBase >= 16 ? (Increment > 0 ? 31 : 16) : (Increment > 0 ? 15 : 1);
    } else if (processBase >= 16) {
        base = base < 16 ? 16 : base > 31 ? 31 : base;
    } else {
        base = base < 1 ? 1 : base > 15 ? 15 : base;
    }
    SCHAR oldBase = Thread->BasePriority;
    Thread->BasePriority = (SCHAR)base;
    Thread->Quantum = Thread->ApcState.Process->ThreadQuantum;
    Thread->PriorityDecrement = 0;
    LONG priority = base >= 16 ? base : Thread->Priority - oldBase + base;
    if (priority < base)
        priority = base;
    SetPriorityThread(Thread, (SCHAR)priority);
    FloorResumeThread(Thread);
    KiUnlockDispatcherDatabase(old);
    return previous;
}

XBAPI BOOLEAN NTAPI KeSetDisableBoostThread(PKTHREAD Thread, BOOLEAN Disable) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    BOOLEAN previous = Thread->DisableBoost;
    Thread->DisableBoost = Disable;
    KiUnlockDispatcherDatabase(old);
    return previous;
}

// Boost a variable-priority thread that has no outstanding decrement (e.g. after I/O completion).
XBAPI void NTAPI KeBoostPriorityThread(PKTHREAD Thread, KPRIORITY Increment) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    if (Thread->Priority < 16 && !Thread->PriorityDecrement && !Thread->DisableBoost) {
        LONG priority = Thread->BasePriority + Increment;
        if (priority > Thread->Priority) {
            if (priority > 15)
                priority = 15;
            Thread->PriorityDecrement = (SCHAR)(priority - Thread->BasePriority);
            SetPriorityThread(Thread, (SCHAR)priority);
        }
    }
    KiUnlockDispatcherDatabase(old);
}

// Change a process's base priority and shift its threads by the same amount within their class.
XBAPI KPRIORITY NTAPI KeSetPriorityProcess(PKPROCESS Process, KPRIORITY BasePriority) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    KPRIORITY previous = Process->BasePriority;
    LONG delta = BasePriority - previous;
    Process->BasePriority = (SCHAR)BasePriority;
    for (PLIST_ENTRY e = Process->ThreadListHead.Flink; e != &Process->ThreadListHead; e = e->Flink) {
        PKTHREAD t = CONTAINING_RECORD(e, KTHREAD, ThreadListEntry);
        FloorSuspendThread(t);
        LONG low = BasePriority >= 16 ? 16 : 1, high = BasePriority >= 16 ? 31 : 15;
        LONG base = t->BasePriority + delta;
        base = base < low ? low : base > high ? high : base;
        t->BasePriority = (SCHAR)base;
        t->Quantum = Process->ThreadQuantum;
        t->PriorityDecrement = 0;
        SetPriorityThread(t, (SCHAR)base);
        FloorResumeThread(t);
    }
    KiUnlockDispatcherDatabase(old);
    return previous;
}
