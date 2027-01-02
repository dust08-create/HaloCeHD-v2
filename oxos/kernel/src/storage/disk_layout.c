// SPDX-License-Identifier: GPL-2.0-only
// The hard disk's layout (spec/evox/03, spec/oxos_internal/05_exfat_storage_spec.md, spec/oxos_internal/45): retail FATX partitions (the fixed table, the
// automatic F:/G: of a larger disk or a PARTINFO table, both from Paul Bartholomew's (oz_paulb) LBA48 patch, 2003, GPL), or an exFAT volume (GPT, MBR or the
// whole disk). Read once, at the first open of a partition or the power-cycle count.
#include <storage/storage.h>
#include <diagnostics/diagnostics.h>
#include <diagnostics/kprof.h>
#include <runtime/runtime.h>
#include <hardware/ide/ide.h>
#include <hardware/ide/host_proof.h>
#include <filesystems/filesystems.h>
#include <io/io.h>
#include <memory/memory.h>
#include <objects/objects.h>
#include <core/core.h>

// The whole disk without remapping (not named): the layout is read through it. DiskLayoutKnown is set under DiskLayoutLock.
static PDEVICE_OBJECT DiskPhysical;
static KEVENT DiskLayoutLock;
static volatile LONG DiskLayoutKnown;

// Partition table and layout flags survive quick reboots in XK_PERSIST so cold-boot partition discovery
// (GPT/MBR/PARTINFO/HostAdoptLayout) lives completely in boot-only .xkb and is freed before title entry.
XK_PERSIST IDE_PARTITION DiskPartitions[15];
XK_PERSIST BOOLEAN DiskHasEXFATLayout;
PDEVICE_OBJECT EXFATVolumeDevice; // the exFAT partition (not named), from the 4 KB disk boundary at or before its start
XK_PERSIST ULONG EXFATVolumeBias; // bytes from the device's start to the volume's: the file system's 4 KB blocks then fall on the disk's
XK_PERSIST BOOLEAN DiskHasForeignLayout;
static XK_PERSIST BOOLEAN DiskLayoutCached;
static XK_PERSIST LONGLONG EXFATVolumeStart, EXFATVolumeLength;

void InitDiskLayout(void) {
    if (!KiQuickRebootFlag)
        DiskLayoutCached = FALSE;
    CreateDiskDevice(0x81, 0, (LONGLONG)DiskLengthInSectors << 9, &DiskPhysical, IDE_KIND_PHYSICAL);
    KeInitializeEvent(&DiskLayoutLock, SynchronizationEvent, TRUE);
}

// Layout reads: a failed read is tried twice more (10 ms apart), so one bad read at power-on cannot change the layout.
NTSTATUS ReadDiskSectors(ULONGLONG Lba, PVOID Buffer, ULONG Length) {
    KPROF_ENTER(KPROF_SLOT_IDE_READ_SEC);
    LARGE_INTEGER o;
    NTSTATUS status = STATUS_SUCCESS;
    for (ULONG attempt = 0; attempt < 3; attempt++) {
        if (attempt) {
            XK_SERIAL("disk: layout read of sector %llu failed (%#lx), retrying\n", Lba, status);
            KeStallExecutionProcessor(10000);
        }
        o.QuadPart = (LONGLONG)(Lba << 9);
        status = IoSynchronousFsdRequest(IRP_MJ_READ, DiskPhysical, Buffer, Length, &o);
        if (NT_SUCCESS(status))
            break;
    }
    KPROF_EXIT(KPROF_SLOT_IDE_READ_SEC);
    return status;
}

// What the volumes decided at the cold boot where the disk alone leaves its FATX layout open (spec/oxos_internal/45 §9).
enum {
    DISK_F_SMALL = 1,     // F: from 24 sectors, not only above 0x200000
    DISK_F_TO_END = 2,    // F: to the disk's end (at most 0x7FFFFFFF8 sectors from sector 0), no G:
    DISK_G_TO_END = 4,    // G: to the disk's end (at most sector 0xFFFFFFFF) without the 0x74000000 cap, from 24 sectors
    DISK_NO_END_TABLE = 8 // a table 8 sectors before the end or in the last sector is a stale copy: not used
};
XK_PERSIST ULONG DiskFATXLayoutChoice;

// Cold-boot partition discovery (GPT/MBR/PARTINFO/FATX/HostAdoptLayout): runs once before FreeBootPages(),
// then lives in boot-only .xkb/.xka$y and is reclaimed before title entry.
#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

