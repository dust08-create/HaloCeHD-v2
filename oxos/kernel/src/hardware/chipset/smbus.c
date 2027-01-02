// SPDX-License-Identifier: GPL-2.0-only
// SMBus host controller (MCPX, I/O 0xC000), SMC services, firmware return (spec/stock/12).
#include <hardware/chipset/chipset.h>
#include <hardware/video/video.h>
#include <hardware/ide/ide.h>
#include <arch/arch.h>
#include <diagnostics/diagnostics.h>
#include <diagnostics/kprof.h>
#include <core/core.h>
#include <titles/titles.h>
#include <filesystems/filesystems.h>

// The SMC (SMBus address 0x20) and its registers that more than one section uses.
#define SMC_ADDRESS ((UCHAR)0x20)
#define SMC_RESET ((UCHAR)0x02)
#define SMC_TRAY_STATE ((UCHAR)0x03)
#define SMC_SCRATCH ((UCHAR)0x1B)
#if H720_PROBE1
#define SMC_FAN_MODE ((UCHAR)0x05)
#define SMC_FAN_SPEED ((UCHAR)0x06)
#define SMC_CPU_TEMP ((UCHAR)0x09)
#define SMC_BOARD_TEMP ((UCHAR)0x0A)
#define SMC_FAN_READBACK ((UCHAR)0x10)
#define ADM1032_ADDRESS ((UCHAR)0x98)
#define ADM1032_BOARD_TEMP ((UCHAR)0x00)
#define ADM1032_CPU_TEMP ((UCHAR)0x01)
XK_PERSIST H720_THERMAL_BLOCK H720Thermal;
static KDPC ThermalDpc;
static KTIMER ThermalTimer;
static KEVENT ThermalWakeEvent;
static UCHAR ThermalLastWritten, ThermalAutoSent, ThermalPeriodicCnt;
#endif

static volatile ULONG CurrentTrayState = 0xFFFFFFFFu, TrayStateChanges; // updated by SMC events
static volatile UCHAR ShutdownPending;                                  // a shutdown or reset is under way
#if H720_PROBE1 && H720_WATCHDOG
__attribute__((unused)) static ULONG SmcScratch;                        // the scratch register as last written
#else
static ULONG SmcScratch;                                                // the scratch register as last written
#endif
volatile LONG ConsoleStopping;                                          // an extension's launch or reset is under way: the first one wins
// Boot flags (the reference's 0x8003B138, kept across quick reboots), derived from the SMC at cold boot (spec/stock/12 §4): 0x08 SMC "reset on eject" off (0x19
// = 1), 0x10/0x20/0x80 from the scratch register, 0x40 tray ejected at boot.
XK_PERSIST volatile ULONG BootFlags;

// --- SMBus host controller (MCPX, I/O 0xC000)
#define SMB_STATUS ((USHORT)0xC000)
#define SMB_CONTROL ((USHORT)0xC002)
#define SMB_ADDRESS ((USHORT)0xC004)
#define SMB_DATA ((USHORT)0xC006)
#define SMB_COMMAND ((USHORT)0xC008)
#define SMB_FIFO ((USHORT)0xC009)
#define SMB_STATUS_COLLISION ((UCHAR)0x02)
#define SMB_STATUS_PROTOCOL ((UCHAR)0x04)
#define SMB_STATUS_DONE ((UCHAR)0x10)
#define SMB_STATUS_TIMEOUT ((UCHAR)0x20)
#define STATUS_IO_TIMEOUT_ ((NTSTATUS)0xC00000B5)
#define STATUS_IO_DEVICE_ERROR_ ((NTSTATUS)0xC0000185)
#define SMB_TRY_AGAIN ((NTSTATUS)0x103) // an attempt ended in a collision or protocol error
#if H720_PROBE1
#define STATUS_ACCESS_DENIED_ ((NTSTATUS)0xC0000022)
#endif

// One transaction at a time: threads wait for the lock; callers at DISPATCH_LEVEL and above cannot wait, and go ahead.
static KEVENT SMBusLock;
static bool SMBusLockReady;

// Diagnostics.
volatile ULONG SMBusRaisedWhileBusy; // SMBus calls at DISPATCH_LEVEL+ while a thread held the lock
volatile ULONG SMBusLastBlock;       // (host status << 8) | byte count of the last block transfer

static bool CanWaitOnSMBus(void) {
    if (BugCheckInProgress || KeGetCurrentIrql() >= DISPATCH_LEVEL)
        return false;
#if H720_PROBE1 && H720_WATCHDOG
    if (WdIsInHandoff())
        return false;
#endif
#ifndef XK_HOST_TEST
    ULONG flags;
    __asm__ volatile("pushfl; popl %0" : "=r"(flags));
    if (!(flags & 0x200u))
        return false;
#endif
    return true;
}

static bool AcquireSMBus(void) {
    if (!SMBusLockReady) {
        KeInitializeEvent(&SMBusLock, SynchronizationEvent, TRUE);
        SMBusLockReady = true;
    }
    if (!CanWaitOnSMBus()) {
        if (!SMBusLock.Header.SignalState)
            SMBusRaisedWhileBusy = SMBusRaisedWhileBusy + 1;
        return false;
    }
    WaitForObject(&SMBusLock);
    return true;
}

static void ReleaseSMBus(bool acquired) {
    if (acquired)
        SignalEvent(&SMBusLock);
}

// Transfer size: 1 byte, or with the word flag 2 bytes, or 4 bytes for the 32-bit devices at 0xE0-0xE7 (the 1.6 video encoder; the 5838 kernel's rule,
// spec/stock/20 §1).
static ULONG SMBusSize(UCHAR Address, BOOLEAN WordFlag) {
    return !WordFlag ? 1 : (Address & 0xF8) == 0xE0 ? 4 : 2;
}

