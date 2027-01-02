// Diagnostics (src/diagnostics/): what a console that freezes or faults leaves for the next boot, what the boot loader and the hardware report at start-up, the
// debug log (its ring and the serial port) and the log files in C:\OXOS\log. The CMOS bytes 0x70-0x7F hold the records; a serial build
// (spec/oxos_internal/03_debug_serial.md) prints them, and the reports, at the next boot.
#pragma once
#include <runtime/types.h>
#include <diagnostics/wd_rb.h>

// --- The hang block (boot_marks.c): what the previous starts left in CMOS, copied into the persisted section so the PC can read it with `xbx peek` (probe
// 4, #792). Little endian, offsets in the comments. The PC writes nothing but the two switch bytes.
typedef struct _H720_HANG_RECORD {
    ULONG Seq;  // +0x00 BootSeq of the start that copied this record (that start came after the one the record describes); 0 = empty slot
    ULONG Kind; // +0x04 'P' (0x50) a start-up that did not finish; 'X' (0x58) an exception with the machine-check words; 'Y' (0x59) an exception with CR2;
                //       'B' (0x42) a bug check
    ULONG W[6]; // +0x08 by Kind. P: last mark address, mark count, 1 if the watchdog wrote a stall record (else 0), stalled EIP, IRQL, seconds since the
                //       last mark. X: vector (3 = NMI task, 8 = double-fault task), EIP, MCG_STATUS low, bank 1 status low, bank 1 status high byte.
                //       Y: vector, EIP, CR2. B: bug check code, parameter 1, caller (for 0x1E: the access violation's address, the faulting EIP), the last
                //       named step + 1 (0 = none; STEP_* + 1).
} H720_HANG_RECORD;
XK_SIZE(H720_HANG_RECORD, 0x20);

typedef struct _H720_HANG_BLOCK {
    ULONG Magic;         // 0x00
    ULONG Size;          // 0x04
    UCHAR SuspendOn;     // 0x08 switch (a), default 0: suspend the other title threads before the shutdown callbacks (poke 1 = on)
    UCHAR GpuOff;        // 0x09 switch (b), default 0 = ON: the quick reboot's quiesce drains the GPU's command FIFO (100 ms at most), stops its pusher and puller and resets the FIFO and graphics engines; poke 1 = leave the GPU alone (for comparison)
    UCHAR HungSeq;       // 0x0A BootSeq (low byte) of the start whose title was running when the last start found CMOS 0x70 = 'T' (0 otherwise)
    UCHAR HungRun;       // 0x0B how long that start had run, in units of 4.096 s since the kernel started (0xFF = 255 or more, about 17 minutes); 0 otherwise
    ULONG BootSeq;       // 0x0C starts this block has seen (cold start 1, each quick reboot +1)
    ULONG Taken;         // 0x10 records copied so far
    ULONG Newest;        // 0x14 slot (0 or 1) of the newest record; valid when Taken > 0
    ULONG CleanSince;    // 0x18 starts that began after a clean end (a title started) since the newest record was taken
    ULONG LastMarkSeen;  // 0x1C CMOS 0x70 as the last start found it (0x50 'P', 0x54 'T', 0x58, 0x59, 0x42; 0 = anything else)
    ULONG SuspendRuns;   // 0x20 times switch (a) suspended threads
    ULONG SuspendCount;  // 0x24 threads suspended by the last run
    ULONG SuspendFired;  // 0x28 times the 1 s guard resumed them because a shutdown callback did not finish
    ULONG GpuRuns;       // 0x2C times switch (b) reset the engines
    ULONG GpuPmcBefore;  // 0x30 PMC 0xFD000200 before the reset (last run)
    ULONG GpuPmcAfter;   // 0x34 and after it
    ULONG FreeGuardHits; // 0x38 times MmFreeContiguousMemory stopped at a page that is no allocation's (a page table, GPU instance page or kernel page)
    ULONG FreeGuardInfo; // 0x3C the first such hit: pfn of the call's first page (bits 0-15), the pfn stopped at (bits 16-31); 0 = none
    H720_HANG_RECORD Rec[2]; // 0x40, 0x60
    ULONG HungEip[3];    // 0x80 EIPs the clock tick sampled in the last start while its title ran (CMOS 0x73-0x7E), newest first; [1] keeps only the low 27 bits and bit 31, [2] also loses bits 0 and 1 (hang_pack.h) (0xB0000000 reads as 0x80000000); only HungSamples of them are valid
    UCHAR HungIrql;      // 0x8C IRQL at the newest sample (CMOS 0x7C bits 0 to 4)
    UCHAR HungIdle;      // 0x8D 1 = the newest sample interrupted the idle thread (everything waits)
    UCHAR HungSamples;   // 0x8E how many of HungEip are valid (0 to 3; 0 unless CMOS 0x70 was 'T' and that start ran at least 4 s)
    UCHAR HungPad;       // 0x8F
    // The graphics stop of the quick reboot's quiesce (last run; GpuRuns, GpuPmcBefore and GpuPmcAfter above are its counter and PMC words):
    ULONG GpuStBefore;   // 0x90 PGRAPH status 0x400700 when the quiesce began (0 = idle)
    ULONG GpuStAfter;    // 0x94 the same after the reset
    ULONG GpuDmaGet;     // 0x98 PFIFO CACHE1 DMA_GET 0x3244 when the wait ended (equal to DmaPut = the FIFO had run empty)
    ULONG GpuDmaPut;     // 0x9C DMA_PUT 0x3240 then
    ULONG GpuIntr[3];    // 0xA0 the interrupt causes pending when the wait ended, as the wait leaves them (interrupts are off): PMC 0x100, PGRAPH 0x400100, PFIFO 0x2100
    ULONG GpuWaitTicks;  // 0xAC PM timer ticks (3.375 MHz) the wait took; 0 = nothing to wait for
    UCHAR GpuWaitOut;    // 0xB0 1 = the last wait ran out (100 ms) before the FIFO was empty and 0x400700 read 0
    UCHAR GpuOuts;       // 0xB1 times the wait ran out (up to 255)
    UCHAR GpuPad[2];     // 0xB2
    // The CMOS self-test (BootMarksDone, once per start, interrupts off; the old contents are put back): per byte 0x70 to 0x7E, a bit is set when a value written
    // (0x00, 0xFF, each single bit) did not read back with that bit as written.
    UCHAR CmosBad[15];   // 0xB4 CMOS 0x70 at 0xB4, 0x71 at 0xB5, ... 0x7E at 0xC2: the bits that do not hold (0 = all hold)
    UCHAR CmosTested;    // 0xC3 1 = the self-test ran in this start (0 = it has not yet: the mask is not known)
    // #805: the same test for bytes of the first bank that no record of ours uses (the clock-set signature lives in the second bank): candidates to take the hang
    // samples off 0x7D and 0x7E. [0] and [1] CMOS 0x0E and 0x0F, [2 + n] CMOS 0x60 + n for n = 0 to 15.
    UCHAR CmosFreeBad[18]; // 0xC4 the bits that do not hold (0 = all hold)
    UCHAR CmosFreePad[2];  // 0xD6
} H720_HANG_BLOCK;
XK_SIZE(H720_HANG_BLOCK, 0xD8);

