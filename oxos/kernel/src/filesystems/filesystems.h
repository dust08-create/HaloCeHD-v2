// File systems: their mount routines and the cache they share (spec/stock/16 §Fsc).
#pragma once
#include <io/io.h>

// What the cache needs to know about a volume's device (the reference's layout: device, length, sector size).
typedef struct _FSCACHE_EXTENSION {
    PDEVICE_OBJECT TargetDeviceObject;
    LARGE_INTEGER PartitionLength;
    ULONG SectorSize;
} FSCACHE_EXTENSION;

// The cache size (titles' exports).
XBAPI ULONG NTAPI FscGetCacheSize(void);
XBAPI NTSTATUS NTAPI FscSetCacheSize(ULONG NumberOfCachePages);

// The cache partitions' formats from C:\OXOS\cache\oxos_cache_partitions.cache, on an exFAT disk (filesystems/hddfs/volume_exfat.cpp): at a cold boot,
// boot-only.
void ReadCachePartitions(void);

void InitCache(void);
void HDDFSPublishAll(ULONG WaitMs);      // shutdown: publish every growing file's size (hddfs/volume.cpp, #790)
void HDDFSLimitShared(ULONG CachePages);
void HDDFSShrinkBegin(void);             // before the cache shrinks: the file system's lock exclusive, so no reader holds a block and waits for a second
void HDDFSShrinkEnd(ULONG CachePages);   // after it: the readers' limit follows the new size, then the lock is released
// Map the block holding `offset` (read from the device if not cached); *buffer points at `offset` itself. Every map is matched by UnmapCacheBuffer,
// WriteCacheBuffer or DiscardCacheBuffer.
NTSTATUS MapCacheBuffer(FSCACHE_EXTENSION *ext, LONGLONG offset, BOOLEAN writable, PVOID *buffer);
NTSTATUS MapEmptyCacheBuffer(FSCACHE_EXTENSION *ext, LONGLONG offset, PVOID *buffer);
void UnmapCacheBuffer(PVOID buffer);
void DiscardCacheBuffer(PVOID buffer);
NTSTATUS WriteCacheBuffer(FSCACHE_EXTENSION *ext, LONGLONG offset, ULONG length, PVOID buffer);
void InvalidateCacheDevice(FSCACHE_EXTENSION *ext);
void InvalidateCacheRange(FSCACHE_EXTENSION *ext, LONGLONG offset, ULONG length);
// The PTE that maps cache element ElementIndex (the page accounting in memory/init.cpp).
ULONG *CachePte(ULONG ElementIndex);
NTSTATUS CachedRead(FSCACHE_EXTENSION *ext, UCHAR fileFlags, LONGLONG offset, ULONG length, PVOID buffer, bool toEnd);

// Mounting (filesystems/mount.cpp): the routines the I/O manager tries for a disk and for a CD-ROM, registered at start-up.
void InitFileSystems(void);

// The file systems' set-up and mount routines (filesystems/hddfs/volume.c, filesystems/raw.c, xdvdfs.c).
void HDDFSInitialize(void);
NTSTATUS RawMountVolume(PDEVICE_OBJECT TargetDevice);
NTSTATUS XdvdfsMountVolume(PDEVICE_OBJECT TargetDevice);

// The title's D: folder on the hard disk (filesystems/hddfs/dispatch.cpp, spec/oxos_internal/25 §2): remembered before the title starts, so that D: reports a
// DVD's 2048-byte sectors.
void HDDFSRememberTitleFolder(void);
// The title deleted \??\D: (to link it elsewhere): the folder reports the disk's own sector size again.
void HDDFSForgetTitleFolder(void);
// Export 415, oxos_file_sectors (spec/oxos_internal/53 §8.2): an open file's runs of absolute sectors on the hard disk (OXOS_SECTOR_RUN, oxos_sdk.h).
NTSTATUS GetFileSectors(HANDLE File, OXOS_SECTOR_RUN *Runs, ULONG MaxRuns, ULONG *Count);
// [storage] show_exfat_as_fatx = yes (read at a cold boot): an exFAT volume names its file system "FATX", not "exFAT" (spec/oxos_internal/05 §3.1).
extern XK_PERSIST bool ExfatShownAsFatx;

