// I/O manager (spec/stock/11).
#pragma once
#include <objects/objects.h>

typedef ULONG ACCESS_MASK;

typedef struct _IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef void(NTAPI *PIO_APC_ROUTINE)(PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, ULONG Reserved);

struct _DEVICE_OBJECT;
struct _IRP;
struct _FILE_OBJECT;
typedef NTSTATUS(NTAPI *PDRIVER_DISPATCH)(struct _DEVICE_OBJECT *DeviceObject, struct _IRP *Irp);
typedef void(NTAPI *PDRIVER_STARTIO)(struct _DEVICE_OBJECT *DeviceObject, struct _IRP *Irp);
typedef void(NTAPI *PDRIVER_DELETEDEVICE)(struct _DEVICE_OBJECT *DeviceObject);
typedef NTSTATUS(NTAPI *PDRIVER_DISMOUNTVOLUME)(struct _DEVICE_OBJECT *DeviceObject);
typedef NTSTATUS(NTAPI *PIO_COMPLETION_ROUTINE)(struct _DEVICE_OBJECT *DeviceObject, struct _IRP *Irp, PVOID Context);

#define FSCTL_DISMOUNT_VOLUME ((ULONG)0x90020)
#define IRP_MJ_CREATE ((UCHAR)0)
#define IRP_MJ_CLOSE ((UCHAR)1)
#define IRP_MJ_READ ((UCHAR)2)
#define IRP_MJ_WRITE ((UCHAR)3)
#define IRP_MJ_QUERY_INFORMATION ((UCHAR)4)
#define IRP_MJ_SET_INFORMATION ((UCHAR)5)
#define IRP_MJ_FLUSH_BUFFERS ((UCHAR)6)
#define IRP_MJ_QUERY_VOLUME_INFORMATION ((UCHAR)7)
#define IRP_MJ_DIRECTORY_CONTROL ((UCHAR)8)
#define IRP_MJ_FILE_SYSTEM_CONTROL ((UCHAR)9)
#define IRP_MJ_DEVICE_CONTROL ((UCHAR)0xA)
#define IRP_MJ_INTERNAL_DEVICE_CONTROL ((UCHAR)0xB)
#define IRP_MJ_SHUTDOWN ((UCHAR)0xC)
#define IRP_MJ_CLEANUP ((UCHAR)0xD)
#define IRP_MJ_MAXIMUM_FUNCTION ((UCHAR)0xD)

typedef struct _DRIVER_OBJECT {
    PDRIVER_STARTIO DriverStartIo;
    PDRIVER_DELETEDEVICE DriverDeleteDevice;
    PDRIVER_DISMOUNTVOLUME DriverDismountVolume;
    PDRIVER_DISPATCH MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
} DRIVER_OBJECT, *PDRIVER_OBJECT;
XK_SIZE(DRIVER_OBJECT, 0x44);

#define DO_RAW_MOUNT_ONLY ((ULONG)1)
#define DO_EXCLUSIVE ((ULONG)2)
#define DO_DIRECT_IO ((ULONG)4)
#define DO_DEVICE_HAS_NAME ((ULONG)8)
#define DO_DEVICE_INITIALIZING ((ULONG)0x10)
#define DO_STARTIO_BUSY ((UCHAR)1)
#define DO_STARTIO_REQUESTED ((UCHAR)2)
#define DO_STARTIO_REQUESTED_BYKEY ((UCHAR)4)
#define FILE_DEVICE_CD_ROM ((UCHAR)2)
#define FILE_DEVICE_DISK ((UCHAR)7)
#define FILE_DEVICE_UNKNOWN ((UCHAR)0x22)
#define FILE_DEVICE_MEMORY_UNIT ((UCHAR)0x3A)
#define FILE_DEVICE_MEDIA_BOARD ((UCHAR)0x3B)

