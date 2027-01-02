// SPDX-License-Identifier: GPL-2.0-only
// Virtual disc images: an Xbox disc image (XISO, a full disc dump or CCI) on the hard disk stands in for the DVD drive
// (spec/oxos_internal/16_virtual_discs.md). The device interface is rmenhal's virtual DVD drive from NKPatcher (cdromimagedrv.asm, 2004, GPL-2.0), with
// the extended mount request of Team Resurgent's Hermes (src/external.h, GPL-3.0): the control device
// \Device\Virtual0\Image0 (links \Device\CdRom1, \??\CdRom1:), mount and unmount device controls, image slots 1 and 2 (\Device\Virtual0\Image1, Image2). OXOS
// design:
// - A mounted DVD image is the console's disc: \Device\CdRom0 serves it (ServeVirtualDvd, called by the drive's read and device-control routines), so D: and
//   every title's view of the drive need no renamed devices or links.
// - Mounts survive quick reboots (the slot table is in .persist): a launcher mounts an image, then launches \Device\CdRom0\default.xbe through a quick reboot.
//   A cold boot (or an eject, which resets the console) forgets them.
// - Image files are read through their file system with the ordinary file calls, in the caller's thread.
// - All non-trivial code (including .cci CCIM LZ4 decompression) lives in reclaimable .xkf_vdv so it is kept resident only when needed.
#include <storage/storage.h>
#include <io/io.h>
#include <core/core.h>
#include <memory/memory.h>
#include <objects/objects.h>
#include <runtime/runtime.h>
#include <diagnostics/diagnostics.h>
#include <diagnostics/kprof.h>
#include <diagnostics/kbench.h>
#include <titles/titles.h>

extern DRIVER_OBJECT VirtualDiscDriverObject;
ULONG VirtualDiscReads, VirtualDiscErrors;    // diagnostics (tests/boot_test.py): image reads, failed ones
volatile NTSTATUS VirtualDiscLastMountStatus; // the last mount or unmount request's result
volatile ULONG VirtualDiscLaunchUnmounts;     // diagnostics (tests/boot_test.py): launches away from the disc that unmounted a mounted image

#define VD_SLOTS 2U // images 1 and 2 (0 is the control device)
#define VD_NAME 159U // longest path or link name kept (160 B with NUL; saves 620 B .persist)
#define VD_SECTOR 0x800U
#define VD_GAME_PARTITION 0x18300000ULL // full disc dumps: where the game partition starts
#define IOCTL_VD_PRESENT ((ULONG)0x1EE7CD00)
#define IOCTL_VD_MOUNT ((ULONG)0x1EE7CD01)
#define IOCTL_VD_UNMOUNT ((ULONG)0x1EE7CD02)
#define IOCTL_VD_PRESENT2 ((ULONG)0x0CE52B00)
#define IOCTL_VD_MOUNT2 ((ULONG)0x0CE52B01)
#define IOCTL_VD_UNMOUNT2 ((ULONG)0x0CE52B02)
#define IOCTL_CDROM_READ_TOC ((ULONG)0x24000)
#define IOCTL_CDROM_GET_LAST_SESSION ((ULONG)0x24038)
#define IOCTL_CDROM_GET_DRIVE_GEOMETRY ((ULONG)0x2404C)
#define IOCTL_CDROM_AUTHENTICATE_DISK ((ULONG)0x24080)
#define IOCTL_SCSI_PASS_THROUGH_DIRECT ((ULONG)0x4D014)
#define STATUS_NO_MEDIA_IN_DEVICE_ ((NTSTATUS)0xC0000013)
#define STATUS_UNRECOGNIZED_MEDIA_ ((NTSTATUS)0xC0000014)
#define CCI_MAGIC ((ULONG)0x4D494343) // "CCIM"
#define CCI_WINDOW 1024U              // index entries cached per part

// What a mount needs again after a quick reboot.
typedef struct _VD_SAVED {
    UCHAR InUse, Type, Parts;
    UCHAR MountedByLastTitle; // mounted by the title that ran last (an attach XBE): its quick reboot boots the image, not ends it
    CHAR Path[2][VD_NAME + 1];
    CHAR Link[VD_NAME + 1];
} VD_SAVED;

typedef struct _VD_PART {
    HANDLE File;
    ULONGLONG Start, Length; // the part's range of the image (bytes)
    // CCI: the block index and a window of it.
    ULONGLONG IndexAt;
    ULONG FirstBlock, Blocks;
    ULONG WindowFirst; // first block whose entry is in Window; 0xFFFFFFFF = empty
    PULONG Window;     // CCI_WINDOW + 1 entries
} VD_PART;

typedef struct _VD_SLOT {
    PDEVICE_OBJECT Device;
    volatile BOOLEAN Mounted;
    UCHAR Type;
    UCHAR Parts;
    BOOLEAN LinkMade;
    ULONGLONG Skip;   // full disc dumps: the game partition's offset
    ULONGLONG Length; // the image as presented (bytes)
    VD_PART Part[2];
    volatile LONG Busy; // requests in progress (unmount waits for them)
    KEVENT Lock;        // CCI: one block buffer per slot
    PUCHAR Block;       // CCI: a stored block (up to two sectors)
} VD_SLOT;

