// SPDX-License-Identifier: GPL-2.0-only
// A title delivered by netboot (OXOS addition; spec/oxos_internal/09_netboot.md §7). tools/netboot/netboot.py --title DIR appends the title's files (a package)
// to the image it serves and leaves a marker in the downloaded bank. At entry the kernel notes where the package is; the memory manager keeps those pages off
// the free lists; the title-launch thread writes the files to E:\<name>\ or E:\<folder>\<name>\ (the XBE as <name>.xbe), gives the pages back, and launches
// that XBE (D: = its folder)
// instead of the disc or the dashboard. A quick reboot finds no package (the marker is cleared once read), so a title's own reboots and launches behave as
// usual.
#include <titles/titles.h>
#include <io/io.h>
#include <core/core.h>
#include <memory/memory.h>
#include <objects/objects.h>
#include <runtime/runtime.h>
#include <diagnostics/diagnostics.h>

#define NETBOOT_BANK ((ULONG)0x80800000)  // the downloaded image, still mapped by the 2BL at kernel entry
#define NETBOOT_MARKER_AT ((ULONG)0x5FE0) // 'OXTI', package offset in the image, package size
#define NETBOOT_PAYLOAD_MAGIC ((ULONG)0x504B584F)
#define NETBOOT_MARKER_MAGIC ((ULONG)0x4954584F)
#define NETBOOT_PACKAGE_MAGIC ((ULONG)0x5054584F) // OXKP OXTI OXTP
#define NETBOOT_MAX_IMAGE ((ULONG)0x400000)       // the 2BL's limit (kernel/boot/netboot.cpp)

typedef struct _NETBOOT_PACKAGE_HEADER { // little-endian, at the package's start
    ULONG Magic, Version, Count;
    char Name[16]; // the title's folder and the XBE's base name, NUL-padded
} NETBOOT_PACKAGE_HEADER;

typedef struct _NETBOOT_PACKAGE_FOLDER { // version 2: after the header
    char Name[32];                       // the folder on E: that holds the title's folder (E:\<this>\<Name>\), NUL-padded
} NETBOOT_PACKAGE_FOLDER;

typedef struct _NETBOOT_PACKAGE_ENTRY {
    char Name[64];      // file name inside the folder, NUL-padded
    ULONG Offset, Size; // from the package's start
} NETBOOT_PACKAGE_ENTRY;

static ULONG NetbootPackagePhysical, NetbootPackageSize; // physical address and size of the package; 0 when there is none
static ULONG NetbootMarkerSeen[5];                       // diagnostics: payload magic, marker magic, offset, size, package magic

// At kernel entry (cold boot), before anything can reuse the downloaded bank's pages.
void ReadNetbootTitle(void) {
#if H720_PROBE1
    return; // the probe kernel installs no netboot package (it would write the disk): none is ever seen
#else
    volatile ULONG *bank = (volatile ULONG *)NETBOOT_BANK;
    NetbootMarkerSeen[0] = bank[0x6000 / 4];
    NetbootMarkerSeen[1] = bank[NETBOOT_MARKER_AT / 4];
    NetbootMarkerSeen[2] = bank[NETBOOT_MARKER_AT / 4 + 1];
    NetbootMarkerSeen[3] = bank[NETBOOT_MARKER_AT / 4 + 2];
    if (bank[0x6000 / 4] != NETBOOT_PAYLOAD_MAGIC || bank[NETBOOT_MARKER_AT / 4] != NETBOOT_MARKER_MAGIC)
        return;
    ULONG offset = bank[NETBOOT_MARKER_AT / 4 + 1], size = bank[NETBOOT_MARKER_AT / 4 + 2];
    bank[NETBOOT_MARKER_AT / 4] = 0; // read once: a quick reboot must not find it again
    if (offset < 0x40000 || offset % PAGE_SIZE || size < sizeof(NETBOOT_PACKAGE_HEADER) || offset + size > NETBOOT_MAX_IMAGE)
        return;
    const NETBOOT_PACKAGE_HEADER *header = (const NETBOOT_PACKAGE_HEADER *)(NETBOOT_BANK + offset);
    NetbootMarkerSeen[4] = header->Magic;
    if (header->Magic != NETBOOT_PACKAGE_MAGIC || (header->Version != 1 && header->Version != 2) || !header->Count || header->Count > 64)
        return;
    NetbootPackagePhysical = (NETBOOT_BANK & 0x0FFFFFFF) + offset;
    NetbootPackageSize = size;
#endif
}

// Memory-manager start-up: the package's pages stay off the free lists until the title is installed.
bool IsNetbootTitlePage(ULONG pfn) {
    return NetbootPackageSize && pfn >= (NetbootPackagePhysical >> PAGE_SHIFT) &&
           pfn < ((NetbootPackagePhysical + NetbootPackageSize + PAGE_SIZE - 1) >> PAGE_SHIFT);
}

// --- Installing and launching the package: only at a cold boot (a quick reboot never has one), so boot-only
// (spec/oxos_internal/18 §2); the title launcher asks BootPagesPresent() first.