// One attempt: SMB_TRY_AGAIN for a collision or protocol error (try again), else the result.
static NTSTATUS SMBusAttempt(UCHAR Address, UCHAR Command, ULONG Size, bool Read, ULONG *Value, UCHAR *Status) {
    outb(SMB_ADDRESS, Read ? (UCHAR)(Address | 1) : (UCHAR)(Address & 0xFE));
    outb(SMB_COMMAND, Command);
    if (!Read && Size == 4) {
        for (int i = 0; i < 4; i++)
            outb(SMB_FIFO, (UCHAR)(*Value >> (8 * i)));
        outb(SMB_DATA, 4);
    } else if (!Read) {
        outw(SMB_DATA, (USHORT)*Value);
    }
    outw(SMB_STATUS, inw(SMB_STATUS)); // clear
    outb(SMB_CONTROL, Size == 4 ? 0x0D : Size == 2 ? 0x0B : 0x0A); // start; block/word/byte (polled)
    UCHAR status = 0;
    for (ULONG us = 0; us < 50000; us += 10) {
        status = inb(SMB_STATUS);
        if (status & (SMB_STATUS_DONE | SMB_STATUS_TIMEOUT | SMB_STATUS_COLLISION | SMB_STATUS_PROTOCOL))
            break;
        KeStallExecutionProcessor(10);
    }
    if (status & SMB_STATUS_DONE) {
        if (Read && Size == 4) {
            SMBusLastBlock = ((ULONG)status << 8) | inb(SMB_DATA);
            if ((inb(SMB_DATA) & 0x3F) != 4)
                return STATUS_IO_DEVICE_ERROR_;
            ULONG v = 0;
            for (int i = 0; i < 4; i++)
                v |= (ULONG)inb(SMB_FIFO) << (8 * i);
            *Value = v;
        } else if (Read) {
            *Value = Size == 2 ? inw(SMB_DATA) : inb(SMB_DATA);
        }
        return STATUS_SUCCESS;
    }
    if (Size == 4)
        SMBusLastBlock = ((ULONG)status << 8) | 0xFFu;
    *Status = status;
    if (!(status & (SMB_STATUS_COLLISION | SMB_STATUS_PROTOCOL)))
        return (status & SMB_STATUS_TIMEOUT) ? STATUS_IO_TIMEOUT_ : STATUS_IO_DEVICE_ERROR_;
    return SMB_TRY_AGAIN;
}

// One byte/word/block transaction, polled. The reference retries collisions/protocol errors up to 20 times, 2 ms apart. A 4-byte transfer uses the block
// protocol: the bytes go through the FIFO (0xC009), low byte first, with the byte count in the data register. Each attempt runs with interrupts disabled:
// callers at DISPATCH_LEVEL and above (DPCs, a title's interrupt routine) cannot take the lock, and one of them preempting a transaction half-way overwrote its
// address, command and data registers (a write could reach the wrong SMC register). An attempt takes well under 1 ms.
static NTSTATUS SMBusTransaction(UCHAR Address, UCHAR Command, ULONG Size, bool Read, ULONG *Value) {
#if H720_PROBE1
    // The probe kernel never writes the EEPROM (SMBus 0xA8, either form of the address byte): the one place every SMBus transfer of this kernel passes, so
    // the exported write, the HAL and the error history all stop here.
    if (!Read && (Address & 0xFE) == 0xA8)
        return STATUS_ACCESS_DENIED_;
#endif
    XK_MARK("mark: SMBus transaction");
    for (int attempt = 0; attempt < 20; attempt++) {
        UCHAR status;
        ULONG flags = save_flags_cli();
        NTSTATUS result = SMBusAttempt(Address, Command, Size, Read, Value, &status); /* cli-bounded: polls SMB_STATUS <=50ms (5000x10us) */
        restore_flags(flags);
        if (result != SMB_TRY_AGAIN) {
            XK_MARK(NT_SUCCESS(result) ? "mark: SMBus done" : "mark: SMBus failed");
            return result;
        }
        XK_MARK("mark: SMBus retry");
        KeStallExecutionProcessor(2000);
    }
    return STATUS_IO_DEVICE_ERROR_;
}

XBAPI NTSTATUS NTAPI HalReadSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN ReadWordValue, PULONG DataValue) {
    KPROF_ENTER(KPROF_SLOT_SMBUS_READ);
    bool acquired = AcquireSMBus();
    ULONG v = 0;
    NTSTATUS status = SMBusTransaction(SlaveAddress, CommandCode, SMBusSize(SlaveAddress, ReadWordValue), true, &v);
    ReleaseSMBus(acquired);
    *DataValue = v;
    KPROF_EXIT(KPROF_SLOT_SMBUS_READ);
    return status;
}

XBAPI NTSTATUS NTAPI HalWriteSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN WriteWordValue, ULONG DataValue) {
    XK_MARK("mark: SMBus write, taking the lock");
    bool acquired = AcquireSMBus();
    ULONG v = DataValue;
    NTSTATUS status = SMBusTransaction(SlaveAddress, CommandCode, SMBusSize(SlaveAddress, WriteWordValue), false, &v);
    ReleaseSMBus(acquired);
    return status;
}

// --- SMC tray state

// Tray state: 0x10 open/closing, 0x40 no media, 0x60 media present (other values read as 0x10).
XBAPI NTSTATUS NTAPI HalReadSMCTrayState(PULONG TrayState, PULONG TrayStateChangeCount) {
    ULONG state = CurrentTrayState, count = TrayStateChanges;
    NTSTATUS status = STATUS_SUCCESS;
    if (state == 0xFFFFFFFFu) {
        ULONG v;
        status = HalReadSMBusValue(SMC_ADDRESS, SMC_TRAY_STATE, FALSE, &v);
        if (NT_SUCCESS(status)) {
            state = v & 0x70u;
            if (state != 0x40 && state != 0x60)
                state = 0x10;
        }
    }
    *TrayState = state;
    if (TrayStateChangeCount)
        *TrayStateChangeCount = count;
    return status;
}

// --- Shutdown notifications (priority-ordered, highest first) and SMC housekeeping

typedef struct _HAL_SHUTDOWN_REGISTRATION HAL_SHUTDOWN_REGISTRATION, *PHAL_SHUTDOWN_REGISTRATION;
typedef void(NTAPI *PHAL_SHUTDOWN_NOTIFICATION)(PHAL_SHUTDOWN_REGISTRATION ShutdownRegistration);
struct _HAL_SHUTDOWN_REGISTRATION {
    PHAL_SHUTDOWN_NOTIFICATION NotificationRoutine;
    LONG Priority;
    LIST_ENTRY ListEntry;
};

static LIST_ENTRY ShutdownList = {&ShutdownList, &ShutdownList};