typedef struct _DEVICE_OBJECT {
    CSHORT Type;
    USHORT Size;
    LONG ReferenceCount;
    PDRIVER_OBJECT DriverObject;
    struct _DEVICE_OBJECT *MountedOrSelfDevice;
    struct _IRP *CurrentIrp;
    ULONG Flags;
    PVOID DeviceExtension;
    UCHAR DeviceType;
    UCHAR StartIoFlags;
    CHAR StackSize;
    BOOLEAN DeletePending;
    ULONG SectorSize;
    ULONG AlignmentRequirement;
    KDEVICE_QUEUE DeviceQueue;
    KEVENT DeviceLock;
    ULONG StartIoKey;
} DEVICE_OBJECT, *PDEVICE_OBJECT;
XK_OFFSET(DEVICE_OBJECT, DeviceQueue, 0x28);
XK_OFFSET(DEVICE_OBJECT, DeviceLock, 0x34);
XK_SIZE(DEVICE_OBJECT, 0x48);

typedef struct _IO_COMPLETION_CONTEXT {
    PVOID Port;
    PVOID Key;
} IO_COMPLETION_CONTEXT, *PIO_COMPLETION_CONTEXT;

#define FO_SYNCHRONOUS_IO ((UCHAR)1)
#define FO_ALERTABLE_IO ((UCHAR)2)
#define FO_NO_INTERMEDIATE_BUFFERING ((UCHAR)4)
#define FO_SEQUENTIAL_ONLY ((UCHAR)8)
#define FO_HANDLE_CREATED ((UCHAR)0x20)
#define FO_RANDOM_ACCESS ((UCHAR)0x40)

#pragma pack(push, 4) // CurrentByteOffset sits at 0x14
typedef struct _FILE_OBJECT {
    CSHORT Type;
    UCHAR DeletePending : 1;
    UCHAR ReadAccess : 1;
    UCHAR WriteAccess : 1;
    UCHAR DeleteAccess : 1;
    UCHAR SharedRead : 1;
    UCHAR SharedWrite : 1;
    UCHAR SharedDelete : 1;
    UCHAR Reserved : 1;
    UCHAR Flags;
    PDEVICE_OBJECT DeviceObject;
    PVOID FsContext;
    PVOID FsContext2;
    NTSTATUS FinalStatus;
    LARGE_INTEGER CurrentByteOffset;
    struct _FILE_OBJECT *RelatedFileObject;
    PIO_COMPLETION_CONTEXT CompletionContext;
    LONG LockCount;
    KEVENT Lock;
    KEVENT Event;
} FILE_OBJECT, *PFILE_OBJECT;
#pragma pack(pop)
XK_OFFSET(FILE_OBJECT, CurrentByteOffset, 0x14);
XK_OFFSET(FILE_OBJECT, CompletionContext, 0x20);
XK_OFFSET(FILE_OBJECT, Event, 0x38);
XK_SIZE(FILE_OBJECT, 0x48);

typedef struct _SHARE_ACCESS {
    UCHAR OpenCount, Readers, Writers, Deleters, SharedRead, SharedWrite, SharedDelete;
} SHARE_ACCESS, *PSHARE_ACCESS;

typedef enum _FILE_INFORMATION_CLASS {
    FileDirectoryInformation = 1, FileFullDirectoryInformation, FileBothDirectoryInformation, FileBasicInformation,
    FileStandardInformation, FileInternalInformation, FileEaInformation, FileAccessInformation, FileNameInformation,
    FileRenameInformation, FileLinkInformation, FileNamesInformation, FileDispositionInformation,
    FilePositionInformation, FileFullEaInformation, FileModeInformation, FileAlignmentInformation,
    FileAllInformation, FileAllocationInformation, FileEndOfFileInformation, FileAlternateNameInformation,
    FileStreamInformation, FilePipeInformation, FilePipeLocalInformation, FilePipeRemoteInformation,
    FileMailslotQueryInformation, FileMailslotSetInformation, FileCompressionInformation, FileCopyOnWriteInformation,
    FileCompletionInformation, FileMoveClusterInformation, FileQuotaInformation, FileReparsePointInformation,
    FileNetworkOpenInformation, FileObjectIdInformation, FileTrackingInformation, FileMaximumInformation
} FILE_INFORMATION_CLASS;

typedef enum _FS_INFORMATION_CLASS {
    FileFsVolumeInformation = 1, FileFsLabelInformation, FileFsSizeInformation, FileFsDeviceInformation,
    FileFsAttributeInformation, FileFsControlInformation, FileFsFullSizeInformation, FileFsObjectIdInformation,
    FileFsMaximumInformation
} FS_INFORMATION_CLASS;