static XK_PERSIST VD_SAVED SavedVirtualDiscs[VD_SLOTS];
static VD_SLOT VirtualDiscSlots[VD_SLOTS];
static PDEVICE_OBJECT VirtualDiscControl;
static volatile LONG VirtualDvdSlot; // the slot (1, 2) that stands in for the drive, 0 = the drive itself
static KEVENT VirtualDiscMountLock;  // mount and unmount, one at a time

// --- Helpers (reclaimable .xkf_vdv section)

#pragma code_seg(".xkf_vdv$m")
#pragma const_seg(".xkf_vr")

static bool IsDvdType(UCHAR t) {
    return t == 'D' || t == 'd';
}

static NTSTATUS VdComplete(PIRP Irp, NTSTATUS Status, ULONG_PTR Information) {
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = NT_SUCCESS(Status) ? Information : 0;
    IofCompleteRequest(Irp, 0);
    return Status;
}

static NTSTATUS VdReadFile(HANDLE File, ULONGLONG Offset, PVOID Buffer, ULONG Length) {
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER o;
    o.QuadPart = (LONGLONG)Offset;
    NTSTATUS status = NtReadFile(File, NULL, NULL, NULL, &iosb, Buffer, Length, &o);
    if (NT_SUCCESS(status) && iosb.Information != Length)
        status = STATUS_END_OF_FILE;
    return status;
}

// --- LZ4 blocks (CCI)

// Shared single-source LZ4 block decoder used by both production .xkf_vdv Lz4Decode()
// and dev-only resident XkLz4DecodeBench() (zero duplicated decoder logic; always_inline
// guarantees XkLz4DecodeBench in resident .text never calls into reclaimed .xkf_vdv pages).
static __attribute__((always_inline)) inline bool Lz4DecodeCore(const UCHAR *src, ULONG srcLen, PUCHAR dst, ULONG dstLen) {
    ULONG ip = 0, op = 0;
    while (ip < srcLen) {
        UCHAR token = src[ip++];
        ULONG n = token >> 4;
        if (__builtin_expect(n < 15u && srcLen - ip >= 16u && dstLen - op >= 16u, 1)) {
            if (n != 0u) {
                __builtin_memcpy(dst + op, src + ip, 4);
                __builtin_memcpy(dst + op + 4, src + ip + 4, 4);
                if (__builtin_expect(n > 8u, 0)) {
                    __builtin_memcpy(dst + op + 8, src + ip + 8, 4);
                    __builtin_memcpy(dst + op + 12, src + ip + 12, 4);
                }
                ip += n;
                op += n;
            }
        } else {
            if (n == 15u) {
                UCHAR b;
                do {
                    if (ip >= srcLen)
                        return false;
                    b = src[ip++];
                    n += b;
                } while (b == 255u);
            }
            if (n > srcLen - ip || n > dstLen - op)
                return false;
            if (n != 0u) {
                memcpy(dst + op, src + ip, n);
                ip += n;
                op += n;
            }
            if (ip == srcLen) // the last sequence has literals only
                break;
        }
        if (__builtin_expect(srcLen - ip < 2u, 0))
            return false;
        USHORT dist16;
        __builtin_memcpy(&dist16, src + ip, 2);
        ULONG distance = dist16;
        ip += 2u;
        n = (token & 15u) + 4u;
        if (__builtin_expect((token & 15u) == 15u, 0)) {
            UCHAR b;
            do {
                if (ip >= srcLen)
                    return false;
                b = src[ip++];
                n += b;
            } while (b == 255u);
        }
        if (__builtin_expect(!distance || distance > op || n > dstLen - op, 0))
            return false;
        ULONG end = op + n;
        if (__builtin_expect(distance >= 8u && dstLen - end >= 8u, 1)) {
            PUCHAR out = dst + op;
            const UCHAR *ref = out - distance;
            PUCHAR limit = dst + end;
            do {
                __builtin_memcpy(out, ref, 4);
                __builtin_memcpy(out + 4, ref + 4, 4);
                out += 8;
                ref += 8;
            } while (out < limit);
            op = end;
        } else if (distance >= 4u && dstLen - end >= 4u) {
            PUCHAR out = dst + op;
            const UCHAR *ref = out - distance;
            PUCHAR limit = dst + end;
            do {
                __builtin_memcpy(out, ref, 4);
                out += 4;
                ref += 4;
            } while (out < limit);
            op = end;
        } else if (distance >= 4u) {
            while (end - op >= 4u) {
                __builtin_memcpy(dst + op, dst + op - distance, 4);
                op += 4u;
            }
            while (op < end) {
                dst[op] = dst[op - distance];
                op++;
            }
        } else {
            if (distance == 1u) {
                ULONG pat = (ULONG)dst[op - 1u] * 0x01010101u;
                while (end - op >= 4u) {
                    __builtin_memcpy(dst + op, &pat, 4);
                    op += 4u;
                }
            }
            while (op < end) {
                dst[op] = dst[op - distance];
                op++;
            }
        }
    }
    return op == dstLen;
}

