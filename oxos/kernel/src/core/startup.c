// SPDX-License-Identifier: GPL-2.0-only
// Kernel start-up after the 2BL hand-off (spec/stock/01_boot.md, spec/stock/02_executive_init.md).
#include <core/core.h>
#include <core/system_time.h> // XK_BUILD_DATE, XK_BUILD_TIME (the banner)
#include <core/scheduler.h>   // StartHangDumps (serial builds)
#include <arch/arch.h>
#include <hardware/chipset/chipset.h>
#include <hardware/video/video.h>
#include <diagnostics/diagnostics.h>
#include <hardware/usb/pad_reports.h>
#include <memory/memory.h>
#include <storage/storage.h>
#include <runtime/runtime.h>
#include <hardware/chipset/serial.h>
#include <titles/titles.h>
#include <filesystems/filesystems.h>
#include <hardware/ide/disk_stats.h>
#if XK_BOOT_SELFTEST
#include <kernel_self_tests.h> // tests/kernel_self_tests (SELFTEST=1 builds only)
#endif
#if XK_STATEDUMP
#include "../../../tools/statedump/statedump.h"
#endif

// The quick reboot's state (spec/stock/02 §1: flag and count), which the assembly in arch/ reads: C names.
XK_PERSIST volatile UCHAR KiQuickRebootFlag;
XK_PERSIST volatile ULONG KiQuickRebootCount;

// Boot progress, readable from the emulator monitor (tests/boot_test.py).
volatile ULONG BootStage;

// Same version as the reference kernel so titles that test it behave identically.
XBAPI XBOX_KRNL_VERSION XboxKrnlVersion = {1, 0, 4627, 1};
const char KernelVersionText[16] = "OXOS-H7";

// --- Start-up (spec/stock/01 §2, spec/stock/02)

// Serial log of the start-up steps (SERIAL=1 builds, spec/oxos_internal/03_debug_serial.md).
#define KiBootStep(name) XK_SERIAL("boot: %s\n", name)

static void SetStage(UCHAR code) {
    BootStage = code;
    post(code);
}

#if XK_STATEDUMP
static void StateDumpOut(const char *Line) {
    XK_SERIAL("%s", Line);
}
#endif

#if XK_REBOOT_TEST
static void NTAPI RebootTestThread(PVOID Context) {
    SleepMilliseconds(1000 * XK_REBOOT_TEST);
    XK_SERIAL("reboot test: the power cycle\n");
    PowerCycle();
}
#endif

