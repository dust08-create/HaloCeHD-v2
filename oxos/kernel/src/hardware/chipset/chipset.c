// SPDX-License-Identifier: GPL-2.0-only
// PCI configuration access and the Xbox chipset set-up (spec/stock/02_executive_init.md §3.7-3.8).
#include <hardware/chipset/chipset.h>
#include <hardware/video/video.h>
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <core/core.h>

// Bus 0 device numbers on the Xbox (MCPX + NV2A host bridge).
enum {
    DEV_HOST = 0, DEV_LPC = 1, DEV_USB0 = 2, DEV_USB1 = 3, DEV_NIC = 4,
    DEV_APU = 5, DEV_AC97 = 6, DEV_IDE = 9, DEV_AGP = 0x1E,
};

// --- PCI configuration access
#define PCI_ADDRESS ((USHORT)0xCF8)
#define PCI_DATA ((USHORT)0xCFC)

static ULONG PciAddress(ULONG bus, ULONG slot, ULONG reg) {
    PCI_SLOT_NUMBER s;
    s.u.AsULONG = slot;
    return 0x80000000u | (bus << 16) | (s.u.bits.DeviceNumber << 11) | (s.u.bits.FunctionNumber << 8) | (reg & 0xFCu);
}

XBAPI void NTAPI HalReadWritePCISpace(ULONG BusNumber, ULONG SlotNumber, ULONG RegisterNumber, PVOID Buffer, ULONG Length, BOOLEAN WritePCISpace) {
    // Whole 32-bit configuration cycles only: a byte or word is read, or merged into its dword and written back. Suspected on the first console runs
    // (2026-10-21): byte-wide cycles through 0xCFD-0xCFF did not reach the MCPX devices (the IDE controller stayed off and its configuration read as 0xFF);
    // xemu accepts either. To confirm.
    ULONG flags = save_flags_cli();
    UCHAR *p = (UCHAR *)Buffer;
    for (ULONG i = 0; i < Length;) {
        ULONG reg = RegisterNumber + i, shift = (reg & 3) * 8;
        ULONG n = 4 - (reg & 3) < Length - i ? 4 - (reg & 3) : Length - i; // bytes in this dword
        outl(PCI_ADDRESS, PciAddress(BusNumber, SlotNumber, reg)); /* cli-bounded: O(1) PCI config address calc */
        ULONG v = inl(PCI_DATA);
        if (WritePCISpace) {
            for (ULONG k = 0; k < n; k++)
                v = (v & ~(0xFFu << (shift + 8 * k))) | ((ULONG)p[i + k] << (shift + 8 * k));
            outl(PCI_ADDRESS, PciAddress(BusNumber, SlotNumber, reg)); /* cli-bounded: O(1) PCI config address calc */
            outl(PCI_DATA, v);
        } else {
            for (ULONG k = 0; k < n; k++)
                p[i + k] = (UCHAR)(v >> (shift + 8 * k));
        }
        i += n;
    }
    // As the reference (0x8001530C): cli ... sti around the cycles, so it always returns with interrupts enabled.
    (void)flags;
    sti();
}

UCHAR ReadPci8(ULONG bus, ULONG dev, ULONG reg) {
    UCHAR v;
    HalReadWritePCISpace(bus, dev, reg, &v, 1, FALSE);
    return v;
}

ULONG ReadPci32(ULONG bus, ULONG dev, ULONG reg) {
    ULONG v;
    HalReadWritePCISpace(bus, dev, reg, &v, 4, FALSE);
    return v;
}

void WritePci8(ULONG bus, ULONG dev, ULONG reg, UCHAR v) {
    HalReadWritePCISpace(bus, dev, reg, &v, 1, TRUE);
}

void WritePci16(ULONG bus, ULONG dev, ULONG reg, USHORT v) {
    HalReadWritePCISpace(bus, dev, reg, &v, 2, TRUE);
}

void WritePci32(ULONG bus, ULONG dev, ULONG reg, ULONG v) {
    HalReadWritePCISpace(bus, dev, reg, &v, 4, TRUE);
}

