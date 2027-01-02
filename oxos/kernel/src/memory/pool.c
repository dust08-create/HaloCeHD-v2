// SPDX-License-Identifier: GPL-2.0-only
// Executive pool (spec/stock/09 §5), the reference's allocator (ExAllocatePoolWithTag 0x80012e11, ExFreePool 0x80012fc8, initialisation 0x80012dc2). Requests
// above 0xFD8 bytes get whole pages; smaller ones get a block with an 8-byte header inside a pool page, sized in 32-byte units (header included), so
// ExQueryPoolBlockSize is units * 32 - 8.
//
// - Sizes of 1-8 units first use a per-size lookaside list (an S-list holding at most 2 freed blocks).
// - Free blocks sit on doubly linked lists by size: list i holds blocks of i + 1 units. An allocation of n units takes the first block from list n upwards (so
//   a block larger than n), or else a new page, which starts as one free 128-unit block. The block is split: at a page start the allocation takes the front,
//   elsewhere the end.
// - Freeing merges the block with free neighbours (PreviousSize finds the one in front) and returns the page to the memory manager once the whole page is free.
// - Everything except the lookaside lists runs at DISPATCH_LEVEL, page allocation included.
#include <memory/memory.h>
#include <core/core.h>
#if H720_PROBE1 && H720_WATCHDOG
#include <diagnostics/diagnostics.h>
#endif
#include <runtime/runtime.h>
#include <diagnostics/kprof.h>

typedef struct _POOL_HEADER {
    UCHAR PreviousSize; // units of the block in front in the same page; 0 at a page start
    UCHAR PoolIndex;    // POOL_IN_USE while handed out
    UCHAR PoolType;     // 1 = in use (or on a lookaside list), 0 = on a free list
    UCHAR BlockSize;    // units, header included
    ULONG PoolTag;
} POOL_HEADER;
XK_SIZE(POOL_HEADER, 8);

// A free block: the header, then its free-list links.
typedef struct _POOL_FREE_BLOCK {
    POOL_HEADER Header;
    LIST_ENTRY Links;
} POOL_FREE_BLOCK;

// The reference's 0x18-byte lookaside descriptor (table at 0x80036328, indexed by units). The S-list header is 8-byte aligned, as one must be: the push/pop is
// a locked cmpxchg8b, and a misaligned one is a split lock when it crosses a cache line (very slow on a console; a modern Linux host throttles the unit tests
// to a crawl on it).
typedef struct _POOL_LOOKASIDE {
    SLIST_HEADER List;
    USHORT MaximumDepth;
    USHORT Spare;
    ULONG TotalAllocates;
    ULONG AllocateHits;
    ULONG Spare2;
} POOL_LOOKASIDE;
XK_STATIC_ASSERT(sizeof(POOL_LOOKASIDE) == 0x18 && _Alignof(POOL_LOOKASIDE) == 8, "POOL_LOOKASIDE");

#define POOL_SMALL_LIMIT 0xFD8U
#define POOL_UNIT 32U
#define POOL_UNITS_PER_PAGE (0x1000U / POOL_UNIT)
#define POOL_LOOKASIDE_UNITS 8U
#define POOL_LOOKASIDE_DEPTH 2U
#define POOL_IN_USE ((UCHAR)0x80)

static LIST_ENTRY PoolListHeads[POOL_UNITS_PER_PAGE];          // [i]: free blocks of i + 1 units
static POOL_LOOKASIDE PoolLookaside[POOL_LOOKASIDE_UNITS + 1]; // [units]: freed small blocks kept for reuse
// Statistics as the reference keeps them (0x80036400..0x8003640C), plus the number of blocks handed out.
ULONG PoolAllocateCalls, PoolFreeCalls;
volatile ULONG PoolPages, PoolLargePages, PoolBlocks;

static inline bool IsPageAligned(const void *p) {
    return ((ULONG)p & (PAGE_SIZE - 1)) == 0;
}

static inline POOL_HEADER *PoolBlockAt(POOL_HEADER *h, LONG units) {
    return (POOL_HEADER *)((UCHAR *)h + units * (LONG)POOL_UNIT);
}

static inline POOL_HEADER *PoolHeaderOf(PLIST_ENTRY links) {
    return &CONTAINING_RECORD(links, POOL_FREE_BLOCK, Links)->Header;
}

static inline PLIST_ENTRY PoolLinksOf(POOL_HEADER *h) {
    return &((POOL_FREE_BLOCK *)h)->Links;
}

