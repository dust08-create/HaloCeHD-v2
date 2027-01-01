// Hand-over record reception at cold boot (OXOS kernel-from-disk / H7BOOT swap contract).
// Stripped of flashed-BIOS staging, splash hand-over, and kernel_modules boot-info writers.
#include <titles/titles.h>
#include <core/core.h>
#include <hardware/chipset/chipset.h>
#include <hardware/video/video.h>
#include <runtime/runtime.h>
#include <diagnostics/diagnostics.h>
#include <titles/hand_over_record.h>
#include <hardware/ide/host_proof.h>

namespace xk::titles {

XK_PERSIST volatile ULONG KernelFromDiskFlags;
ULONG BootedFrom;
XK_PERSIST KERNEL_ID H720KernelId;
XK_BOOT_DATA static char HandOverGame[HAND_OVER_PATH_BYTES];

namespace {

constexpr ULONG RECORD_MAGIC = 0x464B584F; // 'OXKF'

struct KERNEL_FROM_DISK_RECORD {
    ULONG Magic;
    ULONG Self;
    ULONG Version;
    ULONG Flags;
    ULONG BootFlags;
    char FlashedVersion[24];
    ULONG ScreenPhysical;
    ULONG ScreenBytes;
    ULONG DisplayMode;
    ULONG DisplayCr25;
};

constexpr ULONG BOOT_SOURCE_RECORD = 0x80002390, BOOT_SOURCE_MAGIC = 0x5342584F;

} // namespace

#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

void TakeHandOverGame(char *Out) {
    memcpy(Out, HandOverGame, HAND_OVER_PATH_BYTES);
    memset(HandOverGame, 0, sizeof(HandOverGame));
    Out[HAND_OVER_PATH_BYTES - 1] = 0;
}

void TakeBootRecords(ULONG Argument) {
    KernelFromDiskFlags = 0;
    hardware::ide::HostProofClear();
    auto source = (volatile ULONG *)BOOT_SOURCE_RECORD;
    BootedFrom = source[0] == BOOT_SOURCE_MAGIC && source[1] == 2 ? BOOTED_FROM_NETBOOT : BOOTED_FROM_FLASH;
    source[0] = 0;
    H720KernelId.Magic = KERNEL_ID_MAGIC;
    H720KernelId.Size = sizeof(KERNEL_ID);
    H720KernelId.Version = KERNEL_ID_VERSION;
    H720KernelId.Flags = 0;
    for (ULONG i = 0; i < sizeof(H720KernelId.Sha); i++)
        H720KernelId.Sha[i] = 0;
    if (Argument < 0x00100000 || Argument > 0x04000000 - sizeof(KERNEL_FROM_DISK_RECORD) || (Argument & 3))
        return;
    auto record = (const volatile KERNEL_FROM_DISK_RECORD *)Argument;
    if (record->Magic != RECORD_MAGIC || record->Self != Argument || !HandOverVersionKnown(record->Version))
        return;
    HandOverGame[0] = 0;
    if (HandOverRecordBytes(record->Version) && HandOverAddressOk(Argument, HandOverRecordBytes(record->Version))) {
        HandOverGamePath((const volatile ULONG *)Argument, HandOverGame);
        hardware::ide::HostProofTake((const volatile ULONG *)Argument);
        unsigned long long hostTime;
        HandOverSystemTime((const volatile ULONG *)Argument, &hostTime);
        core::HandedSystemTime = (LONGLONG)hostTime;
        if (HandOverKernelSha((const volatile ULONG *)Argument, H720KernelId.Sha))
            H720KernelId.Flags = KERNEL_ID_HAS_SHA;
    }
    BootedFrom = BOOTED_FROM_DISK;
    KernelFromDiskFlags = record->Flags | KERNEL_FROM_DISK_HANDED_OVER;
    hardware::chipset::BootFlags = record->BootFlags & ~0x20UL;
    if (record->DisplayMode)
        hardware::video::SetDisplayState(record->DisplayMode, (UCHAR)record->DisplayCr25);
}

#pragma const_seg()
#pragma code_seg()

} // namespace xk::titles