static void PciOr8(ULONG bus, ULONG dev, ULONG reg, UCHAR bits) {
    WritePci8(bus, dev, reg, (UCHAR)(ReadPci8(bus, dev, reg) | bits));
}

// A function's whole configuration space read, edited and written back, as the reference does for each device it sets up (0x80063908): every register is
// rewritten with its current value (status bits that are write-one-to-clear are cleared), and the interrupt pin is written as well.
typedef struct _PCI_SPACE {
    UCHAR b[0x100];
} PCI_SPACE;

static inline void PciSet8(PCI_SPACE *s, ULONG r, UCHAR v) {
    s->b[r] = v;
}

static inline void PciSet16(PCI_SPACE *s, ULONG r, USHORT v) {
    s->b[r] = (UCHAR)v;
    s->b[r + 1] = (UCHAR)(v >> 8);
}

static inline void PciSet32(PCI_SPACE *s, ULONG r, ULONG v) {
    for (int i = 0; i < 4; i++)
        s->b[r + i] = (UCHAR)(v >> (8 * i));
}

static inline volatile ULONG *NvReg(ULONG offset) {
    return (volatile ULONG *)(0xFD000000u + offset);
}

// --- Bus masters left running (OXOS addition, spec/oxos_internal/10_dma_quiesce.md). A modchip menu (XeniumOS) or
// another OS that started this image without a full hardware reset can leave the USB host controllers, the NIC, the audio and IDE DMA engines or the GPU's FIFO
// running, writing into RAM the kernel is about to reuse: corruption that hangs the boot at varying places on hardware, never in xemu. Before anything here
// enables bus mastering: turn bus mastering off and stop or reset each engine. The video overlay (PVIDEO, PMC bit 28):
// stopped and idle, on every boot (cold, and the quick reboot that starts the next title). A dashboard that played video through it can leave a buffer marked
// in use (0x8700) with an interrupt pending and addresses it never cleared; the hardware then never finishes that buffer, and a title whose graphics set-up
// stops the overlay and waits for 0x8700 to clear waits for ever. The overlay is stopped, and reset only when the buffer is not released (a reset also clears
// 0x8088/0x808C, which the boot display sets: they are kept).
void IdleVideoOverlay(void) {
    if (!(*(volatile ULONG *)0xFD000200u & 0x10000000u))
        return;
    __attribute__((unused)) ULONG buffer = *NvReg(0x8700), stop = *NvReg(0x8704), intr = *NvReg(0x8100), enable = *NvReg(0x8140);
    *NvReg(0x8140) = 0;          // interrupts off
    *NvReg(0x8704) = 0x11;       // stop both buffers
    *NvReg(0x8700) = 0;          // no buffer in use
    *NvReg(0x8100) = 0xFFFFFFFFu; // pending interrupts acknowledged
    // The overlay finishes a stopped buffer at a vertical blank: up to 50 ms. A buffer still marked in use after that is one the overlay never finishes (its
    // addresses were left unset): the overlay is reset (PMC bit 28 off and on), keeping 0x8088 / 0x808C, which the boot display sets (spec/oxos_internal/25
    // §4).
    for (ULONG ms = 0; ms < 50 && (*NvReg(0x8700) & 0x11u); ms++)
        KeStallExecutionProcessor(1000);
    if (*NvReg(0x8700) & 0x11u) {
        ULONG v8088 = *NvReg(0x8088), v808c = *NvReg(0x808C);
        volatile ULONG *pmc = (volatile ULONG *)0xFD000200u;
        *pmc = *pmc & ~0x10000000u;
        *pmc = *pmc | 0x10000000u;
        *NvReg(0x8088) = v8088;
        *NvReg(0x808C) = v808c;
        *NvReg(0x8140) = 0;
        *NvReg(0x8100) = 0xFFFFFFFFu;
        XK_SERIAL("*** video overlay: the buffer was not released (buffer %lx stop %lx interrupt %lx enable %lx): reset\n", buffer, stop, intr, enable);
    }
}

