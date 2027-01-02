// SPDX-License-Identifier: GPL-2.0-only
// HDDFS, the hard disk's file system driver (src/filesystems/hddfs/; the files named below are there): one driver for FATX volumes (spec/stock/04 §6,
// spec/stock/04b) and the folder partitions of an exFAT disk (spec/oxos_internal/07_exfat_driver.md). Titles see every volume as "FATX".
//
// Names say which format code serves: HDDFS for what both share (HDDFSLookup, HDDFS_VOLUME; dispatch.c, volume.c, open_files.c), FATX for FATX only
// (FATXLookup, *_fatx.c), EXFAT for exFAT only (EXFATWalk, EXFATFlags, *_exfat.c). The format names are in capitals so they cannot be read as the NT
// executive's Ex prefix (ExAllocatePoolWithTag).
#pragma once
#include <filesystems/filesystems.h>
#include <storage/storage.h>
#include <runtime/runtime.h>

// --- FATX's on-disk format. Its name limits apply on exFAT volumes too: titles expect them.

#define FATX_SIGNATURE ((ULONG)0x58544146) // "FATX"
#define FATX_MAX_NAME 42U
#define FATX_MAX_PATH 250U // FATX's own limits: exFAT volumes have exFAT's (HDDFS_MAX_NAME, no path limit)
#define FATX_DIRENT_NEVER_USED ((UCHAR)0x00)
#define FATX_DIRENT_NEVER_USED2 ((UCHAR)0xFF)
#define FATX_DIRENT_DELETED ((UCHAR)0xE5)

typedef struct _FATX_DIRENT {
    UCHAR FileNameLength;
    UCHAR FileAttributes;
    CHAR FileName[FATX_MAX_NAME];
    ULONG FirstCluster;
    ULONG FileSize;
    ULONG CreationTime;
    ULONG LastWriteTime;
    ULONG LastAccessTime;
} FATX_DIRENT;
XK_SIZE(FATX_DIRENT, 64);

// --- Shared by both formats

// FAT entry values (the same on FATX32 and exFAT) and the block size of the cache.
#define HDDFS_CLUSTER_FREE ((ULONG)0)
#define HDDFS_CLUSTER_LAST ((ULONG)0xFFFFFFFF)
#define HDDFS_CLUSTER_BAD ((ULONG)0xFFFFFFF7)
#define HDDFS_BLOCK_SIZE ((ULONG)0x1000)

// The results of a create (NT's values; the file attributes are in io/io.h).
#define FILE_SUPERSEDED ((ULONG)0)
#define FILE_OPENED ((ULONG)1)
#define FILE_CREATED ((ULONG)2)
#define FILE_OVERWRITTEN ((ULONG)3)

// EXFATFlags: the file's clusters are consecutive; its FAT entries are not used.
#define EXFAT_NOFATCHAIN ((UCHAR)0x01)

// The longest name: exFAT's (FATX's is FATX_MAX_NAME).
#define HDDFS_MAX_NAME 255U

// A directory entry as the layers exchange it: the fields both formats have, what an exFAT entry set adds, and a name as long as exFAT's (last, so the other
// fields stay at short offsets).
typedef struct _HDDFS_ENTRY {
    UCHAR FileNameLength;
    UCHAR FileAttributes;
    ULONG FirstCluster;
    ULONG FileSize;
    ULONG CreationTime;
    ULONG LastWriteTime;
    ULONG LastAccessTime;
    UCHAR EXFATFlags;         // EXFAT_NOFATCHAIN
    UCHAR EXFATEntries;       // entries in the set (file, stream, names)
    ULONG EXFATAllocClusters; // clusters allocated (DataLength rounded up)
    ULONG EXFATDirLength;     // directories: DataLength
    ULONG FileSizeHigh;       // exFAT files of 4 GB or more: the size's high dword
    CHAR FileName[HDDFS_MAX_NAME];
} HDDFS_ENTRY;

#define FCB_DIRECTORY ((ULONG)0x02)
#define FCB_DELETE_PENDING ((ULONG)0x10)
#define FCB_ROOT ((ULONG)0x20)
#define FCB_VOLUME ((ULONG)0x40)
#define FCB_DIRENT_DIRTY ((ULONG)0x80)
#define FCB_EXFAT_DISK_ROOT ((ULONG)0x100) // the exFAT root directory: no length, its FAT chain ends it
#define FCB_GROW_PENDING ((ULONG)0x200)    // #790 probe 17: FileSize is ahead of the entry on the disk (PublishedSize); see HDDFSGrowDefer

