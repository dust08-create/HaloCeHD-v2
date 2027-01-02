// The dispatcher's internals, shared by the files of src/core/ only (spec/stock/06, 07): thread scheduling, waits, APC and DPC delivery, timers, interrupt
// delivery, the FPU's lazy switching and thread creation. The dispatcher "lock" is DISPATCH_LEVEL on this uniprocessor. What other folders use is in core.h.
#pragma once
#include <core/core.h>

#if !(H720_WATCHDOG && !defined(XK_HOST_TEST))
static inline void WdCheckPassiveIf(ULONG Tag) { (void)Tag; }
#endif

#ifdef __cplusplus
namespace xk::core {
#if !(H720_WATCHDOG && !defined(XK_HOST_TEST))
using ::WdCheckPassiveIf;
#endif
extern "C" {
#endif

// --- Interrupts and the clock (interrupts.cpp, clock.cpp, deferred_calls.cpp)

void ClockInterrupt(KIRQL interruptedIrql);
void CheckTimers(void);
#if XK_DEBUG_SERIAL
void DumpTimers(void); // the hang dump (interrupts.cpp): the timer list and the expiry DPC
void StartHangDumps(void); // serial builds: starts the hang dump's thread (interrupts.cpp), before the first title
extern PKTHREAD TitleMainThread; // serial builds: the thread that entered the running title, one of the title threads the hang detector watches
#endif
void DispatchInterrupt(void);
void RetireDpcList(void);
void DeliverSoftwareInterrupts(void);      // interrupts disabled on entry and exit
void UpdateRunTime(KIRQL interruptedIrql); // run-time accounting (scheduler.cpp)

// --- Scheduling (scheduler.cpp, thread.cpp)

void ReadyThread(PKTHREAD Thread, bool PreemptEqual
#ifdef __cplusplus
                 = false
#endif
);
void SetPriorityThread(PKTHREAD Thread, SCHAR Priority);
bool SelectYieldThread(PKTHREAD Current);
LONG SwapThread(void); // caller at DISPATCH_LEVEL with its wait state set up
void InitializeProcesses(void);
#if H720_WATCHDOG && !defined(XK_HOST_TEST)
void WdCheckPassiveIf(ULONG Tag); // #1476 Hole F: trap title/kernel cli leaks (IF=0) at passive waits/yields/switches
#endif
void InitializeThread(PKTHREAD Thread, PVOID KernelStack, ULONG KernelStackSize, ULONG TlsDataSize, PKSYSTEM_ROUTINE SystemRoutine, PVOID StartRoutine,
                      PVOID StartContext, PKPROCESS Process);
// Terminated threads whose kernel stacks are freed after the switch away from them.
void ReapDeadThreads(void);

// --- Waits, APCs, queues and timers (wait.cpp, async_calls.cpp, queue.cpp, timer.cpp)

void WaitTest(DISPATCHER_HEADER *Object, LONG Increment);
void UnwaitThread(PKTHREAD Thread, LONG WaitStatus, LONG Increment);
extern LIST_ENTRY WaitInListHead;
bool InsertQueueApc(PKAPC Apc, LONG Increment);
void DeliverApc(void);
void ExecuteUserApcs(void);
void NTAPI SuspendNop(PKAPC Apc, PKNORMAL_ROUTINE *NormalRoutine, PVOID *NormalContext, PVOID *SystemArgument1, PVOID *SystemArgument2); // the suspension APC (async_calls.cpp)
void NTAPI SuspendThread(PVOID NormalContext, PVOID SystemArgument1, PVOID SystemArgument2);
void ActivateWaiterQueue(PKQUEUE Queue);
LONG InsertQueue(PKQUEUE Queue, PLIST_ENTRY Entry, bool Head);
bool InsertTimerRelative(PKTIMER Timer, LONGLONG DueTime);
void RemoveTimerIfInserted(PKTIMER Timer);

// --- The FPU (float_state.cpp): lazy switching and each thread's save area

void InitializeNpx(void);
void InitializeNpxArea(PKTHREAD t);
void NpxPrepareSwitch(PKTHREAD next);
void NpxRelease(PKTHREAD t);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::core
#endif