static bool Lz4Decode(const UCHAR *src, ULONG srcLen, PUCHAR dst, ULONG dstLen) {
    KPROF_ENTER(KPROF_SLOT_CCI_LZ4);
    bool ok = Lz4DecodeCore(src, srcLen, dst, dstLen);
    KPROF_EXIT(KPROF_SLOT_CCI_LZ4);
    return ok;
}

// The stored offset of CCI block `Block` (and the next) of a part: index entries x 4, through the cached window.
static NTSTATUS CciEntries(VD_PART *p, ULONG Block, ULONG *This, ULONG *Next) {
    if (p->WindowFirst == 0xFFFFFFFF || Block < p->WindowFirst || Block >= p->WindowFirst + CCI_WINDOW) {
        ULONG first = Block & ~(CCI_WINDOW - 1);
        ULONG count = p->Blocks + 1 - first < CCI_WINDOW + 1 ? p->Blocks + 1 - first : CCI_WINDOW + 1;
        p->WindowFirst = 0xFFFFFFFF;
        NTSTATUS status = VdReadFile(p->File, p->IndexAt + (ULONGLONG)first * 4, p->Window, count * 4);
        if (!NT_SUCCESS(status))
            return status;
        p->WindowFirst = first;
    }
    *This = p->Window[Block - p->WindowFirst] << 2; // 32-bit: bits 30-31 (the writer's flags) drop out
    *Next = p->Window[Block - p->WindowFirst + 1] << 2;
    return STATUS_SUCCESS;
}

static NTSTATUS CciReadBlock(VD_SLOT *s, VD_PART *p, ULONG Block, PUCHAR Out) {
    ULONG at, next;
    NTSTATUS status = CciEntries(p, Block, &at, &next);
    if (!NT_SUCCESS(status))
        return status;
    ULONG stored = next - at;
    if (next < at || !stored || stored > 2 * VD_SECTOR)
        return (NTSTATUS)0xC0000032; // STATUS_DISK_CORRUPT_ERROR
    if (stored == VD_SECTOR)         // kept as it is
        return VdReadFile(p->File, at, Out, VD_SECTOR);
    status = VdReadFile(p->File, at, s->Block, stored);
    if (!NT_SUCCESS(status))
        return status;
    ULONG pad = s->Block[0]; // padding count, then the LZ4 block, then the padding
    if (pad + 1 > stored || !Lz4Decode(s->Block + 1, stored - 1 - pad, Out, VD_SECTOR))
        return (NTSTATUS)0xC0000032;
    return STATUS_SUCCESS;
}

// --- Reading an image: plain parts, or CCI blocks through the LZ4 decoder above

// Image bytes [Offset, Offset + Length) of a slot: whole sectors (the drive's rules).
static NTSTATUS ReadImage(VD_SLOT *s, ULONGLONG Offset, PUCHAR Buffer, ULONG Length) {
    if (s->Type == 'd') {
        WaitForObject(&s->Lock);
        NTSTATUS status = STATUS_SUCCESS;
        for (; Length && NT_SUCCESS(status); Offset += VD_SECTOR, Buffer += VD_SECTOR, Length -= VD_SECTOR) {
            ULONG i = Offset >= s->Part[1].Start && s->Parts > 1 ? 1 : 0;
            VD_PART *p = &s->Part[i];
            status = CciReadBlock(s, p, (ULONG)((Offset - p->Start) / VD_SECTOR), Buffer);
        }
        SignalEvent(&s->Lock);
        return status;
    }
    Offset += s->Skip;
    while (Length) {
        ULONG i = s->Parts > 1 && Offset >= s->Part[1].Start ? 1 : 0;
        VD_PART *p = &s->Part[i];
        ULONGLONG within = Offset - p->Start, left = p->Length - within;
        ULONG n = left < Length ? (ULONG)left : Length;
        if (!n)
            return STATUS_INVALID_PARAMETER;
        NTSTATUS status = VdReadFile(p->File, within, Buffer, n);
        if (!NT_SUCCESS(status))
            return status;
        Offset += n;
        Buffer += n;
        Length -= n;
    }
    return STATUS_SUCCESS;
}

// --- Requests to an image (its own device, or \Device\CdRom0 while it stands in for the drive)