typedef struct _WdFaultRegs {
    ULONG Eax, Ebx, Ecx, Edx, Esi, Edi, Ebp, Esp, Eip, EFlags;
    USHORT Cs, Ss, Ds, Es, Fs, Gs;
    ULONG Vector, ErrCode;
} WdFaultRegs;

#if H720_BESPOKE && !H720_WATCHDOG
static inline void BootMark(const char *Format) { (void)Format; }
static inline void BootMarkCallback(const char *Routine) { (void)Routine; }
static inline ULONG LastBootStep(void) { return 0; }
static inline void BootMarkWatchdog(ULONG Eip, UCHAR Irql, bool Idle) { (void)Eip; (void)Irql; (void)Idle; }
static inline void BootMarksDone(void) {}
static inline void TakePreviousBootMarks(void) {}
static inline void ReportPreviousBootMarks(void) {}
static inline void BootStep(ULONG Step) { (void)Step; }
static inline void BootMarksResume(void) {}
static inline void SaveExceptionLastWords(ULONG Vector, ULONG Eip) { (void)Vector; (void)Eip; }
static inline void SaveBugCheckLastWords(ULONG Code, ULONG P1, ULONG Caller) { (void)Code; (void)P1; (void)Caller; }
static inline void ReportLastWords(void) {}
#endif

