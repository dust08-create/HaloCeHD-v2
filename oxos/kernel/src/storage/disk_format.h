// Formatting the hard disk (spec/oxos_internal/30_disk_format.md), shared by its two halves: the partition table and the disk-level jobs
// (storage/disk_format.cpp: GPT, deleting all partitions, recognising a blank disk) and the exFAT volume (filesystems/hddfs/format_exfat.cpp). Neither touches
// the hardware: every sector goes through the caller's DISK_FORMAT_IO (the kernel: the whole-disk device, storage/disk_layout.cpp; the unit tests: an image
// file).
#pragma once
#include <runtime/types.h>

// The disk, in 512-byte sectors.
typedef struct _DISK_FORMAT_IO {
    PVOID Context;
    NTSTATUS (*Write)(PVOID Context, ULONGLONG Lba, const void *Data, ULONG Count);
    NTSTATUS (*Read)(PVOID Context, ULONGLONG Lba, void *Data, ULONG Count);
} DISK_FORMAT_IO;

// The scratch buffer every function below needs (bytes).
#define DISK_FORMAT_SCRATCH ((ULONG)0x10000)

// One file placed on the new volume: Path is relative to the volume's root, its parts separated by '\\', each at most DISK_FORMAT_NAME characters of printable
// ASCII ("E\\ftp\\ftp.xbe"); the folders on the way are created.
#define DISK_FORMAT_NAME ((ULONG)60)
typedef struct _DISK_FORMAT_FILE {
    const char *Path;
    const UCHAR *Data;
    ULONG Length;
} DISK_FORMAT_FILE;

typedef struct _DISK_FORMAT_RESULT {
    ULONGLONG PartitionStart, PartitionSectors; // the exFAT partition (disk sectors)
    ULONG ClusterShift, ClusterCount;
} DISK_FORMAT_RESULT;

// The partition's first sector: 1 MiB in, after OXOS's reserved-area copy (sectors 1024-2047).
#define DISK_FORMAT_PARTITION_START ((ULONGLONG)2048)

// The blank-disk marker's sector (DeleteAllPartitions): one the blank check does not read and the format zeroes.
#define DISK_FORMAT_MARKER ((ULONGLONG)1023)
// The countdown for a blank disk without a marker and for a foreign disk (not FATX, not exFAT), in seconds: release builds, development builds (made without
// VERSION=); and the longest a marker may ask for.
#define DISK_FORMAT_COUNTDOWN ((ULONG)30)
#define DISK_FORMAT_DEV_COUNTDOWN ((ULONG)5)
#define DISK_FORMAT_MAX_COUNTDOWN ((ULONG)600)
// DescribeDisk's flags: a PC partition table, a file system on the whole disk.
#define DISK_FORMAT_PC_TABLE ((ULONG)1)
#define DISK_FORMAT_WHOLE_DISK_FS ((ULONG)2)

// Little-endian stores into on-disk structures.
static inline void StoreLittleEndian16(PUCHAR p, USHORT v) {
    p[0] = (UCHAR)v;
    p[1] = (UCHAR)(v >> 8);
}

static inline void StoreLittleEndian32(PUCHAR p, ULONG v) {
    StoreLittleEndian16(p, (USHORT)v);
    StoreLittleEndian16(p + 2, (USHORT)(v >> 16));
}

static inline void StoreLittleEndian64(PUCHAR p, ULONGLONG v) {
    StoreLittleEndian32(p, (ULONG)v);
    StoreLittleEndian32(p + 4, (ULONG)(v >> 32));
}

#ifdef __cplusplus
namespace xk::storage {
using ::StoreLittleEndian16;
using ::StoreLittleEndian32;
using ::StoreLittleEndian64;
extern "C" {
#endif

// --- storage/disk_format.cpp

NTSTATUS FormatDiskEXFAT(ULONGLONG DiskSectors, ULONG Serial, ULONG Timestamp, const DISK_FORMAT_FILE *File, const DISK_FORMAT_IO *Io, PUCHAR Scratch,
                         DISK_FORMAT_RESULT *Result);
NTSTATUS DeleteAllPartitions(ULONGLONG DiskSectors, const ULONGLONG *Extra, ULONG ExtraCount, ULONG CountdownSeconds, const DISK_FORMAT_IO *Io, PUCHAR Scratch);
ULONG BlankDiskCountdown(const DISK_FORMAT_IO *Io, PUCHAR Scratch, ULONG Default);
ULONG DescribeDisk(ULONGLONG DiskSectors, const DISK_FORMAT_IO *Io, PUCHAR Scratch, char *Out, ULONG Size);
bool IsDiskBlank(ULONGLONG DiskSectors, const DISK_FORMAT_IO *Io, PUCHAR Scratch);
NTSTATUS WriteZeroSectors(const DISK_FORMAT_IO *Io, PUCHAR Scratch, ULONGLONG Lba, ULONGLONG Count);
ULONG Crc32(const UCHAR *Data, ULONG Length);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::storage
#endif
