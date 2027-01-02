// SPDX-License-Identifier: GPL-2.0-only
// Deferred procedure calls (spec/stock/06 §4).
#include <core/core.h>
#include <core/scheduler.h>
#include <arch/arch.h>
#include <hardware/chipset/chipset.h>
#include <diagnostics/kprof.h>

#define Prcb (KiPcr.PrcbData)

XBAPI void NTAPI KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine, PVOID DeferredContext) {
    Dpc->Type = DpcObject;
    Dpc->Inserted = FALSE;
    Dpc->DeferredRoutine = DeferredRoutine;
    Dpc->DeferredContext = DeferredContext;
}

XBAPI BOOLEAN NTAPI KeInsertQueueDpc(PKDPC Dpc, PVOID SystemArgument1, PVOID SystemArgument2) {
    KPROF_ENTER(KPROF_SLOT_KE_QUEUE_DPC);
    ULONG flags = save_flags_cli(); // HIGH_LEVEL for the list update
    BOOLEAN queued = !Dpc->Inserted;
    if (queued) {
        Dpc->SystemArgument1 = SystemArgument1;
        Dpc->SystemArgument2 = SystemArgument2;
        Dpc->Inserted = TRUE;
        InsertTailList(&Prcb.DpcListHead, &Dpc->DpcListEntry); /* cli-bounded: O(1) inline list insert */
        if (!Prcb.DpcRoutineActive && !Prcb.DpcInterruptRequested) {
            Prcb.DpcInterruptRequested = TRUE;
            HalRequestSoftwareInterrupt(DISPATCH_LEVEL); /* cli-bounded: O(1) SWI flag + sti-enabled dispatch */
        }
    }
    restore_flags(flags);
    KPROF_EXIT(KPROF_SLOT_KE_QUEUE_DPC);
    return queued;
}

XBAPI BOOLEAN NTAPI KeRemoveQueueDpc(PKDPC Dpc) {
    ULONG flags = save_flags_cli();
    BOOLEAN wasInserted = Dpc->Inserted;
    if (wasInserted) {
        RemoveEntryList(&Dpc->DpcListEntry); /* cli-bounded: O(1) inline list unlink */
        Dpc->Inserted = FALSE;
    }
    restore_flags(flags);
    return wasInserted;
}

XBAPI BOOLEAN NTAPI KeIsExecutingDpc(void) {
    return (BOOLEAN)Prcb.DpcRoutineActive;
}

// Runs at DISPATCH_LEVEL with interrupts enabled.
void RetireDpcList(void) {
    Prcb.DpcRoutineActive = TRUE;
    for (;;) {
        cli(); /* cli-bounded: pops one DPC from DpcListHead then re-enables IF */
        if (IsListEmpty(&Prcb.DpcListHead)) { /* cli-bounded: O(1) inline list check */
            Prcb.DpcInterruptRequested = FALSE;
            Prcb.DpcRoutineActive = FALSE;
            sti();
            return;
        }
        PKDPC dpc = CONTAINING_RECORD(RemoveHeadList(&Prcb.DpcListHead), KDPC, DpcListEntry);
        dpc->Inserted = FALSE;
        PKDEFERRED_ROUTINE routine = dpc->DeferredRoutine;
        PVOID ctx = dpc->DeferredContext, a1 = dpc->SystemArgument1, a2 = dpc->SystemArgument2;
        sti();
        XK_CALL_TITLE_4(routine, dpc, ctx, a1, a2);
    }
}

void InitializeDpcs(void) {
    InitializeListHead(&Prcb.DpcListHead);
}