// Cold boot only (InitHalPhase0's cold branch): boot-only sections, freed before the first title (spec/oxos_internal/18 §2).
#pragma code_seg(".xkb")
#pragma const_seg(".xka$y")

static void PciEditAll(ULONG bus, ULONG dev, void (*edit)(PCI_SPACE *)) {
    PCI_SPACE s;
    HalReadWritePCISpace(bus, dev, 0, s.b, 0x100, FALSE);
    edit(&s);
    HalReadWritePCISpace(bus, dev, 0, s.b, 0x100, TRUE);
}

static void EditIde(PCI_SPACE *c) {
    c->b[4] |= 5;
    c->b[9] &= 0xFA;
    PciSet32(c, 0x20, 0xFF61);
    PciSet32(c, 0x50, 0x00000002);
    PciSet32(c, 0x58, 0x20202020);
    PciSet32(c, 0x60, 0xC0C0C0C0);
}

static void EditNic(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet32(c, 0x10, 0xFEF00000);
    PciSet32(c, 0x14, 0x0000E001);
    PciSet8(c, 0x3C, 4);
    PciSet8(c, 0x3D, 0);
}

static void EditUsb0(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet32(c, 0x10, 0xFED00000);
    PciSet8(c, 0x3C, 1);
    PciSet8(c, 0x3D, 0);
}

static void EditUsb1(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet32(c, 0x10, 0xFED08000);
    PciSet8(c, 0x3C, 9);
    PciSet8(c, 0x3D, 0);
}

static void EditAc97(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet8(c, 0x3C, 6);
    PciSet8(c, 0x3D, 0);
    PciSet32(c, 0x10, 0x0000D001);
    PciSet32(c, 0x14, 0x0000D201);
    PciSet32(c, 0x18, 0xFEC00000);
}

static void EditApu(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet8(c, 0x3C, 5);
    PciSet8(c, 0x3D, 0);
    PciSet32(c, 0x10, 0xFE800000);
}

static void EditAgp(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet16(c, 0x26, (USHORT)(0xF3F0u | ((XboxHardwareInfo.Flags & 8u) << 7)));
    PciSet8(c, 0x18, 0x00);
    PciSet8(c, 0x19, 0x01);
    PciSet8(c, 0x1A, 0x01);
    PciSet32(c, 0x20, 0xFE70FD00);
    PciSet16(c, 0x24, 0xF000);
}

static void EditNv2a(PCI_SPACE *c) {
    c->b[4] |= 7;
    PciSet8(c, 0x3C, 3);
    PciSet8(c, 0x3D, 1);
}