void InitPool(void) {
    PoolAllocateCalls = PoolFreeCalls = 0;
    PoolPages = 0;
    PoolLargePages = 0;
    for (ULONG i = 0; i < POOL_UNITS_PER_PAGE; i++)
        InitializeListHead(&PoolListHeads[i]);
    for (ULONG i = 0; i <= POOL_LOOKASIDE_UNITS; i++) {
        memset(&PoolLookaside[i].List, 0, sizeof(PoolLookaside[i].List));
        PoolLookaside[i].MaximumDepth = POOL_LOOKASIDE_DEPTH;
        PoolLookaside[i].TotalAllocates = PoolLookaside[i].AllocateHits = 0;
    }
}

static PVOID AllocatePoolPages(ULONG bytes) {
    return AllocateMappedPages((bytes + PAGE_SIZE - 1) >> PAGE_SHIFT, PTE_PRESENT | PTE_WRITE | PTE_ACCESSED | PTE_DIRTY, false, MmPoolUsage);
}

// Returns the number of pages freed.
static ULONG FreePoolPages(PVOID va) {
    return MmFreeSystemMemory(va, MmQueryAllocationSize(va));
}

XBAPI PVOID NTAPI ExAllocatePoolWithTag(SIZE_T NumberOfBytes, ULONG Tag) {
    KPROF_ENTER(KPROF_SLOT_EX_ALLOC_POOL);
    if (NumberOfBytes > POOL_SMALL_LIMIT) {
        KIRQL old = KeRaiseIrqlToDpcLevel();
        PoolAllocateCalls++;
        PVOID p = AllocatePoolPages(NumberOfBytes);
        if (p)
            PoolLargePages = PoolLargePages + ((NumberOfBytes + PAGE_SIZE - 1) >> PAGE_SHIFT);
#if H720_PROBE1 && H720_WATCHDOG
        else
            WdNoteOom((ULONG)__builtin_return_address(0), NumberOfBytes);
#endif
        KfLowerIrql(old);
        KPROF_EXIT(KPROF_SLOT_EX_ALLOC_POOL);
        return p;
    }

    ULONG units = (NumberOfBytes + sizeof(POOL_HEADER) + POOL_UNIT - 1) / POOL_UNIT;
    if (units <= POOL_LOOKASIDE_UNITS) {
        POOL_LOOKASIDE *l = &PoolLookaside[units];
        l->TotalAllocates++;
        ULONG *body = (ULONG *)InterlockedPopEntrySList(&l->List);
        if (body) {
            l->AllocateHits++;
            POOL_HEADER *h = (POOL_HEADER *)body - 1;
            h->PoolType = 1;
            h->PoolIndex = POOL_IN_USE;
            h->PoolTag = Tag;
            body[0] = 0; // the S-list link
            __atomic_add_fetch(&PoolBlocks, 1, __ATOMIC_RELAXED);
            KPROF_EXIT(KPROF_SLOT_EX_ALLOC_POOL);
            return body;
        }
    }

    KIRQL old = KeRaiseIrqlToDpcLevel();
    PoolAllocateCalls++;
    PLIST_ENTRY head = &PoolListHeads[units]; // blocks of units + 1 and more
    while (IsListEmpty(head)) {
        if (++head == &PoolListHeads[POOL_UNITS_PER_PAGE]) {
            POOL_HEADER *page = (POOL_HEADER *)AllocatePoolPages(PAGE_SIZE);
            if (!page) {
#if H720_PROBE1 && H720_WATCHDOG
                WdNoteOom((ULONG)__builtin_return_address(0), NumberOfBytes);
#endif
                KfLowerIrql(old);
                KPROF_EXIT(KPROF_SLOT_EX_ALLOC_POOL);
                return NULL;
            }
            PoolPages = PoolPages + 1;
            page->PreviousSize = 0;
            page->PoolIndex = 0;
            page->PoolType = 0;
            page->BlockSize = (UCHAR)POOL_UNITS_PER_PAGE;
            head = &PoolListHeads[POOL_UNITS_PER_PAGE - 1];
            InsertHeadList(head, PoolLinksOf(page));
        }
    }
    PLIST_ENTRY links = head->Flink;
    RemoveEntryList(links);
    POOL_HEADER *found = PoolHeaderOf(links), *h = found;
    if (found->BlockSize != units) {
        ULONG rest = found->BlockSize - units;
        POOL_HEADER *freeBlock, *after;
        if (found->PreviousSize == 0) {
            // At a page start: the allocation takes the front, the rest follows it.
            freeBlock = PoolBlockAt(found, (LONG)units);
            freeBlock->BlockSize = (UCHAR)rest;
            freeBlock->PreviousSize = (UCHAR)units;
            freeBlock->PoolIndex = 0;
            after = PoolBlockAt(freeBlock, (LONG)rest);
            if (!IsPageAligned(after))
                after->PreviousSize = (UCHAR)rest;
        } else {
            // Elsewhere the allocation takes the end and the free block stays where it was.
            freeBlock = found;
            freeBlock->BlockSize = (UCHAR)rest;
            h = PoolBlockAt(found, (LONG)rest);
            h->PreviousSize = (UCHAR)rest;
            after = PoolBlockAt(h, (LONG)units);
            if (!IsPageAligned(after))
                after->PreviousSize = (UCHAR)units;
        }
        h->BlockSize = (UCHAR)units;
        freeBlock->PoolType = 0;
        InsertTailList(&PoolListHeads[rest - 1], PoolLinksOf(freeBlock));
    }
    h->PoolType = 1;
    h->PoolIndex = POOL_IN_USE;
    h->PoolTag = Tag;
    ULONG *body = (ULONG *)(h + 1);
    body[0] = body[1] = 0; // the free-list links
    __atomic_add_fetch(&PoolBlocks, 1, __ATOMIC_RELAXED);
    KfLowerIrql(old);
    KPROF_EXIT(KPROF_SLOT_EX_ALLOC_POOL);
    return body;
}