typedef union _FILE_SEGMENT_ELEMENT {
    PVOID Buffer;
    ULONG Alignment;
} FILE_SEGMENT_ELEMENT, *PFILE_SEGMENT_ELEMENT;

#pragma pack(push, 4) // Read.ByteOffset sits at +0xC
typedef struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    UCHAR Flags;
    UCHAR Control;
    union {
        struct {
            ACCESS_MASK DesiredAccess;
            ULONG Options;
            USHORT FileAttributes;
            USHORT ShareAccess;
            POBJECT_STRING RemainingName;
        } Create;
        struct {
            ULONG Length;
            union {
                ULONG BufferOffset;
                PVOID CacheBuffer;
            };
            LARGE_INTEGER ByteOffset;
        } Read;
        struct {
            ULONG Length;
            union {
                ULONG BufferOffset;
                PVOID CacheBuffer;
            };
            LARGE_INTEGER ByteOffset;
        } Write;
        struct {
            ULONG Length;
            POBJECT_STRING FileName;
            FILE_INFORMATION_CLASS FileInformationClass;
        } QueryDirectory;
        struct {
            ULONG Length;
            FILE_INFORMATION_CLASS FileInformationClass;
        } QueryFile;
        struct {
            ULONG Length;
            FILE_INFORMATION_CLASS FileInformationClass;
            struct _FILE_OBJECT *FileObject;
        } SetFile;
        struct {
            ULONG Length;
            FS_INFORMATION_CLASS FsInformationClass;
        } QueryVolume;
        struct {
            ULONG OutputBufferLength;
            PVOID InputBuffer;
            ULONG InputBufferLength;
            ULONG IoControlCode;
        } DeviceIoControl;
        struct {
            ULONG OutputBufferLength;
            PVOID InputBuffer;
            ULONG InputBufferLength;
            ULONG FsControlCode;
        } FileSystemControl;
        struct {
            PVOID Argument1, Argument2, Argument3, Argument4;
        } Others;
    } Parameters;
    PDEVICE_OBJECT DeviceObject;
    struct _FILE_OBJECT *FileObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID Context;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;
#pragma pack(pop)
XK_OFFSET(IO_STACK_LOCATION, DeviceObject, 0x14);
XK_SIZE(IO_STACK_LOCATION, 0x24);

#define SL_PENDING_RETURNED ((UCHAR)1)
#define SL_INVOKE_ON_CANCEL ((UCHAR)0x20)
#define SL_INVOKE_ON_SUCCESS ((UCHAR)0x40)
#define SL_INVOKE_ON_ERROR ((UCHAR)0x80)
#define SL_RESTART_SCAN ((UCHAR)1)
#define SL_RETURN_SINGLE_ENTRY ((UCHAR)2)
#define SL_INDEX_SPECIFIED ((UCHAR)4)
#define SL_CASE_SENSITIVE ((UCHAR)0x80)

#define IRP_NOCACHE ((ULONG)1)
#define IRP_PAGING_IO ((ULONG)2)
#define IRP_SYNCHRONOUS_API ((ULONG)4)
#define IRP_CREATE_OPERATION ((ULONG)8)
#define IRP_READ_OPERATION ((ULONG)0x10)
#define IRP_WRITE_OPERATION ((ULONG)0x20)
#define IRP_CLOSE_OPERATION ((ULONG)0x40)
#define IRP_DEFER_IO_COMPLETION ((ULONG)0x80)
#define IRP_UNLOCK_USER_BUFFER ((ULONG)0x200)

