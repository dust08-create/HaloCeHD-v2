// SPDX-License-Identifier: GPL-2.0-only
// The first OHCI controller, driven by polling for the boot's controller read (spec/oxos_internal/32 §3): its registers (OpenHCI 1.0a), the root hub's ports,
// and the endpoint and transfer descriptors the controller follows, all in one uncached page. Control transfers wait for their end; interrupt-IN pipes are read
// without waiting. Boot-only.
#include <hardware/usb/usb.h>
#include <core/core.h>
#include <memory/memory.h>
#include <runtime/runtime.h>
#include <diagnostics/diagnostics.h>

#if !H720_BESPOKE
#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

// OHCI registers (32-bit words; the controller at the address the kernel's PCI set-up gives USB 0).
#define OHCI_BASE 0xFED00000U
#define HC_REVISION 0x00U
#define HC_CONTROL 0x04U
#define HC_COMMAND_STATUS 0x08U
#define HC_INTERRUPT_STATUS 0x0CU
#define HC_INTERRUPT_DISABLE 0x14U
#define HC_HCCA 0x18U
#define HC_CONTROL_HEAD_ED 0x20U
#define HC_BULK_HEAD_ED 0x28U
#define HC_FM_INTERVAL 0x34U
#define HC_PERIODIC_START 0x40U
#define HC_LS_THRESHOLD 0x44U
#define HC_RH_DESCRIPTOR_A 0x48U
#define HC_RH_STATUS 0x50U
#define HC_RH_PORT_STATUS 0x54U
// HcControl: control-bulk ratio 4:1, the periodic and control lists on, the controller running (USBOPERATIONAL).
#define HC_CONTROL_RUN (0x03U | 0x04U | 0x10U | 0x80U)
#define HC_RESET 0x01U
#define HC_CONTROL_LIST_FILLED 0x02U // HcCommandStatus
#define RH_SET_GLOBAL_POWER 0x10000U // HcRhStatus
// HcRhPortStatus: the state bits, and what a write does.
#define PORT_CONNECTED 0x1U
#define PORT_ENABLED 0x2U
#define PORT_LOW_SPEED 0x200U
#define PORT_RESET_DONE 0x100000U
#define PORT_SET_RESET 0x10U
#define PORT_SET_POWER 0x100U
#define PORT_CLEAR_CHANGES 0x1F0000U

// An endpoint descriptor (ED) and a general transfer descriptor (TD): 16 bytes each, 16-byte aligned.
typedef struct _OHCI_ED {
    ULONG Info;  // function address, endpoint, direction, speed, skip, maximum packet size
    ULONG TailP; // the TD after the last one queued (never processed)
    ULONG HeadP; // the next TD; bit 0 halted, bit 1 the data toggle carried between TDs
    ULONG NextED;
} OHCI_ED;

typedef struct _OHCI_TD {
    ULONG Info;   // rounding, direction, delay interrupt, data toggle, error count, condition code
    ULONG Cbp;    // the next byte to move (0 once all moved)
    ULONG NextTD;
    ULONG Be;     // the buffer's last byte
} OHCI_TD;
XK_STATIC_ASSERT(sizeof(OHCI_ED) == 16 && sizeof(OHCI_TD) == 16, "OHCI_ED and OHCI_TD are 16 bytes");

#define ED_IN (2U << 11)
#define ED_LOW_SPEED (1U << 13)
#define ED_SKIP (1U << 14)
#define ED_HALTED 1U
// TD Info: buffer rounding (a short packet ends the TD without an error), the direction (SETUP / OUT / IN), no interrupt, the data toggle (from the TD: DATA0,
// DATA1; or 0: carried in the ED), condition code "not accessed".
#define TD_ROUNDING (1U << 18)
#define TD_SETUP (0U << 19)
#define TD_OUT (1U << 19)
#define TD_IN (2U << 19)
#define TD_NO_INTERRUPT (7U << 21)
#define TD_DATA0 (2U << 24)
#define TD_DATA1 (3U << 24)
#define TD_NOT_ACCESSED (0xFU << 28)