struct _HDDFS_VOLUME;
typedef struct _HDDFS_VOLUME HDDFS_VOLUME;
struct _EXFAT_DISK;
typedef struct _EXFAT_DISK EXFAT_DISK;

typedef struct _HDDFS_FCB {
    LIST_ENTRY SiblingLink;
    LIST_ENTRY ChildList;
    struct _HDDFS_FCB *Parent;
    ULONG Flags;
    LONG ReferenceCount; // file objects not yet closed, plus open children
    // Titles' XGetFilePhysicalSortKey reads the first cluster at FsContext + 0x1C on a "FATX" volume (and returns 0 when bit 0 of the first byte is set:
    // SiblingLink is a pointer, so it never is). spec/oxos_internal/25.
    ULONG FirstCluster;
    LONG CleanupCount; // file objects not yet cleaned up
    SHARE_ACCESS ShareAccess;
    UCHAR Attributes;
    UCHAR NameLength;
    ULONG FileSize;
    ULONG DirentIndex;                   // position of the entry in the parent directory
    ULONG CreationTime, LastWriteTime, LastAccessTime;
    ULONG HintClusterIndex, HintCluster; // last chain position looked up
    UCHAR EXFATFlags, EXFATEntries;      // exFAT (HDDFS_ENTRY)
    ULONG EXFATAllocClusters, EXFATDirLength;
    ULONG FileSizeHigh;                  // exFAT: files of 4 GB or more (FATX sizes are 32-bit)
    // #790 probe 17, a growing file on the game's FATX partition: the size and first cluster the entry on the disk holds (what a power cut leaves); the file's
    // FileSize runs ahead of it while FCB_GROW_PENDING is set, and the file is on HDDFSGrowList from GrowSince (milliseconds, HDDFSNowMs) until it is published.
    ULONG PublishedSize, GrowSince;
    HDDFS_VOLUME *GrowVolume;
    LIST_ENTRY GrowLink;
    CHAR Name[HDDFS_MAX_NAME];           // last: the other fields stay at short offsets
} HDDFS_FCB;

XK_OFFSET(HDDFS_FCB, FirstCluster, 0x1C);

static inline ULONGLONG HDDFSFileSize64(const HDDFS_FCB *f) {
    return (ULONGLONG)f->FileSizeHigh << 32 | f->FileSize;
}

// Per file object (FsContext2): directory enumeration state.
typedef struct _HDDFS_CCB {
    ULONG NextIndex;
    BOOLEAN HaveMask;
    USHORT MaskLength;
    CHAR Mask[HDDFS_MAX_NAME + 2];
} HDDFS_CCB;

typedef struct _HDDFS_ALLOC {
    ULONG FreeClusters;
    ULONG AllocationHint;
} HDDFS_ALLOC;

// A format's directory operations (directory_fatx.c, directory_exfat.c), chosen when the volume is mounted.
typedef struct _HDDFS_FORMAT {
    NTSTATUS (*Lookup)(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, HDDFS_ENTRY *Found, ULONG *Index);
    NTSTATUS (*ReadEntry)(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG Index, HDDFS_ENTRY *Entry);
    NTSTATUS (*NextEntry)(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG *Index, HDDFS_ENTRY *Entry);
    NTSTATUS (*InitDirectory)(HDDFS_VOLUME *v, ULONG *First);
    NTSTATUS (*RemoveDirent)(HDDFS_VOLUME *v, HDDFS_FCB *f);
    NTSTATUS (*CreateDirent)(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, UCHAR Attributes, ULONG FirstCluster, ULONG *Index);
    NTSTATUS (*FlushFcb)(HDDFS_VOLUME *v, HDDFS_FCB *f);
    NTSTATUS (*DeleteDirent)(HDDFS_VOLUME *v, HDDFS_FCB *f);
    NTSTATUS (*IsDirectoryEmpty)(HDDFS_VOLUME *v, HDDFS_FCB *dir);
} HDDFS_FORMAT;