static ULONG Crc32(const UCHAR *Data, ULONG Length) {
    ULONG crc = 0xFFFFFFFF;
    while (Length--) {
        crc ^= *Data++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// The first partition holding exFAT (any type GUID: Linux tools may leave theirs) of a GPT whose header (at Lba) and entry array check out. With Lenient, an
// entry array that fails its CRC is used too. Sector holds the partition's boot sector afterwards.
static bool DiskReadGpt(ULONGLONG Lba, PUCHAR Sector, ULONGLONG *Start, ULONGLONG *Last, bool Lenient) {
    if (!NT_SUCCESS(ReadDiskSectors(Lba, Sector, 512)) || memcmp(Sector, "EFI PART", 8) != 0)
        return false;
    ULONG size = *(PULONG)(Sector + 12), crc = *(PULONG)(Sector + 16);
    if (size < 92 || size > 512)
        return false;
    *(PULONG)(Sector + 16) = 0;
    if (Crc32(Sector, size) != crc)
        return false;
    ULONGLONG entriesLba = *(ULONGLONG *)(Sector + 72);
    ULONG count = *(PULONG)(Sector + 80), entrySize = *(PULONG)(Sector + 84), entriesCrc = *(PULONG)(Sector + 88);
    if (entrySize < 128 || entrySize > 512 || count == 0 || count * entrySize > 0x10000)
        return false;
    ULONG bytes = (count * entrySize + 511) & ~511u;
    PUCHAR entries = (PUCHAR)ExAllocatePoolWithTag(bytes, 'tpgI');
    if (!entries)
        return false;
    bool found = false;
    if (NT_SUCCESS(ReadDiskSectors(entriesLba, entries, bytes)) && (Lenient || Crc32(entries, count * entrySize) == entriesCrc)) {
        for (ULONG i = 0; i < count && !found; i++) {
            PUCHAR e = entries + i * entrySize;
            *Start = *(ULONGLONG *)(e + 32);
            *Last = *(ULONGLONG *)(e + 40);
            found = *Start && *Last >= *Start && *Last < DiskLengthInSectors && NT_SUCCESS(ReadDiskSectors(*Start, Sector, 512)) &&
                    memcmp(Sector + 3, "EXFAT   ", 8) == 0;
        }
    }
    ExFreePool(entries);
    return found;
}

static ULONGLONG PlaceDefaultPartition(ULONG number, ULONGLONG start, ULONGLONG end, bool full) {
    const ULONGLONG CAP = 0x74000000, MIN = 0x200000, SMALL = 24;
    ULONGLONG length = end > start ? end - start : 0;
    if (length > CAP && !full)
        length = CAP;
    if (length > MIN || (full && length >= SMALL)) {
        DiskPartitions[number].Start = start;
        DiskPartitions[number].Length = length;
    }
    return start + length;
}

// FATX partitions without a table (oz_paulb's F:/G: split, spec/evox/03 §2; the cap and minimum as observed, spec/oxos_internal/45 §5).
static void DiskDefaultPartitions(ULONG Choice) {
    const ULONGLONG RETAIL_END = 0xEE8AB0, LBA28_END = 0x0FFFFFFF;
    DiskPartitions[1].Start = 0x55F400; // E:
    DiskPartitions[1].Length = 0x9896B0;
    DiskPartitions[2].Start = 0x465400; // C:
    DiskPartitions[2].Length = 0xFA000;
    for (ULONG i = 0; i < 3; i++) { // X:, Y:, Z:
        DiskPartitions[3 + i].Start = 0x400 + i * 0x177000;
        DiskPartitions[3 + i].Length = 0x177000;
    }
    ULONGLONG n = DiskLengthInSectors;
    if (n <= RETAIL_END)
        return;
    if (Choice & DISK_F_TO_END) {
        DiskPartitions[6].Start = RETAIL_END;
        DiskPartitions[6].Length = (n < 0x7FFFFFFF8ULL ? n : 0x7FFFFFFF8ULL) - RETAIL_END;
        return;
    }
    ULONGLONG fEnd = PlaceDefaultPartition(6, RETAIL_END, n < LBA28_END ? n : LBA28_END, (Choice & DISK_F_SMALL) != 0);
    PlaceDefaultPartition(7, fEnd, n < 0xFFFFFFFFULL || !(Choice & DISK_G_TO_END) ? n : 0xFFFFFFFFULL, (Choice & DISK_G_TO_END) != 0);
}

// A PARTINFO table (oz_paulb's format, spec/evox/03 §3) at sector 0, or (AtEnd) 8 sectors before the end or in the last sector.
static bool DiskReadPartitionTable(PUCHAR Sector, bool AtEnd) {
    ULONGLONG n = DiskLengthInSectors;
    const ULONGLONG places[2] = {AtEnd ? n - 8 : 0, n - 1};
    for (ULONG p = 0; p < (AtEnd ? 2u : 1u); p++) {
        ULONGLONG lba = places[p];
        if (!NT_SUCCESS(ReadDiskSectors(lba, Sector, 512)) || memcmp(Sector, "****PARTINFO****", 16) != 0)
            continue;
        memset(DiskPartitions, 0, sizeof(DiskPartitions));
        for (ULONG i = 0; i < 14; i++) {
            PUCHAR e = Sector + 0x30 + 0x20 * i;
            ULONGLONG start = *(PULONG)(e + 0x14) | (ULONGLONG)*(PUSHORT)(e + 0x1C) << 32;
            ULONGLONG length = *(PULONG)(e + 0x18) | (ULONGLONG)*(PUSHORT)(e + 0x1E) << 32;
            if ((*(PULONG)(e + 0x10) & 0x80000000) && length && start < n && length <= n - start) {
                DiskPartitions[i + 1].Start = start;
                DiskPartitions[i + 1].Length = length;
            }
        }
        return true;
    }
    return false;
}

// Whether a FATX volume at Start of Length sectors checks out (spec/oxos_internal/45 §9).
static bool DiskCheckFATXVolume(ULONGLONG Start, ULONGLONG Length, PUCHAR Sector, bool *HasEntries) {
    if (HasEntries)
        *HasEntries = false;
    if (Length < 24 || !NT_SUCCESS(ReadDiskSectors(Start, Sector, 512)) || *(PULONG)Sector != 0x58544146) // "FATX"
        return false;
    ULONG spc = *(PULONG)(Sector + 8), root = *(PULONG)(Sector + 12), shift = 12;
    if (spc < 8 || spc > 0x10000 || (spc & (spc - 1)) || !root)
        return false;
    while ((1u << shift) < (spc << 9))
        shift++;
    ULONGLONG bytes = Length << 9;
    ULONG entries = (ULONG)(bytes >> shift) + 1;
    ULONGLONG fat = (((ULONGLONG)entries << (entries < 0xFFF0 ? 1 : 2)) + 0xFFF) & ~0xFFFull;
    if (fat >= bytes - 4096)
        return false;
    ULONGLONG clusters = (bytes - 4096 - fat) >> shift;
    if (root - 1 >= clusters || clusters > 0x0FFFFFFF ||
        !NT_SUCCESS(ReadDiskSectors(Start + ((4096 + fat + ((ULONGLONG)(root - 1) << shift)) >> 9), Sector, 512)))
        return false;
    bool liveEntries = false;
    for (ULONG i = 0; i < 512; i += 64) {
        UCHAR length = Sector[i];
        if (length == 0xFF || (length == 0 && i)) {
            if (HasEntries)
                *HasEntries = liveEntries;
            return true;
        }
        if (length == 0xE5)
            continue;
        if (!length || length > 42 || (Sector[i + 1] & ~0x37))
            return false;
        for (ULONG c = 0; c < length; c++) {
            UCHAR ch = Sector[i + 2 + c];
            if (ch < 0x20 || ch > 0x7E || ch == '"' || ch == '*' || ch == '/' || ch == ':' || ch == '<' || ch == '>' || ch == '?' || ch == '\\' || ch == '|')
                return false;
        }
        liveEntries = true;
    }
    if (HasEntries)
        *HasEntries = liveEntries;
    return true;
}

static ULONG DiskCountFittingVolumes(PUCHAR Sector) {
    ULONG count = 0;
    for (ULONG i = 6; i < 15; i++) {
        if (DiskPartitions[i].Length && DiskCheckFATXVolume(DiskPartitions[i].Start, DiskPartitions[i].Length, Sector, NULL))
            count++;
    }
    return count;
}

static ULONG DiskChooseFATXLayout(PUCHAR Sector) {
    const ULONGLONG RETAIL_END = 0xEE8AB0, LBA28_END = 0x0FFFFFFF;
    ULONGLONG n = DiskLengthInSectors;
    ULONG choice = 0;
    if (n > RETAIL_END) {
        memset(DiskPartitions, 0, sizeof(DiskPartitions));
        DiskDefaultPartitions(0);
        IDE_PARTITION f = DiskPartitions[6], g = DiskPartitions[7];
        bool fEntries = false;
        bool fFits = f.Length && DiskCheckFATXVolume(f.Start, f.Length, Sector, &fEntries);
        bool gFits = g.Length && DiskCheckFATXVolume(g.Start, g.Length, Sector, NULL);
        ULONGLONG fullEnd = n < 0x7FFFFFFF8ULL ? n : 0x7FFFFFFF8ULL;
        bool fullEntries = false;
        bool fullFits = fullEnd > RETAIL_END && DiskCheckFATXVolume(RETAIL_END, fullEnd - RETAIL_END, Sector, &fullEntries);
        if (fullFits && !gFits && (!fFits || (!fEntries && fullEntries))) {
            choice = DISK_F_TO_END;
        } else {
            ULONGLONG fSmall = (n < LBA28_END ? n : LBA28_END) - RETAIL_END;
            ULONGLONG gFull = (n < 0xFFFFFFFFULL ? n : 0xFFFFFFFFULL) - LBA28_END;
            if (!f.Length && DiskCheckFATXVolume(RETAIL_END, fSmall, Sector, NULL))
                choice |= DISK_F_SMALL;
            if (n > LBA28_END && gFull != g.Length && !gFits && DiskCheckFATXVolume(LBA28_END, gFull, Sector, NULL))
                choice |= DISK_G_TO_END;
        }
    }
    memset(DiskPartitions, 0, sizeof(DiskPartitions));
    DiskDefaultPartitions(choice);
    ULONG withoutTable = DiskCountFittingVolumes(Sector);
    memset(DiskPartitions, 0, sizeof(DiskPartitions));
    if (DiskReadPartitionTable(Sector, true) && DiskCountFittingVolumes(Sector) < withoutTable)
        choice |= DISK_NO_END_TABLE;
    memset(DiskPartitions, 0, sizeof(DiskPartitions));
    XK_SERIAL("disk: FATX layout without a table at sector 0: choice %#lx\n", choice);
    return choice;
}

static bool LeavesReservedArea(const UCHAR *sector, ULONGLONG at) {
    ULONG fatOffset = *(const ULONG *)(sector + 80);
    XK_SERIAL("disk: exFAT at sector %#llx, FAT at %#lx sectors into it\n", at, fatOffset);
    return at >= 2048 || (at + 24 <= 1024 && at + fatOffset >= 2048);
}

static void DiskReadLayout(void) {
    memset(DiskPartitions, 0, sizeof(DiskPartitions));
    DiskHasEXFATLayout = FALSE;
    DiskHasForeignLayout = FALSE;
    EXFATVolumeBias = 0;
    EXFATVolumeStart = EXFATVolumeLength = 0;
    PUCHAR sector = (PUCHAR)ExAllocatePoolWithTag(512, 'tyLI');
    ULONGLONG start = 0, last = 0;
    bool found = false, pcTable = false;
    if (sector && NT_SUCCESS(ReadDiskSectors(0, sector, 512)) && *(PUSHORT)(sector + 510) == 0xAA55 && memcmp(sector, "****PARTINFO****", 16) != 0) {
        if (sector[446 + 4] == 0xEE) { // protective MBR: GPT, the primary header, else the backup
            pcTable = true;
            const ULONGLONG headers[2] = {1, DiskLengthInSectors - 1};
            for (ULONG pass = 0; pass < 2 && !found; pass++) {
                for (ULONG h = 0; h < 2; h++) {
                    ULONGLONG lba = headers[h];
                    if (!found && DiskReadGpt(lba, sector, &start, &last, pass == 1)) {
                        found = true;
                        if (pass == 1)
                            XK_SERIAL("disk: GPT entry array at header %llu fails its CRC; using it\n", lba);
                    }
                }
            }
        } else { // MBR: the first entry holding exFAT
            UCHAR table[64];
            memcpy(table, sector + 446, sizeof(table));
            for (ULONG i = 0; i < 4 && !found; i++) {
                PUCHAR e = table + 16 * i;
                if (e[4] && *(PULONG)(e + 12)) {
                    pcTable = pcTable || e[4] == 0x07;
                    start = *(PULONG)(e + 8);
                    last = start + *(PULONG)(e + 12) - 1;
                    found = NT_SUCCESS(ReadDiskSectors(start, sector, 512)) && memcmp(sector + 3, "EXFAT   ", 8) == 0;
                }
            }
        }
    }
    found = found && last < DiskLengthInSectors && NT_SUCCESS(ReadDiskSectors(start, sector, 512)) && memcmp(sector + 3, "EXFAT   ", 8) == 0 &&
            LeavesReservedArea(sector, start);
    if (!found && sector && NT_SUCCESS(ReadDiskSectors(0, sector, 512)) && memcmp(sector + 3, "EXFAT   ", 8) == 0) {
        ULONGLONG length = *(ULONGLONG *)(sector + 72);
        start = 0;
        last = length - 1;
        found = LeavesReservedArea(sector, 0) && length > *(PULONG)(sector + 80) && length <= DiskLengthInSectors;
    }
    EXFATVolumeBias = (ULONG)(start & 7) << 9;
    if (found) {
        EXFATVolumeStart = (LONGLONG)((start & ~7ull) << 9);
        EXFATVolumeLength = (LONGLONG)((last - start + 1) << 9) + EXFATVolumeBias;
        if (NT_SUCCESS(CreateDiskDevice(0x80, EXFATVolumeStart, EXFATVolumeLength, &EXFATVolumeDevice, IDE_KIND_VOLUME)))
            DiskHasEXFATLayout = TRUE;
    }
    if (!DiskHasEXFATLayout && pcTable) {
        DiskHasForeignLayout = TRUE;
        XK_SERIAL("disk: PC partition table without a usable exFAT volume: no partitions, writes refused\n");
    } else if (!DiskHasEXFATLayout && (!sector || !DiskReadPartitionTable(sector, false))) {
        if (sector)
            DiskFATXLayoutChoice = DiskChooseFATXLayout(sector);
        if (!sector || (DiskFATXLayoutChoice & DISK_NO_END_TABLE) || !DiskReadPartitionTable(sector, true))
            DiskDefaultPartitions(DiskFATXLayoutChoice);
    }
    if (sector)
        ExFreePool(sector);
}

#if H720_PROBE1
static bool HostCheckFatx(ULONGLONG Start, ULONGLONG Length, void *Ctx) {
    return DiskCheckFATXVolume(Start, Length, (PUCHAR)Ctx, NULL);
}
#endif

static __attribute__((noinline)) void DetectDiskLayoutCold(void) {
#if H720_PROBE1
    if (HostProofHasTable()) {
        memset(DiskPartitions, 0, sizeof(DiskPartitions));
        DiskHasEXFATLayout = FALSE;
        DiskHasForeignLayout = FALSE;
        PUCHAR sector = (PUCHAR)ExAllocatePoolWithTag(512, 'tyLI');
        HostAdoptLayout(DiskLengthInSectors, sector ? HostCheckFatx : NULL, sector);
        if (sector)
            ExFreePool(sector);
        XK_SERIAL("disk: format host-adopted (FATX)\n");
    } else {
        DiskReadLayout();
        XK_SERIAL("disk: format %s\n", DiskHasEXFATLayout ? "exFAT" : DiskHasForeignLayout ? "foreign (no partitions)" : "FATX");
    }
#else
    DiskReadLayout();
    XK_SERIAL("disk: format %s\n", DiskHasEXFATLayout ? "exFAT" : DiskHasForeignLayout ? "foreign (no partitions)" : "FATX");
#endif
    DiskLayoutCached = TRUE;
}

#pragma const_seg()
#pragma code_seg()

// Reads the layout once on cold boot (in .xkb); quick reboots reuse the persisted partition table directly.
void DetectDiskLayout(void) {
    if (DiskLayoutKnown)
        return;
    WaitForObject(&DiskLayoutLock);
    if (!DiskLayoutKnown) {
        if (DiskLayoutCached) {
            if (DiskHasEXFATLayout && !EXFATVolumeDevice)
                CreateDiskDevice(0x80, EXFATVolumeStart, EXFATVolumeLength, &EXFATVolumeDevice, IDE_KIND_VOLUME);
        } else if (BootPagesPresent()) {
            DetectDiskLayoutCold();
        }
        DiskLayoutKnown = 1;
#if H720_PROBE1
        HostProofAfterLayout();
#endif
    }
    SignalEvent(&DiskLayoutLock);
}