XBAPI void KiSystemStartup(ULONG arg0, const UCHAR *bootKeys, ULONG handOverRecord) {
    TakePreviousBootMarks(); // first: the previous start's record is copied before anything here can hang or write a mark
    BootStep(STEP_ENTRY);
    H720InitDiskStats(); // probe 1b: the counter block, then the stall measured against the PM timer
    BootStep(STEP_STALL_CAL);
    if (!KiQuickRebootFlag) // cold boot only: the calibration persists across quick reboots (clock.c), and its code is boot-only
        CalibrateStall();
    BootStep(STEP_DRAM);
    CheckDramRefresh();
    if (!KiQuickRebootFlag)
        // A title delivered by netboot (titles/title_netboot.cpp): before the bank's pages are reused.
        ReadNetbootTitle();
    SetStage(POST_ENTRY);
#if XK_DEBUG_SERIAL
    InitSerial();
    XK_SERIAL("\nOXOS kernel (" XK_BUILD_DATE " " XK_BUILD_TIME "): %s boot\n", KiQuickRebootFlag ? "quick" : "cold");
#endif

    // arg0 and the key block the 2BL hands over are ignored (D-arch-314: OXOS holds no keys). Erase the 2BL image (0x6000 bytes at 0x80400000), as the stock
    // kernel does; a quick reboot keeps memory and nothing is erased.
    bool quick = KiQuickRebootFlag != 0;
    if (!quick) {
        memset((PVOID)0x80400000, 0, 0x6000);
        TakeBootRecords(handOverRecord); // Kernel From Disk (spec/oxos_internal/54 §4): the hand-over record, or where the 2BL got this kernel
    }
#if H720_PROBE1 && H720_WATCHDOG
    else {
        WdSetStage(WD_STAGE_OXOS_INIT);
    }
#endif

    BootStep(STEP_PROCESSOR);
    KiBootStep("processor");
    InitializeProcessor();

    // As the reference (KfLowerIrql(1) at 0x8001C838, before its executive init): the start-up runs at APC_LEVEL, and with interrupts enabled from the PIC
    // set-up on, so the clock, timers and DPCs run while the drivers start. (The PIC is not set up yet: only the IRQL value changes here;
    // InitPic masks every line.)
    KiPcr.Irql = APC_LEVEL;
    SetStage(POST_HAL_PHASE0);
    BootStep(STEP_HAL0);
    KiBootStep("HAL phase 0");
    InitHalPhase0(/*coldBoot=*/!quick);
    // Fast green blink: the kernel is starting (steady green once the title is entered).
    SetBootLed(0x0A);
    BootStep(STEP_LED);

    TakeBootLoaderRecords(quick);
    BootStep(STEP_MEMORY);
    KiBootStep("memory manager");
    InitMemoryManager(quick);
    BootStep(STEP_MEMORY_DONE);
    ReportMachineChecksAtBoot(quick);
    ReportRefresh();
#if XK_DEBUG_SERIAL
    ReportPadCalibration();
#endif
    ReportPreviousBootMarks();
    ReportLastWords();
#if XK_DEBUG_SERIAL
    {
        static const char *const what[] = {"not probed", "64 MB", "more than 64 MB", "unclear"};
        XK_SERIAL("ram: %s\n", what[RamProbe & 3]);
    }
#endif
    if (!quick)
        DetectHardware();
    InitializeDpcs();
    InitializeTimers();
    BootStep(STEP_SCHEDULER);
    KiBootStep("scheduler");
    InitializeScheduler(KiBootStack + KI_BOOT_STACK_SIZE, KiBootStack);
    // The reference enables its system interrupts here (0x80031876, called at 0x80015907, after the memory manager and the hardware detection, before the
    // object and I/O managers): the clock (IRQ 0, latched) first. Its IRQ 8 (RTC, whose interrupts stay off) and IRQ 11 (SMBus) handlers have no counterpart
    // here yet (our SMBus polls); IRQ 12 (SMC events) is enabled by StartSmcEvents below.
    HalEnableSystemInterrupt(0, Latched); // PIT clock
    BootStep(STEP_OBJECTS);
    KiBootStep("object manager");
    InitObjectManager();
    BootStep(STEP_IO);
    KiBootStep("I/O manager");
    InitIoSystem();
#if !H720_PROBE1
    StartPadReports(); // the pads' state while titles run (spec/oxos_internal/22 §9)
#endif
    InitFileSystems();
    InitializeSystemTime();
    BootStep(STEP_EEPROM);
    KiBootStep("EEPROM");
    InitEeprom();
    BootStep(STEP_VIDEO);
    KiBootStep("AV");
    if (!quick) {
        InitVideo();
        BootStep(STEP_SMC);
        InitSmcColdBoot((KernelFromDiskFlags & KERNEL_FROM_DISK_HANDED_OVER) != 0);
    } else {
        ResetQuickRebootVideo();
        BootStep(STEP_SMC);
    }
    BootStep(STEP_IDE);
    KiBootStep("IDE");
    InitIdeChannel();
    BootStep(STEP_IDE_DONE);
    StartSmcEvents();

#if XK_BOOT_SELFTEST
    if (!quick)
        KiRunBootSelfTests();
#endif
#if XK_STATEDUMP
    // The machine-state probe (tools/statedump, make STATEDUMP=1), where a reference dump is taken.
    statedump_Dump(StateDumpOut, "OXOS (end of start-up)");
#endif
#if XK_REBOOT_TEST
    // debug (make REBOOT_TEST=N): a reboot N seconds into every boot (also inside a title), through the power cycle
    CreateSystemThread(RebootTestThread, NULL, 0, 8);
#endif
#if XK_DEBUG_SERIAL
    StartHangDumps(); // serial builds: the hang dump's own thread (interrupts.c)
#endif
    KiBootStep("title launcher");
    StartTitleLauncher();
    BootStep(STEP_LAUNCHER);

    KfRaiseIrql(DISPATCH_LEVEL); // the idle loop runs at DISPATCH_LEVEL
    SetStage(POST_IDLE);
#if XK_BOOT_SELFTEST
    if (!quick)
        KiReleaseBootSpinners();
#endif
    BootStep(STEP_IDLE);
    IdleLoop();
}

// --- Fatal paths

volatile ULONG LastExceptionVector = 0xFFFFFFFF;
volatile ULONG LastExceptionCode;
volatile ULONG LastExceptionEip;
volatile ULONG LastExceptionEsp;

XBAPI void UnexpectedException(ULONG vector, ULONG errorCode, ULONG eip) {
    SaveExceptionLastWords(vector, eip);
    XK_SERIAL("*** unexpected exception %lu, error code %#lx, eip %#lx\n", vector, errorCode, eip);
    if (vector == 18)
        ReportMachineCheckBanks("#MC");
    LastExceptionVector = vector;
    LastExceptionCode = errorCode;
    LastExceptionEip = eip;
    post((UCHAR)(POST_EXCEPTION | (vector & 0x1F)));
#if H720_PROBE1 && H720_WATCHDOG && !defined(XK_HOST_TEST)
    if (WdIsArmed()) {
        ULONG esp;
        __asm__ volatile("mov %%esp, %0" : "=r"(esp));
        WdHandoff(vector == 8 ? WD_CAUSE_DF : WD_CAUSE_EXC, vector, eip, esp, read_cr2(), errorCode);
    }
#endif
    for (;;) {
        cli(); /* cli-bounded: fatal exception halt loop (calls halt() below) */
        halt(); /* cli-bounded: single hlt instruction */
    }
}

#if H720_PROBE1 && H720_WATCHDOG
KTRAP_FRAME_XK LastExceptionFrame;
volatile ULONG LastExceptionHasFrame;
#endif