XBAPI void NTAPI HalRegisterShutdownNotification(PHAL_SHUTDOWN_REGISTRATION ShutdownRegistration, BOOLEAN Register) {
    KIRQL old = KeRaiseIrqlToDpcLevel();
    if (!Register) {
        for (PLIST_ENTRY e = ShutdownList.Flink; e != &ShutdownList; e = e->Flink) {
            if (e == &ShutdownRegistration->ListEntry) {
                RemoveEntryList(e);
                break;
            }
        }
    } else {
        PLIST_ENTRY e = ShutdownList.Flink;
        while (e != &ShutdownList &&
               CONTAINING_RECORD(e, HAL_SHUTDOWN_REGISTRATION, ListEntry)->Priority >= ShutdownRegistration->Priority)
            e = e->Flink;
        InsertTailList(e, &ShutdownRegistration->ListEntry); // in front of the first lower priority
    }
    KfLowerIrql(old);
}

static void RunShutdownNotifications(void) {
    BootStep(STEP_SHUT_CALLBACKS);
    for (;;) {
        KIRQL old = KeRaiseIrqlToDpcLevel();
        PLIST_ENTRY e = IsListEmpty(&ShutdownList) ? NULL : RemoveHeadList(&ShutdownList);
        KfLowerIrql(old);
        if (!e)
            break;
        PHAL_SHUTDOWN_REGISTRATION r = CONTAINING_RECORD(e, HAL_SHUTDOWN_REGISTRATION, ListEntry);
        BootMarkCallback((const char *)r->NotificationRoutine); // the callback's own address names it if it hangs
        ArmShutdownGuard();
        XK_CALL_TITLE_1(r->NotificationRoutine, r);
        DisarmShutdownGuard();
    }
}

XBAPI BOOLEAN NTAPI HalIsResetOrShutdownPending(void) {
    return ShutdownPending != 0;
}

XBAPI void NTAPI HalWriteSMCScratchRegister(ULONG ScratchRegister) {
    SmcScratch = ScratchRegister;
#if H720_PROBE1
    return; // the probe kernel leaves the SMC scratch register as the host kernel set it
#else
    HalWriteSMBusValue(SMC_ADDRESS, SMC_SCRATCH, FALSE, ScratchRegister);
#endif
}

XBAPI void NTAPI HalEnableSecureTrayEject(void) {
    if (BootFlags & 8u) {
        BootFlags &= ~8u;
        for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, 0x19, FALSE, 0)); i++) {
            // Retry until the SMC accepts the write (bounded).
        }
    }
}

// Boot status on the front LED (spec/oxos_internal/03_debug_serial.md §6): an SMC LED sequence (register 0x08: bits 7-4 red, 3-0 green, one bit per quarter of
// the cycle) in custom mode (0x07 = 1).
void SetBootLed(UCHAR Pattern) {
    HalWriteSMBusValue(SMC_ADDRESS, 0x08, FALSE, Pattern);
    HalWriteSMBusValue(SMC_ADDRESS, 0x07, FALSE, 1);
}

static inline volatile ULONG *NvReg(ULONG offset) {
    return (volatile ULONG *)(0xFD000000u + offset);
}

static inline volatile ULONG *NicReg(ULONG offset) {
    return (volatile ULONG *)(0xFEF00000u + offset);
}