// Every MCPX function and the GPU at entry: bus mastering off, each engine stopped or reset.
static void QuiesceBusMasters(void) {
    static const ULONG DEVS[] = {DEV_USB0, DEV_USB1, DEV_NIC, DEV_APU, DEV_AC97, DEV_IDE};
    for (ULONG i = 0; i < sizeof(DEVS) / sizeof(DEVS[0]); i++) {
        ULONG d = DEVS[i];
        ULONG cmd = ReadPci32(0, d, 4);
        WritePci16(0, d, 4, (USHORT)(cmd & ~4u)); // bus master off
    }
    // Memory-mapped engines in 0xFEC00000-0xFEFFFFFF (USB 0xFED00000 / 0xFED08000, NIC 0xFEF00000): not mapped yet (the 2BL maps only RAM, the NV2A and the
    // flash), so map that 4 MB window uncached for a moment through the page directory's self-map (entry 0x300: the directory at 0xC0300000).
    volatile ULONG *pd = (volatile ULONG *)0xC0300000u;
    ULONG saved = pd[0x3FB];
    pd[0x3FB] = 0xFEC00000u | 0x9Bu; // present, writable, write-through, cache-disabled, 4 MB
    __asm__ volatile("invlpg (%0)" ::"r"(0xFEC00000u) : "memory");
    static const ULONG OHCI[] = {DEV_USB0, DEV_USB1};
    for (ULONG j = 0; j < sizeof(OHCI) / sizeof(OHCI[0]); j++) { // OHCI: HcControl 0x04, HcCommandStatus 0x08, HcHCCA 0x18
        ULONG d = OHCI[j];
        ULONG bar = ReadPci32(0, d, 0x10) & ~0xFFFu;
        if (bar < 0xFEC00000u || bar >= 0xFF000000u || !(ReadPci32(0, d, 4) & 2u))
            continue;
        *(volatile ULONG *)(bar + 0x14) = 0xC000007Fu; // HcInterruptDisable: all
        *(volatile ULONG *)(bar + 4) = 0;              // HcControl: USB reset state, every list off
        *(volatile ULONG *)(bar + 8) = 1;              // HcCommandStatus: host controller reset (clears HCCA and the list pointers)
        for (int i = 0; i < 100 && (*(volatile ULONG *)(bar + 8) & 1u); i++)
            KeStallExecutionProcessor(1);
        *(volatile ULONG *)(bar + 4) = 0; // HcControl: back to USBRESET (the reset ends in USBSUSPEND; see KiQuickRebootQuiesce)
    }
    ULONG nic = ReadPci32(0, DEV_NIC, 0x10) & ~0xFFFu;
    if (nic >= 0xFEC00000u && nic < 0xFF000000u && (ReadPci32(0, DEV_NIC, 4) & 2u)) {
        *(volatile ULONG *)(nic + 0x84) = 0;     // transmitter off
        *(volatile ULONG *)(nic + 0x94) = 0;     // receiver off
        *(volatile ULONG *)(nic + 0x004) = 0;    // interrupts masked
        *(volatile ULONG *)(nic + 0x144) = 0x14; // TxRxControl: reset
        KeStallExecutionProcessor(10);
        *(volatile ULONG *)(nic + 0x144) = 0x04;
        *(volatile ULONG *)(nic + 0x100) = 0;
        *(volatile ULONG *)(nic + 0x104) = 0;
    }
    pd[0x3FB] = saved;
    __asm__ volatile("invlpg (%0)" ::"r"(0xFEC00000u) : "memory");
    // AC'97 bus-master channels (I/O BAR1; ICH layout: control at 0x0B, 0x1B, 0x2B, S/PDIF 0x7B): stop, then reset.
    static const USHORT AC97_CONTROL[] = {0x0B, 0x1B, 0x2B, 0x7B};
    ULONG aci = ReadPci32(0, DEV_AC97, 0x14);
    if ((aci & 1u) && (aci & ~3u) && (ReadPci32(0, DEV_AC97, 4) & 1u)) {
        for (ULONG i = 0; i < sizeof(AC97_CONTROL) / sizeof(AC97_CONTROL[0]); i++) {
            USHORT c = AC97_CONTROL[i];
            outb((USHORT)((aci & ~3u) + c), 0);
            outb((USHORT)((aci & ~3u) + c), 2);
        }
    }
    // IDE bus master (I/O BAR4): stop.
    ULONG ide = ReadPci32(0, DEV_IDE, 0x20);
    if ((ide & 1u) && (ide & ~3u))
        outb((USHORT)(ide & ~3u), 0);
    // GPU: its FIFO and graphics engines reset (PMC 0x200 bits 8 and 12 off and on; the NV2A registers are mapped).
    volatile ULONG *pmc = (volatile ULONG *)0xFD000200u;
    ULONG enable = *pmc;
    // The FIFO's registers only while the FIFO is switched on (PMC bit 8): a switched-off GPU block does not answer properly, and touching one froze consoles
    // (2026-10-23).
    *pmc = enable & ~0x1100u;
    *pmc = enable;
    IdleVideoOverlay();
    // Frame-buffer tiles and Z compression off (spec/oxos_internal/10 §2 step 7.3). They power up holding junk (PFB 0x100300/0x100304 0x04000000, 0x100324 0x10
    // on the 1.4 console). On a stock console the kernel's graphics device clears them before any title (spec/stock/22 §7); OXOS has no boot animation, so it
    // does it here. nxdk's pbkit copies them into the graphics engine as it finds them. This is one part of the graphics-engine state pbkit relies on; its apps
    // still fail on a cold boot without the rest (open, spec 10 §2 step 7.3).
    volatile ULONG *pfb = (volatile ULONG *)0xFD100000u;
    for (ULONG i = 0; i < 8; i++) {
        pfb[(0x240 + 16 * i) / 4] = 0; // tile i: off, then its limit and pitch
        pfb[(0x244 + 16 * i) / 4] = 0;
        pfb[(0x248 + 16 * i) / 4] = 0;
        pfb[(0x300 + 4 * i) / 4] = 0; // Z compression for tile i
    }
    pfb[0x324 / 4] = 0; // Z-compression tag offset
}