// The page: the HCCA (its 32 interrupt-table entries first), the EDs, the TDs and the buffers.
typedef struct _USB_HOST_PAGE {
    ULONG InterruptTable[32];
    UCHAR HccaRest[256 - 128];
    OHCI_ED Control;
    OHCI_ED Pipes[USB_HOST_PIPES];
    UCHAR Pad0[256 - 16 * (1 + USB_HOST_PIPES)];
    OHCI_TD ControlTds[4];             // SETUP, data, status, and the tail
    OHCI_TD PipeTds[USB_HOST_PIPES][2]; // the one queued, and the tail
    UCHAR Setup[8];
    UCHAR Pad1[8];
    UCHAR ControlData[256];
    UCHAR PipeData[USB_HOST_PIPES][2][64];
} USB_HOST_PAGE;
XK_STATIC_ASSERT(sizeof(USB_HOST_PAGE) <= PAGE_SIZE, "one page: no buffer crosses a page boundary");

static USB_HOST_PAGE *HostPage;               // null while the controller is stopped
static ULONG RootPortCount;                   // the root hub's ports
static ULONG PipeQueuedTd[USB_HOST_PIPES];    // per pipe: which of its two TDs is queued (the other is the tail)
static USHORT PipePacketSize[USB_HOST_PIPES]; // per pipe: its packet size (0: not open)

static inline volatile ULONG *Register(ULONG Offset) {
    return (volatile ULONG *)(OHCI_BASE + Offset);
}

static ULONG PhysicalAddress(const void *p) {
    return MmGetPhysicalAddress((PVOID)p);
}

static void SleepMs(ULONG Ms) {
    SleepMilliseconds(Ms);
}

// --- The controller and its root hub

bool UsbStart(void) {
    if ((*Register(HC_REVISION) & 0xFFu) != 0x10u) // OHCI 1.0
        return false;
    HostPage = (USB_HOST_PAGE *)MmAllocateContiguousMemoryEx(PAGE_SIZE, 0, 0x3FFFFFFu, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!HostPage)
        return false;
    memset(HostPage, 0, PAGE_SIZE);
    for (ULONG i = 0; i < USB_HOST_PIPES; i++)
        PipePacketSize[i] = 0;
    ULONG interval = *Register(HC_FM_INTERVAL) & 0x3FFFu;
    if (!interval)
        interval = 0x2EDFu; // 12000 bit times, less one: a 1 ms frame
    *Register(HC_COMMAND_STATUS) = HC_RESET;
    for (ULONG us = 0; us < 1000 && (*Register(HC_COMMAND_STATUS) & HC_RESET); us += 10)
        KeStallExecutionProcessor(10);
    // In USBSUSPEND after the reset: running again within 2 ms, as the specification asks.
    *Register(HC_HCCA) = PhysicalAddress(HostPage);
    HostPage->Control.Info = ED_SKIP;
    *Register(HC_CONTROL_HEAD_ED) = PhysicalAddress(&HostPage->Control);
    *Register(HC_BULK_HEAD_ED) = 0;
    *Register(HC_INTERRUPT_DISABLE) = 0xC000007Fu; // polled: no interrupts
    *Register(HC_INTERRUPT_STATUS) = 0x7Fu;
    ULONG largest = (interval - 210) * 6 / 7; // the largest packet a frame takes, as the specification computes it
    *Register(HC_FM_INTERVAL) = ((*Register(HC_FM_INTERVAL) & 0x80000000u) ^ 0x80000000u) | (largest << 16) | interval;
    *Register(HC_PERIODIC_START) = interval * 9 / 10;
    *Register(HC_LS_THRESHOLD) = 0x628u;
    *Register(HC_CONTROL) = HC_CONTROL_RUN;
    RootPortCount = *Register(HC_RH_DESCRIPTOR_A) & 0xFFu;
    if (RootPortCount > 15)
        RootPortCount = 15;
    *Register(HC_RH_STATUS) = RH_SET_GLOBAL_POWER;
    for (ULONG p = 0; p < RootPortCount; p++)
        *Register(HC_RH_PORT_STATUS + 4 * p) = PORT_SET_POWER;
    // Power good (the root hub's own time, 2 ms units), then 100 ms for a device to settle after it is connected.
    SleepMs((*Register(HC_RH_DESCRIPTOR_A) >> 24) * 2 + 100);
    return true;
}