// --- Firmware return: quick reboot and reset (spec/stock/12 §2)
// Stop bus masters that could write into memory the restarted kernel hands out again.
void KiQuickRebootQuiesce(void) {
    BootStep(STEP_QUIESCE);
    outb(0x21, 0xFF); // mask both PICs
    outb(0xA1, 0xFF);
    // The IDE bus master is left running, as the reference leaves it (spec/stock/29 §2): the drive finishes the command in flight (at most 128 KB, a few ms)
    // and the restarted kernel sends the disk nothing. Stopping it here cut a transfer short and left the drive holding the rest of a read, which the next
    // boot's IDENTIFY then read as the drive's identity (a launch during a download, 2026-11-25).
    // OHCI host controller resets (USB 0 and 1). A controller leaves its reset in USBSUSPEND, so put it back in USBRESET (HcControl 0), the state a title finds
    // after a cold boot: a title's USB library that finds the controller suspended resumes it with a 20 ms sleep inside XInitDevices, and a title whose other
    // thread asks for its input devices meanwhile initializes them twice (spec/oxos_internal/25 §5).
    static const ULONG OHCI[2] = {0xFED00000u, 0xFED08000u};
    for (ULONG j = 0; j < 2; j++) {
        volatile ULONG *hc = (volatile ULONG *)OHCI[j];
        hc[2] = 1; // HcCommandStatus: HostControllerReset (done within 10 us)
        for (int i = 0; i < 10000 && (hc[2] & 1u); i++) {
            // Wait for the reset to finish (within 10 us; bounded).
        }
        hc[1] = 0; // HcControl: USBRESET, every list off
    }
    // AC'97: both output channels stopped. The codec's cold reset is left alone, as the stock kernel leaves it: asserting it on a codec that had been running
    // froze the codec until the power was removed, about one quick reboot in 13 (spec/oxos_internal/46 §2).
    *(volatile UCHAR *)0xFEC0011Bu = 0;  // PCM out: stopped
    *(volatile UCHAR *)0xFEC0017Bu = 0;  // S/PDIF out: stopped
    *(volatile ULONG *)0xFD000140u = 0;  // NV2A interrupts off
#if H720_BESPOKE && !H720_WATCHDOG
    {
        ULONG enable = *NvReg(0x200);
        if ((enable & 0x1100u) != 0) {
            bool fifoOn = (enable & 0x0100u) != 0, graphOn = (enable & 0x1000u) != 0;
            ULONG start = inl(0x8008), iters = 0;
            while ((fifoOn && *NvReg(0x3244) != *NvReg(0x3240)) || (graphOn && *NvReg(0x400700) != 0)) {
                if (inl(0x8008) - start >= 337500u || ++iters >= 1000000u)
                    break;
            }
            if (fifoOn) {
                *NvReg(0x3220) = 0;
                *NvReg(0x3200) = 0;
                *NvReg(0x3250) = 0;
                *NvReg(0x2500) = 0;
            }
            if (graphOn)
                *NvReg(0x400720) = 0;
            *NvReg(0x200) = enable & ~0x1100u;
            (void)*NvReg(0x200);
            KeStallExecutionProcessor(10);
            *NvReg(0x200) = enable;
            (void)*NvReg(0x200);
            *NvReg(0x100) = 0xFFFFFFFFu;
            if (graphOn)
                *NvReg(0x400100) = 0xFFFFFFFFu;
            if (fifoOn)
                *NvReg(0x2100) = 0xFFFFFFFFu;
            if ((*NvReg(0x200) & 0x1000u) && *NvReg(0x400700) != 0)
                HalReturnToFirmware(4);
        }
    }
#else
    if (!H720Hang.GpuOff) {
        // The GPU's graphics stop (H720 #780: the new title's start-up waits for PGRAPH 0x400700 = 0 for ever when the engine is left busy). The title's threads
        // are stopped, so nobody adds commands. In this order: (a) wait, 100 ms at most, until the command FIFO has run empty (DMA_GET 0x3244 = DMA_PUT 0x3240)
        // and the engine is idle; (b) the FIFO's pusher and puller off, as the error screens do (spec/oxos_internal/29 §3 step 2) and the stock graphics device's
        // teardown (spec/stock/29 §6); (c) the FIFO and graphics engines reset (PMC_ENABLE 0xFD000200 bits 8 and 12 off, then the old value back), as
        // QuiesceBusMasters does at a cold boot (spec/oxos_internal/10 §2 step 7.2), in every case: it is what helps when the engine is stuck and would never
        // drain. Only the scan-out (PCRTC, PRAMDAC) and the overlay stay. A block that is switched off is never touched (reading it can hang).
        H720_HANG_BLOCK *hang = &H720Hang;
        ULONG enable = *NvReg(0x200);
        hang->GpuPmcBefore = enable;
        if ((enable & 0x1100u) != 0) {
            bool fifoOn = (enable & 0x0100u) != 0, graphOn = (enable & 0x1000u) != 0;
            if (graphOn)
                hang->GpuStBefore = *NvReg(0x400700);
            ULONG start = inl(0x8008), waited = 0, iters = 0; // the ACPI PM timer, 3.375 MHz: 337500 ticks = 100 ms
            while ((fifoOn && *NvReg(0x3244) != *NvReg(0x3240)) || (graphOn && *NvReg(0x400700) != 0)) {
                waited = inl(0x8008) - start;
                if (waited >= 337500u || ++iters >= 1000000u)
                    break;
            }
            hang->GpuWaitTicks = waited;
            hang->GpuWaitOut = waited >= 337500u ? 1 : 0;
            if (hang->GpuWaitOut && hang->GpuOuts < 255)
                hang->GpuOuts++;
            if (fifoOn) {
                hang->GpuDmaGet = *NvReg(0x3244);
                hang->GpuDmaPut = *NvReg(0x3240);
            }
            hang->GpuIntr[0] = *NvReg(0x100);
            hang->GpuIntr[1] = graphOn ? *NvReg(0x400100) : 0;
            hang->GpuIntr[2] = fifoOn ? *NvReg(0x2100) : 0;
            if (fifoOn) {
                *NvReg(0x3220) = 0; // the push buffer fetch (the pusher) off
                *NvReg(0x3200) = 0; // CACHE1 access off
                *NvReg(0x3250) = 0; // the puller off
                *NvReg(0x2500) = 0; // no channel switches
            }
            if (graphOn)
                *NvReg(0x400720) = 0; // the graphics engine's FIFO off
            *NvReg(0x200) = enable & ~0x1100u;
            (void)*NvReg(0x200);
            KeStallExecutionProcessor(10); // hold PFIFO/PGRAPH reset cleanly (matching NIC reset below)
            *NvReg(0x200) = enable;
            (void)*NvReg(0x200);
            *NvReg(0x100) = 0xFFFFFFFFu;
            if (graphOn)
                *NvReg(0x400100) = 0xFFFFFFFFu;
            if (fifoOn)
                *NvReg(0x2100) = 0xFFFFFFFFu;
            hang->GpuRuns++;
            hang->GpuPmcAfter = *NvReg(0x200);
            if (hang->GpuPmcAfter & 0x1000u) {
                hang->GpuStAfter = *NvReg(0x400700);
                if (hang->GpuStAfter != 0) {
#if H720_PROBE1 && H720_WATCHDOG
                    WdNoteColdReset('G', hang->GpuStAfter, hang->GpuIntr[1]);
                    HalReturnToFirmware(4); // #1053: escalate wedged PGRAPH
#else
                    HalReturnToFirmware(4); // PGRAPH still wedged after PMC_ENABLE reset: escalate to cold reset
#endif
                }
            }
        } else {
            hang->GpuPmcAfter = *NvReg(0x200);
        }
        BootStep(STEP_QUIESCE_GPU);
    }
#endif
    // NIC (spec/oxos_internal/25 §7): transmitter and receiver off, then the descriptor engine reset and the card left as the 2BL leaves it at a cold boot
    // (shared/network/network_card.h ResetCard). A receiver left on writes every frame the network sends into the receive buffers of the title that just ended,
    // memory the next title is given. The engine's place in each ring survives a title driver's own reset (TxRxControl 0x10 alone): the next title starts
    // its ring at entry 0 while the card fills entry N, and its network never sees a frame (2026-11-28, spec 25 §7.1).
    *NicReg(0x084) = 0; // NvTxControl
    *NicReg(0x094) = 0; // NvRxControl
    for (int i = 0; i < 100000 && (*NicReg(0x098) & 1u); i++) {
        // Wait for a frame being received to finish (NvRxStatus busy; bounded).
    }
    *NicReg(0x144) = 0x14; // NvTxRxControl: reset, with bit 2 (the ring positions go back to entry 0 only with it)
    (void)*NicReg(0x144);
    KeStallExecutionProcessor(10);
    *NicReg(0x144) = 0x04;
    *NicReg(0x104) = 0;     // NvRxRing
    *NicReg(0x100) = 0;     // NvTxRing
    *NicReg(0x188) = 0;     // NvAdapterControl
    *NicReg(0x004) = 0;     // NvIrqMask
    *NicReg(0x000) = 0x1FF; // NvIrqStatus: every pending cause acknowledged
    BootStep(STEP_QUIESCE_DONE);
}

