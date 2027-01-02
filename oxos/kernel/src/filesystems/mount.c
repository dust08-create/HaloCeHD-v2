// SPDX-License-Identifier: GPL-2.0-only
// Which file system mounts a volume: the I/O manager asks these routines when a device is first opened.
#include <filesystems/filesystems.h>
#include <storage/storage.h>
#include <filesystems/hddfs/hddfs.h>
#include <memory/memory.h>

// CD-ROM: XDVDFS first, then UDF (DVD-video) when XDVDFS does not recognise the media (spec/stock/04c §2, spec/stock/04d).
static NTSTATUS MountDvdVolume(PDEVICE_OBJECT TargetDevice) {
    if (!XkfHasDvd)
        return STATUS_UNRECOGNIZED_VOLUME;
    NTSTATUS status = XdvdfsMountVolume(TargetDevice);
    return status == STATUS_UNRECOGNIZED_VOLUME ? UdfMountVolume(TargetDevice) : status;
}

// Disks: the folder partitions of an exFAT disk mount as exFAT views; every other partition as FATX.
static NTSTATUS MountDiskVolume(PDEVICE_OBJECT TargetDevice) {
    PCSZ folder = FolderOfPartition(TargetDevice);
    if (folder)
        return XkfHasExfat ? EXFATMountVolume(TargetDevice, folder) : STATUS_UNRECOGNIZED_VOLUME;
    return FATXMountVolume(TargetDevice);
}

void InitFileSystems(void) {
    RegisteredFileSystems.Disk = MountDiskVolume;
    RegisteredFileSystems.CdRom = MountDvdVolume;
    RegisteredFileSystems.Raw = RawMountVolume;
}