XBAPI PVOID NTAPI ExAllocatePool(SIZE_T NumberOfBytes) {
    return ExAllocatePoolWithTag(NumberOfBytes, 'enoN');
}

XBAPI void NTAPI ExFreePool(PVOID P) {
    KPROF_ENTER(KPROF_SLOT_EX_FREE_POOL);
    if (IsPageAligned(P)) {
        KIRQL old = KeRaiseIrqlToDpcLevel();
        PoolFreeCalls++;
        PoolLargePages = PoolLargePages - FreePoolPages(P);
        KfLowerIrql(old);
        KPROF_EXIT(KPROF_SLOT_EX_FREE_POOL);
        return;
    }
    POOL_HEADER *h = (POOL_HEADER *)P - 1;
    if (h->PoolIndex != POOL_IN_USE)
        KeBugCheckEx(0xC2, 7, 0x376, (ULONG)h, (ULONG)P); // BAD_POOL_CALLER: not a live block (double free)
    h->PoolIndex = 0;
    __atomic_sub_fetch(&PoolBlocks, 1, __ATOMIC_RELAXED);
    if (h->BlockSize <= POOL_LOOKASIDE_UNITS) {
        POOL_LOOKASIDE *l = &PoolLookaside[h->BlockSize];
        if (l->List.Depth < l->MaximumDepth) {
            InterlockedPushEntrySList(&l->List, (PSINGLE_LIST_ENTRY)P); // stays PoolType 1: never merged while there
            KPROF_EXIT(KPROF_SLOT_EX_FREE_POOL);
            return;
        }
    }

    KIRQL old = KeRaiseIrqlToDpcLevel();
    PoolFreeCalls++;
    bool merged = false;
    POOL_HEADER *next = PoolBlockAt(h, h->BlockSize);
    if (!IsPageAligned(next) && next->PoolType == 0) {
        RemoveEntryList(PoolLinksOf(next));
        h->BlockSize = (UCHAR)(h->BlockSize + next->BlockSize);
        merged = true;
    }
    if (h->PreviousSize) {
        POOL_HEADER *prev = PoolBlockAt(h, -(LONG)h->PreviousSize);
        if (prev->PoolType == 0) {
            RemoveEntryList(PoolLinksOf(prev));
            prev->BlockSize = (UCHAR)(prev->BlockSize + h->BlockSize);
            h = prev;
            merged = true;
        }
    }
    if (IsPageAligned(h) && IsPageAligned(PoolBlockAt(h, h->BlockSize))) {
        // The whole page is free: back to the memory manager.
        FreePoolPages(h);
        PoolPages = PoolPages - 1;
    } else {
        h->PoolType = 0;
        if (merged) {
            next = PoolBlockAt(h, h->BlockSize);
            if (!IsPageAligned(next))
                next->PreviousSize = h->BlockSize;
            InsertTailList(&PoolListHeads[h->BlockSize - 1], PoolLinksOf(h));
        } else {
            InsertHeadList(&PoolListHeads[h->BlockSize - 1], PoolLinksOf(h));
        }
    }
    KfLowerIrql(old);
    KPROF_EXIT(KPROF_SLOT_EX_FREE_POOL);
}

XBAPI ULONG NTAPI ExQueryPoolBlockSize(PVOID PoolBlock) {
    if (IsPageAligned(PoolBlock))
        return MmQueryAllocationSize(PoolBlock);
    return ((POOL_HEADER *)PoolBlock - 1)->BlockSize * POOL_UNIT - sizeof(POOL_HEADER);
}