void UsbStop(void) {
    if (!HostPage)
        return;
    // A reset stops every list (no more DMA into the page) and leaves USBSUSPEND; USBRESET resets the bus as at power-on, the state a title's USB driver
    // expects (as hardware/chipset/chipset.c leaves it).
    *Register(HC_COMMAND_STATUS) = HC_RESET;
    for (ULONG us = 0; us < 1000 && (*Register(HC_COMMAND_STATUS) & HC_RESET); us += 10)
        KeStallExecutionProcessor(10);
    *Register(HC_CONTROL) = 0;
    *Register(HC_HCCA) = 0;
    *Register(HC_CONTROL_HEAD_ED) = 0;
    MmFreeContiguousMemory(HostPage);
    HostPage = NULL;
}

ULONG UsbRootPorts(void) {
    return RootPortCount;
}

bool UsbResetPort(ULONG Port, bool *LowSpeed) {
    volatile ULONG *port = Register(HC_RH_PORT_STATUS + 4 * Port);
    if (!(*port & PORT_CONNECTED))
        return false;
    *port = PORT_SET_RESET;
    for (ULONG ms = 0; ms < 100 && !(*port & PORT_RESET_DONE); ms += 5)
        SleepMs(5);
    *port = PORT_CLEAR_CHANGES;
    SleepMs(10); // reset recovery
    *LowSpeed = (*port & PORT_LOW_SPEED) != 0;
    return (*port & PORT_ENABLED) != 0;
}

// --- Control transfers

// The condition code a TD ended with; 0xF while the controller has not finished it.
static ULONG TdCondition(const OHCI_TD *Td) {
    return Td->Info >> 28;
}

static void FillTd(OHCI_TD *Td, ULONG Info, const void *Buffer, ULONG Length, const OHCI_TD *Next) {
    Td->Info = Info | TD_NO_INTERRUPT | TD_NOT_ACCESSED;
    Td->Cbp = Length ? PhysicalAddress(Buffer) : 0;
    Td->Be = Length ? Td->Cbp + Length - 1 : 0;
    Td->NextTD = Next ? PhysicalAddress(Next) : 0;
}

LONG UsbControlTransfer(const USB_DEVICE *Device, UCHAR RequestType, UCHAR Request, USHORT Value, USHORT Index, USHORT Length, PVOID Data) {
    if (!HostPage || Length > sizeof(HostPage->ControlData))
        return -1;
    USB_HOST_PAGE *page = HostPage;
    bool in = (RequestType & 0x80u) != 0;
    UCHAR setup[8] = {RequestType, Request, (UCHAR)Value, (UCHAR)(Value >> 8), (UCHAR)Index, (UCHAR)(Index >> 8), (UCHAR)Length, (UCHAR)(Length >> 8)};
    memcpy(page->Setup, setup, sizeof(setup));
    if (!in && Length)
        memcpy(page->ControlData, Data, Length);
    OHCI_TD *setupTd = &page->ControlTds[0], *dataTd = &page->ControlTds[1], *statusTd = &page->ControlTds[2],
            *tail = &page->ControlTds[3];
    FillTd(setupTd, TD_SETUP | TD_DATA0, page->Setup, 8, Length ? dataTd : statusTd);
    if (Length)
        FillTd(dataTd, (in ? TD_IN | TD_ROUNDING : TD_OUT) | TD_DATA1, page->ControlData, Length, statusTd);
    FillTd(statusTd, (in ? TD_OUT : TD_IN) | TD_DATA1, NULL, 0, tail);
    memset(tail, 0, sizeof(*tail));
    page->Control.Info = Device->Address | (Device->LowSpeed ? ED_LOW_SPEED : 0) | ((ULONG)Device->MaxPacket0 << 16);
    page->Control.TailP = PhysicalAddress(tail);
    page->Control.HeadP = PhysicalAddress(setupTd);
    *Register(HC_COMMAND_STATUS) = HC_CONTROL_LIST_FILLED;
    ULONGLONG end = KeQueryInterruptTime() + 100 * 10000;
    while (TdCondition(statusTd) == 0xFu && !(page->Control.HeadP & ED_HALTED) && KeQueryInterruptTime() < end)
        KeStallExecutionProcessor(20);
    *Register(HC_INTERRUPT_STATUS) = 0x7Fu; // the done queue's write-back, and the frame bits
    bool done = TdCondition(statusTd) == 0;
    // Idle again: skipped while its queue is emptied (after an error or a timeout the TDs are still on it).
    page->Control.Info |= ED_SKIP;
    SleepMs(1);
    page->Control.HeadP = page->Control.TailP;
    if (!done)
        return -1;
    ULONG moved = !Length || !dataTd->Cbp ? Length : dataTd->Cbp - PhysicalAddress(page->ControlData);
    if (in && moved)
        memcpy(Data, page->ControlData, moved);
    return (LONG)moved;
}