#ifdef __cplusplus
namespace xk::diagnostics {
using ::H720_HANG_RECORD;
using ::H720_HANG_BLOCK;
using ::WdFaultRegs;
constexpr ULONG H720_HANG_MAGIC = 0x31483748; // "H7H1"
#if H720_BESPOKE && !H720_WATCHDOG
using ::BootMark;
using ::BootMarkCallback;
using ::LastBootStep;
using ::BootMarkWatchdog;
using ::BootMarksDone;
using ::TakePreviousBootMarks;
using ::ReportPreviousBootMarks;
using ::BootStep;
using ::BootMarksResume;
using ::SaveExceptionLastWords;
using ::SaveBugCheckLastWords;
using ::ReportLastWords;
#endif
enum : ULONG {
#else
#define H720_HANG_MAGIC ((ULONG)0x31483748)
enum {
#endif
    STEP_ENTRY,           // 0 kernel entry, record of the previous start taken
    STEP_STALL_CAL,       // 1 stall calibration (PM timer)
    STEP_DRAM,            // 2 DRAM refresh check
    STEP_PROCESSOR,       // 3 GDT, IDT, TSS
    STEP_HAL0,            // 4 HAL phase 0 (PIC, video overlay; cold: whole chipset)
    STEP_LED,             // 5 the fast green LED was just set
    STEP_MEMORY,          // 6 memory manager begins
    STEP_MEMORY_DONE,     // 7 memory manager done
    STEP_SCHEDULER,       // 8 DPCs, timers, scheduler
    STEP_OBJECTS,         // 9 object manager
    STEP_IO,              // 10 I/O manager, pad reports, file systems
    STEP_EEPROM,          // 11 EEPROM, system time
    STEP_VIDEO,           // 12 video (AV) set-up
    STEP_SMC,             // 13 SMC cold-boot work, splash
    STEP_IDE,             // 14 IDE channel set-up begins
    STEP_IDE_DONE,        // 15 IDE done, SMC events started
    STEP_LAUNCHER,        // 16 title launcher thread created
    STEP_IDLE,            // 17 boot thread enters the idle loop
    STEP_TITLE_THREAD,    // 18 TitleThread runs
    STEP_MODULES,         // 19 kernel modules loaded
    STEP_EXTENSIONS,      // 20 quick boot: launch data page, extensions
    STEP_LAUNCH,          // 21 the launch (which title) is decided
    STEP_IMAGE,           // 22 title image: open, headers, sections
    STEP_LAUNCHED,        // 23 image loaded
    STEP_PREPARE,         // 24 prepare to enter the title (splash end, display move)
    STEP_PREPARED,        // 25 ready: LED solid green and the marks end next
    STEP_SHUT_BEGIN,      // 26 HalReturnToFirmware(2) entered (marks resume)
    STEP_SHUT_EXT,        // 27 extensions' exit event
    STEP_SHUT_SUSPENDED,  // 28 switch (a): title threads suspended
    STEP_SHUT_CALLBACKS,  // 29 shutdown callbacks begin (each callback's own address is a mark too)
    STEP_SHUT_DONE,       // 30 callbacks finished
    STEP_QUIESCE,         // 31 KiQuickRebootQuiesce entered (interrupts off, no watchdog from here)
    STEP_QUIESCE_GPU,     // 32 switch (b): GPU engines reset
    STEP_QUIESCE_DONE,    // 33 quiesce finished (the restore of the data and the jump still follow)
    STEP_SETTLE,          // 34 SettleDisk entered (the disk's wait and flush; not on a power-off or reset: the marks are off then)
    STEP_SETTLE_TIMEOUT,  // 35 SettleDisk: the bus master did not finish in 300 ms and was stopped
    STEP_JUMP,            // 36 just before the data restore and the jump into KernelEntry: the one mark that makes a shutdown count as clean
    STEP_DISK_RESET,      // 37 disk start-up (#790): bus master stopped, controller at UDMA 2, SRST begins
    STEP_DISK_RESET_DONE, // 38 the drive answered not busy, no data request after the reset
    STEP_DISK_SETFEAT,    // 39 SET FEATURES PIO 4 and UDMA 2 begin
    STEP_DISK_SETFEAT_DONE, // 40 both accepted
    STEP_DISK_IDENTIFY,   // 41 IDENTIFY begins
    STEP_DISK_IDENTIFY_DONE, // 42 the 256 words are read
    STEP_COUNT
};

#ifdef __cplusplus
extern "C" {
#endif

// --- Start-up marks (boot_marks.c)
#if !H720_BESPOKE || H720_WATCHDOG
void BootMark(const char *Format);
void BootMarkCallback(const char *Routine); // a shutdown callback's address: counts while the shutdown accepts only step marks
ULONG LastBootStep(void);                   // the last named step + 1 (0 = none)
void BootMarkWatchdog(ULONG Eip, UCHAR Irql, bool Idle); // each clock interrupt: the interrupted EIP and IRQL, and whether the idle thread was running
void BootMarksDone(void);                   // the title is starting: the marks stop ('T')
void TakePreviousBootMarks(void);
void ReportPreviousBootMarks(void);         // serial builds: where the previous boot's start-up stopped
extern volatile BOOLEAN BootMarksOn;
void BootStep(ULONG Step);   // BootMark(&H720StepMarks[Step])
void BootMarksResume(void);  // HalReturnToFirmware(2): the marks start again for the shutdown and the next start (not over a last-words record)

// --- Last words (last_words.c): a record in CMOS that survives a power cycle.
void SaveExceptionLastWords(ULONG Vector, ULONG Eip);
void SaveBugCheckLastWords(ULONG Code, ULONG P1, ULONG Caller);
void ReportLastWords(void); // serial builds: the previous boot's record, then the marks go on again
#endif

extern H720_HANG_BLOCK H720Hang; // XK_PERSIST; zero at a cold start (except what TakePreviousBootMarks copies from CMOS)
extern const char H720StepMarks[48];

// --- Watchdog #763 Slice 1: L0 Recovery Block (XK_PERSIST, export 448 oxos_wd_rb) and L1 exception / bugcheck handoff.
#if H720_WATCHDOG
extern wd_rb_t H720WdRb;
extern ULONG H720H7Rb[4];     // XK_PERSIST (boot_marks.c), export 450 oxos_h7rb (16 B H7RB carrier)
extern UCHAR H720H7Pk[2048];  // XK_PERSIST (boot_marks.c), export 451 oxos_h7pk (2048 B H7PK carrier)
extern wd_hb_t H720WdHb;      // XK_PERSIST (boot_marks.c); WdHbBootInit at kernel entry, export 449 oxos_wd_hb
#if H720_PROBE1
extern char H720WdRelaunchPath[160];
extern volatile ULONG WdOomCaller, WdOomBytes, WdOomCount;
void WdNoteOom(ULONG Caller, ULONG Bytes);
void WdNoteTitleLoaded(ULONG FolderLength);
void WdArmForTitle(void);
void WdSetStage(ULONG Stage);
bool WdIsArmed(void);
bool WdIsInHandoff(void);
void WdNoteColdReset(UCHAR Kind, ULONG Code, ULONG Eip);
bool WdFallbackPath(char *Out, ULONG Cap, ULONG *FolderLen);
XK_NORETURN void WdHandoffRegs(ULONG Cause, ULONG Code, const WdFaultRegs *Regs, ULONG Cr2, ULONG Extra);
XK_NORETURN void WdHandoff(ULONG Cause, ULONG Code, ULONG Eip, ULONG Esp, ULONG Cr2, ULONG Extra);
#endif
#endif

// --- Boot reports (boot_reports.c)
void CheckDramRefresh(void);
void TakeBootLoaderRecords(bool Quick);
void ReportMachineChecksAtBoot(bool Quick);
void ReportMachineCheckBanks(const char *When);
#if XK_DEBUG_SERIAL
void ReportPadCalibration(void);
#endif
void ReportRefresh(void);
extern ULONG MachineCheckBanks;

// --- The debug log (serial_log.c)
void LogLine(const char *Format, ...);
void LogLineArgs(const char *Format, __builtin_va_list Args);
#if XK_DEBUG_SERIAL
extern char DebugLog[XK_BOOT_SELFTEST ? 8192 : 256];
extern volatile ULONG DebugLogPosition;
void StartLogCapture(char *Buffer, ULONG Size);
ULONG StopLogCapture(void);
void PrintLogText(const char *Text, ULONG Length);
#endif

// --- Log files (file_log.c)
void AppendLogLine(const char *LogName, const char *Format, ...);
void CreateOXOSFolders(void);

#ifdef __cplusplus
} // extern "C"
} // namespace xk::diagnostics
#endif

// --- Log points in kernel code

#ifdef __cplusplus
#define XK_MARK_ID() ([] { static const char XkMark = 0; return &XkMark; }())
#define XK_DIAG_NS(fn) ::xk::diagnostics::fn
#else
#define XK_MARK_ID() ({ static const char XkMark = 0; &XkMark; })
#define XK_DIAG_NS(fn) fn
#endif
#if XK_DEBUG_SERIAL
#define XK_MARK(Label) XK_DIAG_NS(BootMark)(Label)
#define XK_SERIAL(...) XK_DIAG_NS(LogLine)(__VA_ARGS__)
#define XK_SERIAL_NO_MARK(...) XK_DIAG_NS(LogLine)(__VA_ARGS__)
#elif H720_BESPOKE && !H720_WATCHDOG
#define XK_MARK(Label) ((void)0)
#define XK_SERIAL(Format, ...) ((void)0)
#define XK_SERIAL_NO_MARK(Format, ...) ((void)0)
#else
#define XK_MARK(Label) XK_DIAG_NS(BootMark)(XK_MARK_ID())
#define XK_SERIAL(Format, ...) XK_DIAG_NS(BootMark)(XK_MARK_ID())
#define XK_SERIAL_NO_MARK(Format, ...) ((void)0)
#endif