// A power cycle through the SMC (register 0x02 = 0x40, the SMC's power-cycle command, xboxdevwiki "PIC"), so the next boot is a cold one: the in-game
// reset's reboot (spec/oxos_internal/22 §6), now the kernel's last resort and oxos_console_reset(OXOS_RESET_COLD). A reset (0x02 = 1, then port 0xCF9) while a
// title is using the GPU left most of the X-codes' GPU and memory set-up undone at the next boot (spec/oxos_internal/22 §5). The SMBus is polled, so this works
// at any IRQL. If the SMC does not cut the power within two seconds, the reference reset follows.
void PowerCycle(void) {
    HDDFSPublishAll(1000); // a title's growing files keep their tail (#790); bounded: the sweeper does the work, this waits at most 1 s
    SettleDisk(true);      // the drive's write cache is lost with the power
    for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, 0x02, FALSE, 0x40)); i++) {
        // Retry until the SMC accepts the power cycle (up to five tries).
    }
    for (ULONG ms = 0; ms < 2000; ms++)
        KeStallExecutionProcessor(1000);
    HalReturnToFirmware(1);
}

// oxos_console_reset (spec/oxos_internal/34 §7.3): 1 powers the console off and on (PowerCycle), 2 resets it through the SMC. Returns only on failure.
NTSTATUS ResetConsole(ULONG Kind) {
    if (Kind != 1 && Kind != 2)
        return (NTSTATUS)0xC000000D; // STATUS_INVALID_PARAMETER
    if (InterlockedExchange(&ConsoleStopping, 1))
        return (NTSTATUS)0x80000011; // STATUS_DEVICE_BUSY
    XK_SERIAL("reset: an extension asks for a %s\n", Kind == 1 ? "power cycle" : "reset");
    if (Kind == 1)
        PowerCycle();
    HalReturnToFirmware(1);
    return (NTSTATUS)0xC0000001; // STATUS_UNSUCCESSFUL: not reached
}

// Routine 2 (quick reboot) runs the shutdown notifications and re-enters the kernel; every other routine resets at once: 4 (fatal error) first leaves scratch 2
// for the next boot (spec/stock/12 §2).
XK_PERSIST volatile ULONG H720FwLast[2];

XBAPI void NTAPI HalReturnToFirmware(ULONG Routine) {
    H720FwLast[0] = Routine;
    H720FwLast[1] = (ULONG)__builtin_return_address(0);
    XK_SERIAL("firmware: HalReturnToFirmware(%lu) from %p\n", Routine, __builtin_return_address(0));
#if H720_PROBE1 && H720_WATCHDOG
    if (Routine != 2) {
        ULONG caller = (ULONG)__builtin_return_address(0);
        if (!WdIsInHandoff())
            WdNoteColdReset('F', Routine, caller);
        if (WdIsArmed() && !WdIsInHandoff()) {
            ULONG esp;
            __asm__ volatile("mov %%esp, %0" : "=r"(esp));
            WdHandoff(WD_CAUSE_FW_RET, Routine, caller, esp, 0, 0);
        }
    }
#endif
    if (Routine != 2) {
        if (Routine == 1) // not a fatal error (4): the scheduler and the file system are not trusted then
            HDDFSPublishAll(1000); // growing files whose size waits for its publish (#790): the sweeper publishes, this waits at most 1 s
        SettleDisk(true); // a write in flight finishes, the drive's cache is flushed (only if something was written)
#if !H720_PROBE1
        if (Routine == 4)
            HalWriteSMBusValue(SMC_ADDRESS, SMC_SCRATCH, FALSE, 2);
#endif
        // OXOS: the SMC's reset alone, and port 0xCF9 only if the SMC has not reset the console within two seconds. The reference writes 0xCF9 right after the
        // SMC request: the chipset then restarts and runs the X-codes at once, and the SMC's reset, which arrives later over the SMBus, can undo their GPU and
        // memory set-up (1 warm reboot in 10 on the 1.4 test console: every X-code setting at its power-on value, the next boot stopped; spec/oxos_internal/22
        // §7). The SMBus is polled, so the request works at any IRQL.
        for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_RESET, FALSE, 1)); i++) {
            // Retry until the SMC accepts the reset (up to five tries).
        }
        for (ULONG ms = 0; ms < 2000; ms++)
            KeStallExecutionProcessor(1000);
        outb(0xCF9, 0x0E); // full reset through the reset control register
        for (;;) {
            // Wait for the reset to take the console down.
        }
    }
#if H720_PROBE1 && H720_WATCHDOG
    // Intentional quick reboot (Save Transfer RESTART TO APPLY, xbx relaunch, or L4 rl_kexec):
    // disarm H7HB so shutdown notifications cannot trip the hang timer; when no L4 packet is pending
    // (H720H7Rb[3] bit 1 == 0), clear fault state so the next boot never shows a false crash banner.
    H720WdHb.flags = (wd_u8)(H720WdHb.flags & ~WD_HB_F_ARMED);
    if (!WdIsInHandoff() && (H720H7Rb[0] != WD_RB_MAGIC || !(H720H7Rb[3] & 2u))) {
        wd_rb_mark_healthy(&H720WdRb);
        H720H7Rb[0] = 0u;
        __asm__ volatile("" ::: "memory");
        H720H7Rb[1] = 0u;
        H720H7Rb[2] = 0u;
        H720H7Rb[3] = 1u;
        __asm__ volatile("" ::: "memory");
        H720H7Rb[0] = WD_RB_MAGIC;
    }
#endif
    BootMarksResume();
    BootStep(STEP_SHUT_BEGIN);
    BootStep(STEP_SHUT_EXT);
    SuspendTitleThreadsForShutdown();
    BootStep(STEP_SHUT_SUSPENDED);
    HDDFSPublishAll(1000); // the title's threads are stopped (outside the lock: it is held in a critical region): its open files keep what they wrote
    RunShutdownNotifications();
    SettleDisk(false); // the restarted kernel hands the title's buffers out again: a write still reading them must be over first
    BootStep(STEP_SHUT_DONE);
    KiQuickReboot();
}

// --- SMC events (spec/stock/12 §4). The SMC raises EXTSMI# (ACPI GPE0 bit 1) on the SCI, IRQ 12. The reference runs an
// asynchronous SMBus state machine; ours runs the same register writes in a DPC (SmcDpcRoutine).

#define SMC_AV_PACK ((UCHAR)0x04)
#define SMC_SHUTDOWN_NOTICE ((UCHAR)0x0B)
#define SMC_TRAY_EJECT ((UCHAR)0x0C)
#define SMC_OS_RESPONSE ((UCHAR)0x0D)
#define SMC_INTERRUPT_REASON ((UCHAR)0x11)
#define SMC_RESET_ON_EJECT ((UCHAR)0x19)

