// SPDX-License-Identifier: GPL-2.0-only
// Objects behind handles: events, mutants, semaphores, timers, and the Nt wait calls (spec/stock/10 §5).
#include <objects/objects.h>
#include <runtime/runtime.h>
#include <core/core.h>

#define STATUS_INVALID_PARAMETER_OB ((NTSTATUS)0xC000000D)
#define STATUS_MUTANT_NOT_OWNED ((NTSTATUS)0xC0000046)
#define STATUS_SEMAPHORE_LIMIT_EXCEEDED ((NTSTATUS)0xC0000047)
#define EVENT_INCREMENT ((LONG)1)
#define MUTANT_INCREMENT ((LONG)1)
#define SEMAPHORE_INCREMENT ((LONG)1)

typedef struct _ETIMER {
    KTIMER KeTimer;
    KAPC TimerApc;
    KDPC TimerDpc;
    BOOLEAN ApcAssociated;
} ETIMER;

static void NTAPI DeleteMutant(PVOID Object) {
    PKMUTANT m = (PKMUTANT)Object;
    if (m->OwnerThread)
        KeReleaseMutant(m, MUTANT_INCREMENT, TRUE, FALSE);
}

static void NTAPI DeleteTimer(PVOID Object) {
    ETIMER *t = (ETIMER *)Object;
    KeCancelTimer(&t->KeTimer);
    KeRemoveQueueDpc(&t->TimerDpc);
}

XBAPI OBJECT_TYPE ExEventObjectType = {ExAllocatePoolWithTag, ExFreePool, NULL, NULL, NULL, (PVOID)0, 'vevE'};
XBAPI OBJECT_TYPE ExMutantObjectType = {ExAllocatePoolWithTag, ExFreePool, NULL, DeleteMutant, NULL, (PVOID)0, 'atuM'};
XBAPI OBJECT_TYPE ExSemaphoreObjectType = {ExAllocatePoolWithTag, ExFreePool, NULL, NULL, NULL, (PVOID)0, 'ameS'};
XBAPI OBJECT_TYPE ExTimerObjectType = {ExAllocatePoolWithTag, ExFreePool, NULL, DeleteTimer, NULL, (PVOID)0, 'emiT'};

// --- Events

XBAPI NTSTATUS NTAPI NtCreateEvent(PHANDLE EventHandle, POBJECT_ATTRIBUTES ObjectAttributes, EVENT_TYPE EventType, BOOLEAN InitialState) {
    if (EventType != NotificationEvent && EventType != SynchronizationEvent)
        return STATUS_INVALID_PARAMETER_OB;
    PVOID o;
    NTSTATUS status = ObCreateObject(&ExEventObjectType, ObjectAttributes, sizeof(KEVENT), &o);
    if (!NT_SUCCESS(status)) {
        *EventHandle = NULL;
        return status;
    }
    KeInitializeEvent((PKEVENT)o, EventType, InitialState);
    return ObInsertObject(o, ObjectAttributes, 0, EventHandle);
}