#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

static void ReleaseNetbootPackage(void) {
    ULONG first = NetbootPackagePhysical >> PAGE_SHIFT;
    ULONG last = (NetbootPackagePhysical + NetbootPackageSize + PAGE_SIZE - 1) >> PAGE_SHIFT;
    NetbootPackageSize = 0;
    for (ULONG pfn = first; pfn < last; pfn++)
        FreeContiguousPage(pfn);
}

static void PackageTitleName(char *out, const char *in, ULONG max) { // a NUL-padded name, '\\' and ':' refused
    ULONG i = 0;
    for (; i < max - 1 && in[i]; i++)
        out[i] = (in[i] == '\\' || in[i] == ':' || in[i] == '/') ? '_' : in[i];
    out[i] = 0;
}

// The title-launch thread, cold boot: install the package's files and launch its XBE. FALSE when there is no package or the launch failed (the usual disc /
// dashboard selection follows).
bool HasNetbootTitle(void) {
    return NetbootPackageSize != 0;
}

bool LaunchNetbootTitle(void) {
    if (!NetbootPackageSize) {
        if (NetbootMarkerSeen[1] == NETBOOT_MARKER_MAGIC) { // a title was sent but not taken: say why
            XK_SERIAL("netboot title: refused (payload %08lx, marker %08lx, offset %#lx, size %#lx, package %08lx)\n", NetbootMarkerSeen[0],
                      NetbootMarkerSeen[1], NetbootMarkerSeen[2], NetbootMarkerSeen[3], NetbootMarkerSeen[4]);
        }
        return false;
    }
    const UCHAR *base = (const UCHAR *)(0x80000000 | NetbootPackagePhysical);
    const NETBOOT_PACKAGE_HEADER *header = (const NETBOOT_PACKAGE_HEADER *)base;
    const NETBOOT_PACKAGE_FOLDER *folder = (const NETBOOT_PACKAGE_FOLDER *)(header + 1); // version 2 only
    const NETBOOT_PACKAGE_ENTRY *entries = (const NETBOOT_PACKAGE_ENTRY *)(header->Version == 2 ? (const void *)(folder + 1) : (const void *)(header + 1));
    char title[16], parent[32], dir[96], path[192];
    PackageTitleName(title, header->Name, sizeof(title));
    PackageTitleName(parent, header->Version == 2 ? folder->Name : "", sizeof(parent));
    HANDLE h;
    NTSTATUS status = STATUS_SUCCESS;
    if (parent[0]) { // E:\<parent>\ first, then the title's folder inside it
        snprintf(dir, sizeof(dir), "\\Device\\Harddisk0\\Partition1\\%s", parent);
        status = CreateFile(dir, GENERIC_WRITE, 0, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &h, 0);
        if (NT_SUCCESS(status))
            NtClose(h);
        snprintf(dir, sizeof(dir), "\\Device\\Harddisk0\\Partition1\\%s\\%s", parent, title);
    } else {
        snprintf(dir, sizeof(dir), "\\Device\\Harddisk0\\Partition1\\%s", title);
    }
    if (NT_SUCCESS(status)) {
        status = CreateFile(dir, GENERIC_WRITE, 0, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &h, 0);
        if (NT_SUCCESS(status))
            NtClose(h);
    }
    XK_SERIAL("netboot title: %s, %lu files, %lu bytes -> %s (folder %#lx)\n", title, header->Count, NetbootPackageSize, dir, status);
    bool written = NT_SUCCESS(status);
    for (ULONG i = 0; written && i < header->Count; i++) {
        const NETBOOT_PACKAGE_ENTRY *e = &entries[i];
        if (e->Offset + e->Size > NetbootPackageSize) {
            written = false;
            break;
        }
        char name[64];
        PackageTitleName(name, e->Name, sizeof(name));
        snprintf(path, sizeof(path), "%s\\%s", dir, name);
        status = CreateFile(path, GENERIC_WRITE, 0, FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE, &h, 0);
        if (NT_SUCCESS(status)) {
            IO_STATUS_BLOCK iosb;
            LARGE_INTEGER at = {0};
            status = e->Size ? NtWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)(base + e->Offset), e->Size, &at) : STATUS_SUCCESS;
            NtClose(h);
        }
        XK_SERIAL("netboot title: %s, %lu bytes: %#lx\n", path, e->Size, status);
        written = NT_SUCCESS(status);
    }
    ReleaseNetbootPackage();
    if (!written)
        return false;
    // D: is the title's folder, as for a title launched from the hard disk.
    bool linked = NT_SUCCESS(CreateLink("\\??\\D:", dir));
    snprintf(path, sizeof(path), "%s\\%s.xbe", dir, title);
    status = LoadImage(path, FALSE, NULL);
    XK_SERIAL("netboot title: launch %s: %#lx\n", path, status);
    if (NT_SUCCESS(status))
        return true;
    if (linked)
        DeleteLink("\\??\\D:");
    return false;
}

#pragma code_seg()
#pragma const_seg()
