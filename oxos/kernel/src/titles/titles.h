// Title loading and launch (spec/stock/05): the state other subsystems read, the netboot title and the import tracer.
#pragma once
#include <core/core.h>
#include <objects/objects.h>
#include <runtime/types.h>

// The launch state other subsystems read (titles/title_loader.cpp).
XBAPI_EXTERN PVOID LaunchDataPage;             // the page a title passes to the next one it launches (spec/stock/05 §9)
XBAPI_EXTERN OBJECT_STRING XeImageFileName;    // the running title's XBE (\Device\...)

// An XBE section header (spec/stock/05 §2), as the title loader reads it.
typedef struct _XBE_SECTION_HEADER {
    ULONG Flags, VirtualAddress, VirtualSize, PointerToRawData, SizeOfRawData, SectionName;
    ULONG SectionReferenceCount;
    USHORT *HeadSharedPageReferenceCount, *TailSharedPageReferenceCount;
    UCHAR SectionDigest[20];
} XBE_SECTION_HEADER;
XK_SIZE(XBE_SECTION_HEADER, 0x38);

// Game-agnostic in-memory .jmp hotpatch table (Issue #6): populated in XK_PERSIST by a launcher XBE before
// XLaunchNewImage("\Device\CdRom0\default.xbe") and applied to each loaded XBE section in LoadXbeSection().
// Compatible with Jay's .jmp offset:hexbytes records (default: raw XBE file offset; XK_HOTPATCH_REC_VA: VA).
#define XK_HOTPATCH_MAGIC ((ULONG)0x504D4A48) // "HJMP"
#define XK_HOTPATCH_VERSION ((ULONG)1)
#define XK_HOTPATCH_FLAG_ACTIVE ((ULONG)1)  // table is armed for the next matching title load
#define XK_HOTPATCH_FLAG_PERSIST ((ULONG)2) // keep armed across subsequent title loads
#define XK_HOTPATCH_REC_VA ((UCHAR)1)       // record Offset is a virtual address (0 = raw XBE file offset)

typedef struct _XK_HOTPATCH_RECORD {
    ULONG Offset;     // XBE file offset (default) or virtual address (when Flags & XK_HOTPATCH_REC_VA)
    USHORT Length;    // patch byte count in Data[]
    UCHAR Flags;      // XK_HOTPATCH_REC_*
    UCHAR Reserved;
    ULONG DataOffset; // byte offset into XK_HOTPATCH_TABLE.Data
} XK_HOTPATCH_RECORD;
XK_SIZE(XK_HOTPATCH_RECORD, 12);

typedef struct _XK_HOTPATCH_TABLE {
    ULONG Magic;          // XK_HOTPATCH_MAGIC
    ULONG Version;        // XK_HOTPATCH_VERSION
    ULONG Flags;          // XK_HOTPATCH_FLAG_*
    ULONG TargetTitleId;  // 0 = any non-dashboard title; non-zero = exact XBE certificate TitleId
    ULONG RecordCount;    // number of XK_HOTPATCH_RECORD entries at Records
    ULONG DataBytes;      // total byte length of Data
    ULONG AppliedCount;   // diagnostics: patches applied during the current/last title load
    ULONG Reserved;
    const XK_HOTPATCH_RECORD *Records; // persisted contiguous buffer
    const UCHAR *Data;                 // persisted contiguous byte payload
} XK_HOTPATCH_TABLE;
XK_SIZE(XK_HOTPATCH_TABLE, 40);

static inline bool IsLaunchAwayFromDisc(const char *Path) {
    bool onDisc = strncasecmp(Path, "\\Device\\CdRom0", 14) == 0 && (!Path[14] || Path[14] == '\\');
    return !onDisc && strncasecmp(Path, "\\Device\\Harddisk0\\Partition1\\TDATA\\", 35) != 0;
}

#ifdef __cplusplus
namespace xk::titles {
using ::XBE_SECTION_HEADER;
using ::XK_HOTPATCH_RECORD;
using ::XK_HOTPATCH_TABLE;
using ::IsLaunchAwayFromDisc;
constexpr ULONG KERNEL_FROM_DISK_HANDED_OVER = 0x80000000;
constexpr ULONG KERNEL_FROM_DISK_BUTTONS_CHECKED = 1;
enum : ULONG { BOOTED_FROM_FLASH = 1, BOOTED_FROM_NETBOOT = 2, BOOTED_FROM_DISK = 3 };
extern "C" {
#else
#define KERNEL_FROM_DISK_HANDED_OVER ((ULONG)0x80000000)
#define KERNEL_FROM_DISK_BUTTONS_CHECKED ((ULONG)1)
enum { BOOTED_FROM_FLASH = 1, BOOTED_FROM_NETBOOT = 2, BOOTED_FROM_DISK = 3 };
#endif

extern XK_PERSIST XK_HOTPATCH_TABLE XkHotpatchTable;

extern ULONG ConsoleGameRegion;      // the console's game region (from the EEPROM; all regions until it is read)
extern ULONG DiscTitleId;            // the title pinned to the current game disc (0 = none)
extern UCHAR TitleDiscAuthenticated; // the disc in the drive passed the DVD authentication
extern UCHAR TitleOnHardDisk;        // the running title was started from the hard disk (not the dashboard)

void StartTitleLauncher(void);
void LaunchAtColdBoot(void);
bool ServeFileManager(void);

void ReadNetbootTitle(void);
bool LaunchNetbootTitle(void);
bool HasNetbootTitle(void);
NTSTATUS LoadImage(PCSZ Path, BOOLEAN Dashboard, char *Target
#ifdef __cplusplus
                   = nullptr
#endif
);
NTSTATUS SwitchTitle(const char *Path);
NTSTATUS PauseTitle(BOOLEAN Pause);
void SuspendTitleThreadsForShutdown(void);
void ArmShutdownGuard(void);
void DisarmShutdownGuard(void);
PVOID AllocateLaunchDataPage(void);
char *ReadOXOSFile(PCSZ Path, ULONG MaxSize, ULONG Tag, ULONG *Got, NTSTATUS *Status);
ULONG KernelExportAddress(ULONG Ordinal);
bool IsNetbootTitlePage(ULONG pfn);

extern volatile ULONG KernelFromDiskFlags;
void TakeHandOverGame(char *Out);
extern ULONG BootedFrom;
void TakeBootRecords(ULONG Argument);
UCHAR *PrepareKernelFromDisk(void);
void WriteBootRecord(const UCHAR *Stage);
void BootPreparedKernel(UCHAR *Stage);
void DiscardPreparedKernel(UCHAR *Stage);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::titles
#endif

// The import tracer (titles/title_tracer.cpp, TRACE_IMPORTS builds): its ring of calls, read by the bug check report.
ULONG XkTraceWrap(USHORT ordinal, ULONG target);
#define XK_TRACE_WORDS 15U
#define XK_TRACE_RING 0x8000U
#define XK_TRACE_MAX_IMPORTS 512U
#define XK_TRACE_HIGH_PHYSICAL ((ULONG)0x7C00000)
#define XK_TRACE_HIGH_BYTES ((ULONG)(XK_TRACE_RING * XK_TRACE_WORDS * 4 + XK_TRACE_MAX_IMPORTS * 10))
XBAPI_EXTERN volatile ULONG (*XkTraceRing)[XK_TRACE_WORDS];
XBAPI_EXTERN volatile ULONG XkTraceCount;
XBAPI void XkTraceThreadExit(PKTHREAD Thread);
