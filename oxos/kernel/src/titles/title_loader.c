// SPDX-License-Identifier: GPL-2.0-only
// XBE loader and title launch (spec/stock/05 §2-4).
#include <titles/titles.h>
#include <diagnostics/diagnostics.h>
#include <io/io.h>
#include <core/core.h>
#include <core/scheduler.h> // TitleMainThread (serial builds)
#include <runtime/runtime.h>
#include <titles/title_start_call.h>
#include <titles/hand_over_record.h>
#include <hardware/chipset/chipset.h>
#include <hardware/ide/disk_stats.h> // H720Stats: why the dashboard (#790)
#include <hardware/video/video.h>
#include <storage/storage.h>
#include <memory/memory.h>
#include <crypto/crypto.h>
#include <filesystems/filesystems.h>

// The exported launch state (titles see these names).
OBJECT_STRING XeImageFileName;
XK_PERSIST PVOID LaunchDataPage;

#define XBE_BASE ((ULONG)0x10000)
#define XBE_MAGIC ((ULONG)0x48454258) // "XBEH"
// The XOR keys of the header's entry point (+0x128) and kernel thunk table address (+0x158): retail and debug XBEs.
#define XBE_ENTRY_KEY_RETAIL ((ULONG)0xA8FC57AB)
#define XBE_THUNK_KEY_RETAIL ((ULONG)0x5B6D40B6)
#define XBE_ENTRY_KEY_DEBUG ((ULONG)0x94859D4B)
#define XBE_THUNK_KEY_DEBUG ((ULONG)0xEFB1F152)
#define XBE_SECTION_WRITABLE ((ULONG)1)
#define XBE_SECTION_PRELOAD ((ULONG)2)
#define XBE_SECTION_HEAD_RO ((ULONG)0x10)
#define XBE_SECTION_TAIL_RO ((ULONG)0x20)
#define XBE_INIT_LIMIT_64_MB ((ULONG)4) // header +0x124 (init flags): the title keeps to 64 MB on a 128 MB console
// The titles whose contiguous memory may reach the upper 64 MB of a 128 MB console (test image): stock Halo CE (older mod builds) and Halo CE HD,
// the mod's own title ID "H720" (#691, D-arch-201).
#define UPPER_CONTIGUOUS_TITLE_ID_STOCK ((ULONG)0x4D530004)
#define UPPER_CONTIGUOUS_TITLE_ID_H720 ((ULONG)0x48373230)
#define STATUS_INVALID_IMAGE_FORMAT ((NTSTATUS)0xC000007B)
#define STATUS_ORDINAL_NOT_FOUND ((NTSTATUS)0xC0000138)
#define STATUS_REGION_MISMATCH ((NTSTATUS)0xC0050001)
#define STATUS_MEDIA_MISMATCH ((NTSTATUS)0xC0050002)

static ULONG XbeField(ULONG offset) {
    return *(ULONG *)(XBE_BASE + offset);
}

#ifndef XK_RETAIL_MEDIA_POLICY
#define XK_RETAIL_MEDIA_POLICY 0
#endif
XK_PERSIST ULONG DiscTitleId;            // the title pinned to the current game disc (0 = none)
UCHAR TitleOnHardDisk;                   // the title was loaded from the hard disk (LoadImageFile; not the dashboard)
static BOOLEAN TitleIsDashboard;         // the loaded image is a dashboard (keep .xkf_vdvd/.xkf_dvd resident)
XK_PERSIST UCHAR TitleDiscAuthenticated; // set by the DVD authentication (src/hardware/ide/dvd_drive.cpp)

// --- Exported state
XBAPI UCHAR XboxSignatureKey[16], XboxLANKey[16], XboxAlternateSignatureKeys[16][16];
// No Microsoft key: an open BSAFE key with public exponent 1 (2048 bits, modulus unused), so a valid signature is the PKCS#1 block of the digest itself. The
// CD-ROM driver signs the disc security sectors titles read this way (spec/stock/04 §3a); anything signed by Microsoft does not verify, as with no key at all
// (spec/stock/05 §4.5).
XBAPI UCHAR XePublicKeyData[284] = {'R', 'S', 'A', '1', 0x08, 0x01, 0, 0, 0, 0x08, 0, 0, 0xFF, 0, 0, 0, 1, 0, 0, 0};

XK_PERSIST ULONG ConsoleGameRegion = 0x7FFFFFFF; // all regions until the EEPROM is read

// Load diagnostics: the last load's status, an import missing from the kernel.
volatile NTSTATUS LastLoadStatus;
volatile ULONG LastMissingOrdinal;

static NTSTATUS ReadWholeFile(HANDLE h, PVOID buffer, ULONG length, ULONG offset, ULONG *got) {
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER o;
    o.QuadPart = offset;
    NTSTATUS status = NtReadFile(h, NULL, NULL, NULL, &iosb, buffer, length, &o);
    if (got)
        *got = NT_SUCCESS(status) ? iosb.Information : 0;
    return status;
}

