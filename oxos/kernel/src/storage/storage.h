// Storage: what sits on the IDE drives (hardware/ide/): the hard disk's layout and partitions (disk_layout.cpp, spec/evox/03, spec/oxos_internal/45,
// spec/oxos_internal/05), formatting it (disk_format.cpp) and virtual discs (virtual_disc.cpp, spec/oxos_internal/16).
#pragma once
#include <io/io.h>
#include <hardware/ide/ide.h>

// FATX disk partitions 1-14 (sectors): the retail five, the automatic F: and G: of a larger disk, or the disk's own PARTINFO table (oz_paulb's, spec/evox/03;
// spec/oxos_internal/45 §5). Index = partition number.
typedef struct _IDE_PARTITION {
    ULONGLONG Start, Length;
} IDE_PARTITION;

// The layout (disk_layout.c): the partitions the disk devices are created over (spec/oxos_internal/45 §5).
extern IDE_PARTITION DiskPartitions[15];
void InitDiskLayout(void); // disk start-up: the whole-disk device the layout is read through
void DetectDiskLayout(void);
// Reads whole-disk sectors; a failed read is tried twice more (10 ms apart).
NTSTATUS ReadDiskSectors(ULONGLONG Lba, PVOID Buffer, ULONG Length);

// exFAT layout (spec/oxos_internal/05_exfat_storage_spec.md): set before the first partition lookup.
extern BOOLEAN DiskHasEXFATLayout;
extern PDEVICE_OBJECT EXFATVolumeDevice; // the exFAT partition, from the 4 KB disk boundary at or before its start
extern ULONG EXFATVolumeBias;             // bytes from EXFATVolumeDevice's start to the exFAT volume's (0 when the partition starts on a 4 KB boundary)
extern BOOLEAN DiskHasForeignLayout; // a PC partition table without a usable exFAT volume: no partitions, no writes

// The virtual disc driver's hooks in the DVD driver (virtual_disc.cpp), and its restart: the disc images mounted before a quick reboot are mounted again (the
// title launcher calls it).
bool ServeVirtualDvd(PIRP Irp, NTSTATUS *Status);
bool IsDvdImageMounted(void);
void RestoreVirtualDiscMounts(void);
void UnmountVirtualDiscs(void);
bool HasVirtualDiscFromLastTitle(void);
void ForgetVirtualDiscMounters(void);
void InitVirtualDiscs(void); // start-up: the virtual disc control device (the IDE start-up calls it)
ULONG CopyVirtualDiscMounts(void *Out, ULONG Size);
void RestoreVirtualDiscMountsFrom(const void *In, ULONG Size);

