// Memory manager (spec/stock/09). Physical layout of the low 64 MB (all the RAM of a retail console):
//   physical 0x00000-0x0FFFF reserved (page directory at 0xF000), kernel image from 0x10000, free RAM up to 0x3FDFFFF, GPU instance memory 0x3FE0000-0x3FEFFFF
//   (uncached), page tables for the 0x80000000 mapping from 0x3FF0000: 16 pages, or 32 with 128 MB (to 0x400FFFF).
// With 128 MB (spec/stock/09 §10) the upper 64 MB is free RAM from 0x4010000, except a second GPU instance memory at 0x7FE0000-0x7FEFFFF; a title gets it only
// when its XBE does not ask for the 64 MB limit.
// Virtual: 0x80000000 + PA maps all RAM with 4 KB PTEs (PTE array at 0x83FF0000); contiguous memory is returned at 0x80000000|PA. System memory, kernel stacks
// and I/O mappings use 0xD0000000-0xEFFFFFFF.
#pragma once
#include <runtime/types.h>

#define PAGE_SIZE ((ULONG)0x1000)
#define PAGE_SHIFT ((ULONG)12)
#define MM_LOW_PAGES ((ULONG)0x4000)
#define MM_MAX_PAGES ((ULONG)0x8000)
#define MM_GPU_INSTANCE_FIRST_PFN ((ULONG)0x3FE0)
#define MM_PAGE_TABLES_FIRST_PFN ((ULONG)0x3FF0)
#define MM_HIGHEST_CONTIGUOUS_PFN ((ULONG)0x3FDF)
#define MM_HIGHEST_UPPER_CONTIGUOUS_PFN (MM_HIGHEST_CONTIGUOUS_PFN + MM_LOW_PAGES)

static inline ULONG ContiguousHighestPfn(bool UpperAllowed, ULONG HighestPhysicalPageOfRam) {
    return UpperAllowed && HighestPhysicalPageOfRam >= MM_HIGHEST_UPPER_CONTIGUOUS_PFN ? MM_HIGHEST_UPPER_CONTIGUOUS_PFN : MM_HIGHEST_CONTIGUOUS_PFN;
}

#define MM_SYSTEM_PHYSICAL_MAP ((ULONG)0x80000000)
#define MM_SYSTEM_PTE_BASE ((ULONG)0xD0000000)
#define MM_SYSTEM_PTE_END ((ULONG)0xF0000000)
#define MM_CODE_WINDOW ((ULONG)0xBFC00000)
#define MM_CODE_WINDOW_PDE (MM_CODE_WINDOW >> 22)

// Win32 protection flags accepted by the Mm APIs (others fail, as in the reference).
#define PAGE_READONLY ((ULONG)0x02)
#define PAGE_READWRITE ((ULONG)0x04)
#define PAGE_NOCACHE ((ULONG)0x200)
#define PAGE_WRITECOMBINE ((ULONG)0x400)

// PTE bits. Bit 9 marks the last page of an allocation; bit 10 marks persistent pages.
#define PTE_PRESENT ((ULONG)0x01)
#define PTE_WRITE ((ULONG)0x02)
#define PTE_PWT ((ULONG)0x08)
#define PTE_PCD ((ULONG)0x10)
#define PTE_ACCESSED ((ULONG)0x20)
#define PTE_DIRTY ((ULONG)0x40)
#define PTE_LARGE ((ULONG)0x80)
#define PTE_END_OF_ALLOCATION ((ULONG)0x200)
#define PTE_PERSIST ((ULONG)0x400)

#define PTE_ADDRESS_OF(va) ((ULONG)(0xC0000000UL + (((ULONG)(va) >> 12) << 2)))

#ifdef __cplusplus
constexpr ULONG PteAddressOf(ULONG va) {
    return 0xC0000000UL + ((va >> 12) << 2);
}
#else
static inline ULONG PteAddressOf(ULONG va) {
    return PTE_ADDRESS_OF(va);
}
#endif

static inline ULONG *PteAddress(ULONG va) {
    return (ULONG *)PTE_ADDRESS_OF(va);
}

