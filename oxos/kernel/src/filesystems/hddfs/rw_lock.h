// SPDX-License-Identifier: GPL-2.0-only
// H720 #790 (probe 17): the file system's lock as a shared/exclusive lock. Pure logic on plain pointers and counters, so the kernel (volume.c, which wraps it in
// the dispatcher's wait and the priority floor) and the host test (tests/unit/hddfs_lock_sim.cpp) compile the same code. The kernel owns only the mechanism: who
// may hold the lock together (D-arch-288); what a holder does under it is the file system's business.
//
// Rules: any number of readers (up to MaxShared) hold it together; a writer holds it alone. Waiters are served in arrival order: a reader that arrives while
// anybody waits queues behind them (so a writer is never starved by a stream of readers), and the head of the queue is granted as soon as the state allows it
// (a run of readers at the head is granted together). A thread never takes the lock twice: the caller's rule, as it was with the event.
//
// The caller serialises every call (the kernel: DISPATCH_LEVEL on the one processor; the test: one thread).
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

typedef struct _HDDFS_RWWAITER {
    struct _HDDFS_RWWAITER *Next;
    bool Writer;
    void *Thread; // the waiting thread (the caller's; the logic never looks at it)
    void *Event;  // what the caller wakes it with (never looked at)
} HDDFS_RWWAITER;

typedef struct _HDDFS_RWLOCK {
    unsigned Readers;   // shared holders now
    bool Writer;        // held exclusive now
    unsigned MaxShared; // at most this many shared holders at once (the file cache has only 16 pages at boot: each reader keeps a couple mapped)
    HDDFS_RWWAITER *Head, *Tail;
    unsigned PeakReaders; // most shared holders seen at once
    unsigned Overlaps;    // shared acquisitions that found another shared holder inside
} HDDFS_RWLOCK;

// Takes the lock at once when nobody holds it against the request and nobody waits. Returns false when the caller has to queue (RwQueuePtr) and wait.
static inline bool RwTryAcquirePtr(HDDFS_RWLOCK *L, bool Writer) {
    if (L->Head)
        return false;
    if (Writer) {
        if (L->Writer || L->Readers)
            return false;
        L->Writer = true;
        return true;
    }
    if (L->Writer || L->Readers >= L->MaxShared)
        return false;
    if (L->Readers)
        L->Overlaps++;
    if (++L->Readers > L->PeakReaders)
        L->PeakReaders = L->Readers;
    return true;
}

static inline void RwQueuePtr(HDDFS_RWLOCK *L, HDDFS_RWWAITER *W) {
    W->Next = (HDDFS_RWWAITER *)0;
    if (L->Tail)
        L->Tail->Next = W;
    else
        L->Head = W;
    L->Tail = W;
}

static inline void RwGrantNextPtr(HDDFS_RWLOCK *L, void (*Grant)(HDDFS_RWWAITER *)) {
    HDDFS_RWWAITER *w;
    while ((w = L->Head) != (HDDFS_RWWAITER *)0) {
        if (w->Writer) {
            if (L->Writer || L->Readers)
                break;
            L->Writer = true;
        } else {
            if (L->Writer || L->Readers >= L->MaxShared)
                break;
            if (L->Readers)
                L->Overlaps++;
            if (++L->Readers > L->PeakReaders)
                L->PeakReaders = L->Readers;
        }
        L->Head = w->Next;
        if (!L->Head)
            L->Tail = (HDDFS_RWWAITER *)0;
        Grant(w);
    }
}

static inline void RwReleaseSharedPtr(HDDFS_RWLOCK *L) {
    L->Readers--;
}

static inline void RwReleaseExclusivePtr(HDDFS_RWLOCK *L) {
    L->Writer = false;
}

#ifdef __cplusplus
static inline bool RwTryAcquire(HDDFS_RWLOCK &L, bool Writer) {
    return RwTryAcquirePtr(&L, Writer);
}

static inline void RwQueue(HDDFS_RWLOCK &L, HDDFS_RWWAITER *W) {
    RwQueuePtr(&L, W);
}

template <class GRANT>
static inline void RwGrantNext(HDDFS_RWLOCK &L, GRANT Grant) {
    while (HDDFS_RWWAITER *w = L.Head) {
        if (w->Writer) {
            if (L.Writer || L.Readers)
                break;
            L.Writer = true;
        } else {
            if (L.Writer || L.Readers >= L.MaxShared)
                break;
            if (L.Readers)
                L.Overlaps++;
            if (++L.Readers > L.PeakReaders)
                L.PeakReaders = L.Readers;
        }
        L.Head = w->Next;
        if (!L.Head)
            L.Tail = nullptr;
        Grant(w);
    }
}

static inline void RwReleaseShared(HDDFS_RWLOCK &L) {
    RwReleaseSharedPtr(&L);
}

static inline void RwReleaseExclusive(HDDFS_RWLOCK &L) {
    RwReleaseExclusivePtr(&L);
}
#endif