volatile ULONG SmcEventCount, SmcLastReason, SciCount; // diagnostics (boot tests)
// These two survive quick reboots, as in the reference (its STICKY section, 0x8003AFEC and 0x8003AFE8): a title started from the dashboard still knows the
// cold-boot AV pack (re-plugging the same cable must not reset) and counts as a running title for eject and tray events even before its image is loaded.
XK_PERSIST static ULONG BootAvPack = 7;            // AV pack at cold boot (7 = none)
XK_PERSIST static volatile BOOLEAN SmcEventsArmed; // set once the first image is loaded; never cleared

// An eject handled before the first image is loaded: a title launch is refused.
static volatile BOOLEAN EjectBeforeLaunch;

// The SMC DPC, queued by the SCI interrupt for SMC events, or with a shutdown or reset write (register, value) to make.
static volatile UCHAR RequestRegister, RequestValue;
static KDPC SmcDpc;
static KTIMER SmcRetryTimer; // the SMBus was in use when the DPC ran
static KINTERRUPT SciInterrupt;

static void WriteSmc(UCHAR Register, ULONG Value) {
    for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, Register, FALSE, Value)); i++) {
        // Retry until the SMC accepts the write (bounded).
    }
}

// Cold boot only (start-up's !quick call): boot-only code, freed before the first title (spec/oxos_internal/18 §2).
#pragma code_seg(".xkb")

// Cold boot (the reference's 0x80054f2d): AV pack, events pending from before the kernel, the scratch register. HandedOver: a kernel from disk
// (spec/oxos_internal/54 §4), whose BootFlags came with the hand-over record: the flashed kernel already took the SMC's events and scratch bits, opened the
// tray for an eject-button power-on and wrote the scratch register.
void InitSmcColdBoot(bool HandedOver) {
    ULONG v;
#if H720_PROBE1
    // Start immediately at the 40% minimum floor (SMC duty 20/50, manual mode 1) until the 2 s ThermalDpc curve takes over.
    for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_FAN_SPEED, FALSE, 20)); i++) {
    }
    for (int i = 0; i < 5 && !NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_FAN_MODE, FALSE, 1)); i++) {
    }
#endif
    if (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_AV_PACK, FALSE, &v)))
        BootAvPack = v & 7u;
    if (HandedOver) {
        if (BootFlags & 0x40u)
            CurrentTrayState = 0x20;
        return;
    }
    bool eject = false;
    if (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_INTERRUPT_REASON, FALSE, &v))) {
        eject = (v & 0x20u) != 0;
        if (v & 0x24u)
            HalWriteSMBusValue(SMC_ADDRESS, SMC_OS_RESPONSE, FALSE, 4);
    }
    ULONG scratch = 0;
    if (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_SCRATCH, FALSE, &scratch)) && (scratch & 1u))
        eject = true;
    HalWriteSMCScratchRegister(4);
    if (scratch & 4u)
        BootFlags |= 0x10u;
    if (scratch & 2u)
        BootFlags |= 0x20u; // the previous boot ended in a fatal error
    if (scratch & 8u)
        BootFlags |= 0x80u;
    if (eject) {
        BootFlags |= 0x48u;
        HalWriteSMBusValue(SMC_ADDRESS, SMC_RESET_ON_EJECT, FALSE, 1);
        HalWriteSMBusValue(SMC_ADDRESS, SMC_TRAY_EJECT, FALSE, 0); // open the tray
        CurrentTrayState = 0x20;
    }
}

#pragma code_seg()

// Final step of every SMC-driven shutdown or reset (the reference's 0x80014867 chain).
// #790: this runs in the SMC's DPC, where no thread (the sweeper) can run, so a growing file's pending size is not published here: a power-off by the power
// button or the eject reset loses the tail the entries do not name, at most GrowMs (2 s) plus the sweeper's 500 ms of writing. No damage (hddfs.h, growing files).
XK_NORETURN static void SmcShutdown(UCHAR Register, UCHAR Value) {
    ShutdownPending = 1;
    HalWriteSMBusValue(SMC_ADDRESS, SMC_SHUTDOWN_NOTICE, FALSE, 1);
    outb(0x80D3, 5);
    if ((Register == SMC_OS_RESPONSE && Value == 1) || (Register == SMC_RESET && Value == 0x80)) {
        // Powering off: flush the disk cache and spin it down first, then give it 125 ms.
        SettleDisk(false); // a write in flight finishes first (the flush below would be ignored while the drive is busy)
        outb(0x1F6, 0xA0);
        outb(0x1F7, 0xE7); // FLUSH CACHE
        for (ULONG i = 0; i < 1000000 && (inb(0x3F6) & 0x80u); i++)
            KeStallExecutionProcessor(1);
        outb(0x1F7, 0xE0); // STANDBY IMMEDIATE
        KeStallExecutionProcessor(125000);
    }
    WriteSmc(Register, Value);
    for (;;)
        __asm__ volatile("sti; hlt");
}

static void RequestSmc(UCHAR Register, UCHAR Value) {
    ShutdownPending = 1;
    RequestRegister = Register;
    RequestValue = Value;
    KeInsertQueueDpc(&SmcDpc, NULL, NULL);
}

XBAPI void NTAPI HalInitiateShutdown(void) {
    RequestSmc(SMC_RESET, 0x80); // power off
}