struct _HDDFS_VOLUME {
    PDEVICE_OBJECT TargetDevice; // where the blocks are (exFAT: the exFAT partition)
    PDEVICE_OBJECT MountTarget;  // the device mounted (FATX: TargetDevice; exFAT: the folder partition)
    BOOLEAN IsEXFAT;
    const HDDFS_FORMAT *Format;  // its directory operations
    ULONG FirstClusterNumber;    // 1 (FATX) or 2 (exFAT)
    HDDFS_ALLOC *Alloc;          // FATX: OwnAlloc; exFAT: shared by the disk's folder partitions
    HDDFS_ALLOC OwnAlloc;
    EXFAT_DISK *EXFATDisk;
    ULONG PartitionNumber;       // exFAT: the folder partition's number
    ULONG UsedClusters;          // exFAT X/Y/Z: clusters in the folder (their size is fixed at 750 MB)
    ULONG OwnClusters;           // exFAT X/Y/Z: of those, the folder's own directory clusters (at the last count)
    LONGLONG ReportedLength;     // exFAT: the folder partition's reported length
    LONGLONG PartitionLength;
    ULONG SectorSize;
    UCHAR ClusterShift;
    UCHAR FatEntryShift;    // 1 = FATX16, 2 = FATX32
    BOOLEAN Dismounted;
    ULONG BytesPerCluster;
    ULONG NumberOfClusters; // data clusters are numbered FirstClusterNumber..FirstClusterNumber+NumberOfClusters-1
    ULONG FatByteOffset;
    LONGLONG DataByteOffset;
    ULONG SerialNumber;
    HDDFS_FCB RootFcb;
    HDDFS_FCB VolumeFcb;              // opens of the volume itself
    FSCACHE_EXTENSION CacheExtension; // a FATX partition's key in the file system cache
    // The key its blocks are cached under: &CacheExtension on FATX; on exFAT one key for the whole disk, shared by every folder volume (C:, E:, X:, ...), so a
    // block (the allocation bitmap, the FAT) has one cached copy. With a key each, a folder volume wrote back its stale copy of a bitmap sector over another's
    // change.
    FSCACHE_EXTENSION *Cache;
};

// The exFAT disk all folder volumes share (volume_exfat.c).
struct _EXFAT_DISK {
    BOOLEAN Mounted;
    UCHAR ClusterShift;
    ULONG BytesPerCluster, ClusterCount, FatByteOffset, Serial;
    LONGLONG HeapByteOffset, BitmapByteOffset;
    HDDFS_ALLOC Alloc;
    USHORT Upcase[256];
    HDDFS_FCB Root; // the volume's root directory (it has no entry set)
};

// Directory entry types and an entry set as read from the disk.
#define EXFAT_ENTRY_END ((UCHAR)0x00)
#define EXFAT_ENTRY_BITMAP ((UCHAR)0x81)
#define EXFAT_ENTRY_UPCASE ((UCHAR)0x82)
#define EXFAT_ENTRY_FILE ((UCHAR)0x85)
#define EXFAT_ENTRY_STREAM ((UCHAR)0xC0)
#define EXFAT_ENTRY_NAME ((UCHAR)0xC1)
#define EXFAT_MAX_SET 19U // file + stream + 17 name entries (255 characters)

typedef struct _EXFAT_SET {
    UCHAR e[EXFAT_MAX_SET][32];
    ULONG Count;
} EXFAT_SET;

#define HDDFS_GROW_BYTES ((ULONG)1)
#define HDDFS_GROW_TIME ((ULONG)2)
#define HDDFS_GROW_FLUSH ((ULONG)3)

#ifndef H720_FLUSH
#define H720_FLUSH H720_PROBE1
#endif