XBAPI NTSTATUS NTAPI NtSetEvent(HANDLE EventHandle, PLONG PreviousState) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(EventHandle, &ExEventObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    LONG prev = KeSetEvent((PKEVENT)o, EVENT_INCREMENT, FALSE);
    if (PreviousState)
        *PreviousState = prev;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtClearEvent(HANDLE EventHandle) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(EventHandle, &ExEventObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    ((PKEVENT)o)->Header.SignalState = 0;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtPulseEvent(HANDLE EventHandle, PLONG PreviousState) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(EventHandle, &ExEventObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    LONG prev = KePulseEvent((PKEVENT)o, EVENT_INCREMENT, FALSE);
    if (PreviousState)
        *PreviousState = prev;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtQueryEvent(HANDLE EventHandle, EVENT_BASIC_INFORMATION *EventInformation) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(EventHandle, &ExEventObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    PKEVENT e = (PKEVENT)o;
    EventInformation->EventType = (EVENT_TYPE)e->Header.Type;
    EventInformation->EventState = e->Header.SignalState;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

// --- Mutants

XBAPI NTSTATUS NTAPI NtCreateMutant(PHANDLE MutantHandle, POBJECT_ATTRIBUTES ObjectAttributes, BOOLEAN InitialOwner) {
    PVOID o;
    NTSTATUS status = ObCreateObject(&ExMutantObjectType, ObjectAttributes, sizeof(KMUTANT), &o);
    if (!NT_SUCCESS(status)) {
        *MutantHandle = NULL;
        return status;
    }
    KeInitializeMutant((PKMUTANT)o, InitialOwner);
    return ObInsertObject(o, ObjectAttributes, 0, MutantHandle);
}

XBAPI NTSTATUS NTAPI NtReleaseMutant(HANDLE MutantHandle, PLONG PreviousCount) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(MutantHandle, &ExMutantObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    PKMUTANT m = (PKMUTANT)o;
    if (m->OwnerThread != KeGetCurrentThread()) {
        ObfDereferenceObject(o);
        return STATUS_MUTANT_NOT_OWNED;
    }
    LONG prev = KeReleaseMutant(m, MUTANT_INCREMENT, FALSE, FALSE);
    if (PreviousCount)
        *PreviousCount = prev;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtQueryMutant(HANDLE MutantHandle, MUTANT_BASIC_INFORMATION *MutantInformation) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(MutantHandle, &ExMutantObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    PKMUTANT m = (PKMUTANT)o;
    MutantInformation->CurrentCount = m->Header.SignalState;
    MutantInformation->OwnedByCaller = m->OwnerThread == KeGetCurrentThread();
    MutantInformation->AbandonedState = m->Abandoned;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

// --- Semaphores

XBAPI NTSTATUS NTAPI NtCreateSemaphore(PHANDLE SemaphoreHandle, POBJECT_ATTRIBUTES ObjectAttributes, LONG InitialCount, LONG MaximumCount) {
    if (MaximumCount <= 0 || InitialCount < 0 || InitialCount > MaximumCount)
        return STATUS_INVALID_PARAMETER_OB;
    PVOID o;
    NTSTATUS status = ObCreateObject(&ExSemaphoreObjectType, ObjectAttributes, sizeof(KSEMAPHORE), &o);
    if (!NT_SUCCESS(status)) {
        *SemaphoreHandle = NULL;
        return status;
    }
    KeInitializeSemaphore((PKSEMAPHORE)o, InitialCount, MaximumCount);
    return ObInsertObject(o, ObjectAttributes, 0, SemaphoreHandle);
}

XBAPI NTSTATUS NTAPI NtReleaseSemaphore(HANDLE SemaphoreHandle, LONG ReleaseCount, PLONG PreviousCount) {
    if (ReleaseCount <= 0)
        return STATUS_INVALID_PARAMETER_OB;
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(SemaphoreHandle, &ExSemaphoreObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    PKSEMAPHORE s = (PKSEMAPHORE)o;
    LONG cur = s->Header.SignalState;
    if (cur + ReleaseCount > s->Limit || cur + ReleaseCount < cur) {
        ObfDereferenceObject(o);
        return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    }
    LONG prev = KeReleaseSemaphore(s, SEMAPHORE_INCREMENT, ReleaseCount, FALSE);
    if (PreviousCount)
        *PreviousCount = prev;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtQuerySemaphore(HANDLE SemaphoreHandle, SEMAPHORE_BASIC_INFORMATION *SemaphoreInformation) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(SemaphoreHandle, &ExSemaphoreObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    PKSEMAPHORE s = (PKSEMAPHORE)o;
    SemaphoreInformation->CurrentCount = s->Header.SignalState;
    SemaphoreInformation->MaximumCount = s->Limit;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

// --- Timers (optional APC to the thread that set the timer)

static void NTAPI TimerApcKernelRoutine(PKAPC Apc, PKNORMAL_ROUTINE *NormalRoutine, PVOID *NormalContext, PVOID *SystemArgument1, PVOID *SystemArgument2) {
    (void)Apc;
    (void)NormalRoutine;
    (void)NormalContext;
    (void)SystemArgument1;
    (void)SystemArgument2;
}

static void NTAPI TimerDpcRoutine(PKDPC Dpc, PVOID Context, PVOID SystemArgument1, PVOID SystemArgument2) {
    (void)Dpc;
    ETIMER *t = (ETIMER *)Context;
    if (t->ApcAssociated)
        KeInsertQueueApc(&t->TimerApc, SystemArgument1, SystemArgument2, 0);
}

XBAPI NTSTATUS NTAPI NtCreateTimer(PHANDLE TimerHandle, POBJECT_ATTRIBUTES ObjectAttributes, TIMER_TYPE TimerType) {
    if (TimerType != NotificationTimer && TimerType != SynchronizationTimer)
        return STATUS_INVALID_PARAMETER_OB;
    PVOID o;
    NTSTATUS status = ObCreateObject(&ExTimerObjectType, ObjectAttributes, sizeof(ETIMER), &o);
    if (!NT_SUCCESS(status)) {
        *TimerHandle = NULL;
        return status;
    }
    ETIMER *t = (ETIMER *)o;
    KeInitializeTimerEx(&t->KeTimer, TimerType);
    KeInitializeDpc(&t->TimerDpc, TimerDpcRoutine, t);
    t->ApcAssociated = FALSE;
    return ObInsertObject(o, ObjectAttributes, 0, TimerHandle);
}

XBAPI NTSTATUS NTAPI NtSetTimerEx(HANDLE TimerHandle, PLARGE_INTEGER DueTime, PTIMER_APC_ROUTINE TimerApcRoutine, KPROCESSOR_MODE ApcMode, PVOID TimerContext,
                                  BOOLEAN ResumeTimer, LONG Period, PBOOLEAN PreviousState) {
    (void)ResumeTimer;
    if (Period < 0)
        return STATUS_INVALID_PARAMETER_OB;
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(TimerHandle, &ExTimerObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    ETIMER *t = (ETIMER *)o;
    KIRQL old = KeRaiseIrqlToDpcLevel();
    BOOLEAN state = t->KeTimer.Header.SignalState != 0;
    KeCancelTimer(&t->KeTimer);
    KeRemoveQueueDpc(&t->TimerDpc);
    t->ApcAssociated = TimerApcRoutine != NULL;
    if (TimerApcRoutine) {
        // Called as the APC's normal routine (three 32-bit arguments, stdcall); cast through void (*)(void) for clang 19+.
        KeInitializeApc(&t->TimerApc, KeGetCurrentThread(), TimerApcKernelRoutine, NULL, (PKNORMAL_ROUTINE)(void (*)(void))TimerApcRoutine, ApcMode,
                        TimerContext);
    }
    KeSetTimerEx(&t->KeTimer, *DueTime, Period, &t->TimerDpc);
    KfLowerIrql(old);
    if (PreviousState)
        *PreviousState = state;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtCancelTimer(HANDLE TimerHandle, PBOOLEAN CurrentState) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(TimerHandle, &ExTimerObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    ETIMER *t = (ETIMER *)o;
    KeCancelTimer(&t->KeTimer);
    KeRemoveQueueDpc(&t->TimerDpc);
    if (CurrentState)
        *CurrentState = t->KeTimer.Header.SignalState != 0;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

XBAPI NTSTATUS NTAPI NtQueryTimer(HANDLE TimerHandle, TIMER_BASIC_INFORMATION *TimerInformation) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(TimerHandle, &ExTimerObjectType, &o);
    if (!NT_SUCCESS(status))
        return status;
    ETIMER *t = (ETIMER *)o;
    LONGLONG remaining = 0;
    if (t->KeTimer.Header.Inserted)
        remaining = (LONGLONG)t->KeTimer.DueTime - (LONGLONG)KeQueryInterruptTime();
    TimerInformation->RemainingTime.QuadPart = remaining > 0 ? remaining : 0;
    TimerInformation->TimerState = t->KeTimer.Header.SignalState != 0;
    ObfDereferenceObject(o);
    return STATUS_SUCCESS;
}

// --- Waits through handles (WaitReason UserRequest)

XBAPI NTSTATUS NTAPI NtWaitForSingleObjectEx(HANDLE Handle, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout) {
    PVOID o;
    NTSTATUS status = ObReferenceObjectByHandle(Handle, NULL, &o);
    if (!NT_SUCCESS(status))
        return status;
    status = KeWaitForSingleObject(GetWaitableObject(o), UserRequest, WaitMode, Alertable, Timeout);
    ObfDereferenceObject(o);
    return status;
}

XBAPI NTSTATUS NTAPI NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout) {
    return NtWaitForSingleObjectEx(Handle, UserMode, Alertable, Timeout);
}

XBAPI NTSTATUS NTAPI NtWaitForMultipleObjectsEx(ULONG Count, HANDLE Handles[], WAIT_TYPE WaitType, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
                                                PLARGE_INTEGER Timeout) {
    if (Count == 0 || Count > 64 || (WaitType != WaitAll && WaitType != WaitAny))
        return STATUS_INVALID_PARAMETER_OB;
    PVOID objects[64], waitables[64];
    KWAIT_BLOCK blocks[64];
    NTSTATUS status = STATUS_SUCCESS;
    ULONG n = 0;
    for (; n < Count; n++) {
        status = ObReferenceObjectByHandle(Handles[n], NULL, &objects[n]);
        if (!NT_SUCCESS(status))
            break;
        waitables[n] = GetWaitableObject(objects[n]);
    }
    if (NT_SUCCESS(status)) {
        status = KeWaitForMultipleObjects(Count, waitables, WaitType, UserRequest, WaitMode, Alertable, Timeout, blocks);
    }
    while (n)
        ObfDereferenceObject(objects[--n]);
    return status;
}

XBAPI NTSTATUS NTAPI NtSignalAndWaitForSingleObjectEx(HANDLE SignalHandle, HANDLE WaitHandle, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
                                                      PLARGE_INTEGER Timeout) {
    PVOID signal, wait;
    NTSTATUS status = ObReferenceObjectByHandle(SignalHandle, NULL, &signal);
    if (!NT_SUCCESS(status))
        return status;
    status = ObReferenceObjectByHandle(WaitHandle, NULL, &wait);
    if (!NT_SUCCESS(status)) {
        ObfDereferenceObject(signal);
        return status;
    }
    POBJECT_TYPE type = OBJECT_TO_OBJECT_HEADER(signal)->Type;
    // Signal with Wait=TRUE so the wait starts atomically at DISPATCH_LEVEL.
    if (type == &ExEventObjectType) {
        KeSetEvent((PKEVENT)signal, EVENT_INCREMENT, TRUE);
    } else if (type == &ExSemaphoreObjectType) {
        KeReleaseSemaphore((PKSEMAPHORE)signal, SEMAPHORE_INCREMENT, 1, TRUE);
    } else if (type == &ExMutantObjectType && ((PKMUTANT)signal)->OwnerThread == KeGetCurrentThread()) {
        KeReleaseMutant((PKMUTANT)signal, MUTANT_INCREMENT, FALSE, TRUE);
    } else {
        status = STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (NT_SUCCESS(status))
        status = KeWaitForSingleObject(GetWaitableObject(wait), UserRequest, WaitMode, Alertable, Timeout);
    ObfDereferenceObject(wait);
    ObfDereferenceObject(signal);
    return status;
}

// Any ready thread gets the processor, lower priorities included (spec/stock/07); not a zero-length delay, which only yields to equal or higher priorities.
XBAPI NTSTATUS NTAPI NtYieldExecution(void) {
    return YieldExecution();
}