// --- Interrupt-IN pipes, polled by the controller every frame

// Queues pipe Pipe's next read on TD Which; the other TD becomes the tail.
static void QueueRead(ULONG Pipe, ULONG Which) {
    USB_HOST_PAGE *page = HostPage;
    OHCI_TD *td = &page->PipeTds[Pipe][Which], *tail = &page->PipeTds[Pipe][Which ^ 1];
    memset(tail, 0, sizeof(*tail));
    FillTd(td, TD_ROUNDING, page->PipeData[Pipe][Which], PipePacketSize[Pipe], tail);
    PipeQueuedTd[Pipe] = Which;
    page->Pipes[Pipe].TailP = PhysicalAddress(tail);
}

bool UsbOpenPipe(ULONG Pipe, const USB_DEVICE *Device, UCHAR Endpoint, USHORT MaxPacket) {
    if (!HostPage || Pipe >= USB_HOST_PIPES || PipePacketSize[Pipe])
        return false;
    USB_HOST_PAGE *page = HostPage;
    PipePacketSize[Pipe] = MaxPacket < 64 ? MaxPacket : 64;
    OHCI_ED *ed = &page->Pipes[Pipe];
    ed->Info = Device->Address | ((ULONG)(Endpoint & 0xFu) << 7) | ED_IN | (Device->LowSpeed ? ED_LOW_SPEED : 0) | ((ULONG)PipePacketSize[Pipe] << 16);
    ed->NextED = 0;
    QueueRead(Pipe, 0);
    ed->HeadP = PhysicalAddress(&page->PipeTds[Pipe][0]); // toggle carry 0: DATA0 first, as after SET_CONFIGURATION
    // Linked into the periodic list last, once complete: the first pipe from every interrupt-table entry, the others after the one before.
    ULONG physical = PhysicalAddress(ed);
    if (Pipe == 0) {
        for (ULONG i = 0; i < 32; i++)
            page->InterruptTable[i] = physical;
    } else {
        page->Pipes[Pipe - 1].NextED = physical;
    }
    return true;
}

LONG UsbReadPipe(ULONG Pipe, PVOID Data, ULONG Size) {
    if (!HostPage || Pipe >= USB_HOST_PIPES || !PipePacketSize[Pipe])
        return -1;
    USB_HOST_PAGE *page = HostPage;
    ULONG which = PipeQueuedTd[Pipe];
    OHCI_TD *td = &page->PipeTds[Pipe][which];
    if (page->Pipes[Pipe].HeadP & ED_HALTED)
        return -1;
    if (TdCondition(td) == 0xFu)
        return 0;
    *Register(HC_INTERRUPT_STATUS) = 0x7Fu;
    if (TdCondition(td) != 0)
        return -1;
    const UCHAR *buffer = page->PipeData[Pipe][which];
    ULONG length = td->Cbp ? td->Cbp - PhysicalAddress(buffer) : PipePacketSize[Pipe];
    if (length > Size)
        length = Size;
    memcpy(Data, buffer, length);
    QueueRead(Pipe, which ^ 1);
    return (LONG)length;
}
#endif // !H720_BESPOKE