static NTSTATUS OpenImage(HANDLE *h) {
    OBJECT_ATTRIBUTES a = {NULL, &XeImageFileName, OBJ_CASE_INSENSITIVE};
    IO_STATUS_BLOCK iosb;
    return NtOpenFile(h, GENERIC_READ | SYNCHRONIZE, &a, &iosb, FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
}

// --- Kernel files in C:\OXOS: C: on a FATX disk, /C/OXOS on an exFAT disk

// A whole file of at most MaxSize bytes, in pool memory the caller frees, with its length in *Got. Null when it does not open (*Status says why:
// STATUS_OBJECT_NAME_NOT_FOUND when it does not exist), is empty or larger, or cannot be read.
char *ReadOXOSFile(PCSZ Path, ULONG MaxSize, ULONG Tag, ULONG *Got, NTSTATUS *Status) {
    *Got = 0;
    HANDLE h;
    NTSTATUS status = OpenFile(Path, GENERIC_READ, FILE_SHARE_READ, FILE_NON_DIRECTORY_FILE, &h);
    *Status = status;
    if (!NT_SUCCESS(status))
        return NULL;
    IO_STATUS_BLOCK iosb;
    ULONG info[6] = {0}; // FILE_STANDARD_INFORMATION: EndOfFile at +8
    status = NtQueryInformationFile(h, &iosb, info, sizeof(info), FileStandardInformation);
    ULONG size = info[2];
    if (NT_SUCCESS(status) && (info[3] || size > MaxSize))
        status = STATUS_INSUFFICIENT_RESOURCES;
    char *text = NT_SUCCESS(status) && size ? (char *)ExAllocatePoolWithTag(size, Tag) : NULL;
    if (text)
        status = ReadWholeFile(h, text, size, 0, Got);
    NtClose(h);
    *Status = status;
    if (text && !NT_SUCCESS(status)) {
        ExFreePool(text);
        return NULL;
    }
    return text;
}

// --- Game-agnostic in-memory .jmp hotpatch engine (Issue #6)
// A launcher XBE populates XkHotpatchTable in XK_PERSIST (with persisted contiguous Records + Data buffers)
// before calling XLaunchNewImage("\Device\CdRom0\default.xbe"). When active and matching the loaded title,
// ApplyPatches() overlays matching .jmp offset:hexbytes (or VA) records onto each loaded section in LoadXbeSection()
// (covering both preloaded sections and dynamically loaded sections via XeLoadSection). Zero cost when inactive.

XK_PERSIST XK_HOTPATCH_TABLE XkHotpatchTable;
static bool HotpatchArmedForTitle;

static void LoadPatches(ULONG TitleId, BOOLEAN Dashboard) {
    HotpatchArmedForTitle = false;
    if (XkHotpatchTable.Magic != XK_HOTPATCH_MAGIC || XkHotpatchTable.Version != XK_HOTPATCH_VERSION || !(XkHotpatchTable.Flags & XK_HOTPATCH_FLAG_ACTIVE))
        return;
    bool valid = XkHotpatchTable.RecordCount && XkHotpatchTable.DataBytes && XkHotpatchTable.Records && XkHotpatchTable.Data &&
                 MmIsAddressValid((PVOID)XkHotpatchTable.Records) &&
                 MmIsAddressValid((PVOID)(XkHotpatchTable.Records + XkHotpatchTable.RecordCount - 1)) &&
                 MmIsAddressValid((PVOID)XkHotpatchTable.Data) &&
                 MmIsAddressValid((PVOID)(XkHotpatchTable.Data + XkHotpatchTable.DataBytes - 1));
    if (!valid) {
        XkHotpatchTable.Flags &= ~XK_HOTPATCH_FLAG_ACTIVE;
        return;
    }
    bool match = XkHotpatchTable.TargetTitleId ? (XkHotpatchTable.TargetTitleId == TitleId) : !Dashboard;
    if (match) {
        HotpatchArmedForTitle = true;
        XkHotpatchTable.AppliedCount = 0;
        if (!(XkHotpatchTable.Flags & XK_HOTPATCH_FLAG_PERSIST))
            XkHotpatchTable.Flags &= ~XK_HOTPATCH_FLAG_ACTIVE; // consumed for this title (HotpatchArmedForTitle stays true for XeLoadSection)
    } else if (!(XkHotpatchTable.Flags & XK_HOTPATCH_FLAG_PERSIST)) {
        XkHotpatchTable.Flags &= ~XK_HOTPATCH_FLAG_ACTIVE;
    }
}

static void ApplyPatches(const XBE_SECTION_HEADER *s) {
    if (!HotpatchArmedForTitle)
        return;
    ULONG count = XkHotpatchTable.RecordCount;
    ULONG dataBytes = XkHotpatchTable.DataBytes;
    const XK_HOTPATCH_RECORD *recs = XkHotpatchTable.Records;
    const UCHAR *data = XkHotpatchTable.Data;
    for (ULONG i = 0; i < count; i++) {
        const XK_HOTPATCH_RECORD *r = &recs[i];
        ULONG len = r->Length;
        if (!len || r->DataOffset > dataBytes || len > dataBytes - r->DataOffset || r->Offset > 0xFFFFFFFFu - len)
            continue;
        ULONG recStart = r->Offset, recEnd = recStart + len;
        ULONG secStart, secEnd, baseVa;
        if (r->Flags & XK_HOTPATCH_REC_VA) {
            secStart = s->VirtualAddress;
            secEnd = secStart + s->VirtualSize;
            baseVa = secStart;
        } else {
            if (!s->SizeOfRawData)
                continue;
            secStart = s->PointerToRawData;
            secEnd = secStart + s->SizeOfRawData;
            baseVa = s->VirtualAddress;
        }
        if (recStart < secEnd && recEnd > secStart) {
            ULONG lo = recStart > secStart ? recStart : secStart;
            ULONG hi = recEnd < secEnd ? recEnd : secEnd;
            memcpy((PUCHAR)(baseVa + (lo - secStart)), data + r->DataOffset + (lo - recStart), hi - lo);
            XkHotpatchTable.AppliedCount++;
        }
    }
}

// --- H7MAP compacted XBE page loader metadata (optional non-preloaded XBE section "H7MAP")
// Layout: 16-byte header { Magic='H7MP', Version=1, BitmapPages, Flags } + ceil(BitmapPages/8) dead-page bitmap bytes
// indexed from XBE_BASE (page p covers VA = XBE_BASE + p*0x1000; bit=1 => dead page: zero physical RAM, unmapped P=0).
#define XK_H7MAP_MAGIC   0x504D3748u /* "H7MP" */
#define XK_H7MAP_VERSION 1u

typedef struct _XK_H7MAP_HEADER {
    ULONG Magic;
    ULONG Version;
    ULONG BitmapPages;
    ULONG Flags;
} XK_H7MAP_HEADER;

static inline bool H7MapPageDead(const UCHAR *bitmap, ULONG bitmapPages, ULONG imagePage) {
    if (!bitmap || imagePage >= bitmapPages)
        return false;
    return (bitmap[imagePage >> 3] & (UCHAR)(1u << (imagePage & 7u))) != 0;
}

static bool H7MapRangeHasDead(const UCHAR *bitmap, ULONG bitmapPages, ULONG startVa, ULONG size) {
    if (!bitmap || !size || startVa < XBE_BASE)
        return false;
    ULONG p0 = (startVa - XBE_BASE) >> 12;
    ULONG p1 = ((startVa + size - 1u) - XBE_BASE) >> 12;
    for (ULONG p = p0; p <= p1 && p < bitmapPages; p++) {
        if (H7MapPageDead(bitmap, bitmapPages, p))
            return true;
    }
    return false;
}

static PUCHAR ReadH7MapBitmap(HANDLE file, const XBE_SECTION_HEADER *secs, ULONG count, ULONG sizeOfHeaders, ULONG sizeOfImage, ULONG *outPages) {
    *outPages = 0;
    for (ULONG i = 0; i < count; i++) {
        ULONG nameVa = secs[i].SectionName;
        if (nameVa < XBE_BASE || nameVa + 6u > XBE_BASE + sizeOfHeaders)
            continue;
        const char *name = (const char *)(ULONG_PTR)nameVa;
        if (name[0] != 'H' || name[1] != '7' || name[2] != 'M' || name[3] != 'A' || name[4] != 'P' || name[5] != 0)
            continue;
        if (secs[i].SizeOfRawData < sizeof(XK_H7MAP_HEADER) || secs[i].SizeOfRawData > 0x4000u)
            return NULL;
        XK_H7MAP_HEADER hdr;
        ULONG got = 0;
        if (!NT_SUCCESS(ReadWholeFile(file, &hdr, sizeof(hdr), secs[i].PointerToRawData, &got)) || got != sizeof(hdr))
            return NULL;
        ULONG maxPages = (sizeOfImage + 0xFFFu) >> 12;
        if (hdr.Magic != XK_H7MAP_MAGIC || hdr.Version != XK_H7MAP_VERSION || !hdr.BitmapPages || hdr.BitmapPages > maxPages)
            return NULL;
        ULONG bytes = (hdr.BitmapPages + 7u) >> 3;
        if (sizeof(hdr) + bytes > secs[i].SizeOfRawData)
            return NULL;
        PUCHAR bm = (PUCHAR)ExAllocatePoolWithTag(bytes, 'mP7H');
        if (!bm)
            return NULL;
        if (!NT_SUCCESS(ReadWholeFile(file, bm, bytes, secs[i].PointerToRawData + sizeof(hdr), &got)) || got != bytes) {
            ExFreePool(bm);
            return NULL;
        }
        *outPages = hdr.BitmapPages;
        return bm;
    }
    return NULL;
}

// --- Sections (refcounted; neighbouring sections share their head/tail pages)

static NTSTATUS LoadXbeSectionCompacted(HANDLE file, XBE_SECTION_HEADER *s, const UCHAR *h7map, ULONG h7mapPages) {
    bool compacted = H7MapRangeHasDead(h7map, h7mapPages, s->VirtualAddress, s->VirtualSize);
    NTSTATUS status;
    if (!compacted) {
        PVOID base = (PVOID)s->VirtualAddress;
        SIZE_T size = s->VirtualSize;
        status = CommitImageMemory(&base, &size);
    } else {
        ULONG pageStart = s->VirtualAddress & ~0xFFFu;
        ULONG pageEnd = (s->VirtualAddress + s->VirtualSize + 0xFFFu) & ~0xFFFu;
        ULONG secPages = (pageEnd - pageStart) >> 12;
        ULONG bmBytes = (secPages + 7u) >> 3;
        PUCHAR secBm = (PUCHAR)ExAllocatePoolWithTag(bmBytes ? bmBytes : 1u, 'sP7H');
        if (!secBm)
            return STATUS_INSUFFICIENT_RESOURCES;
        memset(secBm, 0, bmBytes ? bmBytes : 1u);
        ULONG firstImgPage = (pageStart - XBE_BASE) >> 12;
        for (ULONG p = 0; p < secPages; p++) {
            if (H7MapPageDead(h7map, h7mapPages, firstImgPage + p))
                secBm[p >> 3] |= (UCHAR)(1u << (p & 7u));
        }
        status = xk_mm_commit_image_compacted((PVOID)pageStart, pageEnd - pageStart, secBm, secPages);
        ExFreePool(secBm);
    }
    XK_MARK("mark: load: section committed");
    if (!NT_SUCCESS(status))
        return status;
    (*s->HeadSharedPageReferenceCount)++;
    (*s->TailSharedPageReferenceCount)++;
    if (!compacted) {
        if (s->SizeOfRawData)
            status = ReadWholeFile(file, (PVOID)s->VirtualAddress, s->SizeOfRawData, s->PointerToRawData, NULL);
        XK_MARK("mark: load: section read");
        if (NT_SUCCESS(status)) {
            if (s->VirtualSize > s->SizeOfRawData)
                memset((PUCHAR)s->VirtualAddress + s->SizeOfRawData, 0, s->VirtualSize - s->SizeOfRawData);
            ApplyPatches(s);
            XK_MARK("mark: load: section checked");
        }
    } else {
        ULONG cur = s->VirtualAddress;
        ULONG end = s->VirtualAddress + s->VirtualSize;
        ULONG rawEnd = s->VirtualAddress + s->SizeOfRawData;
        while (NT_SUCCESS(status) && cur < end) {
            ULONG pageVa = cur & ~0xFFFu;
            ULONG nextVa = pageVa + 0x1000u;
            if (nextVa > end)
                nextVa = end;
            ULONG imgPage = (pageVa - XBE_BASE) >> 12;
            if (!H7MapPageDead(h7map, h7mapPages, imgPage)) {
                if (cur < rawEnd) {
                    ULONG readEnd = nextVa < rawEnd ? nextVa : rawEnd;
                    ULONG chunk = readEnd - cur;
                    status = ReadWholeFile(file, (PVOID)cur, chunk, s->PointerToRawData + (cur - s->VirtualAddress), NULL);
                    if (NT_SUCCESS(status) && readEnd < nextVa)
                        memset((PUCHAR)readEnd, 0, nextVa - readEnd);
                } else {
                    memset((PUCHAR)cur, 0, nextVa - cur);
                }
            }
            cur = nextVa;
        }
        XK_MARK("mark: load: section read");
        if (NT_SUCCESS(status)) {
            ApplyPatches(s);
            XK_MARK("mark: load: section checked");
        }
    }
    if (!NT_SUCCESS(status)) {
        (*s->HeadSharedPageReferenceCount)--;
        (*s->TailSharedPageReferenceCount)--;
        return status;
    }
    s->SectionReferenceCount = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS LoadXbeSection(HANDLE file, XBE_SECTION_HEADER *s) {
    return LoadXbeSectionCompacted(file, s, NULL, 0);
}

static void UnloadXbeSection(XBE_SECTION_HEADER *s) {
    ULONG start = s->VirtualAddress, end = s->VirtualAddress + s->VirtualSize;
    if (--*s->HeadSharedPageReferenceCount)
        start = (start + 0x1000) & ~0xFFFu;
    if (--*s->TailSharedPageReferenceCount)
        end &= ~0xFFFu;
    if (start < end) {
        PVOID base = (PVOID)start;
        SIZE_T size = end - start;
        NtFreeVirtualMemory(&base, &size, MEM_DECOMMIT);
    }
}

XBAPI NTSTATUS NTAPI XeLoadSection(XBE_SECTION_HEADER *Section) {
    if (Section->SectionReferenceCount) {
        Section->SectionReferenceCount++;
        return STATUS_SUCCESS;
    }
    HANDLE h;
    NTSTATUS status = OpenImage(&h);
    if (NT_SUCCESS(status)) {
        status = LoadXbeSection(h, Section);
        NtClose(h);
    }
    return status;
}

XBAPI NTSTATUS NTAPI XeUnloadSection(XBE_SECTION_HEADER *Section) {
    if (!Section->SectionReferenceCount)
        return STATUS_INVALID_PARAMETER;
    if (--Section->SectionReferenceCount == 0)
        UnloadXbeSection(Section);
    return STATUS_SUCCESS;
}

#ifndef XK_TRACE_IMPORTS
#define XK_TRACE_IMPORTS 0
#endif

// --- Kernel thunks: entries are ordinals (low 16 bits), resolved through our own export directory.

ULONG KernelExportAddress(ULONG Ordinal) {
    PUCHAR image = (PUCHAR)0x80010000;
    PUCHAR nt = image + *(ULONG *)(image + 0x3C);
    ULONG exportRva = *(ULONG *)(nt + 0x78);
    if (!exportRva)
        return 0;
    PUCHAR exports = image + exportRva;
    ULONG index = Ordinal - *(ULONG *)(exports + 0x10);
    PULONG functions = (PULONG)(image + *(ULONG *)(exports + 0x1C));
    if (index >= *(ULONG *)(exports + 0x14) || !functions[index])
        return 0;
    return (ULONG)image + functions[index];
}

static NTSTATUS ResolveKernelThunks(PULONG thunk) {
    NTSTATUS status = STATUS_SUCCESS;
    for (; *thunk; thunk++) {
        ULONG ordinal = *thunk & 0xFFFF;
        ULONG target = KernelExportAddress(ordinal);
        if (!target) {
            LastMissingOrdinal = ordinal;
            status = STATUS_ORDINAL_NOT_FOUND; // keep going so the list of missing ordinals is complete
            continue;
        }
        *thunk = target;
#if XK_TRACE_IMPORTS
        *thunk = XkTraceWrap((USHORT)ordinal, *thunk);
#endif
    }
    return status;
}

// --- Loading an image (spec/stock/05 §4)

// Media of the launch device (spec/stock/05 §4.10): 1 hard disk, CD 0xC, DVD variants otherwise.
static NTSTATUS MediaFlags(HANDLE file, ULONG *flags) {
    IO_STATUS_BLOCK iosb;
    ULONG dev[2];
    NTSTATUS status = NtQueryVolumeInformationFile(file, &iosb, dev, sizeof(dev), FileFsDeviceInformation);
    if (!NT_SUCCESS(status))
        return status;
    if (dev[0] != FILE_DEVICE_CD_ROM) {
        *flags = 1;
        return STATUS_SUCCESS;
    }
    // An authenticated Xbox game disc, or a disc image.
    if (TitleDiscAuthenticated || IsDvdImageMounted()) {
        *flags = 2;
        return STATUS_SUCCESS;
    }
    ULONG in[6] = {0}, out[6] = {0};
    status = NtDeviceIoControlFile(file, NULL, NULL, NULL, &iosb, 0x335140 /*IOCTL_DVD_READ_STRUCTURE*/, in, sizeof(in), out, sizeof(out));
    if (status == (NTSTATUS)0xC0000014) { // not a DVD
        *flags = 0xC;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status))
        return status;
    UCHAR layer = ((PUCHAR)out)[6];
    *flags = (layer & 0x0F) == 1 ? ((layer & 0x60) ? 0x24 : 0x14) : ((layer & 0x60) ? 0x84 : 0x44);
    return STATUS_SUCCESS;
}

static void ReleaseImage(void) {
    PVOID base = (PVOID)XBE_BASE;
    SIZE_T size = 0;
    NtFreeVirtualMemory(&base, &size, 0x8000 /*MEM_RELEASE*/);
}

static bool XbeVaInside(ULONG va, ULONG sizeOfImage) {
    return va >= XBE_BASE && va < XBE_BASE + sizeOfImage;
}

static bool XbeEntryThunkUsable(ULONG e, ULONG t, ULONG sizeOfImage) {
    return XbeVaInside(e, sizeOfImage) && (!t || XbeVaInside(t, sizeOfImage));
}

static NTSTATUS LoadImageFile(PCSZ Path, BOOLEAN Dashboard) {
    BootStep(STEP_IMAGE);
    if (XeImageFileName.Buffer)
        ExFreePool(XeImageFileName.Buffer);
    ULONG n = 0;
    while (Path[n])
        n++;
    XeImageFileName.Buffer = (PCHAR)ExAllocatePoolWithTag(n + 1, 'nFeX');
    if (!XeImageFileName.Buffer)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(XeImageFileName.Buffer, Path, n + 1);
    XeImageFileName.Length = (USHORT)n;
    XeImageFileName.MaximumLength = (USHORT)(n + 1);

    HANDLE h;
    NTSTATUS status = OpenImage(&h);
    if (!NT_SUCCESS(status))
        return status;
    PUCHAR head = (PUCHAR)ExAllocatePoolWithTag(0x1000, 'iHeX');
    ULONG got = 0;
    if (!head) {
        NtClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = ReadWholeFile(h, head, 0x1000, 0, &got);
    ULONG sizeOfHeaders = *(ULONG *)(head + 0x108), sizeOfImage = *(ULONG *)(head + 0x10C);
    bool reserved = false;
    if (NT_SUCCESS(status) && (got < 0x178 || *(ULONG *)head != XBE_MAGIC || sizeOfHeaders < 0x179 || sizeOfImage < sizeOfHeaders ||
                               *(ULONG *)(head + 0x104) != XBE_BASE))
        status = STATUS_INVALID_IMAGE_FORMAT;
    if (NT_SUCCESS(status)) {
        PVOID base = (PVOID)XBE_BASE;
        SIZE_T size = sizeOfImage;
        status = NtAllocateVirtualMemory(&base, 0, &size, MEM_RESERVE, PAGE_READWRITE);
        reserved = NT_SUCCESS(status);
        size = sizeOfHeaders;
        if (reserved)
            status = CommitImageMemory(&base, &size);
    }
    if (NT_SUCCESS(status)) {
        memcpy((PVOID)XBE_BASE, head, got < sizeOfHeaders ? got : sizeOfHeaders);
        XK_MARK("mark: load: first page copied");
        if (sizeOfHeaders > got)
            status = ReadWholeFile(h, (PVOID)(XBE_BASE + got), sizeOfHeaders - got, got, NULL);
    }
    ExFreePool(head);
    // The header fields only once the headers are in memory: a file that failed the first-page checks reserved nothing.
    bool loaded = NT_SUCCESS(status);
    ULONG cert = loaded ? XbeField(0x118) : 0, sections = loaded ? XbeField(0x120) : 0, count = loaded ? XbeField(0x11C) : 0;
    if (NT_SUCCESS(status) &&
        (cert < XBE_BASE || cert + 0x1D0 > XBE_BASE + sizeOfHeaders || sections < XBE_BASE || sections + count * 0x38 > XBE_BASE + sizeOfHeaders ||
         XbeField(0x15C)))
        status = STATUS_INVALID_IMAGE_FORMAT;
    if (NT_SUCCESS(status)) {
        // Entry point and thunk table are XOR-encoded: the retail keys when they give an entry point and thunk table inside the image, else the debug keys. A
        // thunk table at 0 is an XBE with no kernel imports for the loader (packed XBEs such as EvolutionX's dashboard resolve their own), and is left
        // unresolved.
        ULONG entry = XbeField(0x128), thunk = XbeField(0x158);
        if (XbeEntryThunkUsable(entry ^ XBE_ENTRY_KEY_RETAIL, thunk ^ XBE_THUNK_KEY_RETAIL, sizeOfImage)) {
            entry ^= XBE_ENTRY_KEY_RETAIL;
            thunk ^= XBE_THUNK_KEY_RETAIL;
        } else {
            entry ^= XBE_ENTRY_KEY_DEBUG;
            thunk ^= XBE_THUNK_KEY_DEBUG;
        }
        *(ULONG *)(XBE_BASE + 0x128) = entry;
        *(ULONG *)(XBE_BASE + 0x158) = thunk;
        if (!XbeEntryThunkUsable(entry, thunk, sizeOfImage))
            status = STATUS_INVALID_IMAGE_FORMAT;
    }
    // Media/region policy: XK_RETAIL_MEDIA_POLICY=1 enforces both like a retail kernel; the default behaves like a modded BIOS (which patches the stock kernel
    // to allow any media and region), so discs that cannot be authenticated (backups, XISOs in emulators) still start. Authenticated discs are pinned either
    // way.
    ULONG region = NT_SUCCESS(status) ? *(ULONG *)(cert + 0xA0) : 0;
    if (NT_SUCCESS(status) && !(region & ConsoleGameRegion) && XK_RETAIL_MEDIA_POLICY)
        status = STATUS_REGION_MISMATCH;
    ULONG media = 0; // 1 = the hard disk (MediaFlags); only checked for titles
    if (NT_SUCCESS(status) && !Dashboard) {
        status = MediaFlags(h, &media);
        if (NT_SUCCESS(status) && !(*(ULONG *)(cert + 0x9C) & media) && XK_RETAIL_MEDIA_POLICY)
            status = STATUS_MEDIA_MISMATCH;
        if (NT_SUCCESS(status) && media == 2) { // an authenticated game disc runs one title until it is changed
            ULONG titleId = *(ULONG *)(cert + 8);
            if (!DiscTitleId)
                DiscTitleId = titleId;
            else if (DiscTitleId != titleId)
                status = STATUS_MEDIA_MISMATCH;
        }
    }
    TitleOnHardDisk = media == 1;
    TitleIsDashboard = Dashboard;
    XBE_SECTION_HEADER *sec = (XBE_SECTION_HEADER *)sections;
    if (NT_SUCCESS(status))
        LoadPatches(*(ULONG *)(cert + 8), Dashboard);
    XK_MARK("mark: load: patches read");
    ULONG h7mapPages = 0;
    PUCHAR h7map = NT_SUCCESS(status) ? ReadH7MapBitmap(h, sec, count, sizeOfHeaders, sizeOfImage, &h7mapPages) : NULL;
    for (ULONG i = 0; NT_SUCCESS(status) && i < count; i++) {
        if (sec[i].Flags & XBE_SECTION_PRELOAD)
            status = LoadXbeSectionCompacted(h, &sec[i], h7map, h7mapPages);
    }
    if (h7map)
        ExFreePool(h7map);
    // SMC events from now on; an eject handled during boot sends a disc title back (to the dashboard), as the reference does (spec/stock/05 §4.16). A title on
    // the hard disk still starts: a console without a DVD drive reports an eject at every boot.
    XK_MARK("mark: load: sections loaded");
    if (NT_SUCCESS(status) && ArmSmcEvents(Dashboard) && !Dashboard && media != 1)
        status = (NTSTATUS)0xC000003A;
    XK_MARK("mark: load: SMC events armed");
    // SMC "reset on eject" (spec/stock/05 §4.16): kept off (0x19 = 1, boot flag 8) for the dashboard, titles allowed on non-secure media, boot flag 4 and
    // manufacturing units; turned back on for everything else.
    if (NT_SUCCESS(status)) {
        bool keepOff = Dashboard || (*(ULONG *)(cert + 0x9C) & 0x80000000) || (BootFlags & 4) || (ConsoleGameRegion & 0x80000000);
        if (!keepOff && (!KiQuickRebootFlag || (BootFlags & 8))) {
            BootFlags &= ~8;
            while (!NT_SUCCESS(HalWriteSMBusValue(0x20, 0x19, FALSE, 0))) {
                // Retry until the SMC accepts the write.
            }
        } else if (keepOff && !KiQuickRebootFlag && !(BootFlags & 8)) {
            BootFlags |= 8;
            while (!NT_SUCCESS(HalWriteSMBusValue(0x20, 0x19, FALSE, 1))) {
                // Retry until the SMC accepts the write.
            }
        }
    }
    XK_MARK("mark: load: SMC reset on eject set");
    if (NT_SUCCESS(status) && XbeField(0x158)) // 0: no kernel thunk table
        status = ResolveKernelThunks((PULONG)XbeField(0x158));
    XK_MARK("mark: load: kernel thunks resolved");
    if (NT_SUCCESS(status)) {
        for (ULONG i = 0; i < count; i++) {
            if ((sec[i].Flags & (XBE_SECTION_PRELOAD | XBE_SECTION_WRITABLE)) != XBE_SECTION_PRELOAD)
                continue;
            ULONG start = sec[i].VirtualAddress, end = start + sec[i].VirtualSize;
            if (!(sec[i].Flags & XBE_SECTION_TAIL_RO))
                end &= ~0xFFFu;
            if (!(sec[i].Flags & XBE_SECTION_HEAD_RO))
                start = (start + 0x1000) & ~0xFFFu;
            if (start < end) {
                PVOID base = (PVOID)start;
                SIZE_T size = end - start;
                ULONG old;
                NtProtectVirtualMemory(&base, &size, PAGE_EXECUTE_READ, &old);
            }
        }
        XK_MARK("mark: load: sections protected");
        // The per-title keys (XboxLANKey, XboxSignatureKey, XboxAlternateSignatureKeys) are exported as zero data: OXOS holds no certificate key (D-arch-314).
        // A 128 MB console's upper half, unless the XBE asks for the 64 MB limit (spec/stock/09 §10).
        bool noLimit = !(XbeField(0x124) & XBE_INIT_LIMIT_64_MB);
        if (noLimit)
            AllowUpperMemory();
        // Contiguous memory above 64 MB only for the titles that ask for it (decided here for every load, so the next title starts without it): a
        // title that is not held to 64 MB and has one of these title IDs (the certificate's +8). Other titles without the limit flag (homebrew) get what
        // v0.6.9 gave.
        ULONG titleId = *(ULONG *)(cert + 8);
        AllowUpperContiguousMemory(noLimit && (titleId == UPPER_CONTIGUOUS_TITLE_ID_STOCK || titleId == UPPER_CONTIGUOUS_TITLE_ID_H720));
    }
    NtClose(h);
    if (NT_SUCCESS(status))
        SetGamePartition(Path); // level 2 (D-arch-285): the partition of the image the kernel really started
    if (!NT_SUCCESS(status) && reserved)
        ReleaseImage();
    LastLoadStatus = status;
    return status;
}

// Path's title-loading event (spec/oxos_internal/34 §7.2), then Path. Target (INI_REDIRECT_MAX_PATH + 1 bytes), for a launch an extension may redirect: when
// one names an XBE there (oxos_title_redirect), Path is not loaded and the result is STATUS_REPARSE.
NTSTATUS LoadImage(PCSZ Path, BOOLEAN Dashboard, char *Target) {
    SetGamePartition(NULL);
    if (Target)
        Target[0] = 0;
    QueueKeptPagesLast(); // the title's pages from above 0x61000 first, as on the stock kernel
    NTSTATUS status = LoadImageFile(Path, Dashboard);
    XK_SERIAL("load %s: %#lx\n", Path, status);
    if (!NT_SUCCESS(status)) { // #790: the next question of a start that ends on the dashboard
        H720Stats.LoadFailStatus = (ULONG)status;
        H720Stats.LoadFails += (H720Stats.LoadFails < 255);
    }
    return status;
}

// --- Launch (spec/stock/05 §1-3, §5)

volatile ULONG TitleLaunched;          // 1 = disc title, 2 = dashboard, 3 = from the LaunchDataPage, 4 = from the File Manager, 5 = the boot video player
volatile ULONG LaunchReason;           // the cold-boot pre-launch check result (§1)
volatile ULONG DashboardLaunchData[3]; // diagnostics: {type, reason, code} as last written for the dashboard

// The dashboard (spec/oxos_internal/19_dashboard_choice.md): the Xbox dashboard, C:\xboxdash.xbe, as the stock kernel starts it.
#define STOCK_DASHBOARD "\\Device\\Harddisk0\\Partition2\\xboxdash.xbe"

// The launch data page's layout (one 4 KB page; the fields the kernel reads).
typedef struct _LAUNCH_DATA_PAGE {
    ULONG LaunchDataType;
    ULONG TitleId;
    CHAR LaunchPath[520];
    ULONG Flags;
    UCHAR Pad[492];
    ULONG DashboardReason; // +0x400
    ULONG Reserved;
    ULONG DashboardCode;   // +0x408
    UCHAR LaunchData[3060];
} LAUNCH_DATA_PAGE;
XK_SIZE(LAUNCH_DATA_PAGE, 0x1000);

#if H720_PROBE1 && H720_WATCHDOG
static NTSTATUS LoadFromFolder(PCSZ Path, ULONG FolderLength, bool Redirectable);
#endif

// noinline: the caller's return address says which launch path chose the dashboard (#790: written to the statistics block, resolved with the map).
static __attribute__((noinline)) void LaunchDashboard(void) {
    H720Stats.DashCaller = (ULONG)__builtin_return_address(0);
    H720Stats.HandedOver = (KernelFromDiskFlags & KERNEL_FROM_DISK_HANDED_OVER) != 0;
    H720Stats.DashCount += (H720Stats.DashCount < 255);
#if H720_PROBE1 && H720_WATCHDOG
    { // Dev/playtest recovery: try <game_folder>\default.xbe once before ever falling back to dashboard (#763).
        static bool wdDashFallbackTried;
        CHAR fb[160];
        ULONG fbl = 0;
        if (!wdDashFallbackTried && WdFallbackPath(fb, sizeof(fb), &fbl)) {
            wdDashFallbackTried = true;
            if (NT_SUCCESS(LoadFromFolder(fb, fbl, true)))
                return;
        }
    }
#endif
    if (NT_SUCCESS(LoadImage(STOCK_DASHBOARD, TRUE, NULL)))
        return;
    if (!KiQuickRebootFlag) {
        LAUNCH_DATA_PAGE *ldp = (LAUNCH_DATA_PAGE *)LaunchDataPage;
        ULONG code = 13;
        if (ldp && ldp->LaunchDataType == 1)
            code += ldp->DashboardReason;
        else if (TitleDiscAuthenticated)
            code = 20;
        FatalErrorHalt(code);
    }
    HalReturnToFirmware(4);
}

static bool IsDashboardOnDisk(void) {
    return PathExists(STOCK_DASHBOARD);
}

// Made where PrepareToEnterTitle would move it before the next title: made at the top of memory (MmAllocateContiguousMemory), it sat there, persisted, from
// the quick reboot until that move, and the extensions' TITLE_LOADED came in between (test_extensions caught it there now and then).
PVOID AllocateLaunchDataPage(void) {
    ULONG kernelPhys = MmGetPhysicalAddress((PVOID)0x80010000);
    PVOID page = AllocateKeptMemory(0x1000, 0, kernelPhys - 1, PAGE_READWRITE, false);
    if (!page)
        page = AllocateKeptMemory(0x1000, 0, OXOS_KEPT_MEMORY_HIGHEST, PAGE_READWRITE, false);
    if (!page)
        page = MmAllocateContiguousMemory(0x1000);
    return page;
}

static void LaunchDashboardWithReason(ULONG Reason, ULONG Code) {
    if (!LaunchDataPage)
        LaunchDataPage = AllocateLaunchDataPage();
    if (LaunchDataPage) {
        MmPersistContiguousMemory(LaunchDataPage, 0x1000, TRUE);
        LAUNCH_DATA_PAGE *ldp = (LAUNCH_DATA_PAGE *)LaunchDataPage;
        memset(ldp, 0, 0x1000);
        ldp->LaunchDataType = 1;
        ldp->DashboardReason = Reason;
        ldp->DashboardCode = Code;
        DashboardLaunchData[0] = 1;
        DashboardLaunchData[1] = Reason;
        DashboardLaunchData[2] = Code;
    }
    H720Stats.DashReason = Reason;
    H720Stats.DashCode = Code;
    LaunchDashboard();
}

static void FreeLaunchDataPage(void) {
    PVOID page = LaunchDataPage;
    LaunchDataPage = NULL;
    MmFreeContiguousMemory(page);
}

static bool ShowPlainDashboardError(NTSTATUS s) {
    return s == (NTSTATUS)0xC0000010 || s == (NTSTATUS)0xC0000013 || s == (NTSTATUS)0xC0000015 || s == (NTSTATUS)0xC0000034 || s == (NTSTATUS)0xC000003A ||
           s == (NTSTATUS)0xC00000A3 || s == (NTSTATUS)0xC000014F;
}

static NTSTATUS LoadFromFolder(PCSZ Path, ULONG FolderLength, bool Redirectable) {
    (void)Redirectable;
    char folder[256];
    bool linked = false;
    if (FolderLength && FolderLength < sizeof(folder)) {
        strlcpy(folder, Path, FolderLength + 1);
        linked = NT_SUCCESS(CreateLink("\\??\\D:", folder));
    }
    NTSTATUS status = LoadImage(Path, FALSE, NULL);
    if (!NT_SUCCESS(status) && linked)
        DeleteLink("\\??\\D:");
#if H720_PROBE1 && H720_WATCHDOG
    if (NT_SUCCESS(status))
        WdNoteTitleLoaded(FolderLength);
#endif
    return status;
}

static bool RedirectLaunch(PCSZ Path) {
    (void)Path;
    return false;
}

enum { BOOT_VIDEO_NONE = 0, BOOT_VIDEO_COLD_BOOT = 1, BOOT_VIDEO_QUICK_REBOOT = 2, BOOT_VIDEO_TITLE = 3 };
XK_PERSIST volatile ULONG BootVideoPlace;

#if H720_PROBE1 && H720_WATCHDOG
// Flush a sealed 1536 B H7PK packet directly to <game_folder>\h720dev\crash\CRASH.BIN right before
// launching the fallback/relaunch title so the crash dump survives even if default.xbe swaps kernels
// (wiping .persist) or is a release build without a dev crash flusher (#1476).
static void WdFlushPendingCrashFile(const char *folderPath, ULONG folderLen) {
    const ULONG *hdr = (const ULONG *)H720H7Pk;
    if (hdr[0] != 0x4B503748u || hdr[2] != 1536u || !folderPath || !folderLen || folderLen + 32u >= 192u)
        return;
    CHAR p[192];
    memcpy(p, folderPath, folderLen);
    static const char suffix[] = "\\h720dev\\crash\\CRASH.BIN";
    memcpy(p + folderLen, suffix, sizeof(suffix));
    OBJECT_STRING s = {(USHORT)(folderLen + sizeof(suffix) - 1), (USHORT)(folderLen + sizeof(suffix)), p};
    OBJECT_ATTRIBUTES oa = {NULL, &s, OBJ_CASE_INSENSITIVE};
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    NTSTATUS st = NtCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (NT_SUCCESS(st) && h) {
        LARGE_INTEGER off = {0};
        NtWriteFile(h, NULL, NULL, NULL, &iosb, H720H7Pk + 0x10, 1536u, &off);
        NtClose(h);
    }
}
#endif

// §2. Returns with TitleLaunched set once an image is loaded (or does not return).
static void LaunchTitle(ULONG Reason) {
    NTSTATUS status;
    LAUNCH_DATA_PAGE *ldp = (LAUNCH_DATA_PAGE *)LaunchDataPage;
    if (!Reason && ldp && (ldp->Flags & 1)) { // already tried once: do not loop
        FreeLaunchDataPage();
        ldp = NULL;
    }
#if H720_PROBE1 && H720_WATCHDOG
    CHAR wdPath[sizeof(H720WdRelaunchPath)];
    wdPath[0] = 0;
    if (H720WdRelaunchPath[0]) {
        memcpy(wdPath, H720WdRelaunchPath, sizeof(wdPath));
        wdPath[sizeof(wdPath) - 1] = 0;
        H720WdRelaunchPath[0] = 0; // always consume so a stale path never persists across LaunchDataPage / Reason boots
    }
    if (!Reason && !ldp && wdPath[0]) {
        ULONG folder = 0;
        for (ULONG i = 0; wdPath[i]; i++) {
            if (wdPath[i] == ';') {
                wdPath[i] = '\\';
                folder = i;
                break;
            }
        }
        ULONG lastStage = (H720H7Rb[0] == WD_RB_MAGIC) ? (H720H7Rb[2] >> 16) : H720WdRb.stage;
        if (wd_should_fallback_default(wdPath, &H720WdRb, lastStage)) {
            // #1476 Hole #2: broken scratch XBE failed early or hit max fails -> fall back to default.xbe and flush CRASH.BIN
            // AFTER LoadFromFolder() sets H720Game.GamePart (level-2 write guard).
            if (WdFallbackPath(wdPath, sizeof(wdPath), &folder) && NT_SUCCESS(LoadFromFolder(wdPath, folder, true))) {
                WdFlushPendingCrashFile(wdPath, folder);
                TitleLaunched = 3;
                return;
            }
        }
        status = LoadFromFolder(wdPath, folder, true);
        if (NT_SUCCESS(status)) {
            if (folder)
                WdFlushPendingCrashFile(wdPath, folder);
            TitleLaunched = 3;
            return;
        }
        // Scratch XBE (e.g. h720dev\xbx\bench_head.xbe) missing/deleted: fall back to <game_folder>\default.xbe (#763).
        if (WdFallbackPath(wdPath, sizeof(wdPath), &folder) && NT_SUCCESS(LoadFromFolder(wdPath, folder, true))) {
            TitleLaunched = 3;
            return;
        }
    }
#endif
    if (!Reason && ldp) {
        // A. A title asked for another title.
        ldp->Flags |= 1;
        CHAR path[361];
        memcpy(path, ldp->LaunchPath, 360);
        path[360] = 0;
        if (ldp->LaunchDataType == 0xFFFFFFFF)
            FreeLaunchDataPage();
        if (!path[0]) {
            TitleLaunched = 2;
            LaunchDashboard();
            return;
        }
        // "\Device\...\dir;name.xbe": D: is the directory, the image is dir\name.xbe.
        ULONG folder = 0;
        for (ULONG i = 0; path[i]; i++) {
            if (path[i] == ';') {
                path[i] = '\\';
                folder = i;
                break;
            }
        }
        // An image that is not on the disc (a dashboard starting a title from the hard disk): a disc image left mounted by an earlier launch is unmounted, so
        // this title's own restart or exit falls back to the dashboard, not to that image's title (spec/oxos_internal/16 §5).
        if (IsLaunchAwayFromDisc(path))
            UnmountVirtualDiscs();
        // The redirect file's target in its place (spec/oxos_internal/33), else the image the page names.
        if (RedirectLaunch(path)) {
            TitleLaunched = 3;
            return;
        }
        status = LoadFromFolder(path, folder, true);
        if (NT_SUCCESS(status)) {
            TitleLaunched = 3;
            return;
        }
    } else {
        // B. A title delivered by netboot (titles/title_netboot.c), else the disc, else the dashboard. The netbooted title runs whatever the dashboard would
        // be asked to do (a console without a clock backup always has a reason: the clock is not set).
        if (BootPagesPresent() && LaunchNetbootTitle()) {
            TitleLaunched = 1;
            return;
        }
        ULONG tray, before, after;
        HalReadSMCTrayState(&tray, &before);
        status = LoadFromFolder("\\Device\\CdRom0\\default.xbe", 0, !LaunchDataPage); // an extension may start its menu in the disc's place
        if (NT_SUCCESS(status)) {
            TitleLaunched = 1;
            return;
        }
        TitleLaunched = 2;
        if (Reason) {
            LaunchDashboardWithReason(3, Reason);
            return;
        }
        HalReadSMCTrayState(&tray, &after);
        if (tray != 0x60) {
            LaunchDashboard();
            return;
        }
        if (before != after)
            status = (NTSTATUS)0xC00000A3;
        if (ShowPlainDashboardError(status)) {
            LaunchDashboard();
            return;
        }
    }
    TitleLaunched = 2;
    LaunchDashboardWithReason(1, status == STATUS_REGION_MISMATCH ? 3 : status == STATUS_MEDIA_MISMATCH ? 5 : 1);
}

// Whether the launch data page asks for a title: a launch path not yet tried (a return to the dashboard asks for none).
static void LaunchAfterQuickReboot(void) {
    ULONG place = BootVideoPlace;
    BootVideoPlace = BOOT_VIDEO_NONE;
    if ((place & 0xFF) == BOOT_VIDEO_TITLE) {
        LaunchReason = place >> 8;
        LaunchTitle(LaunchReason);
        return;
    }
    if (place == BOOT_VIDEO_COLD_BOOT && (BootFlags & 0x08)) {
        TitleLaunched = 2;
        LaunchDashboard();
        return;
    }
    LAUNCH_DATA_PAGE *ldp = (LAUNCH_DATA_PAGE *)LaunchDataPage;
    if (place == BOOT_VIDEO_NONE && (!ldp || (ldp->Flags & 1)) && !HasVirtualDiscFromLastTitle())
        UnmountVirtualDiscs();
    LaunchTitle(0);
}

// The launch data page below the kernel, as on the stock kernel (spec/stock/28 §3), else below the stock kernel's image end, where no title claims memory
// either; left there when it is already. A title makes its own anywhere (XLaunchNewImage: at the top of memory), and left there, persisted, it split the 32
// MB a title's Direct3D takes from there (spec/oxos_internal/34 §8.2). Run first thing after the quick reboot that brings it, before the extensions load and
// the next title loads (until then the extensions' TITLE_LOADED saw it at the top: test_extensions caught it there now and then), and again before a title
// runs.
static void MoveLaunchDataPageLow(void) {
    if (!LaunchDataPage)
        return;
    ULONG kernelPhys = MmGetPhysicalAddress((PVOID)0x80010000), at = MmGetPhysicalAddress(LaunchDataPage);
    if (at < kernelPhys)
        return; // already there
    PVOID page = MmAllocateContiguousMemoryEx(0x1000, 0, kernelPhys - 1, 0, PAGE_READWRITE);
    if (!page)
        page = AllocateKeptMemory(0x1000, 0, OXOS_KEPT_MEMORY_HIGHEST, PAGE_READWRITE, false);
    XK_SERIAL("launch: launch page at %#lx, moved to %#lx\n", at, page ? MmGetPhysicalAddress(page) : 0);
    if (!page) {
        // No low page to be had. A page that lies in the GPU's freed reserve is the reserve's again after the quick reboot: it must not stay the hand-over (the
        // next title could take it as memory). Counted for the PC (H720Hang) and dropped, never freed here; a page elsewhere stays as it was.
        if (IsKernelOwnedPage(at >> PAGE_SHIFT)) {
#if !H720_BESPOKE || H720_WATCHDOG
            H720Hang.FreeGuardHits++;
            if (!H720Hang.FreeGuardInfo)
                H720Hang.FreeGuardInfo = (at >> PAGE_SHIFT) << 16;
#endif
            LaunchDataPage = NULL;
        }
        return;
    }
    memcpy(page, LaunchDataPage, 0x1000);
    MmPersistContiguousMemory(page, 0x1000, TRUE);
    PVOID old = LaunchDataPage;
    LaunchDataPage = page;
    // A page the last title persisted inside the GPU's instance memory (it lay in the part of the spare lower copy the title's claim freed) belongs to that
    // reserve again after the quick reboot, which took all of it: its entry is the reserve's, with no end-of-allocation mark, so a free would run on into the
    // page tables (#792). It was copied, so it is simply left to the reserve.
    if (!IsKernelOwnedPage(at >> PAGE_SHIFT))
        MmFreeContiguousMemory(old);
}

// Just before the title runs: the splash ends (for the boot video player its picture stays on screen until the player's mode set, spec/oxos_internal/38
// §2), the saved display moves below 16 MB, and the launch data page is low (spec/stock/28).
static void PrepareToEnterTitle(void) {
    BootStep(STEP_PREPARE);
    {
        ULONG_PTR start, end;
        VideoTablesInUse(&start, &end);
        FreeBootPages(start, end);
    }
    ReclaimUnusedXkfPages(DiskHasEXFATLayout != 0, IsDvdImageMounted(), !TitleOnHardDisk && !TitleIsDashboard, TitleIsDashboard != 0);
    ForgetVirtualDiscMounters(); // images mounted until now are not this title's
    MoveSavedDisplay();
    MoveLaunchDataPageLow();
    BootStep(STEP_PREPARED);
}

// --- Launches asked for by extensions (spec/oxos_internal/34 §7.3), for in-game shortcuts (spec/oxos_internal/48)

static void NTAPI TitleThread(PVOID StartContext1, PVOID StartContext2);

// The running title's threads, not the caller's (spec/oxos_internal/22 §9.3): those started in title code (below 0x80000000), and the title's main thread
// (the title launcher's thread, which entered the title). Up to Max of them in Threads.
static ULONG ListTitleThreads(PKTHREAD *Threads, ULONG Max) {
    PKTHREAD self = KeGetCurrentThread();
    ULONG count = 0;
    KIRQL old = KeRaiseIrqlToDpcLevel();
    for (PLIST_ENTRY e = SystemProcess.ThreadListHead.Flink; e != &SystemProcess.ThreadListHead && count < Max; e = e->Flink) {
        PKTHREAD t = CONTAINING_RECORD(e, KTHREAD, ThreadListEntry);
        PVOID start = ((PETHREAD)t)->StartAddress;
        if (t != self && ((ULONG)start < 0x80000000 || start == (PVOID)TitleThread))
            Threads[count++] = t;
    }
    KfLowerIrql(old);
    return count;
}

// Suspends every thread of the running title, then 50 ms, so each takes the suspend at its next safe point. Without it a title's own code ran on during the
// quick reboot and wrote to memory already given back.
static void SuspendTitleThreads(void) {
    PKTHREAD threads[64];
    ULONG count = ListTitleThreads(threads, 64);
    for (ULONG i = 0; i < count; i++)
        KeSuspendThread(threads[i]);
    SleepMilliseconds(50);
    XK_SERIAL("title: %lu title threads suspended\n", count);
}

// --- Switch (a) of the probe (diagnostics H720Hang.SuspendOn): the title's other threads are suspended before the shutdown callbacks of a quick reboot, as
// SwitchTitle does before it asks for one. A callback that waits for one of those threads (a sound library waiting for its worker) would then wait for ever, so
// each callback runs under a guard: a timer of one second that resumes every suspended thread (once) when the callback has not returned by then, which is
// how the callbacks ran before the switch. The guard is armed before each callback and cancelled after it.
#if H720_BESPOKE && !H720_WATCHDOG
void SuspendTitleThreadsForShutdown(void) {}
void ArmShutdownGuard(void) {}
void DisarmShutdownGuard(void) {}
#else
static PKTHREAD ShutdownThreads[64]; // the threads this run suspended
static ULONG ShutdownThreadCount;
static KTIMER ShutdownGuardTimer;
static KDPC ShutdownGuardDpc;
static volatile LONG ShutdownGuardFired;

static void NTAPI ShutdownGuardRoutine(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2) {
    if (InterlockedExchange(&ShutdownGuardFired, 1))
        return;
    for (ULONG i = 0; i < ShutdownThreadCount; i++)
        KeResumeThread(ShutdownThreads[i]);
    H720Hang.SuspendFired++;
}

void SuspendTitleThreadsForShutdown(void) {
    if (!H720Hang.SuspendOn || KeGetCurrentIrql() != PASSIVE_LEVEL) // the 50 ms wait needs PASSIVE_LEVEL
        return;
    ShutdownGuardFired = 0;
    ShutdownThreadCount = ListTitleThreads(ShutdownThreads, 64);
    for (ULONG i = 0; i < ShutdownThreadCount; i++)
        KeSuspendThread(ShutdownThreads[i]);
    KeInitializeTimerEx(&ShutdownGuardTimer, NotificationTimer);
    KeInitializeDpc(&ShutdownGuardDpc, ShutdownGuardRoutine, NULL);
    SleepMilliseconds(50); // each takes the suspend at its next safe point
    H720Hang.SuspendRuns++;
    H720Hang.SuspendCount = ShutdownThreadCount;
}

void ArmShutdownGuard(void) {
    if (!ShutdownThreadCount)
        return;
    LARGE_INTEGER due;
    due.QuadPart = -1000 * 10000; // 1 s
    KeSetTimer(&ShutdownGuardTimer, due, &ShutdownGuardDpc);
}

void DisarmShutdownGuard(void) {
    if (ShutdownThreadCount)
        KeCancelTimer(&ShutdownGuardTimer);
}
#endif

NTSTATUS PauseTitle(BOOLEAN Pause) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return (NTSTATUS)0xC0000184; // STATUS_INVALID_DEVICE_STATE
    // The display stays as it is while paused (a screenshot): a mode change under way finishes first, and one asked for waits until the title resumes.
    if (Pause) {
        LockDisplay(DISPLAY_PICTURE);
        SuspendTitleThreads();
        return STATUS_SUCCESS;
    }
    PKTHREAD threads[64];
    ULONG count = ListTitleThreads(threads, 64);
    for (ULONG i = 0; i < count; i++)
        KeResumeThread(threads[i]);
    UnlockDisplay(DISPLAY_PICTURE);
    return STATUS_SUCCESS;
}

NTSTATUS SwitchTitle(const char *Path) {
    ULONG length = Path ? (ULONG)strlen(Path) : 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return (NTSTATUS)0xC0000184; // STATUS_INVALID_DEVICE_STATE
    if (length >= 360) // the title loader reads 360 characters of the launch path
        return STATUS_INVALID_PARAMETER;
    if (Path && !PathExists(Path))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (InterlockedExchange(&ConsoleStopping, 1))
        return (NTSTATUS)0x80000011; // STATUS_DEVICE_BUSY
    // The page must survive the quick reboot whoever allocated it: a title that made its own (an XODK title started without one) does not persist it.
    LAUNCH_DATA_PAGE *page = (LAUNCH_DATA_PAGE *)LaunchDataPage;
    if (!page)
        page = (LAUNCH_DATA_PAGE *)AllocateLaunchDataPage();
    if (page)
        MmPersistContiguousMemory(page, 0x1000, TRUE);
    if (!page) {
        ConsoleStopping = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    SuspendTitleThreads();
    memset(page, 0, 0x1000);
    page->LaunchDataType = 0xFFFFFFFF; // the dashboard: no launch data (the page is freed, spec/stock/05 §2)
    if (Path) {                        // "\Device\...\folder;name.xbe"
        page->LaunchDataType = 0;
        memcpy(page->LaunchPath, Path, length + 1);
        for (ULONG i = length; i-- > 0;) {
            if (page->LaunchPath[i] == '\\') {
                page->LaunchPath[i] = ';';
                break;
            }
        }
    }
    LaunchDataPage = page;
    XK_SERIAL("launch: an extension starts %s\n", Path ? Path : "the dashboard");
    HalReturnToFirmware(2);
    return (NTSTATUS)0xC0000001; // STATUS_UNSUCCESSFUL: not reached
}

// --- The cold boot's choice (spec/stock/03 §4): the pre-launch checks, the SMC boot flags, X for the File Manager and
// B for safe mode. Boot-only (spec/oxos_internal/18 §2): a quick reboot just launches.

#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

// §1: bit 0 the clock was never set (CMOS signature, see NtSetSystemTime) or is outside [2001, 2101); bits 1/2 the user settings are unreadable or lack a
// language (+0x08) / time zone (+0x30).
static ULONG CheckFirstBoot(void) {
    ULONG reason = 0;
    if (CmosSignatureValid()) {
        LARGE_INTEGER now;
        KeQuerySystemTime(&now);
        if (now.QuadPart < 0x1C07385C89DC000LL /* 2001-01-01 */ || now.QuadPart >= 0x2309034F02AC000LL /* 2101-01-01 */)
            reason = 1;
    } else {
        reason = 1;
    }
    UCHAR settings[0x60];
    ULONG type, length;
    if (!NT_SUCCESS(ExQueryNonVolatileSetting(0xFF, &type, settings, sizeof(settings), &length)))
        return reason | 6;
    if (!*(ULONG *)(settings + 0x30))
        reason |= 4;
    if (!settings[0x08])
        reason |= 2;
    return reason;
}

bool ServeFileManager(void) {
    return false;
}

// Boot flag 0x40 (the tray was opened during boot, spec/stock/05 §3): wait while the tray is closing or settling, then the disc if one is in, otherwise the
// dashboard. Deviation (spec/oxos_internal/08 §2): no wait without a DVD drive (its tray state stays 0, so the reference's wait would never end), and at most
// 30 s with one.
static void WaitForTray(void) {
    ULONG state = 0;
    for (ULONG waited = 0; !DvdAbsentReason && waited < 30000; waited += 250) {
        if (!NT_SUCCESS(HalReadSMBusValue(0x20, 0x03, FALSE, &state))) {
            state = 0x10;
            break;
        }
        state &= 0x70;
        if (state != 0x50 && state != 0)
            break;
        SleepMilliseconds(250);
    }
    if (state == 0x60) {
        if (DvdDeviceObject)
            IoDismountVolume(DvdDeviceObject);
        LaunchTitle(0);
    } else {
        TitleLaunched = 2;
        LaunchDashboard();
    }
}

void LaunchAtColdBoot(void) {
    char game[256];
    TakeHandOverGame(game);
    if (BootFlags & 0x20)
        FatalErrorHalt(21);
    ReadCachePartitions();
    if (game[0]) {
        ULONG folder = HandOverGameFolder(game);
        NTSTATUS status = LoadFromFolder(game, folder, true);
        XK_SERIAL("launch: hand-over game %s: %#lx\n", game, status);
        if (NT_SUCCESS(status)) {
            TitleLaunched = 3;
            return;
        }
        FatalErrorHalt(21);
    }
    if (!HasNetbootTitle() && !IsDashboardOnDisk()) {
        XK_SERIAL("launch: no dashboard on the disk\n");
        FatalErrorHalt(13);
    }
    ULONG reason = CheckFirstBoot();
    if ((BootFlags & 4) || (ConsoleGameRegion & 0x80000000)) {
        LaunchTitle(0);
        return;
    }
    LaunchReason = reason;
    if (LaunchReason) {
        LaunchTitle(LaunchReason);
        return;
    }
    if (LaunchNetbootTitle()) {
        TitleLaunched = 1;
        return;
    }
    TitleLaunched = 2;
    if (BootFlags & 0x80) {
        LaunchDashboardWithReason(5, 0);
        return;
    }
    if (BootFlags & 0x40) {
        WaitForTray();
        return;
    }
    BootVideoPlace = BOOT_VIDEO_NONE;
    if (BootFlags & 0x08) {
        LaunchDashboard();
        return;
    }
    LaunchTitle(0);
}

#pragma code_seg()
#pragma const_seg()

static void NTAPI TitleThread(PVOID StartContext1, PVOID StartContext2) {
    BootStep(STEP_TITLE_THREAD);
    RestoreVirtualDiscMounts();
    BootStep(STEP_MODULES);
    if (KiQuickRebootFlag) {
        MoveLaunchDataPageLow();
        BootStep(STEP_EXTENSIONS);
        if (!IsDashboardOnDisk()) {
            XK_SERIAL("launch: no dashboard on the disk: restarting\n");
            HalReturnToFirmware(1);
        }
        BootStep(STEP_LAUNCH);
        LaunchAfterQuickReboot();
    } else {
        BootStep(STEP_LAUNCH);
        LaunchAtColdBoot();
    }
    BootStep(STEP_LAUNCHED);
    HDDFSRememberTitleFolder();
    PrepareToEnterTitle();
    SetBootLed(0x0F); // solid green: the title (dashboard or game) is starting
    BootMarksDone();
#if XK_DEBUG_SERIAL
    CountUnmovablePagesForTitle(AvGetSavedDataAddress());
    TitleMainThread = KeGetCurrentThread();
#endif
#if H720_PROBE1 && H720_WATCHDOG
    WdArmForTitle(); // default-ON before title entry: closes early-boot blind window (#763)
#endif
    CallTitleEntry(); // exactly `call [0x00010128]`
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void StartTitleLauncher(void) {
    HANDLE h;
    if (NT_SUCCESS(PsCreateSystemThreadEx(&h, 0, 0x3000, 0, NULL, NULL, NULL, FALSE, FALSE, TitleThread)))
        NtClose(h);
}