void HandleSmcEvents(ULONG reason) {
    bool manufacturing = (ConsoleGameRegion & 0x80000000u) != 0;
    if (reason & 0x01u) { // power button
#if H720_PROBE1 && H720_WATCHDOG
        WdNoteColdReset('P', reason, 0);
#endif
        WriteSmc(SMC_OS_RESPONSE, 2);
        SmcShutdown(SMC_OS_RESPONSE, 1);
    }
    if ((reason & 0x10u) && !manufacturing) // AV pack removed: outputs off
        SmcSetOutputs(false);
    if ((reason & 0x08u) && !manufacturing) { // AV pack inserted: a different kind needs a reset
        ULONG v;
        if (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_AV_PACK, FALSE, &v)) && (v & 7u) != 7u) {
            if ((v & 7u) != BootAvPack) {
#if H720_PROBE1 && H720_WATCHDOG
                WdNoteColdReset('S', reason, BootAvPack | ((v & 7u) << 8));
                if (WdIsArmed() && !WdIsInHandoff())
                    WdHandoff(WD_CAUSE_SMC, reason, (ULONG)__builtin_return_address(0), 0, BootAvPack, v & 7u);
#else
                SmcShutdown(SMC_RESET, 1);
#endif
            }
            SmcSetOutputs(true);
        }
    }
    if (reason & 0x20u) { // eject button
        TrayStateChanges = TrayStateChanges + 1;
        CurrentTrayState = 0x20;
        WriteSmc(SMC_OS_RESPONSE, 4);
        if (!(BootFlags & 8u)) {
            if (SmcEventsArmed) { // a title is running: reboot, and open the tray during the next boot
#if H720_PROBE1 && H720_WATCHDOG
                WdNoteColdReset('S', reason, SmcEventCount);
                if (WdIsArmed() && !WdIsInHandoff())
                    WdHandoff(WD_CAUSE_SMC, reason, (ULONG)__builtin_return_address(0), 0, BootAvPack, SmcEventCount);
#else
                HalWriteSMCScratchRegister(SmcScratch | 1u);
                SmcShutdown(SMC_RESET, 1);
#endif
            }
            BootFlags |= 0x48u;
            EjectBeforeLaunch = TRUE;
            WriteSmc(SMC_RESET_ON_EJECT, 1);
        }
        WriteSmc(SMC_TRAY_EJECT, 0);
    }
    if (reason & 0x04u) { // tray closed (new media)
        CurrentTrayState = 0xFFFFFFFFu;
        TrayStateChanges = TrayStateChanges + 1;
        TitleDiscAuthenticated = 0;
        DiscTitleId = 0;
        if (!(BootFlags & 8u) && SmcEventsArmed) {
#if H720_PROBE1 && H720_WATCHDOG
            WdNoteColdReset('S', reason, SmcEventCount);
            if (WdIsArmed() && !WdIsInHandoff())
                WdHandoff(WD_CAUSE_SMC, reason, (ULONG)__builtin_return_address(0), 0, BootAvPack, SmcEventCount);
#else
            SmcShutdown(SMC_OS_RESPONSE, 8);
#endif
        }
        WriteSmc(SMC_OS_RESPONSE, 4);
        if (!(BootFlags & 8u)) {
            BootFlags |= 8u;
            EjectBeforeLaunch = TRUE;
            WriteSmc(SMC_RESET_ON_EJECT, 1);
        }
    }
    if (reason & 0x40u) { // tray opening
        TrayStateChanges = TrayStateChanges + 1;
        CurrentTrayState = 0;
    }
    if (reason & 0x02u) { // tray state changed: read it from the SMC again
        TrayStateChanges = TrayStateChanges + 1;
        CurrentTrayState = 0xFFFFFFFFu;
    }
}

// SMC events and shutdown requests run in a DPC, as the reference's (no thread: its stack would cost the title 3 pages, spec/stock/09 §7). The SMBus is polled,
// so it works at DISPATCH_LEVEL; when a passive-level caller is in the middle of a transaction (its lock is taken), the DPC tries again 1 ms later.
static void NTAPI SmcDpcRoutine(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2) {
    (void)Dpc;
    (void)DeferredContext;
    (void)SystemArgument1;
    (void)SystemArgument2;
    AcquireSMBus(); // initialises the lock on first use; no wait at DISPATCH_LEVEL
    if (!SMBusLock.Header.SignalState) {
        LARGE_INTEGER due;
        due.QuadPart = -10000;
        KeSetTimer(&SmcRetryTimer, due, &SmcDpc);
        return;
    }
    KeResetEvent(&SMBusLock);
    if (RequestRegister)
        SmcShutdown(RequestRegister, RequestValue);
    ULONG reason;
    if (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_INTERRUPT_REASON, FALSE, &reason))) {
        SmcLastReason = reason;
        SmcEventCount = SmcEventCount + 1;
        XK_SERIAL("smc: event %#lx\n", reason);
        HandleSmcEvents(reason);
    }
    SignalEvent(&SMBusLock);
}

#if H720_PROBE1
// DISPATCH_LEVEL timer DPC: only wakes the low-priority PASSIVE_LEVEL ThermalWorkerThread (< 1 us instead of 2+ ms SMBus spin).
static void NTAPI ThermalDpcRoutine(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2) {
    KPROF_ENTER(KPROF_SLOT_THERMAL_DPC);
    (void)Dpc;
    (void)DeferredContext;
    (void)SystemArgument1;
    (void)SystemArgument2;
    if (!ShutdownPending && !ConsoleStopping)
        SignalEvent(&ThermalWakeEvent);
    KPROF_EXIT(KPROF_SLOT_THERMAL_DPC);
}