typedef struct _IRP {
    CSHORT Type;
    USHORT Size;
    ULONG Flags;
    LIST_ENTRY ThreadListEntry;
    IO_STATUS_BLOCK IoStatus;
    CHAR StackCount;
    CHAR CurrentLocation;
    BOOLEAN PendingReturned;
    BOOLEAN Cancel;
    PIO_STATUS_BLOCK UserIosb;
    PKEVENT UserEvent;
    union {
        struct {
            PIO_APC_ROUTINE UserApcRoutine;
            PVOID UserApcContext;
        } AsynchronousParameters;
        LARGE_INTEGER AllocationSize;
    } Overlay;
    PVOID UserBuffer;
    PFILE_SEGMENT_ELEMENT SegmentArray;
    ULONG LockedBufferLength;
    union {
        struct {
            union {
                KDEVICE_QUEUE_ENTRY DeviceQueueEntry;
                PVOID DriverContext[5];
            };
            PKTHREAD Thread;
            struct {
                LIST_ENTRY ListEntry;
                union {
                    struct _IO_STACK_LOCATION *CurrentStackLocation;
                    ULONG PacketType;
                };
            };
            struct _FILE_OBJECT *OriginalFileObject;
        } Overlay;
        KAPC Apc;
        PVOID CompletionKey;
    } Tail;
} IRP, *PIRP;
XK_OFFSET(IRP, Overlay, 0x28);
XK_OFFSET(IRP, Tail, 0x3C);
XK_OFFSET(IRP, Tail.Overlay.Thread, 0x50);
XK_OFFSET(IRP, Tail.Overlay.ListEntry, 0x54);
XK_OFFSET(IRP, Tail.Overlay.CurrentStackLocation, 0x5C);
XK_OFFSET(IRP, Tail.Overlay.OriginalFileObject, 0x60);
XK_SIZE(IRP, 0x68);

static inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp) {
    return Irp->Tail.Overlay.CurrentStackLocation;
}

static inline PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP Irp) {
    return Irp->Tail.Overlay.CurrentStackLocation - 1;
}

static inline void IoMarkIrpPending(PIRP Irp) {
    IoGetCurrentIrpStackLocation(Irp)->Control |= SL_PENDING_RETURNED;
}

static inline void IoCopyCurrentIrpStackLocationToNext(PIRP Irp) {
    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp), next = cur - 1;
    __builtin_memcpy(next, cur, __builtin_offsetof(IO_STACK_LOCATION, CompletionRoutine));
    next->Control = 0;
}

static inline void IoSetCompletionRoutine(PIRP Irp, PIO_COMPLETION_ROUTINE Routine, PVOID Context, bool Success, bool Error, bool Cancel) {
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(Irp);
    next->CompletionRoutine = Routine;
    next->Context = Context;
    next->Control = (Success ? SL_INVOKE_ON_SUCCESS : 0) | (Error ? SL_INVOKE_ON_ERROR : 0) | (Cancel ? SL_INVOKE_ON_CANCEL : 0);
}

// Access rights, share modes, dispositions, create options.
#define FILE_READ_DATA ((ACCESS_MASK)1)
#define FILE_WRITE_DATA ((ACCESS_MASK)2)
#define FILE_APPEND_DATA ((ACCESS_MASK)4)
#define FILE_EXECUTE ((ACCESS_MASK)0x20)
#define FILE_READ_ATTRIBUTES ((ACCESS_MASK)0x80)
#define FILE_WRITE_ATTRIBUTES ((ACCESS_MASK)0x100)
#define DELETE ((ACCESS_MASK)0x10000)
#define SYNCHRONIZE ((ACCESS_MASK)0x100000)
#define GENERIC_READ ((ACCESS_MASK)0x80000000)
#define GENERIC_WRITE ((ACCESS_MASK)0x40000000)
#define FILE_SHARE_READ ((ULONG)1)
#define FILE_SHARE_WRITE ((ULONG)2)
#define FILE_SHARE_DELETE ((ULONG)4)
// File attributes (NT's values).
#define FILE_ATTRIBUTE_READONLY ((UCHAR)0x01)
#define FILE_ATTRIBUTE_HIDDEN ((UCHAR)0x02)
#define FILE_ATTRIBUTE_SYSTEM ((UCHAR)0x04)
#define FILE_ATTRIBUTE_DIRECTORY ((UCHAR)0x10)
#define FILE_ATTRIBUTE_ARCHIVE ((UCHAR)0x20)
#define FILE_ATTRIBUTE_NORMAL ((ULONG)0x80)
#define FILE_SUPERSEDE ((ULONG)0)
#define FILE_OPEN ((ULONG)1)
#define FILE_CREATE ((ULONG)2)
#define FILE_OPEN_IF ((ULONG)3)
#define FILE_OVERWRITE ((ULONG)4)
#define FILE_OVERWRITE_IF ((ULONG)5)
#define FILE_DIRECTORY_FILE ((ULONG)1)
#define FILE_WRITE_THROUGH ((ULONG)2)
#define FILE_SEQUENTIAL_ONLY ((ULONG)4)
#define FILE_NO_INTERMEDIATE_BUFFERING ((ULONG)8)
#define FILE_SYNCHRONOUS_IO_ALERT ((ULONG)0x10)
#define FILE_SYNCHRONOUS_IO_NONALERT ((ULONG)0x20)
#define FILE_NON_DIRECTORY_FILE ((ULONG)0x40)
#define FILE_RANDOM_ACCESS ((ULONG)0x800)
#define FILE_DELETE_ON_CLOSE ((ULONG)0x1000)
#define FILE_OPEN_FOR_BACKUP_INTENT ((ULONG)0x4000)
// IoCreateFile Options (the low byte becomes the create stack location's Flags: SL_FORCE_ACCESS_CHECK 1, SL_OPEN_TARGET_DIRECTORY 4).
#define IO_FORCE_ACCESS_CHECK ((ULONG)1)
#define IO_OPEN_TARGET_DIRECTORY ((ULONG)4)
#define IO_NO_PARAMETER_CHECKING ((ULONG)0x100)
#define IO_CHECK_CREATE_PARAMETERS ((ULONG)0x200)

