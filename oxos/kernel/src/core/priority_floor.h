// H720 #790: a floor under one thread's priority while it holds the file system lock. Pure logic on any thread type with Priority and BasePriority (signed
// char), so the kernel (core/thread.cpp, on KTHREAD) and the host test (tests/unit/priority_floor_sim.cpp, on a plain struct) compile the same code.
//
// Why: the lock is held across the disk wait and handed over to the next waiter without a boost. An owner that lost its boost (or was woken without one) stands
// behind a spinning thread of its own priority for up to two quanta, with the lock, while the disk idles and every other file call waits.
//
// How: the floor raises BasePriority as well as Priority. Every place that lowers a priority (the quantum end, the wake-up decay, yield) clamps at the base, so
// the floor holds without a hook in each of them. What is restored at the end is what the thread had when the floor was put on, unless a title changed the
// thread's priorities meanwhile (KeSetPriorityThread, KeSetBasePriorityThread, KeSetPriorityProcess call Suspend before and Resume after their change, so the
// title's value is what gets saved and later restored). Real-time threads (priority 16 and up) are never touched; a thread whose priority and base are already at
// the level or above keeps them. One thread at a time carries the floor (the lock has one owner); Depth counts nested Enter calls of that thread.
#pragma once
#include <stdbool.h>

typedef struct _PRIORITY_FLOOR {
    void *Thread;          // the thread the floor belongs to; null = none
    unsigned long Depth;   // Enter calls of that thread not yet matched by a Leave
    bool Raised;           // the thread's priorities are changed now (SavedPriority and SavedBase hold what they were)
    signed char Level;     // the floor
    signed char SavedPriority, SavedBase;
    unsigned long Busy;    // Enter calls refused because another thread had the floor (never cleared by the floor itself)
} PRIORITY_FLOOR;

typedef void (*PRIORITY_FLOOR_SET_FN)(void *Thread, signed char Priority);

static inline void PriorityFloorRaiseC(PRIORITY_FLOOR *F, void *T, signed char *Prio, signed char *Base,
                                       PRIORITY_FLOOR_SET_FN SetPriority) {
    if (*Prio >= 16 || (*Prio >= F->Level && *Base >= F->Level))
        return;
    F->SavedPriority = *Prio;
    F->SavedBase = *Base;
    F->Raised = true;
    if (*Base < F->Level)
        *Base = F->Level;
    if (*Prio < F->Level)
        SetPriority(T, F->Level);
}

static inline void PriorityFloorEnterC(PRIORITY_FLOOR *F, void *T, signed char Level, signed char *Prio, signed char *Base,
                                       PRIORITY_FLOOR_SET_FN SetPriority) {
    if (F->Thread == T) {
        F->Depth++;
        return;
    }
    if (F->Thread) {
        F->Busy++;
        return;
    }
    F->Thread = T;
    F->Depth = 1;
    F->Raised = false;
    F->Level = Level;
    PriorityFloorRaiseC(F, T, Prio, Base, SetPriority);
}

static inline void PriorityFloorUnraiseC(PRIORITY_FLOOR *F, void *T, signed char *Base, signed char *Dec,
                                         PRIORITY_FLOOR_SET_FN SetPriority) {
    if (!F->Raised)
        return;
    F->Raised = false;
    *Base = F->SavedBase;
    *Dec = 0;
    SetPriority(T, F->SavedPriority);
}

static inline void PriorityFloorLeaveC(PRIORITY_FLOOR *F, void *T, signed char *Base, signed char *Dec,
                                       PRIORITY_FLOOR_SET_FN SetPriority) {
    if (F->Thread != T)
        return;
    if (--F->Depth)
        return;
    PriorityFloorUnraiseC(F, T, Base, Dec, SetPriority);
    F->Thread = (void *)0;
}

static inline void PriorityFloorSuspendC(PRIORITY_FLOOR *F, void *T, signed char *Base, signed char *Dec,
                                         PRIORITY_FLOOR_SET_FN SetPriority) {
    if (F->Thread == T)
        PriorityFloorUnraiseC(F, T, Base, Dec, SetPriority);
}

static inline void PriorityFloorResumeC(PRIORITY_FLOOR *F, void *T, signed char *Prio, signed char *Base,
                                        PRIORITY_FLOOR_SET_FN SetPriority) {
    if (F->Thread == T && !F->Raised)
        PriorityFloorRaiseC(F, T, Prio, Base, SetPriority);
}

static inline void PriorityFloorEndedC(PRIORITY_FLOOR *F, void *T) {
    if (F->Thread == T) {
        F->Thread = (void *)0;
        F->Depth = 0;
        F->Raised = false;
    }
}

static inline signed char PriorityFloorRealBaseC(const PRIORITY_FLOOR *F, const void *T, signed char Base) {
    return F->Thread == T && F->Raised ? F->SavedBase : Base;
}

static inline PRIORITY_FLOOR *PriorityFloorFindArr(PRIORITY_FLOOR *Slots, unsigned N, const void *T) {
    for (unsigned i = 0; i < N; i++) {
        if (Slots[i].Thread == T)
            return &Slots[i];
    }
    return (void *)0;
}

static inline PRIORITY_FLOOR *PriorityFloorTakeArr(PRIORITY_FLOOR *Slots, unsigned N, unsigned long *Busy, const void *T) {
    PRIORITY_FLOOR *freeSlot = (void *)0;
    for (unsigned i = 0; i < N; i++) {
        if (Slots[i].Thread == T)
            return &Slots[i];
        if (!Slots[i].Thread && !freeSlot)
            freeSlot = &Slots[i];
    }
    if (!freeSlot && Busy)
        (*Busy)++;
    return freeSlot;
}