// Low-priority PASSIVE_LEVEL thermal polling worker (priority 1: yields to title threads, acquires SMBusLock cleanly per transaction).
static void NTAPI ThermalWorkerThread(PVOID Context) {
    (void)Context;
    for (;;) {
        WaitForObject(&ThermalWakeEvent);
        if (ShutdownPending || ConsoleStopping)
            continue;
        H720_THERMAL_BLOCK *b = &H720Thermal;
        ULONG cpu = 0, board = 0, fan = 0;
        bool useAdm = (b->Flags & 8u) != 0;
        UCHAR tAddr = useAdm ? ADM1032_ADDRESS : SMC_ADDRESS;
        UCHAR rCpu = useAdm ? ADM1032_CPU_TEMP : SMC_CPU_TEMP;
        UCHAR rBoard = useAdm ? ADM1032_BOARD_TEMP : SMC_BOARD_TEMP;
        bool ok = NT_SUCCESS(HalReadSMBusValue(tAddr, rCpu, FALSE, &cpu)) &&
                  NT_SUCCESS(HalReadSMBusValue(tAddr, rBoard, FALSE, &board));
        if (ShutdownPending || ConsoleStopping)
            continue;
        bool fanOk = NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_FAN_READBACK, FALSE, &fan));
        if (ok && cpu >= 10 && cpu <= 115 && board >= 10 && board <= 100) {
            b->CpuC = (UCHAR)cpu;
            b->BoardC = (UCHAR)board;
            b->ConsecErrs = 0;
            b->Flags |= 1u;
            if (b->CpuC > b->PeakCpuC)
                b->PeakCpuC = b->CpuC;
            if (b->BoardC > b->PeakBoardC)
                b->PeakBoardC = b->BoardC;
        } else {
            b->SmbErrors++;
            if (b->ConsecErrs < 255)
                b->ConsecErrs++;
        }
        if (fanOk && fan <= 50)
            b->FanRead = (UCHAR)fan;
        bool periodic = ThermalPeriodicCnt == 0;
        ThermalPeriodicCnt = (UCHAR)(periodic ? 14 : ThermalPeriodicCnt - 1);
        // Poll ATA SMART temp every 30 s (15 ticks) plus first tick (or retry after busy_skip), while not unsupported or disabled by errors.
        if (!ShutdownPending && !ConsoleStopping && b->SmartState != 2 && b->SmartState != 3 &&
            (b->Samples == 0 || b->SmartState == 4 || periodic)) {
            UCHAR hdd = 0;
            UCHAR st = ReadSmartTempIfIdle(&hdd);
            if (st == 1) {
                b->SmartState = 1;
                b->HddC = hdd;
                b->SmartSamples++;
                b->Flags |= 2u;
                if (hdd > b->PeakHddC)
                    b->PeakHddC = hdd;
            } else if (st == 3) {
                b->SmartFails++;
                b->SmartState = b->SmartFails >= 2 ? 3 : 0; // retry once, then fail-closed for rest of boot
            } else {
                b->SmartState = st; // 2 = unsupported, 4 = busy_skip (retries next 2 s tick)
            }
        }
        if (ShutdownPending || ConsoleStopping)
            continue;
        if (b->Mode == 0) {
            if (!ThermalAutoSent) {
                if (NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_FAN_MODE, FALSE, 0)))
                    ThermalAutoSent = 1;
            }
        } else {
            ThermalAutoSent = 0;
            UCHAR duty = ThermalComputeDuty(b, b->CpuC, b->BoardC, b->HddC);
            b->FanCmd = duty;
            if (duty > b->PeakFanCmd)
                b->PeakFanCmd = duty;
            if (duty != ThermalLastWritten || periodic) {
                if (NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_FAN_SPEED, FALSE, duty)) &&
                    NT_SUCCESS(HalWriteSMBusValue(SMC_ADDRESS, SMC_FAN_MODE, FALSE, 1)))
                    ThermalLastWritten = duty;
            }
        }
        b->Samples++;
    }
}

#pragma code_seg(".xkb")
static __attribute__((noinline)) void InitThermalCold(void) {
    H720_THERMAL_BLOCK *b = &H720Thermal;
    if (b->Magic != H720_THERMAL_MAGIC || b->Size != sizeof(*b)) {
        memset(b, 0, sizeof(*b));
        b->Magic = H720_THERMAL_MAGIC;
        b->Size = sizeof(*b);
        b->TargetCpuC = 60;
        b->TargetBoardC = 55;
        b->TargetHddC = 50;
        b->FloorDuty = 20; // 40%
        b->Mode = 1;
    }
    // Probe ADM1032 (0x98, rev 1.0-1.5) once at cold boot for independent CPU (0x01) vs board (0x00) sensors; fall back to SMC 0x20 on rev 1.6.
    ULONG pCpu = 0, pBoard = 0;
    if (NT_SUCCESS(HalReadSMBusValue(ADM1032_ADDRESS, ADM1032_CPU_TEMP, FALSE, &pCpu)) &&
        NT_SUCCESS(HalReadSMBusValue(ADM1032_ADDRESS, ADM1032_BOARD_TEMP, FALSE, &pBoard)) && pCpu >= 10 && pCpu <= 115 && pBoard >= 10 && pBoard <= 100) {
        b->Flags |= 8u;
    } else {
        b->Flags &= ~8u;
    }
}
#pragma code_seg()
#endif

// SCI: the PM timer overflow (folded into the performance counter) and the SMC's GPE.
static BOOLEAN NTAPI SciService(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    (void)Interrupt;
    (void)ServiceContext;
    BOOLEAN handled = FALSE;
    SciCount = SciCount + 1;
    if (inw(0x8000) & 1u) {
        outw(0x8000, 1);
        PerfCounterOverflow();
        handled = TRUE;
    }
    if (inw(0x8020) & 2u) {
        outw(0x8020, 2);
        KeInsertQueueDpc(&SmcDpc, NULL, NULL);
        handled = TRUE;
    }
    return handled;
}

void StartSmcEvents(void) {
    KeInitializeDpc(&SmcDpc, SmcDpcRoutine, NULL);
    KeInitializeTimerEx(&SmcRetryTimer, NotificationTimer);
    KIRQL irql;
    ULONG vector = HalGetInterruptVector(12, &irql);
    KeInitializeInterrupt(&SciInterrupt, SciService, NULL, vector, irql, LevelSensitive, TRUE);
    KeConnectInterrupt(&SciInterrupt);
#if H720_PROBE1
    if (!KiQuickRebootFlag)
        InitThermalCold();
    ThermalLastWritten = 0;
    ThermalAutoSent = 0;
    ThermalPeriodicCnt = 0;
    KeInitializeEvent(&ThermalWakeEvent, SynchronizationEvent, FALSE);
    KeInitializeDpc(&ThermalDpc, ThermalDpcRoutine, NULL);
    KeInitializeTimerEx(&ThermalTimer, NotificationTimer);
    if (CreateSystemThread(ThermalWorkerThread, NULL, 0, 1) != NULL) {
        LARGE_INTEGER due;
        due.QuadPart = -20000000LL; // 2 s periodic thermal control
        KeSetTimerEx(&ThermalTimer, due, 2000, &ThermalDpc);
    }
#endif
}

// The XBE loader, after the image is in memory (the reference's 0x80014cc9): from now on an eject resets. The dashboard turns the SMC's own reset-on-eject off
// on cold boot. Returns TRUE when an eject was handled before this launch (a disc title must then not start).
BOOLEAN ArmSmcEvents(BOOLEAN Dashboard) {
    SmcEventsArmed = TRUE;
    if (!KiQuickRebootFlag && Dashboard && !(BootFlags & 8u)) {
        BootFlags |= 8u;
        HalWriteSMBusValue(SMC_ADDRESS, SMC_RESET_ON_EJECT, FALSE, 1);
    }
    return EjectBeforeLaunch;
}