// A read or write at this byte offset {LOW, HIGH} uses the file's current position.
#define FILE_USE_FILE_POINTER_POSITION_HIGH ((ULONG)0xFFFFFFFF)
#define FILE_USE_FILE_POINTER_POSITION_LOW ((ULONG)0xFFFFFFFE)

#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xC0000003)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xC000000E)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010)
#define STATUS_END_OF_FILE ((NTSTATUS)0xC0000011)
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022)
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xC0000043)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_NOT_SAME_DEVICE ((NTSTATUS)0xC00000D4)
#define STATUS_UNRECOGNIZED_VOLUME ((NTSTATUS)0xC000014F)

typedef struct _FILE_POSITION_INFORMATION {
    LARGE_INTEGER CurrentByteOffset;
} FILE_POSITION_INFORMATION;
typedef struct _FILE_MODE_INFORMATION {
    ULONG Mode;
} FILE_MODE_INFORMATION;
typedef struct _FILE_ALIGNMENT_INFORMATION {
    ULONG AlignmentRequirement;
} FILE_ALIGNMENT_INFORMATION;
typedef struct _FILE_COMPLETION_INFORMATION {
    HANDLE Port;
    PVOID Key;
} FILE_COMPLETION_INFORMATION;
typedef struct _FILE_DISPOSITION_INFORMATION {
    BOOLEAN DeleteFile;
} FILE_DISPOSITION_INFORMATION;
typedef struct _FILE_RENAME_INFORMATION {
    BOOLEAN ReplaceIfExists;
    HANDLE RootDirectory;
    OBJECT_STRING FileName; // a plain name renames in place; "\\..." or with RootDirectory: may move (same volume)
} FILE_RENAME_INFORMATION;
typedef struct _FILE_NETWORK_OPEN_INFORMATION {
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile;
    ULONG FileAttributes;
} FILE_NETWORK_OPEN_INFORMATION, *PFILE_NETWORK_OPEN_INFORMATION;
typedef struct _FILE_IO_COMPLETION_INFORMATION {
    PVOID KeyContext;
    PVOID ApcContext;
    IO_STATUS_BLOCK IoStatusBlock;
} FILE_IO_COMPLETION_INFORMATION;

XBAPI_EXTERN OBJECT_TYPE IoDeviceObjectType, IoFileObjectType, IoCompletionObjectType;

XBAPI NTSTATUS NTAPI IoCreateDevice(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize, POBJECT_STRING DeviceName, ULONG DeviceType, BOOLEAN Exclusive,
                                    PDEVICE_OBJECT *DeviceObject);
XBAPI void NTAPI IoDeleteDevice(PDEVICE_OBJECT DeviceObject);
XBAPI NTSTATUS NTAPI IoCreateSymbolicLink(POBJECT_STRING SymbolicLinkName, POBJECT_STRING DeviceName);
XBAPI NTSTATUS NTAPI IoDeleteSymbolicLink(POBJECT_STRING SymbolicLinkName);
XBAPI PIRP NTAPI IoAllocateIrp(CCHAR StackSize);
XBAPI void NTAPI IoInitializeIrp(PIRP Irp, USHORT PacketSize, CCHAR StackSize);
XBAPI void NTAPI IoFreeIrp(PIRP Irp);
XBAPI NTSTATUS FASTCALL IofCallDriver(PDEVICE_OBJECT DeviceObject, PIRP Irp);
XBAPI void FASTCALL IofCompleteRequest(PIRP Irp, CCHAR PriorityBoost);
XBAPI PIRP NTAPI IoBuildAsynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset,
                                               PIO_STATUS_BLOCK IoStatusBlock);
