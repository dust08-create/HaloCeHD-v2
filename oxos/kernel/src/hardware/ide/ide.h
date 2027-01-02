// The IDE drives (src/hardware/ide/, spec/stock/04): the channel (ide_channel.cpp), the hard disk (hard_disk.cpp, 48-bit addressing:
// spec/oxos_internal/04_lba48.md) and the DVD drive (dvd_drive.cpp). What sits on them (the disk's layout, formatting, virtual discs) is in storage/.
#pragma once
#include <io/io.h>

typedef BOOLEAN(NTAPI *PIDE_INTERRUPT_ROUTINE)(void);
typedef void(NTAPI *PIDE_FINISHIO_ROUTINE)(void);
typedef BOOLEAN(NTAPI *PIDE_POLL_RESET_COMPLETE_ROUTINE)(void);
typedef void(NTAPI *PIDE_TIMEOUT_EXPIRED_ROUTINE)(void);
typedef void(NTAPI *PIDE_START_PACKET_ROUTINE)(PDEVICE_OBJECT DeviceObject, PIRP Irp);
typedef void(NTAPI *PIDE_START_NEXT_PACKET_ROUTINE)(void);

// Exported as IdexChannelObject (ordinal 357). 4-byte packed: the timer sits at 0x6C.
#pragma pack(push, 4)
typedef struct _IDE_CHANNEL_OBJECT {
    PIDE_INTERRUPT_ROUTINE InterruptRoutine;
    PIDE_FINISHIO_ROUTINE FinishIoRoutine;
    PIDE_POLL_RESET_COMPLETE_ROUTINE PollResetCompleteRoutine;
    PIDE_TIMEOUT_EXPIRED_ROUTINE TimeoutExpiredRoutine;
    PIDE_START_PACKET_ROUTINE StartPacketRoutine;
    PIDE_START_NEXT_PACKET_ROUTINE StartNextPacketRoutine;
    KIRQL InterruptIrql;
    BOOLEAN ExpectingBusMasterInterrupt;
    BOOLEAN StartPacketBusy;
    BOOLEAN StartPacketRequested;
    UCHAR Timeout;
    UCHAR IoRetries;
    UCHAR MaximumIoRetries;
    PIRP CurrentIrp;
    KDEVICE_QUEUE DeviceQueue;
    ULONG PhysicalRegionDescriptorTablePhysical;
    KDPC TimerDpc;
    KDPC FinishDpc;
    KTIMER Timer;
    KINTERRUPT InterruptObject;
} IDE_CHANNEL_OBJECT, *PIDE_CHANNEL_OBJECT;
#pragma pack(pop)
XK_OFFSET(IDE_CHANNEL_OBJECT, InterruptIrql, 0x18);
XK_OFFSET(IDE_CHANNEL_OBJECT, CurrentIrp, 0x20);
XK_OFFSET(IDE_CHANNEL_OBJECT, PhysicalRegionDescriptorTablePhysical, 0x30);
XK_OFFSET(IDE_CHANNEL_OBJECT, FinishDpc, 0x50);
XK_OFFSET(IDE_CHANNEL_OBJECT, Timer, 0x6C);
XK_OFFSET(IDE_CHANNEL_OBJECT, InterruptObject, 0x94);

XBAPI_EXTERN IDE_CHANNEL_OBJECT IdexChannelObject;

typedef struct _PARTITION_INFORMATION {
    LARGE_INTEGER StartingOffset;
    LARGE_INTEGER PartitionLength;
    ULONG HiddenSectors;
    ULONG PartitionNumber;
    UCHAR PartitionType;
    BOOLEAN BootIndicator;
    BOOLEAN RecognizedPartition;
    BOOLEAN RewritePartition;
} PARTITION_INFORMATION, *PPARTITION_INFORMATION;

#pragma pack(push, 4)

typedef struct _IDE_DISK_EXTENSION {
    PDEVICE_OBJECT DeviceObject;
    PARTITION_INFORMATION PartitionInformation;
} IDE_DISK_EXTENSION, *PIDE_DISK_EXTENSION;
#pragma pack(pop)
XK_SIZE(PARTITION_INFORMATION, 0x20);
XK_SIZE(IDE_DISK_EXTENSION, 0x24);

typedef struct _DISK_GEOMETRY {
    LARGE_INTEGER Cylinders;
    ULONG MediaType;
    ULONG TracksPerCylinder;
    ULONG SectorsPerTrack;
    ULONG BytesPerSector;
} DISK_GEOMETRY, *PDISK_GEOMETRY;
XK_SIZE(DISK_GEOMETRY, 0x18);

#define IOCTL_DISK_GET_DRIVE_GEOMETRY ((ULONG)0x70000)
#define IOCTL_DISK_VERIFY ((ULONG)0x70014)
#define IOCTL_DISK_GET_PARTITION_INFO ((ULONG)0x74004)
#define IOCTL_IDE_PASS_THROUGH ((ULONG)0x4D028)
#define IOCTL_CDROM_CHECK_VERIFY ((ULONG)0x24800)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xC0000185)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define STATUS_BUFFER_TOO_SMALL_IO ((NTSTATUS)0xC0000023)
#define STATUS_DISK_RESET_FAILED ((NTSTATUS)0xC000016B)