static NTSTATUS ImageRead(VD_SLOT *s, PIRP Irp) {
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(Irp);
    ULONG length = st->Parameters.Read.Length;
    LONGLONG offset = st->Parameters.Read.ByteOffset.QuadPart;
    PUCHAR buffer = (PUCHAR)Irp->UserBuffer + st->Parameters.Read.BufferOffset;
    if (st->MajorFunction != IRP_MJ_READ)
        return VdComplete(Irp, STATUS_INVALID_PARAMETER, 0); // read-only media
    if (((length | (ULONG)offset) & (VD_SECTOR - 1)) || offset < 0 || (ULONGLONG)offset + length > s->Length || Irp->SegmentArray) {
        XK_SERIAL("vd: read %#llx+%#lx rejected (image %#llx bytes%s)\n", (ULONGLONG)offset, length, s->Length, Irp->SegmentArray ? ", scatter list" : "");
        return VdComplete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    VirtualDiscReads++;
    if (!length)
        return VdComplete(Irp, STATUS_SUCCESS, 0);
    NTSTATUS status = ReadImage(s, (ULONGLONG)offset, buffer, length);
    if (!NT_SUCCESS(status)) {
        VirtualDiscErrors++;
        XK_SERIAL("vd: read %#llx+%#lx: %#lx\n", (ULONGLONG)offset, length, status);
    }
    // As the drive (spec/stock/04c §2, read completion): an accepted read returns STATUS_PENDING whatever the transfer did; the result is in the request.
    IoMarkIrpPending(Irp);
    VdComplete(Irp, status, length);
    return STATUS_PENDING;
}

typedef struct _VD_SCSI_PASS { // SCSI_PASS_THROUGH_DIRECT, Xbox layout (hardware/ide/dvd_drive.cpp)
    USHORT Length;
    UCHAR ScsiStatus, PathId, TargetId, Lun, CdbLength, SenseInfoLength, DataIn, Pad[3];
    ULONG DataTransferLength, TimeOutValue;
    PVOID DataBuffer;
    ULONG SenseInfoOffset;
    UCHAR Cdb[16];
} VD_SCSI_PASS;

static NTSTATUS ImageControl(VD_SLOT *s, PIRP Irp) {
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(Irp);
    ULONG outLen = st->Parameters.DeviceIoControl.OutputBufferLength;
    PUCHAR out = (PUCHAR)Irp->UserBuffer;
    switch (st->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_CDROM_READ_TOC:
    case IOCTL_CDROM_GET_LAST_SESSION: {
        // One data track (NKPatcher's reply for images).
        static const UCHAR toc[12] = {0, 0x12, 1, 1, 0, 0x14, 1, 0, 0, 0, 2, 0};
        if (outLen < sizeof(toc))
            return VdComplete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        memcpy(out, toc, sizeof(toc));
        return VdComplete(Irp, STATUS_SUCCESS, sizeof(toc));
    }
    case IOCTL_CDROM_GET_DRIVE_GEOMETRY: {
        if (outLen < sizeof(DISK_GEOMETRY))
            return VdComplete(Irp, STATUS_BUFFER_TOO_SMALL_IO, 0);
        PDISK_GEOMETRY g = (PDISK_GEOMETRY)out;
        g->Cylinders.QuadPart = (LONGLONG)(s->Length / VD_SECTOR);
        g->MediaType = 11; // RemovableMedia
        g->TracksPerCylinder = 1;
        g->SectorsPerTrack = 1;
        g->BytesPerSector = VD_SECTOR;
        return VdComplete(Irp, STATUS_SUCCESS, sizeof(DISK_GEOMETRY));
    }
    case IOCTL_CDROM_CHECK_VERIFY:
    case IOCTL_CDROM_AUTHENTICATE_DISK:
        return VdComplete(Irp, STATUS_SUCCESS, 0);
    case IOCTL_SCSI_PASS_THROUGH_DIRECT: {
        // The Xbox security commands get the drive emulation's answers (titles that check the disc themselves); TEST UNIT READY succeeds; anything else is not
        // supported.
        VD_SCSI_PASS *p = (VD_SCSI_PASS *)st->Parameters.DeviceIoControl.InputBuffer;
        if (st->Parameters.DeviceIoControl.InputBufferLength < sizeof(VD_SCSI_PASS))
            return VdComplete(Irp, STATUS_INVALID_PARAMETER, 0);
        NTSTATUS status = STATUS_SUCCESS;
        ULONG got = 0;
        const UCHAR *cdb = p->Cdb;
        PUCHAR data = (PUCHAR)p->DataBuffer;
        // The same set as the drive emulation's: MODE SENSE / SELECT of page 0x3E and READ DVD STRUCTURE of the security sector (address 0xFF02FDFF, layer
        // 0xFE). This used to test the layer in the wrong byte, so a title's own security-sector read failed ("dirty disc": Prince of Persia).
        bool security = IsDvdSecurityCommand(cdb, data, p->DataTransferLength);
        if (security)
            EmulatedDvdSecurityReply(cdb, data, p->DataTransferLength, &status, &got);
        else if (cdb[0] != 0x00) // TEST UNIT READY
            status = STATUS_INVALID_DEVICE_REQUEST;
        p->ScsiStatus = NT_SUCCESS(status) ? 0 : 2;
        p->DataTransferLength = got;
        return VdComplete(Irp, status, got);
    }
    default:
        XK_SERIAL("vd:   not supported\n");
        return VdComplete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

// --- Mount and unmount

static void Unmount(ULONG n) {
    VD_SLOT *s = &VirtualDiscSlots[n - 1];
    SavedVirtualDiscs[n - 1].InUse = 0;
    if (!s->Mounted)
        return;
    s->Mounted = FALSE;
    if (VirtualDvdSlot == (LONG)n) {
        ULONG other = 3 - n;
        const VD_SLOT *slot = &VirtualDiscSlots[other - 1];
        VirtualDvdSlot = slot->Mounted && IsDvdType(slot->Type) ? (LONG)other : 0;
        if (DvdDeviceObject)
            IoDismountVolume(DvdDeviceObject); // the next open mounts the drive (or the other image)
        TitleDiscAuthenticated = 0;
        DiscTitleId = 0;
    }
    if (s->Device && s->Device->MountedOrSelfDevice != s->Device)
        IoDismountVolume(s->Device);
    while (s->Busy) // requests that started before the unmount
        SleepMilliseconds(1);
    if (s->LinkMade) {
        DeleteLink(SavedVirtualDiscs[n - 1].Link);
        s->LinkMade = FALSE;
    }
    for (ULONG i = 0; i < s->Parts; i++) {
        NtClose(s->Part[i].File);
        if (s->Part[i].Window)
            ExFreePool(s->Part[i].Window);
    }
    if (s->Block)
        ExFreePool(s->Block);
    s->Block = NULL;
    memset(s->Part, 0, sizeof(s->Part));
    s->Parts = 0;
    XK_SERIAL("vd: slot %lu unmounted\n", n);
}

static void UnmountAll(void) {
    for (ULONG n = 1; n <= VD_SLOTS; n++)
        Unmount(n);
}

static NTSTATUS OpenPart(const CHAR *Path, HANDLE *File, ULONGLONG *Size) {
    NTSTATUS status = OpenFile(Path, GENERIC_READ, FILE_SHARE_READ, FILE_NON_DIRECTORY_FILE, File);
    if (!NT_SUCCESS(status))
        return status;
    struct {
        LARGE_INTEGER AllocationSize, EndOfFile;
        ULONG NumberOfLinks;
        BOOLEAN DeletePending, Directory;
    } info = {0};
    IO_STATUS_BLOCK iosb;
    status = NtQueryInformationFile(*File, &iosb, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(status)) {
        NtClose(*File);
        return status;
    }
    *Size = (ULONGLONG)info.EndOfFile.QuadPart;
    return STATUS_SUCCESS;
}

// Bring slot n up from SavedVirtualDiscs[n - 1]: open the parts, read the format, create the device and the link.
static NTSTATUS Attach(ULONG n) {
    VD_SAVED *saved = &SavedVirtualDiscs[n - 1];
    VD_SLOT *s = &VirtualDiscSlots[n - 1];
    NTSTATUS status = STATUS_SUCCESS;
    s->Type = saved->Type;
    s->Skip = 0;
    s->Length = 0;
    s->Parts = 0;
    for (ULONG i = 0; i < saved->Parts && NT_SUCCESS(status); i++) {
        VD_PART *p = &s->Part[i];
        ULONGLONG size;
        status = OpenPart(saved->Path[i], &p->File, &size);
        if (!NT_SUCCESS(status))
            break;
        s->Parts++;
        p->Start = s->Length;
        if (s->Type == 'd') {
            // CCI header: magic, header size 0x20, image size, index offset, block size 0x800, version 1, alignment 2.
            UCHAR h[32];
            status = VdReadFile(p->File, 0, h, sizeof(h));
            if (NT_SUCCESS(status) && (*(PULONG)h != CCI_MAGIC || *(PULONG)(h + 4) != 0x20 || *(PULONG)(h + 0x18) != VD_SECTOR || h[0x1C] != 1 || h[0x1D] != 2))
                status = STATUS_UNRECOGNIZED_MEDIA_;
            if (!NT_SUCCESS(status))
                break;
            p->Length = *(ULONGLONG *)(h + 8) & ~(ULONGLONG)(VD_SECTOR - 1);
            p->IndexAt = *(ULONGLONG *)(h + 0x10);
            p->Blocks = (ULONG)(p->Length / VD_SECTOR);
            p->WindowFirst = 0xFFFFFFFF;
            p->Window = (PULONG)ExAllocatePoolWithTag((CCI_WINDOW + 1) * 4, 'iCdV');
            if (!p->Window) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
        } else {
            p->Length = size & ~(ULONGLONG)(VD_SECTOR - 1);
        }
        s->Length += p->Length;
    }
    if (NT_SUCCESS(status) && s->Type == 'd' && !(s->Block = (PUCHAR)ExAllocatePoolWithTag(2 * VD_SECTOR, 'bCdV')))
        status = STATUS_INSUFFICIENT_RESOURCES;
    if (NT_SUCCESS(status) && s->Type == 'D' && s->Part[0].Length > VD_GAME_PARTITION + 0x10800) {
        // A full disc dump: the game partition's volume descriptor (sector 32 of it) starts and ends with the magic.
        PUCHAR sector = (PUCHAR)ExAllocatePoolWithTag(VD_SECTOR, 'sCdV');
        if (sector) {
            if (NT_SUCCESS(VdReadFile(s->Part[0].File, VD_GAME_PARTITION + 32 * VD_SECTOR, sector, VD_SECTOR)) &&
                memcmp(sector, "MICROSOFT*XBOX*MEDIA", 20) == 0 && memcmp(sector + VD_SECTOR - 20, "MICROSOFT*XBOX*MEDIA", 20) == 0) {
                s->Skip = VD_GAME_PARTITION;
                s->Length -= VD_GAME_PARTITION;
            }
            ExFreePool(sector);
        }
    }
    if (NT_SUCCESS(status) && !s->Length)
        status = STATUS_UNRECOGNIZED_MEDIA_;
    if (NT_SUCCESS(status) && !s->Device) {
        CHAR name[32];
        snprintf(name, sizeof(name), "\\Device\\Virtual0\\Image%lu", n);
        status = CreateDevice(&VirtualDiscDriverObject, sizeof(ULONG), name, FILE_DEVICE_CD_ROM, &s->Device);
        if (NT_SUCCESS(status)) {
            *(PULONG)s->Device->DeviceExtension = n;
            s->Device->Flags |= DO_DIRECT_IO | 0x40;
            s->Device->AlignmentRequirement = 1;
            s->Device->SectorSize = VD_SECTOR;
            s->Device->Flags &= ~DO_DEVICE_INITIALIZING;
        } else {
            s->Device = NULL;
        }
    }
    if (!NT_SUCCESS(status)) {
        for (ULONG i = 0; i < s->Parts; i++) {
            NtClose(s->Part[i].File);
            if (s->Part[i].Window)
                ExFreePool(s->Part[i].Window);
        }
        if (s->Block)
            ExFreePool(s->Block);
        s->Block = NULL;
        memset(s->Part, 0, sizeof(s->Part));
        s->Parts = 0;
        saved->InUse = 0;
        XK_SERIAL("vd: slot %lu: %s failed %#lx\n", n, saved->Path[0], status);
        return status;
    }
    // The image's own link, unless it names the drive (which already reaches the image).
    s->LinkMade = FALSE;
    if (saved->Link[0]) {
        if (strcmp(saved->Link, "\\Device\\CdRom0") != 0 && strcmp(saved->Link, "\\??\\CdRom0:") != 0) {
            CHAR name[32];
            snprintf(name, sizeof(name), "\\Device\\Virtual0\\Image%lu", n);
            s->LinkMade = NT_SUCCESS(CreateLink(saved->Link, name));
        }
    }
    s->Mounted = TRUE;
    if (IsDvdType(s->Type)) {
        VirtualDvdSlot = (LONG)n;
        TitleDiscAuthenticated = 0;
        DiscTitleId = 0;
        if (DvdDeviceObject)
            IoDismountVolume(DvdDeviceObject); // the next open mounts the image
    }
    XK_SERIAL("vd: slot %lu: %c, %lu part(s), %#llx bytes%s: %s\n", n, s->Type, (ULONG)s->Parts, s->Length, s->Skip ? " (full dump)" : "", saved->Path[0]);
    return STATUS_SUCCESS;
}

// A counted ANSI string from the request, copied (bounded) into Out.
static bool CopyName(const UCHAR *Field, CHAR *Out) {
    const OBJECT_STRING *str = (const OBJECT_STRING *)Field;
    ULONG n = str->Length < VD_NAME ? str->Length : VD_NAME;
    Out[0] = 0;
    if (!n)
        return true;
    if (!str->Buffer || !MmIsAddressValid(str->Buffer) || !MmIsAddressValid(str->Buffer + n - 1))
        return false;
    memcpy(Out, str->Buffer, n);
    Out[n] = 0;
    return true;
}

// The mount request (Hermes's, src/external.h: NKPatcher's with its dword count split into count and type): {count, type, -, -, path[8] (counted strings at
// 4 + 8 i), link at 0x44}. NKPatcher's layout, as ISO launcher (attach) XBEs send it, ends after the paths (0x44 bytes): no link (spec/oxos_internal/16 §2).
static NTSTATUS MountRequest(ULONG Slot, const UCHAR *In, ULONG InLength) {
    if (!In || InLength < 0x44 || !In[0] || In[0] > 2)
        return STATUS_INVALID_DEVICE_REQUEST;
    UCHAR type = In[1];
    if (type == 0)
        type = 'D'; // "replace \Device\CdRom0": every DVD image does here
    if (!IsDvdType(type))
        return STATUS_INVALID_DEVICE_REQUEST; // hard-disk and memory-unit images: not supported (yet)
    if (Slot == 0) { // the control device: the first free slot
        for (Slot = 1; Slot <= VD_SLOTS && VirtualDiscSlots[Slot - 1].Mounted; Slot++) {
            // Find the first free slot.
        }
        if (Slot > VD_SLOTS)
            return STATUS_INVALID_DEVICE_REQUEST;
    } else if (VirtualDiscSlots[Slot - 1].Mounted) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    VD_SAVED *saved = &SavedVirtualDiscs[Slot - 1];
    memset(saved, 0, sizeof(*saved));
    saved->Type = type;
    saved->Parts = In[0];
    for (ULONG i = 0; i < saved->Parts; i++) {
        if (!CopyName(In + 4 + 8 * i, saved->Path[i]) || !saved->Path[i][0])
            return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (InLength >= 0x4C && !CopyName(In + 0x44, saved->Link))
        return STATUS_INVALID_DEVICE_REQUEST;
    saved->InUse = 1;
    saved->MountedByLastTitle = 1;
    NTSTATUS status = Attach(Slot);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
}

// --- The driver (control device and image devices)

static __attribute__((noinline)) NTSTATUS NTAPI VirtualDiscReadImpl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    ULONG n = *(PULONG)DeviceObject->DeviceExtension;
    VD_SLOT *s = n ? &VirtualDiscSlots[n - 1] : NULL;
    if (!s)
        return VdComplete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    InterlockedIncrement(&s->Busy);
    NTSTATUS status = s->Mounted ? ImageRead(s, Irp) : VdComplete(Irp, STATUS_NO_MEDIA_IN_DEVICE_, 0);
    InterlockedDecrement(&s->Busy);
    return status;
}

static __attribute__((noinline)) NTSTATUS NTAPI VirtualDiscDeviceControlImpl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    ULONG n = *(PULONG)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = st->Parameters.DeviceIoControl.IoControlCode;
#if XK_DEBUG_SERIAL
    if (!n) {
        const ULONG *in = (const ULONG *)st->Parameters.DeviceIoControl.InputBuffer;
        ULONG inLength = st->Parameters.DeviceIoControl.InputBufferLength;
        XK_SERIAL("vd: control request %#lx, in %lu bytes (%08lx %08lx %08lx %08lx), out %lu bytes\n", code, inLength, inLength > 3 ? in[0] : 0,
                  inLength > 7 ? in[1] : 0, inLength > 11 ? in[2] : 0, inLength > 15 ? in[3] : 0, st->Parameters.DeviceIoControl.OutputBufferLength);
    }
#endif
    if (code == IOCTL_VD_PRESENT || code == IOCTL_VD_PRESENT2)
        return VdComplete(Irp, STATUS_SUCCESS, 0);
    if (code == IOCTL_VD_MOUNT || code == IOCTL_VD_MOUNT2 || code == IOCTL_VD_UNMOUNT || code == IOCTL_VD_UNMOUNT2) {
        // As NKPatcher's attach: a mount first unmounts its target (the control device: every slot).
        WaitForObject(&VirtualDiscMountLock);
        if (n)
            Unmount(n);
        else
            UnmountAll();
        NTSTATUS status = STATUS_SUCCESS;
        if (code == IOCTL_VD_MOUNT || code == IOCTL_VD_MOUNT2)
            status = MountRequest(n, (const UCHAR *)st->Parameters.DeviceIoControl.InputBuffer, st->Parameters.DeviceIoControl.InputBufferLength);
        VirtualDiscLastMountStatus = status;
        SignalEvent(&VirtualDiscMountLock);
        return VdComplete(Irp, status, 0);
    }
    VD_SLOT *s = n ? &VirtualDiscSlots[n - 1] : NULL;
    if (!s)
        return VdComplete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    InterlockedIncrement(&s->Busy);
    NTSTATUS status = s->Mounted ? ImageControl(s, Irp) : VdComplete(Irp, STATUS_NO_MEDIA_IN_DEVICE_, 0);
    InterlockedDecrement(&s->Busy);
    return status;
}

static __attribute__((noinline)) bool ServeVirtualDvdImpl(PIRP Irp, NTSTATUS *Status) {
    LONG n = VirtualDvdSlot;
    if (!n)
        return false;
    VD_SLOT *s = &VirtualDiscSlots[n - 1];
    InterlockedIncrement(&s->Busy);
    if (!s->Mounted) { // unmounted meanwhile: the drive again
        InterlockedDecrement(&s->Busy);
        return false;
    }
    UCHAR major = IoGetCurrentIrpStackLocation(Irp)->MajorFunction;
    *Status = major == IRP_MJ_DEVICE_CONTROL ? ImageControl(s, Irp) : ImageRead(s, Irp);
    InterlockedDecrement(&s->Busy);
    return true;
}

static __attribute__((noinline)) void InitVirtualDiscsImpl(void) {
    KeInitializeEvent(&VirtualDiscMountLock, SynchronizationEvent, TRUE);
    for (ULONG i = 0; i < VD_SLOTS; i++)
        KeInitializeEvent(&VirtualDiscSlots[i].Lock, SynchronizationEvent, TRUE);
    CreateDirectory("\\Device\\Virtual0");
    // Not a mountable type: opening \Device\CdRom1 reaches this driver directly.
    const char *control = "\\Device\\Virtual0\\Image0";
    if (!NT_SUCCESS(CreateDevice(&VirtualDiscDriverObject, sizeof(ULONG), control, FILE_DEVICE_UNKNOWN, &VirtualDiscControl)))
        return;
    *(PULONG)VirtualDiscControl->DeviceExtension = 0;
    VirtualDiscControl->Flags &= ~DO_DEVICE_INITIALIZING;
    CreateLink("\\Device\\CdRom1", control);
    CreateLink("\\??\\CdRom1:", control);
}

static __attribute__((noinline)) void UnmountVirtualDiscsImpl(void) {
    WaitForObject(&VirtualDiscMountLock);
    if (VirtualDiscSlots[0].Mounted || VirtualDiscSlots[1].Mounted)
        VirtualDiscLaunchUnmounts = VirtualDiscLaunchUnmounts + 1;
    UnmountAll();
    SignalEvent(&VirtualDiscMountLock);
}

static __attribute__((noinline)) void RestoreVirtualDiscMountsImpl(void) {
    WaitForObject(&VirtualDiscMountLock);
    for (ULONG n = 1; n <= VD_SLOTS; n++) {
        if (SavedVirtualDiscs[n - 1].InUse && !VirtualDiscSlots[n - 1].Mounted)
            Attach(n);
    }
    SignalEvent(&VirtualDiscMountLock);
}

#pragma code_seg()
#pragma const_seg()

// --- Resident guarded dispatch wrappers (never jump into reclaimed .xkf_vdvd when XkfHasVdvd == 0)

static NTSTATUS CompleteResident(PIRP Irp, NTSTATUS Status) {
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;
    IofCompleteRequest(Irp, 0);
    return Status;
}

static NTSTATUS NTAPI VirtualDiscCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    return CompleteResident(Irp, STATUS_SUCCESS);
}

static NTSTATUS NTAPI VirtualDiscRead(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    if (!XkfHasVdvd)
        return CompleteResident(Irp, STATUS_NO_MEDIA_IN_DEVICE_);
    return VirtualDiscReadImpl(DeviceObject, Irp);
}

static NTSTATUS NTAPI VirtualDiscDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    if (!XkfHasVdvd)
        return CompleteResident(Irp, STATUS_INVALID_DEVICE_REQUEST);
    return VirtualDiscDeviceControlImpl(DeviceObject, Irp);
}