XBAPI PIRP NTAPI IoBuildSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset,
                                              PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
XBAPI PIRP NTAPI IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer,
                                               ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
XBAPI NTSTATUS NTAPI IoSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset);
XBAPI NTSTATUS NTAPI IoSynchronousDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject, PVOID InputBuffer, ULONG InputBufferLength,
                                                         PVOID OutputBuffer, ULONG OutputBufferLength, PULONG ReturnedOutputBufferLength,
                                                         BOOLEAN InternalDeviceIoControl);
XBAPI void NTAPI IoStartPacket(PDEVICE_OBJECT DeviceObject, PIRP Irp, PULONG Key);
XBAPI void NTAPI IoStartNextPacket(PDEVICE_OBJECT DeviceObject);
XBAPI void NTAPI IoStartNextPacketByKey(PDEVICE_OBJECT DeviceObject, ULONG Key);
XBAPI NTSTATUS NTAPI IoCheckShareAccess(ACCESS_MASK DesiredAccess, ULONG DesiredShareAccess, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess,
                                        BOOLEAN Update);
XBAPI void NTAPI IoSetShareAccess(ACCESS_MASK DesiredAccess, ULONG DesiredShareAccess, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess);
XBAPI void NTAPI IoRemoveShareAccess(PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess);
XBAPI NTSTATUS NTAPI IoInvalidDeviceRequest(PDEVICE_OBJECT DeviceObject, PIRP Irp);
XBAPI NTSTATUS NTAPI IoSetIoCompletion(PVOID IoCompletion, PVOID KeyContext, PVOID ApcContext, NTSTATUS IoStatus, ULONG_PTR IoStatusInformation);

XBAPI NTSTATUS NTAPI IoCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK IoStatusBlock,
                                  PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess, ULONG Disposition, ULONG CreateOptions,
                                  ULONG Options);
XBAPI NTSTATUS NTAPI NtCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK IoStatusBlock,
                                  PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions);
XBAPI NTSTATUS NTAPI NtDeleteFile(POBJECT_ATTRIBUTES ObjectAttributes);
XBAPI NTSTATUS NTAPI NtQueryFullAttributesFile(POBJECT_ATTRIBUTES ObjectAttributes, PFILE_NETWORK_OPEN_INFORMATION FileInformation);
XBAPI NTSTATUS NTAPI NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK IoStatusBlock,
                                ULONG ShareAccess, ULONG OpenOptions);
XBAPI NTSTATUS NTAPI NtReadFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer,
                                ULONG Length, PLARGE_INTEGER ByteOffset);
XBAPI NTSTATUS NTAPI NtWriteFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer,
                                 ULONG Length, PLARGE_INTEGER ByteOffset);
XBAPI NTSTATUS NTAPI NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                           ULONG IoControlCode, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength);
XBAPI NTSTATUS NTAPI NtFsControlFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                     ULONG FsControlCode, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength);
XBAPI NTSTATUS NTAPI NtQueryInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
                                            FILE_INFORMATION_CLASS FileInformationClass);
XBAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
                                          FILE_INFORMATION_CLASS FileInformationClass);
XBAPI NTSTATUS NTAPI NtQueryVolumeInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FsInformation, ULONG Length,
                                                  FS_INFORMATION_CLASS FsInformationClass);
XBAPI NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                          PVOID FileInformation, ULONG Length, FILE_INFORMATION_CLASS FileInformationClass, POBJECT_STRING FileName,
                                          BOOLEAN RestartScan);
XBAPI NTSTATUS NTAPI NtFlushBuffersFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock);
XBAPI NTSTATUS NTAPI NtCreateIoCompletion(PHANDLE IoCompletionHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, ULONG Count);
XBAPI NTSTATUS NTAPI NtSetIoCompletion(HANDLE IoCompletionHandle, PVOID KeyContext, PVOID ApcContext, NTSTATUS IoStatus, ULONG_PTR IoStatusInformation);
XBAPI NTSTATUS NTAPI NtRemoveIoCompletion(HANDLE IoCompletionHandle, PVOID *KeyContext, PVOID *ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                          PLARGE_INTEGER Timeout);
XBAPI void NTAPI NtUserIoApcDispatcher(PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock, ULONG Reserved);