#ifdef __cplusplus
namespace xk::filesystems {
using ::FATX_DIRENT;
using ::HDDFS_ENTRY;
using ::HDDFS_VOLUME;
using ::EXFAT_DISK;
using ::HDDFS_FCB;
using ::HDDFS_CCB;
using ::HDDFS_ALLOC;
using ::HDDFS_FORMAT;
using ::EXFAT_SET;
using ::HDDFSFileSize64;
extern "C" {
#endif

// --- Volume layer (volume.c): shared by both formats. One lock serves all volumes; blocks come from the file system
// cache (filesystems/cache.c) and a block mapped while the lock is held stays usable until the lock is released.

void HDDFSForgetVolume(HDDFS_VOLUME *v);
void HDDFSAcquireVolume(HDDFS_VOLUME *v); // exclusive: every call that writes or changes what readers walk (FCB tree, directories, FAT, sizes)
void HDDFSReleaseVolume(HDDFS_VOLUME *v);
// Shared (#790, probe 17): file data reads and information queries. Any number of them hold the lock together, across the disk wait; a writer waits for them and
// they queue behind a waiting writer. A shared holder changes nothing the others look at (FCB fields it touches are the chain hint, kept as a pair at
// DISPATCH_LEVEL), and keeps at most two cache blocks mapped. HDDFSReleaseShared matches whichever of the two kinds the acquire gave.
void HDDFSAcquireShared(HDDFS_VOLUME *v);
void HDDFSReleaseShared(HDDFS_VOLUME *v);
bool HDDFSLockIsFree(void); // nobody holds or waits for the lock (the host tests check it between requests)
NTSTATUS HDDFSDeviceIo(HDDFS_VOLUME *v, UCHAR Major, LONGLONG Offset, PVOID Buffer, ULONG Length);
NTSTATUS HDDFSMapBlock(HDDFS_VOLUME *v, LONGLONG Offset, PUCHAR *Data);
NTSTATUS HDDFSWriteBlockRange(HDDFS_VOLUME *v, LONGLONG BlockOffset, ULONG Start, ULONG Length);
// A batch: block writes between the two are made once, at the end of the outermost batch. HDDFSEndBatch returns Status, or the first failed write when Status
// is a success. The lock is held throughout.
void HDDFSBeginBatch(void);
NTSTATUS HDDFSEndBatch(NTSTATUS Status);
void HDDFSInvalidateRange(HDDFS_VOLUME *v, LONGLONG Offset, ULONG Length);

#if H720_FLUSH
NTSTATUS HDDFSBarrier(HDDFS_VOLUME *v, bool Force
#ifdef __cplusplus
                      = false
#endif
);
NTSTATUS HDDFSEndCall(HDDFS_VOLUME *v, NTSTATUS Status);
bool HDDFSIsGamePartition(HDDFS_VOLUME *v); // a FATX volume of the game's partition that is not X, Y or Z
#else
static inline NTSTATUS HDDFSBarrier(HDDFS_VOLUME *v, bool Force
#ifdef __cplusplus
                                    = false
#endif
) {
    (void)v;
    (void)Force;
    return STATUS_SUCCESS;
}
static inline NTSTATUS HDDFSEndCall(HDDFS_VOLUME *v, NTSTATUS Status) {
    (void)v;
    return Status;
}
static inline bool HDDFSIsGamePartition(HDDFS_VOLUME *v) {
    (void)v;
    return false;
}
#endif

// #790 probe 17: growing files on the game's FATX partition (volume.c).
bool HDDFSGrowOn(HDDFS_VOLUME *v);
void HDDFSGrowDefer(HDDFS_VOLUME *v, HDDFS_FCB *f);
void HDDFSGrowPublished(HDDFS_FCB *f);
void HDDFSGrowForget(HDDFS_FCB *f);
NTSTATUS HDDFSGrowPublish(HDDFS_VOLUME *v, HDDFS_FCB *f, ULONG Why);
NTSTATUS HDDFSGrowAfterWrite(HDDFS_VOLUME *v, HDDFS_FCB *f);
void HDDFSGrowSweep(bool All
#ifdef __cplusplus
                    = false
#endif
);
void HDDFSGrowPublishVolume(HDDFS_VOLUME *v);
bool HDDFSGrowHasPending(void);
void HDDFSPublishPending(bool All);

// Clusters: the FAT, allocation and the chain of a file.
NTSTATUS HDDFSGetFatEntry(HDDFS_VOLUME *v, ULONG Cluster, ULONG *Value);
NTSTATUS HDDFSSetFatEntry(HDDFS_VOLUME *v, ULONG Cluster, ULONG Value);
NTSTATUS HDDFSAllocateClusters(HDDFS_VOLUME *v, ULONG PreviousLast, ULONG Count, ULONG *First, bool SameSectorLink
#ifdef __cplusplus
                               = false
#endif
);
NTSTATUS HDDFSFreeChain(HDDFS_VOLUME *v, ULONG First, ULONG Limit
#ifdef __cplusplus
                        = ~0u
#endif
);
NTSTATUS HDDFSFileChain(HDDFS_VOLUME *v, HDDFS_FCB *f, ULONG *Count, ULONG *Last);
NTSTATUS HDDFSClusterAtIndex(HDDFS_VOLUME *v, HDDFS_FCB *f, ULONG Index, ULONG *Cluster);
NTSTATUS HDDFSChainLength(HDDFS_VOLUME *v, ULONG First, ULONG *Count, ULONG *Last);
NTSTATUS HDDFSNextCluster(HDDFS_VOLUME *v, HDDFS_FCB *f, ULONG Cluster, ULONG *Next);
LONGLONG HDDFSClusterOffset(HDDFS_VOLUME *v, ULONG Cluster);
bool HDDFSIsValidCluster(HDDFS_VOLUME *v, ULONG Cluster);
void HDDFSVolumeSize(HDDFS_VOLUME *v, ULONG *Total, ULONG *Free, ULONG *SectorsPerUnit);
NTSTATUS HDDFSSetFileSize(HDDFS_VOLUME *v, HDDFS_FCB *f, ULONGLONG NewSize, bool LeaveSize
#ifdef __cplusplus
                          = false
#endif
);

// Names (FATX's rules, on both formats) and timestamps (FATX's format in the FCB).
bool HDDFSIsValidName(const HDDFS_VOLUME *v, const OBJECT_STRING *Name);
bool HDDFSNameEqual(const CHAR *a, ULONG alen, const CHAR *b, ULONG blen);
bool HDDFSWildcardMatch(const CHAR *mask, ULONG mlen, const CHAR *name, ULONG nlen);
ULONG HDDFSCurrentTimestamp(void);
void HDDFSTimestampToTime(ULONG Stamp, PLARGE_INTEGER Time);
ULONG HDDFSTimeToTimestamp(const LARGE_INTEGER *Time);

// --- Open files (open_files.c): the FCB tree.

HDDFS_FCB *HDDFSFindOpenFcb(HDDFS_FCB *dir, const CHAR *Name, ULONG Length);
HDDFS_FCB *HDDFSCreateFcb(HDDFS_FCB *Parent, const HDDFS_ENTRY *e, ULONG Index);
void HDDFSDereferenceFcb(HDDFS_FCB *f);

// --- FATX: its directory entries (directory_fatx.c) and its mount (volume_fatx.c).

NTSTATUS FATXLookup(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, HDDFS_ENTRY *Found, ULONG *Index);
NTSTATUS FATXReadEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG Index, HDDFS_ENTRY *Entry);
NTSTATUS FATXNextEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG *Index, HDDFS_ENTRY *Entry);
NTSTATUS FATXInitDirectory(HDDFS_VOLUME *v, ULONG *First);
NTSTATUS FATXRemoveDirent(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS FATXCreateDirent(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, UCHAR Attributes, ULONG FirstCluster, ULONG *Index);
NTSTATUS FATXFlushFcb(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS FATXDeleteDirent(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS FATXIsDirectoryEmpty(HDDFS_VOLUME *v, HDDFS_FCB *dir);
NTSTATUS FATXMountVolume(PDEVICE_OBJECT TargetDevice);
extern const HDDFS_FORMAT FATXFormat;

// --- exFAT (spec/oxos_internal/07_exfat_driver.md): its entry sets and folder walks (directory_exfat.c), its
// allocation bitmap, folder partitions and mount (volume_exfat.c).

extern EXFAT_DISK *EXFATDisk; // from the first exFAT mount (volume_exfat.c)

NTSTATUS EXFATLookup(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, HDDFS_ENTRY *Found, ULONG *Index);
NTSTATUS EXFATReadEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG Index, HDDFS_ENTRY *Entry);
NTSTATUS EXFATNextEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG *Index, HDDFS_ENTRY *Entry);
NTSTATUS EXFATInitDirectory(HDDFS_VOLUME *v, ULONG *First);
NTSTATUS EXFATRemoveDirent(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS EXFATCreateDirent(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, UCHAR Attributes, ULONG FirstCluster, ULONG *Index);
NTSTATUS EXFATFlushFcb(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS EXFATDeleteDirent(HDDFS_VOLUME *v, HDDFS_FCB *f);
NTSTATUS EXFATIsDirectoryEmpty(HDDFS_VOLUME *v, HDDFS_FCB *dir);
NTSTATUS EXFATMakeChain(HDDFS_VOLUME *v, HDDFS_FCB *f);
bool EXFATClusterFree(HDDFS_VOLUME *v, ULONG Cluster, NTSTATUS *Status);
bool EXFATMayAllocate(HDDFS_VOLUME *v, ULONG Count);
NTSTATUS EXFATMarkCluster(HDDFS_VOLUME *v, ULONG Cluster, bool Used);
NTSTATUS EXFATVolumeTransfer(HDDFS_VOLUME *v, PIRP Irp);
void EXFATVolumeSize(HDDFS_VOLUME *v, ULONG *Total, ULONG *Free, ULONG *SectorsPerUnit);
NTSTATUS EXFATMountVolume(PDEVICE_OBJECT Target, PCSZ Folder);
extern const HDDFS_FORMAT EXFATFormat;

// Shared by the two exFAT files: directory_exfat.c's slots and folder walks, volume_exfat.c's cluster helpers.
NTSTATUS EXFATMapSlot(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG Slot, PUCHAR *Entry, LONGLONG *Block);
bool EXFATIsCacheFolder(HDDFS_VOLUME *v); // X:, Y: or Z:
#if XK_BOOT_SELFTEST
void EXFATForgetCachePartitions(void);
#endif
NTSTATUS EXFATWalk(HDDFS_VOLUME *v, HDDFS_FCB *dir, bool Delete, ULONG Depth, ULONG *Used);
NTSTATUS EXFATCountFolder(HDDFS_VOLUME *v);
NTSTATUS EXFATZeroCluster(HDDFS_VOLUME *v, ULONG Cluster);
NTSTATUS EXFATFreeFile(HDDFS_VOLUME *v, HDDFS_FCB *f);

// --- Requests (dispatch.c): the driver every volume of either format belongs to.

extern DRIVER_OBJECT HDDFSDriverObject;

#ifdef __cplusplus
} // extern "C"
#endif

// --- Directory layer inline dispatch wrappers

static inline NTSTATUS HDDFSLookup(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, HDDFS_ENTRY *Found, ULONG *Index) {
    return v->Format->Lookup(v, dir, Name, Found, Index);
}

static inline NTSTATUS HDDFSReadEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG Index, HDDFS_ENTRY *Entry) {
    return v->Format->ReadEntry(v, dir, Index, Entry);
}

static inline NTSTATUS HDDFSNextEntry(HDDFS_VOLUME *v, HDDFS_FCB *dir, ULONG *Index, HDDFS_ENTRY *Entry) {
    return v->Format->NextEntry(v, dir, Index, Entry);
}

static inline NTSTATUS HDDFSInitDirectory(HDDFS_VOLUME *v, ULONG *First) {
    return v->Format->InitDirectory(v, First);
}

static inline NTSTATUS HDDFSRemoveDirent(HDDFS_VOLUME *v, HDDFS_FCB *f) {
    return v->Format->RemoveDirent(v, f);
}

static inline NTSTATUS HDDFSCreateDirent(HDDFS_VOLUME *v, HDDFS_FCB *dir, const OBJECT_STRING *Name, UCHAR Attributes, ULONG FirstCluster, ULONG *Index) {
    return v->Format->CreateDirent(v, dir, Name, Attributes, FirstCluster, Index);
}

static inline NTSTATUS HDDFSFlushFcb(HDDFS_VOLUME *v, HDDFS_FCB *f) {
    if (f->Flags & FCB_GROW_PENDING) {
        NTSTATUS barrier = HDDFSBarrier(v, true);
        if (!NT_SUCCESS(barrier))
            return barrier;
    }
    NTSTATUS status = v->Format->FlushFcb(v, f);
    if (NT_SUCCESS(status))
        HDDFSGrowPublished(f);
    return status;
}

static inline NTSTATUS HDDFSDeleteDirent(HDDFS_VOLUME *v, HDDFS_FCB *f) {
    return v->Format->DeleteDirent(v, f);
}

static inline NTSTATUS HDDFSIsDirectoryEmpty(HDDFS_VOLUME *v, HDDFS_FCB *dir) {
    return v->Format->IsDirectoryEmpty(v, dir);
}

static inline HDDFS_VOLUME *HDDFSVolume(PDEVICE_OBJECT dev) {
    return (HDDFS_VOLUME *)dev->DeviceExtension;
}

#ifdef __cplusplus
} // namespace xk::filesystems
#endif