DRIVER_OBJECT VirtualDiscDriverObject = {
    NULL,
    NULL,
    NULL,
    {VirtualDiscCreateClose, VirtualDiscCreateClose, VirtualDiscRead, VirtualDiscRead, IoInvalidDeviceRequest, IoInvalidDeviceRequest, IoInvalidDeviceRequest,
     IoInvalidDeviceRequest, IoInvalidDeviceRequest, IoInvalidDeviceRequest, VirtualDiscDeviceControl, IoInvalidDeviceRequest, IoInvalidDeviceRequest,
     IoInvalidDeviceRequest}};

// \Device\CdRom0's read and device-control routines (dvd_drive.cpp): true when a mounted DVD image took the request.
bool ServeVirtualDvd(PIRP Irp, NTSTATUS *Status) {
    if (!XkfHasVdvd || !VirtualDvdSlot)
        return false;
    return ServeVirtualDvdImpl(Irp, Status);
}

// The loader's media check (titles/title_loader.c): a mounted image is an Xbox game disc.
bool IsDvdImageMounted(void) {
    return XkfHasVdvd && VirtualDvdSlot != 0;
}

// Phase 1, after the drive (hardware/ide/ide_channel.cpp): the control device and its links.
void InitVirtualDiscs(void) {
    if (!XkfHasVdvd)
        return;
    InitVirtualDiscsImpl();
}