// The file systems the I/O manager tries when it mounts a volume (internal).
typedef NTSTATUS (*IO_MOUNT_ROUTINE)(PDEVICE_OBJECT TargetDevice);
typedef struct _IO_FILE_SYSTEM {
    IO_MOUNT_ROUTINE Disk;  // FATX
    IO_MOUNT_ROUTINE CdRom; // XDVDFS (UDF is not in the stock retail path)
    IO_MOUNT_ROUTINE Raw;   // raw volume access when opening the device itself
} IO_FILE_SYSTEM;
XBAPI NTSTATUS NTAPI IoDismountVolume(PDEVICE_OBJECT DeviceObject);
XBAPI NTSTATUS NTAPI IoDismountVolumeByName(POBJECT_STRING DeviceName);

#ifdef __cplusplus
namespace xk::io {
extern "C" {
#endif

extern IO_FILE_SYSTEM RegisteredFileSystems;

void InitIoSystem(void);

// OXOS's own files, by path (io/file.cpp): every handle is synchronous (SYNCHRONIZE and FILE_SYNCHRONOUS_IO_NONALERT are added), names any case.
NTSTATUS OpenFile(const char *Path, ACCESS_MASK Access, ULONG Share, ULONG Options, HANDLE *File);
// Disposition and Options as NtCreateFile takes them; Size, when not 0, is the space a new file starts with.
NTSTATUS CreateFile(const char *Path, ACCESS_MASK Access, ULONG Share, ULONG Disposition, ULONG Options, HANDLE *File, ULONGLONG Size
#ifdef __cplusplus
                    = 0
#endif
);
NTSTATUS DeleteFile(const char *Path); // a file or an empty folder
NTSTATUS RenameFile(HANDLE File, const char *NewName, bool Replace);
bool PathExists(const char *Path);
// Devices and links, by name (io/device.cpp).
NTSTATUS CreateDevice(PDRIVER_OBJECT Driver, ULONG ExtensionSize, const char *Name, ULONG Type, PDEVICE_OBJECT *Device);
NTSTATUS CreateLink(const char *Link, const char *Target); // a permanent symbolic link, Link to Target
NTSTATUS DeleteLink(const char *Link);

// Inside the I/O manager (io/device.cpp, io/file.cpp, io/io_requests.cpp).
void DereferenceDevice(PDEVICE_OBJECT DeviceObject);
void NTAPI CloseFileObject(PVOID Object, ULONG SystemHandleCount);
void NTAPI DeleteFileObject(PVOID Object);
void NTAPI DeleteIoCompletion(PVOID Object);
void QueueThreadIrp(PIRP Irp);
void LockUserBuffer(PIRP Irp, ULONG Length);
void CompleteRequestInline(PIRP Irp, PFILE_OBJECT FileObject);
// The parse routines of the device and file object types (io/file.cpp); the IDE disk driver's devices use the first.
NTSTATUS NTAPI ParseDevice(PVOID ParseObject, POBJECT_TYPE ObjectType, ULONG Attributes, POBJECT_STRING CompleteName, POBJECT_STRING RemainingName,
                           PVOID Context, PVOID *Object);
NTSTATUS NTAPI ParseFile(PVOID ParseObject, POBJECT_TYPE ObjectType, ULONG Attributes, POBJECT_STRING CompleteName, POBJECT_STRING RemainingName, PVOID Context,
                         PVOID *Object);
// The file-system control routine of a file system that only handles dismount requests (io/device.cpp).
NTSTATUS NTAPI DismountOnlyFsControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::io
#endif
XBAPI NTSTATUS NTAPI NtReadFileScatter(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                       PFILE_SEGMENT_ELEMENT SegmentArray, ULONG Length, PLARGE_INTEGER ByteOffset);
XBAPI NTSTATUS NTAPI NtWriteFileGather(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                       PFILE_SEGMENT_ELEMENT SegmentArray, ULONG Length, PLARGE_INTEGER ByteOffset);