// --- Chipset set-up (spec/stock/02_executive_init.md §3.7-3.8), and the ACPI power-management block
// The bus masters stopped first, then each MCPX and NV2A function in the reference's order.
void InitPci(void) {
    QuiesceBusMasters();
    // MCPX ISA/LPC bridge.
    WritePci8(0, DEV_LPC, 0x6A, 0x03);
    WritePci32(0, DEV_LPC, 0x6C, 0x0E065491);
    WritePci32(0, DEV_LPC, 0x64, 0x00000B0C);
    PciOr8(0, DEV_LPC, 0x81, 0x08);

    // IDE: I/O + bus master, both channels in legacy mode, bus-master registers at 0xFF60, timings.
    PciEditAll(0, DEV_IDE, EditIde);
    // The bus-master engine keeps its registers across a reset of its owner (a modchip menu or another BIOS started this image): stop it, clear its status and
    // table pointer before anything selects a device. A start bit left set would let the first device to raise DMARQ (the DVD probe's commands) write into
    // reused RAM.
    outb(0xFF60, 0);
    outb(0xFF62, 0x06);
    outl(0xFF64, 0);

    // NIC.
    PciEditAll(0, DEV_NIC, EditNic);

    // USB host controllers.
    PciEditAll(0, DEV_USB0, EditUsb0);
    WritePci32(0, DEV_USB0, 0x50, 0x0000000F);
    PciEditAll(0, DEV_USB1, EditUsb1);
    WritePci32(0, DEV_USB1, 0x50, 0x00000030);

    // AC'97 and APU.
    PciEditAll(0, DEV_AC97, EditAc97);
    PciEditAll(0, DEV_APU, EditApu);

    // LPC bridge register 0x8C: set bit 27, clear bit 26; then MCPX I/O 0x80CD = 8.
    ULONG r8c = ReadPci32(0, DEV_LPC, 0x8C);
    WritePci32(0, DEV_LPC, 0x8C, (r8c & ~(1u << 26)) | (1u << 27));
    outb(0x80CD, 0x08);

    // AC'97 register 0x4E |= 0x0101.
    USHORT r4e;
    HalReadWritePCISpace(0, DEV_AC97, 0x4E, &r4e, 2, FALSE);
    WritePci16(0, DEV_AC97, 0x4E, (USHORT)(r4e | 0x0101u));

    // AGP bridge: bus 0 -> 1, memory window 0xFD000000-0xFE7FFFFF, prefetch window 0xF0000000-0xF3FFFFFF (limit extended when hardware flag 0x08 is set).
    PciEditAll(0, DEV_AGP, EditAgp);

    // Host bridge, then NV2A (bus 1, device 0).
    WritePci32(0, DEV_HOST, 0x48, 0x00000114);
    PciEditAll(1, 0, EditNv2a);
    WritePci32(1, 0, 0x4C, 0x00000114);
    // The graphics engine to a valid live context, before the splash or any title uses the GPU (spec 24).
    InitGraphicsEngine();
}

// ACPI power-management block at I/O 0x8000.
void InitAcpiPm(void) {
    outw(0x8004, (USHORT)(inw(0x8004) | 0x0001u)); // PM1 control: SCI enable
    outw(0x8022, (USHORT)(inw(0x8022) | 0x0002u));
    outw(0x8002, (USHORT)(inw(0x8002) | 0x0001u)); // PM1 enable: timer
    outw(0x8028, (USHORT)(inw(0x8028) | 0x0001u));
}

#pragma const_seg()
#pragma code_seg()