// IOCTL_IDE_PASS_THROUGH buffer (input = output). On return the register bytes hold the drive's error (Features), count, LBA bytes and status (Command).
typedef struct _IDEREGS {
    UCHAR bFeaturesReg, bSectorCountReg, bSectorNumberReg, bCylLowReg, bCylHighReg, bDriveHeadReg, bCommandReg, bHostSendsData;
} IDEREGS;
typedef struct _ATA_PASS_THROUGH {
    IDEREGS IdeReg;
    ULONG DataBufferSize;
    PVOID DataBuffer;
} ATA_PASS_THROUGH;
XK_SIZE(ATA_PASS_THROUGH, 0x10);
#define STATUS_REQUEST_ABORTED ((NTSTATUS)0xC0000240)

// The disk's exports (spec/stock/04 §4): identity and cache partitions.
#define IDE_MAX_PARTITIONS 20U
XBAPI_EXTERN STRING HalDiskModelNumber, HalDiskSerialNumber;
XBAPI_EXTERN ULONG HalDiskCachePartitionCount;

// ATA task file.
#define IDE_DATA ((USHORT)0x1F0)
#define IDE_ERROR ((USHORT)0x1F1)
#define IDE_FEATURES ((USHORT)0x1F1)
#define IDE_COUNT ((USHORT)0x1F2)
#define IDE_LBA0 ((USHORT)0x1F3)
#define IDE_LBA1 ((USHORT)0x1F4)
#define IDE_LBA2 ((USHORT)0x1F5)
#define IDE_DRIVE ((USHORT)0x1F6)
#define IDE_STATUS ((USHORT)0x1F7)
#define IDE_COMMAND ((USHORT)0x1F7)
#define IDE_ALT_STATUS ((USHORT)0x3F6)
#define IDE_CONTROL ((USHORT)0x3F6)
#define IDE_BM_COMMAND ((USHORT)0xFF60)
#define IDE_BM_STATUS ((USHORT)0xFF62)
#define IDE_BM_PRDT ((USHORT)0xFF64)
#define IDE_STATUS_ERR ((UCHAR)0x01)
#define IDE_STATUS_DRQ ((UCHAR)0x08)
#define IDE_STATUS_DF ((UCHAR)0x20)
#define IDE_STATUS_DRDY ((UCHAR)0x40)
#define IDE_STATUS_BSY ((UCHAR)0x80)

// Kinds of disk device: a FATX partition (or Partition0), a folder of the exFAT volume, the exFAT volume itself, and the whole disk.
enum { IDE_KIND_PARTITION, IDE_KIND_FOLDER, IDE_KIND_VOLUME, IDE_KIND_PHYSICAL };

#if !H720_PROBE1
static inline void SetGamePartition(const char *Path) { (void)Path; }
static inline UCHAR ReadSmartTempIfIdle(UCHAR *OutTempC) { (void)OutTempC; return 2; }
#endif

#ifdef __cplusplus
namespace xk::hardware::ide {
#if !H720_PROBE1
using ::SetGamePartition;
using ::ReadSmartTempIfIdle;
#endif
extern "C" {
#endif

// The channel (ide_channel.cpp).
void InitIdeChannel(void);
void StartIdeReset(bool Dvd);
void NTAPI StartIdePacket(PDEVICE_OBJECT DeviceObject, PIRP Irp);
void NTAPI StartNextIdePacket(void);
bool WaitForIdeStatus(UCHAR mask, UCHAR value, ULONG timeoutUs);
bool ProgramIdeDma(PVOID Buffer, ULONG Length);
UCHAR IdeCompletionStatus(PUCHAR BusMasterStatus);

// The hard disk (hard_disk.cpp, spec/stock/04 §4): size, addressing, security state, its devices.
void InitDisk(void);
extern ULONGLONG DiskLengthInSectors;
extern BOOLEAN DiskSupportsLba48;
extern volatile UCHAR DiskLastStatus;
void CountDiskPowerCycle(void);
void DiskModelLine(char *Line, ULONG Size);
NTSTATUS CreateDiskDevice(ULONG Number, LONGLONG Start, LONGLONG Length, PDEVICE_OBJECT *Out, UCHAR Kind
#ifdef __cplusplus
                          = IDE_KIND_PARTITION
#endif
);
PCSZ FolderOfPartition(PDEVICE_OBJECT Device);
void SettleDisk(bool Flush);
void ProveWritePartition(ULONG Number, ULONGLONG Start, ULONGLONG Length);
#if H720_PROBE1
void SetGamePartition(const char *Path);
UCHAR ReadSmartTempIfIdle(UCHAR *OutTempC);
#endif

// The DVD drive (dvd_drive.cpp, spec/stock/04 §3), with the virtual disc driver's needs (storage/virtual_disc.cpp).
void InitDvdDrive(void);
extern PDEVICE_OBJECT DvdDeviceObject;
extern volatile ULONG DvdAbsentReason;
void EmulatedDvdSecurityReply(const UCHAR *cdb, PUCHAR data, ULONG length, NTSTATUS *status, ULONG *got);
bool IsDvdSecurityCommand(const UCHAR *cdb, const UCHAR *data, ULONG length);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::hardware::ide
#endif