bool HasVirtualDiscFromLastTitle(void) {
    if (!XkfHasVdvd)
        return false;
    for (ULONG i = 0; i < VD_SLOTS; i++) {
        if (SavedVirtualDiscs[i].InUse && SavedVirtualDiscs[i].MountedByLastTitle)
            return true;
    }
    return false;
}

void ForgetVirtualDiscMounters(void) {
    for (ULONG i = 0; i < VD_SLOTS; i++)
        SavedVirtualDiscs[i].MountedByLastTitle = 0;
}

void UnmountVirtualDiscs(void) {
    if (!XkfHasVdvd)
        return;
    UnmountVirtualDiscsImpl();
}

ULONG CopyVirtualDiscMounts(void *Out, ULONG Size) {
    if (Size < sizeof(SavedVirtualDiscs))
        return 0;
    memcpy(Out, SavedVirtualDiscs, sizeof(SavedVirtualDiscs));
    return sizeof(SavedVirtualDiscs);
}

void RestoreVirtualDiscMountsFrom(const void *In, ULONG Size) {
    if (!XkfHasVdvd || Size != sizeof(SavedVirtualDiscs))
        return;
    memcpy(SavedVirtualDiscs, In, sizeof(SavedVirtualDiscs));
    RestoreVirtualDiscMountsImpl();
}

// The title-launch thread, before the first title (titles/title_loader.c): mounts from before a quick reboot come back.
void RestoreVirtualDiscMounts(void) {
    if (!XkfHasVdvd)
        return;
    RestoreVirtualDiscMountsImpl();
}

#if H720_KPROF
// Resident wrapper around the single shared Lz4DecodeCore() for kbench (safe even after .xkf_vdv pages are reclaimed on HDD boots).
int XkLz4DecodeBench(const uint8_t *src, uint32_t srcLen, uint8_t *dst, uint32_t dstLen) {
    return Lz4DecodeCore(src, srcLen, dst, dstLen) ? 1 : 0;
}
#endif