static inline ULONG *PdeAddress(ULONG va) {
    return (ULONG *)(0xC0300000UL + ((va >> 22) << 2));
}

static inline void InvalidatePage(ULONG va) {
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

static inline void FlushCaches(void) {
    __asm__ volatile("wbinvd" ::: "memory");
}

#ifdef __cplusplus
namespace xk::memory {
using ::PteAddressOf;
using ::PteAddress;
using ::PdeAddress;
using ::InvalidatePage;
using ::FlushCaches;
extern "C" {
#endif

void InitMemoryManager(bool QuickReboot
#ifdef __cplusplus
                       = false
#endif
);
void InitializeVirtualMemory(void);
bool ProtectToPte(ULONG protect, ULONG *pteBits);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

// Physical pages (spec/stock/09 §7).
#ifdef __cplusplus
enum MMPFN_USAGE : ULONG {
#else
enum MMPFN_USAGE {
#endif
    MmUnknownUsage, MmStackUsage, MmVirtualPageTableUsage, MmSystemPageTableUsage, MmPoolUsage,
    MmVirtualMemoryUsage, MmSystemMemoryUsage, MmImageUsage, MmFsCacheUsage, MmContiguousUsage, MmDebuggerUsage,
    MmMaximumUsage
};

typedef struct _H720_XKF_STATS {
    ULONG Magic;
    ULONG ReclaimedMask;  // bit 0 = .xkf_exfat, bit 1 = .xkf_vdvd, bit 2 = .xkf_dvd
    ULONG ReclaimedPages; // total 4 KB pages returned to physical free pool
    ULONG RangePfn[3][2]; // {firstPfn, endPfn} freed per region (0,0 if kept)
} H720_XKF_STATS;

#ifdef __cplusplus
namespace xk::memory {
using ::H720_XKF_STATS;
constexpr ULONG H720_XKF_MAGIC = 0x4B583748; // "H7XK"
extern "C" {
#else
#define H720_XKF_MAGIC ((ULONG)0x4B583748)
#endif

extern ULONG AllocatedPagesByUsage[MmMaximumUsage];
extern ULONG AvailablePages, NumberOfPhysicalPages;
extern ULONG HighestPhysicalPage; // MM_LOW_PAGES - 1, or MM_MAX_PAGES - 1 with 128 MB
void AllowUpperMemory(void);
bool IsKernelOwnedPage(ULONG Pfn);
extern bool GpuLowerCopyReleased;
void AllowUpperContiguousMemory(bool Allowed);
ULONG HighestContiguousPfn(void);
PVOID AllocateCodePages(ULONG Bytes);
void FreeCodePages(PVOID Base, ULONG Bytes);
#if XK_DEBUG_SERIAL
extern volatile ULONG UnmovablePagesForTitle;
void CountUnmovablePagesForTitle(PVOID Allowed);
#endif
ULONG AllocatePage(ULONG usage, ULONG *ownerPte, bool zero
#ifdef __cplusplus
                   = true
#endif
);
void FreePage(ULONG pfn);
bool AllocateContiguousPages(ULONG count, ULONG lowPfn, ULONG highPfn, ULONG alignPages, ULONG pteBits, ULONG *firstPfn, bool moveBusy
#ifdef __cplusplus
                             = true
#endif
);
PVOID AllocateKeptMemory(ULONG Bytes, ULONG Lowest, ULONG Highest, ULONG Protect, bool BeforeTitle
#ifdef __cplusplus
                         = false
#endif
);
void FreeContiguousPage(ULONG pfn);
void QueueKeptPagesLast(void);
#if XK_DEBUG_SERIAL
void LogKeptPages(const char *When);
#endif
ULONG FreeBootPages(ULONG_PTR KeepStart, ULONG_PTR KeepEnd);
bool BootPagesPresent(void);

extern volatile UCHAR XkfHasExfat, XkfHasVdvd, XkfHasDvd;
extern H720_XKF_STATS H720XkfStats;
ULONG ReclaimUnusedXkfPages(bool IsExfatDisk, bool IsVdvdMounted, bool IsDvdBoot, bool IsDashboard);

// System PTE range 0xD0000000-0xEFFFFFFF
PVOID ReserveSystemPtes(ULONG count);
void ReleaseSystemPtes(PVOID va, ULONG count);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

XBAPI PVOID NTAPI MmAllocateContiguousMemory(ULONG NumberOfBytes);
XBAPI PVOID NTAPI MmAllocateContiguousMemoryEx(ULONG NumberOfBytes, ULONG LowestAcceptableAddress, ULONG HighestAcceptableAddress, ULONG Alignment,
                                               ULONG Protect);
XBAPI void NTAPI MmFreeContiguousMemory(PVOID BaseAddress);
XBAPI void NTAPI MmPersistContiguousMemory(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN Persist);
XBAPI ULONG NTAPI MmQueryAllocationSize(PVOID BaseAddress);
XBAPI PHYSICAL_ADDRESS NTAPI MmGetPhysicalAddress(PVOID BaseAddress);
XBAPI BOOLEAN NTAPI MmIsAddressValid(PVOID VirtualAddress);
XBAPI PVOID NTAPI MmAllocateSystemMemory(ULONG NumberOfBytes, ULONG Protect);
XBAPI ULONG NTAPI MmFreeSystemMemory(PVOID BaseAddress, ULONG NumberOfBytes);
XBAPI PVOID NTAPI MmCreateKernelStack(ULONG NumberOfBytes, BOOLEAN DebuggerThread);
XBAPI void NTAPI MmDeleteKernelStack(PVOID KernelStackBase, PVOID KernelStackLimit);
XBAPI PVOID NTAPI MmMapIoSpace(PHYSICAL_ADDRESS PhysicalAddress, ULONG NumberOfBytes, ULONG Protect);
XBAPI void NTAPI MmUnmapIoSpace(PVOID BaseAddress, ULONG NumberOfBytes);
XBAPI void NTAPI MmSetAddressProtect(PVOID BaseAddress, ULONG NumberOfBytes, ULONG NewProtect);
XBAPI ULONG NTAPI MmQueryAddressProtect(PVOID VirtualAddress);
XBAPI void NTAPI MmLockUnlockPhysicalPage(PHYSICAL_ADDRESS PhysicalAddress, BOOLEAN UnlockPage);
XBAPI void NTAPI MmLockUnlockBufferPages(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN UnlockPages);
XBAPI PVOID NTAPI MmClaimGpuInstanceMemory(ULONG NumberOfBytes, ULONG *NumberOfPaddingBytes);

typedef enum _POOL_TYPE { NonPagedPool = 0, PagedPool = 1 } POOL_TYPE;
XBAPI PVOID NTAPI ExAllocatePool(SIZE_T NumberOfBytes);
XBAPI PVOID NTAPI ExAllocatePoolWithTag(SIZE_T NumberOfBytes, ULONG Tag);
XBAPI void NTAPI ExFreePool(PVOID P);
XBAPI ULONG NTAPI ExQueryPoolBlockSize(PVOID PoolBlock);
#ifdef __cplusplus
namespace xk::memory {
extern "C" {
#endif
void InitPool(void);
#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

// --- Title virtual memory (spec/stock/09 §6)
#define MEM_COMMIT ((ULONG)0x1000)
#define MEM_RESERVE ((ULONG)0x2000)
#define MEM_DECOMMIT ((ULONG)0x4000)
#define MEM_RELEASE ((ULONG)0x8000)
#define MEM_FREE ((ULONG)0x10000)
#define MEM_PRIVATE ((ULONG)0x20000)
#define MEM_RESET ((ULONG)0x80000)
#define MEM_TOP_DOWN ((ULONG)0x100000)
#define MEM_NOZERO ((ULONG)0x800000)

#define PAGE_NOACCESS ((ULONG)0x01)
#define PAGE_WRITECOPY ((ULONG)0x08)
#define PAGE_EXECUTE ((ULONG)0x10)
#define PAGE_EXECUTE_READ ((ULONG)0x20)
#define PAGE_EXECUTE_READWRITE ((ULONG)0x40)
#define PAGE_EXECUTE_WRITECOPY ((ULONG)0x80)
#define PAGE_GUARD ((ULONG)0x100)

#define MM_LOWEST_USER_ADDRESS ((ULONG)0x00010000)
#define MM_HIGHEST_USER_ADDRESS ((ULONG)0x7FFDFFFF)
#define ALLOCATION_GRANULARITY ((ULONG)0x10000)
#define PTE_COMMITTED_NOACCESS ((ULONG)0x800)

typedef struct _MEMORY_BASIC_INFORMATION {
    PVOID BaseAddress;
    PVOID AllocationBase;
    ULONG AllocationProtect;
    ULONG RegionSize;
    ULONG State;
    ULONG Protect;
    ULONG Type;
} MEMORY_BASIC_INFORMATION, *PMEMORY_BASIC_INFORMATION;

typedef struct _MM_STATISTICS {
    ULONG Length;
    ULONG TotalPhysicalPages;
    ULONG AvailablePages;
    ULONG VirtualMemoryBytesCommitted;
    ULONG VirtualMemoryBytesReserved;
    ULONG CachePagesCommitted;
    ULONG PoolPagesCommitted;
    ULONG StackPagesCommitted;
    ULONG ImagePagesCommitted;
} MM_STATISTICS, *PMM_STATISTICS;

XBAPI NTSTATUS NTAPI NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits, PSIZE_T RegionSize, ULONG AllocationType, ULONG Protect);
XBAPI NTSTATUS NTAPI NtFreeVirtualMemory(PVOID *BaseAddress, PSIZE_T RegionSize, ULONG FreeType);
XBAPI NTSTATUS NTAPI NtQueryVirtualMemory(PVOID BaseAddress, PMEMORY_BASIC_INFORMATION Info);
XBAPI NTSTATUS NTAPI NtProtectVirtualMemory(PVOID *BaseAddress, PSIZE_T RegionSize, ULONG NewProtect, PULONG OldProtect);
XBAPI NTSTATUS NTAPI MmQueryStatistics(PMM_STATISTICS Statistics);

// Game-agnostic compacted XBE page loader (zero-fragmentation dead-section reclamation; memory/virtual.c).
XBAPI NTSTATUS xk_mm_commit_image_compacted(PVOID BaseAddress, SIZE_T Size, const UCHAR *DeadPageBitmap, ULONG BitmapPages);

#ifdef __cplusplus
namespace xk::memory {
using ::xk_mm_commit_image_compacted;
extern "C" {
#endif

PVOID AllocateMappedPages(ULONG pages, ULONG pteBits, bool guardPage, ULONG usage);
NTSTATUS CommitImageMemory(PVOID *BaseAddress, PSIZE_T RegionSize);
extern volatile ULONG PoolPages, PoolLargePages, PoolBlocks;
extern volatile ULONG PteListDamaged;
extern volatile ULONG PteDoubleFrees;
extern volatile ULONG Relocations;
extern volatile ULONG CommitFailures;
extern volatile ULONG RamProbe;
extern volatile ULONG GpuSizeBefore, GpuSizeAfter;

#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

// The reference's free-page region (MmGlobalData->RetailPfnRegion, memory/init.cpp): per-colour list heads, then the page count.
#define MM_COLORS 32U
typedef struct _MMPFNFREE {
    USHORT PackedPfnFlink, PackedPfnBlink;
} MMPFNFREE;
typedef struct _MMPFNREGION {
    MMPFNFREE FreePagesByColor[MM_COLORS];
    ULONG AvailablePages;
} MMPFNREGION;
#ifdef __cplusplus
namespace xk::memory {
extern "C" {
#endif
extern MMPFNREGION RetailPfnRegion;
#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

// A range of system PTEs and its free runs (memory/init.cpp, MmGlobalData->SystemPteRange).
typedef struct _MMPTERANGE {
    ULONG Head; // as a run's first PTE: the first free run
    ULONG *FirstCommittedPte, *LastCommittedPte, *LastPte;
    ULONG *AvailablePages;
    ULONG (*AllocatePageTable)(ULONG usage, ULONG *ownerPte, bool zero);
} MMPTERANGE;
#ifdef __cplusplus
namespace xk::memory {
extern "C" {
#endif
extern MMPTERANGE SystemPteRange;
#ifdef __cplusplus
} // extern "C"
} // namespace xk::memory
#endif

