// SPDX-License-Identifier: GPL-2.0-only
// HDDFS file transfers: how one run of a read or write is cut into disk commands (spec/stock/04b, "Read / write"). Pure arithmetic and one loop step,
// shared by dispatch.c and its host test (tests/unit/test_hddfs_read_plan.cpp), so the test runs the code the kernel runs.
#pragma once
#include <runtime/types.h>

typedef enum _HDDFS_PIECE {
    HDDFS_PIECE_CACHE,  // through the block cache (the caller cuts the piece at the end of its block)
    HDDFS_PIECE_DIRECT, // the whole run straight between the disk and the caller's buffer: sector-aligned start and length
    HDDFS_PIECE_HEAD,   // a read's bytes up to the next sector boundary, through the cache; the whole sectors after them are the next piece
    HDDFS_PIECE_MIDDLE, // a read's whole sectors, one disk command straight into the caller's buffer; the bytes after them are a later piece
} HDDFS_PIECE;

typedef struct _HDDFS_PLAN {
    HDDFS_PIECE Kind;
    ULONG Length; // bytes of this piece (CACHE: the whole run, to be cut at the end of its block)
} HDDFS_PLAN;

#define HDDFS_TOUCH_PAGE_SIZE ((ULONG)0x1000) // the processor's page (dispatch.c checks it against PAGE_SIZE)

// Decides the first piece of a run. disk: the run's disk offset (its low 32 bits are enough), run: its length, mask: sector size - 1, block: the cache block
// size (a multiple of the sector size), directBuffer: the disk may fill the caller's buffer itself (it is 4-aligned and the processor need not write it).
// A read with a direct buffer sends its whole sectors to the disk in one command and uses the cache for the bytes before and after them, but only when at
// least a block of whole sectors is left: a shorter read is better served by the cache. A write goes straight to the disk only when it is sector-aligned
// throughout.
static inline HDDFS_PLAN HDDFSPlanRun(ULONG disk, ULONG run, ULONG mask, ULONG block, bool directBuffer, bool write) {
    HDDFS_PLAN plan;
    if (directBuffer && !(disk & mask) && !(run & mask)) {
        plan.Kind = HDDFS_PIECE_DIRECT;
        plan.Length = run;
        return plan;
    }
    if (write || !directBuffer) {
        plan.Kind = HDDFS_PIECE_CACHE;
        plan.Length = run;
        return plan;
    }
    if (disk & mask) {
        ULONG head = (mask + 1) - (disk & mask);
        if (run >= head && run - head >= block) { // run >= head first: the unsigned subtraction must not wrap
            plan.Kind = HDDFS_PIECE_HEAD;
            plan.Length = head;
            return plan;
        }
        plan.Kind = HDDFS_PIECE_CACHE;
        plan.Length = run;
        return plan;
    }
    ULONG whole = run & ~mask;
    if (whole >= block) {
        plan.Kind = HDDFS_PIECE_MIDDLE;
        plan.Length = whole;
        return plan;
    }
    plan.Kind = HDDFS_PIECE_CACHE;
    plan.Length = run;
    return plan;
}

static inline void HDDFSTouchPagesFn(PUCHAR buffer, ULONG bytes, void (*touch)(PUCHAR address)) {
    PUCHAR end = buffer + bytes;
    for (PUCHAR p = buffer; p < end; p = (PUCHAR)(((ULONG_PTR)p + HDDFS_TOUCH_PAGE_SIZE) & ~(ULONG_PTR)(HDDFS_TOUCH_PAGE_SIZE - 1)))
        touch(p);
}

typedef struct _HDDFS_TRANSFER_OPS {
    ULONG BlockSize;
    void (*TouchByte)(PUCHAR address);
    NTSTATUS (*Direct)(void *ctx, bool write, LONGLONG disk, PUCHAR buffer, ULONG bytes);
    NTSTATUS (*Cache)(void *ctx, bool write, LONGLONG disk, PUCHAR buffer, ULONG bytes);
} HDDFS_TRANSFER_OPS;

static inline NTSTATUS HDDFSTransferRunC(const HDDFS_TRANSFER_OPS *ops, void *ctx, LONGLONG disk, ULONG run, PUCHAR buffer, bool throughCache, bool write,
                                         ULONG mask, ULONG *used) {
    bool directBuffer = !throughCache && !((ULONG)(ULONG_PTR)buffer & 3);
    HDDFS_PLAN plan = HDDFSPlanRun((ULONG)disk, run, mask, ops->BlockSize, directBuffer, write);
    *used = plan.Length;
    if (plan.Kind == HDDFS_PIECE_DIRECT || plan.Kind == HDDFS_PIECE_MIDDLE) {
        if (plan.Kind == HDDFS_PIECE_MIDDLE)
            HDDFSTouchPagesFn(buffer, *used, ops->TouchByte);
        return ops->Direct(ctx, write, disk, buffer, *used);
    }
    ULONG room = ops->BlockSize - (ULONG)(disk & (ops->BlockSize - 1));
    if (*used > room)
        *used = room;
    return ops->Cache(ctx, write, disk, buffer, *used);
}

#ifdef __cplusplus
namespace xk::filesystems {

using ::HDDFS_PIECE;
using ::HDDFS_PLAN;
using ::HDDFSPlanRun;

template <class Touch>
static inline void HDDFSTouchPages(PUCHAR buffer, ULONG bytes, Touch &&touch) {
    PUCHAR end = buffer + bytes;
    for (PUCHAR p = buffer; p < end; p = (PUCHAR)(((ULONG_PTR)p + HDDFS_TOUCH_PAGE_SIZE) & ~(ULONG_PTR)(HDDFS_TOUCH_PAGE_SIZE - 1)))
        touch(p);
}

template <class Env>
static inline NTSTATUS HDDFSTransferRun(Env &env, LONGLONG disk, ULONG run, PUCHAR buffer, bool throughCache, bool write, ULONG mask, ULONG &used) {
    bool directBuffer = !throughCache && !((ULONG)(ULONG_PTR)buffer & 3);
    HDDFS_PLAN plan = HDDFSPlanRun((ULONG)disk, run, mask, Env::BLOCK, directBuffer, write);
    used = plan.Length;
    if (plan.Kind == HDDFS_PIECE_DIRECT || plan.Kind == HDDFS_PIECE_MIDDLE) {
        if (plan.Kind == HDDFS_PIECE_MIDDLE)
            HDDFSTouchPages(buffer, used, [&env](PUCHAR address) { env.TouchByte(address); });
        return env.Direct(write, disk, buffer, used);
    }
    ULONG room = Env::BLOCK - (ULONG)(disk & (Env::BLOCK - 1));
    if (used > room)
        used = room;
    return env.Cache(write, disk, buffer, used);
}

} // namespace xk::filesystems
#endif
