// SPDX-License-Identifier: GPL-2.0-only
// Boot reports for the debug log (serial builds): the CPU, and the problems a boot found: machine-check errors, DRAM refresh that was off
// (spec/oxos_internal/20), a GPU clock the 2BL had to put back (spec/oxos_internal/26).
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <core/core.h>

#if !H720_BESPOKE || H720_WATCHDOG
static ULONG RefreshFoundOff = 0xFFFFFFFFu; // the value found when refresh was off at entry (0xFFFFFFFF: it was on)
#endif
#if XK_DEBUG_SERIAL
static ULONG RefreshBootFix[4]; // start.S's record ('RFS0', value), the 2BL's record ('RFEN', value)
static ULONG GpuClockRecord[5]; // the 2BL's GPU clock record (boot/bl.cpp, physical 0x23E0)
static ULONG PadRecord[13];     // the 2BL's pad calibration record (boot/bl.cpp BL_PAD_RESULT, physical 0x2300)
static ULONG PadTableRecord[2]; // the 2BL's flash table read record (physical 0x2334)
#endif

void CheckDramRefresh(void) {
    volatile ULONG *refresh = (volatile ULONG *)0xFD100210u; // NV2A registers, mapped by the boot loader's page directory
    if (!(*refresh & 0x80000000u)) {
#if !H720_BESPOKE || H720_WATCHDOG
        RefreshFoundOff = *refresh;
#endif
        *refresh = 0x80000000u;
    }
}

void TakeBootLoaderRecords(bool Quick) {
    (void)Quick;
#if XK_DEBUG_SERIAL
    for (int i = 0; i < 4; i++)
        RefreshBootFix[i] = Quick ? 0 : ((volatile ULONG *)0x800023D0u)[i < 2 ? i + 2 : i - 2];
    for (int i = 0; i < 5; i++)
        GpuClockRecord[i] = Quick ? 0 : ((volatile ULONG *)0x800023E0u)[i];
    for (int i = 0; i < 13; i++)
        PadRecord[i] = Quick ? 0 : ((volatile ULONG *)0x80002300u)[i];
    for (int i = 0; i < 2; i++)
        PadTableRecord[i] = Quick ? 0 : ((volatile ULONG *)0x80002334u)[i];
#endif
}

ULONG MachineCheckBanks;

#if H720_BESPOKE && !H720_WATCHDOG
void ReportMachineCheckBanks(const char *When) { (void)When; }
void ReportRefresh(void) {}
void ReportMachineChecksAtBoot(bool Quick) { (void)Quick; }
#else
void ReportMachineCheckBanks(const char *When) {
    (void)When;
    for (ULONG i = 0; i < MachineCheckBanks; i++) {
        ULONGLONG st = rdmsr(0x401 + 4 * i);
        if (st >> 63) {
            __attribute__((unused)) ULONGLONG addr = (st >> 58 & 1) ? rdmsr(0x402 + 4 * i) : 0;
            XK_SERIAL("*** machine check bank %lu (%s): status %08lx%08lx address %08lx%08lx\n", i, When, (ULONG)(st >> 32), (ULONG)st, (ULONG)(addr >> 32),
                      (ULONG)addr);
        }
    }
#if XK_DEBUG_SERIAL
    if (MachineCheckBanks && rdmsr(0x17A))
        XK_SERIAL("*** machine check: MCG_STATUS %08lx (%s)\n", (ULONG)rdmsr(0x17A), When);
#endif
}

void ReportRefresh(void) {
    if (RefreshFoundOff != 0xFFFFFFFFu)
        XK_SERIAL("*** refresh: DRAM refresh was off at kernel entry (PFB 0x100210 %08lx); set\n", RefreshFoundOff);
#if XK_DEBUG_SERIAL
    const ULONG *r = RefreshBootFix;
    if (r[0] == 0x30534652u) // 'RFS0'
        XK_SERIAL("*** refresh: DRAM refresh was off after the X-codes (PFB 0x100210 %08lx); start.S set it\n", r[1]);
    if (r[2] == 0x4E454652u) // 'RFEN'
        XK_SERIAL("*** refresh: the 2BL found DRAM refresh off before the kernel (PFB 0x100210 %08lx) and set it\n", r[3]);
    const ULONG *g = GpuClockRecord;
    if (g[0] == 0x4C50564Eu && (g[1] != 0x00011C01u || g[2] != 0x000A0400u || g[3] != 0x00011C01u || g[4] != 0x000A0400u)) {
        XK_SERIAL("*** gpu clock: NVPLL %08lx select %08lx at 2BL start, %08lx %08lx before the kernel; the 2BL set 00011c01 000a0400\n", g[1], g[2],
                  g[3], g[4]);
    }
#endif
}

#if XK_DEBUG_SERIAL
void ReportPadCalibration(void) {
    static const ULONG reg[9] = {0x122C, 0x123C, 0x1230, 0x1240, 0x1234, 0x1244, 0x1238, 0x1248, 0x1214};
    if (PadTableRecord[0] == 0x54444150u) // 'PADT'
        XK_SERIAL("pads: flash table read 3 times, %lu bytes disagreed\n", PadTableRecord[1]);
    if (PadRecord[0] != 0x43444150u && PadRecord[0] != 0x45444150u) { // 'PADC', 'PADE'
        if (PadRecord[0])
            XK_SERIAL("pads: not calibrated (record %08lx)\n", PadRecord[0]);
        return;
    }
    XK_SERIAL("pads: %s method, A %lu B %lu, strap %08lx\n", PadRecord[0] == 0x45444150u ? "EEPROM" : "table", PadRecord[1], PadRecord[2], PadRecord[3]);
    for (int i = 0; i < 9; i++) {
        ULONG now = *(volatile ULONG *)(0xFD000000u + reg[i]);
        XK_SERIAL("pads: %04lx = %08lx%s\n", reg[i], PadRecord[4 + i], now == PadRecord[4 + i] ? "" : " (now different)");
        if (now != PadRecord[4 + i])
            XK_SERIAL("pads: %04lx now %08lx\n", reg[i], now);
    }
}
#endif

void ReportMachineChecksAtBoot(bool Quick) {
    ULONG a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    XK_SERIAL("cpu: signature %08lx, microcode revision %lu\n", a, MicrocodeRevision);
    if (!(d & (1u << 7)) || !(d & (1u << 14))) // no machine-check exception or architecture
        return;
    MachineCheckBanks = (ULONG)rdmsr(0x179) & 0xFFu;
    ReportMachineCheckBanks("at boot");
    if (!Quick) {
        for (ULONG i = 0; i < MachineCheckBanks; i++)
            wrmsr(0x401 + 4 * i, 0);
    }
}
#endif // !(H720_BESPOKE && !H720_WATCHDOG)
