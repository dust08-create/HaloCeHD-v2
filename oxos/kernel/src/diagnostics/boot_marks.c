// SPDX-License-Identifier: GPL-2.0-only
// Start-up marks and the start-up watchdog (spec/oxos_internal/03 §8): CMOS records that name where a start-up that froze stopped, for the next boot to report.
// Off once the title starts, or once a last-words record owns the CMOS bytes (last_words.c).
#include <diagnostics/diagnostics.h>
#include <diagnostics/hang_pack.h>
#include <arch/arch.h>
#include <hardware/chipset/chipset.h>
#include <runtime/runtime.h>

#if H720_BESPOKE && !H720_WATCHDOG
void KiQuickRebootMark(void) {}
#else
volatile BOOLEAN BootMarksOn;
static ULONG BootMarkCount;
#if XK_DEBUG_SERIAL
static ULONG PrevMark, PrevMarkCount;
__attribute__((unused)) static ULONG PrevMarkCaller;
static bool PrevMarkFound, PrevStallFound;
static ULONG PrevStallEip, PrevStallIrql, PrevStallSeconds;
#endif
volatile ULONG LastMarkTick;         // WatchdogTicks at the last mark (the clock interrupt's start-up watchdog)
static volatile ULONG WatchdogTicks; // clock interrupts the watchdog has seen
static volatile BOOLEAN TitleRunning; // the title started and the 'T' record is the newest one: the watchdog keeps CMOS 0x72 current

static volatile BOOLEAN ShutdownMarksOnly; // during a title's shutdown only step marks and callback addresses count (a live title thread's log lines do not)
static volatile ULONG LastStep;            // the last named step + 1 (0 = none), for a bug check's record

static void SetMark(const char *Format) {
    ULONG flags = save_flags_cli(); // the index / data pairs must not interleave with another CMOS access
    if (BootMarkCount++ == 0)
        WriteCmos(0x70, 'P'); /* cli-bounded: O(1) CMOS port I/O */
    for (int i = 0; i < 4; i++)
        WriteCmos((UCHAR)(0x71 + i), (UCHAR)((ULONG)Format >> (8 * i))); /* cli-bounded: O(1) CMOS port I/O (4x) */
    WriteCmos(0x75, (UCHAR)BootMarkCount); /* cli-bounded: O(1) CMOS port I/O */
    WriteCmos(0x76, (UCHAR)(BootMarkCount >> 8)); /* cli-bounded: O(1) CMOS port I/O */
    if (LastMarkTick + 3000 <= WatchdogTicks)
        WriteCmos(0x77, 0); /* cli-bounded: O(1) CMOS port I/O */
    LastMarkTick = WatchdogTicks;
    restore_flags(flags);
}

void BootMark(const char *Format) {
    if (!BootMarksOn)
        return;
    if (ShutdownMarksOnly && !(Format >= H720StepMarks && Format < H720StepMarks + 48))
        return;
    SetMark(Format);
}

// A shutdown callback's address: counts during the shutdown too.
void BootMarkCallback(const char *Routine) {
    if (BootMarksOn)
        SetMark(Routine);
}

// The last step named, for a bug check's record: 0 = none, else the step number + 1.
ULONG LastBootStep(void) {
    return LastStep;
}

#if H720_PROBE1
static ULONG SampleEip[2]; // the title-time samples before the newest (the newest is in the call), for the CMOS record
#endif

// Start-up watchdog (clock interrupt, all builds): no mark for 3 s while the marks are on means start-up is stuck.
void BootMarkWatchdog(ULONG Eip, UCHAR Irql, bool Idle) {
    (void)Idle;
    ULONG now = WatchdogTicks + 1;
    WatchdogTicks = now;
    if (!BootMarksOn) {
        if (TitleRunning && !(now & 0xFFF)) { // every 4.096 s while the 'T' record stands: how long this start has run, in those units (0xFF = 255 or more)
            if (ReadCmos(0x70) != 'T') // a last-words record has taken the bytes
                TitleRunning = FALSE;
            else {
#if H720_PROBE1
                UCHAR packed[7];
                HangPackSamples(SampleEip[0], SampleEip[1], packed);
                SampleEip[1] = SampleEip[0];
                SampleEip[0] = Eip;
                for (int i = 0; i < 7; i++) {
                    WriteCmos(HANG_SAMPLE_CMOS[i], packed[i]);
                    if (ReadCmos(HANG_SAMPLE_CMOS[i]) != packed[i]) {
                        WriteCmos(HANG_SAMPLE_CMOS[i], packed[i]);
                        if (ReadCmos(HANG_SAMPLE_CMOS[i]) != packed[i] && H720Hang.HungPad < 255)
                            H720Hang.HungPad++;
                    }
                }
                for (int i = 0; i < 4; i++)
                    WriteCmos((UCHAR)(0x78 + i), (UCHAR)(Eip >> (8 * i)));
                WriteCmos(0x7C, HangPackIrql(Irql, Idle));
#if H720_WATCHDOG
                WriteCmos(0x60, now >> 12 > 255 ? 255 : (UCHAR)(now >> 12)); // Cerbios-safe HungRun mirror (#763)
#endif
#endif
                WriteCmos(0x72, now >> 12 > 255 ? 255 : (UCHAR)(now >> 12));
            }
        }
#if H720_PROBE1 && H720_WATCHDOG
        else if (TitleRunning && now >= 64u && now < 4096u && !(now & 0x3Fu)) {
            // #1476: sub-4 s early-boot EIP + IRQL|Idle trace in Cerbios-safe CMOS 0x68..0x6D (64 ms cadence).
            if (ReadCmos(0x70) != 'T')
                TitleRunning = FALSE;
            else {
                for (int i = 0; i < 4; i++)
                    WriteCmos((UCHAR)(0x68 + i), (UCHAR)(Eip >> (8 * i)));
                WriteCmos(0x6C, (UCHAR)(now >> 6));
                WriteCmos(0x6D, (UCHAR)((Irql & 0x7Fu) | (Idle ? 0x80u : 0u)));
            }
        }
#endif
        return;
    }
    if (now - LastMarkTick < 3000)
        return;
    WriteCmos(0x77, 'W');
    for (int i = 0; i < 4; i++)
        WriteCmos((UCHAR)(0x78 + i), (UCHAR)(Eip >> (8 * i)));
    WriteCmos(0x7C, Irql);
    ULONG s = (now - LastMarkTick) / 1000;
    WriteCmos(0x7D, (UCHAR)(s > 255 ? 255 : s));
#if H720_PROBE1 && H720_WATCHDOG && !defined(XK_HOST_TEST)
    if (now - LastMarkTick >= 10000u) {
        // #1476 Hole #3a: recover automatically if OXOS boot or title shutdown stalls >= 10 s with IRQs alive.
        WdNoteColdReset('W', LastStep, Eip);
        KiQuickReboot();
    }
#endif
}

#if H720_PROBE1
static void TestCmosBits(void) {
    H720_HANG_BLOCK *b = &H720Hang;
    if (b->CmosTested)
        return;
    ULONG flags = save_flags_cli();
    for (UCHAR reg = 0x70; reg <= 0x7E; reg++) {
        UCHAR old = ReadCmos(reg), bad = 0; /* cli-bounded: O(1) CMOS port I/O (15 regs) */
        for (int i = 0; i < 10; i++) {
            UCHAR pattern = i == 0 ? 0x00 : i == 1 ? 0xFF : (UCHAR)(1u << (i - 2));
            WriteCmos(reg, pattern); /* cli-bounded: O(1) CMOS port I/O (15x10) */
            bad |= (UCHAR)(ReadCmos(reg) ^ pattern); /* cli-bounded: O(1) CMOS port I/O */
        }
        WriteCmos(reg, old); /* cli-bounded: O(1) CMOS port I/O */
        b->CmosBad[reg - 0x70] = bad;
    }
    for (ULONG n = 0; n < 18; n++) { // the same for 0x0E, 0x0F and 0x60 to 0x6F (CmosFreeBad)
        UCHAR reg = n < 2 ? (UCHAR)(0x0E + n) : (UCHAR)(0x60 + n - 2);
        UCHAR old = ReadCmos(reg), bad = 0; /* cli-bounded: O(1) CMOS port I/O (18 regs) */
        for (int i = 0; i < 10; i++) {
            UCHAR pattern = i == 0 ? 0x00 : i == 1 ? 0xFF : (UCHAR)(1u << (i - 2));
            WriteCmos(reg, pattern); /* cli-bounded: O(1) CMOS port I/O (18x10) */
            bad |= (UCHAR)(ReadCmos(reg) ^ pattern); /* cli-bounded: O(1) CMOS port I/O */
        }
        WriteCmos(reg, old); /* cli-bounded: O(1) CMOS port I/O */
        b->CmosFreeBad[n] = bad;
    }
    b->CmosTested = 1;
    restore_flags(flags);
}
#endif

void BootMarksDone(void) {
    BootMarksOn = FALSE;
    ShutdownMarksOnly = FALSE;
#if H720_PROBE1
    TestCmosBits();
#endif
    WriteCmos(0x71, (UCHAR)H720Hang.BootSeq);
    WriteCmos(0x72, 0);
#if H720_PROBE1 && H720_WATCHDOG
    WriteCmos(0x60, 0);
    WriteCmos(0x6C, 0);
    WriteCmos(0x6D, 0);
#endif
    WriteCmos(0x70, 'T');
    TitleRunning = TRUE;
}

// The step marks: one byte each, so a step's address names it. Distinct values keep them out of .bss and apart in the image.
const char H720StepMarks[48] = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
                                21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
                                41, 42, 43, 44, 45, 46, 47, 48};

XK_PERSIST H720_HANG_BLOCK H720Hang; // kept across quick reboots (in the persisted section: no page of its own)
#if H720_WATCHDOG
XK_PERSIST wd_hb_t H720WdHb;     // #763 slice 2 (wd_rb.h): the heartbeat block beside H7RB, kept across quick reboots like H720Hang
XK_PERSIST ULONG H720H7Rb[4];    // #763 / #987 dedicated 16 B H7RB carrier (export 450 oxos_h7rb; never aliases wd_rb_t 448)
XK_PERSIST UCHAR H720H7Pk[2048]; // #763 / #987 dedicated 2048 B H7PK carrier (export 451 oxos_h7pk; survives warm reboot without LaunchDataPage)
XK_PERSIST UCHAR H720Cmos60[16]; // #1476 raw Cerbios-safe CMOS 0x60..0x6F snapshot taken at STEP_ENTRY before any clear
#endif

void BootStep(ULONG Step) {
    if (BootMarksOn)
        LastStep = Step + 1;
    BootMark(&H720StepMarks[Step]);
}

void BootMarksResume(void) {
    ULONG flags = save_flags_cli();
    if (ReadCmos(0x70) != 'T') { /* cli-bounded: O(1) CMOS port I/O */
        restore_flags(flags);
        return;
    }
    BootMarkCount = 0; // the next mark writes 'P' again
    LastMarkTick = WatchdogTicks;
    WriteCmos(0x77, 0);
    ShutdownMarksOnly = TRUE;
    BootMarksOn = TRUE;
    TitleRunning = FALSE;
    restore_flags(flags);
}

// KiQuickReboot, after the quiesce and before the data is restored (which zeroes the flags the marks need): the last mark of a shutdown that went through.
void KiQuickRebootMark(void) {
    BootStep(STEP_JUMP);
}

static ULONG Cmos32(UCHAR At) {
    ULONG v = 0;
    for (int i = 0; i < 4; i++)
        v |= (ULONG)ReadCmos((UCHAR)(At + i)) << (8 * i);
    return v;
}

static void TakeHangRecord(UCHAR Kind) {
    H720_HANG_BLOCK *b = &H720Hang;
    H720_HANG_RECORD r = {0};
    r.Kind = Kind;
    switch (Kind) {
    case 'P': {
        ULONG mark = Cmos32(0x71);
        bool stall = ReadCmos(0x77) == 'W';
        if (mark == (ULONG)&H720StepMarks[STEP_JUMP] && !stall)
            return; // the shutdown reached the jump into the restarted kernel: not a hang
        r.W[0] = mark;
        r.W[1] = (ULONG)(ReadCmos(0x75) | (ReadCmos(0x76) << 8));
        r.W[2] = stall ? 1u : 0u;
        if (stall) {
            r.W[3] = Cmos32(0x78);
            r.W[4] = ReadCmos(0x7C);
            r.W[5] = ReadCmos(0x7D);
        }
        break;
    }
    case 'X':
        r.W[0] = ReadCmos(0x71);
        r.W[1] = Cmos32(0x72);
        r.W[2] = Cmos32(0x76);
        r.W[3] = Cmos32(0x7A);
        r.W[4] = ReadCmos(0x7E);
        break;
    case 'Y':
        r.W[0] = ReadCmos(0x71);
        r.W[1] = Cmos32(0x72);
        r.W[2] = Cmos32(0x76);
        break;
    default: // 'B'
        r.W[0] = Cmos32(0x71);
        r.W[1] = Cmos32(0x75);
        r.W[2] = Cmos32(0x79);
        r.W[3] = ReadCmos(0x7D);
        break;
    }
    ULONG slot = b->Taken ? (b->Newest ^ 1) : 0;
    r.Seq = b->BootSeq;
    b->Rec[slot] = r;
    b->Newest = slot;
    b->Taken++;
    b->CleanSince = 0;
}

void TakePreviousBootMarks(void) {
    // The hang block first: a quick reboot keeps it, a cold start finds zeros (or junk without the magic).
    H720_HANG_BLOCK *b = &H720Hang;
    if (b->Magic != H720_HANG_MAGIC || b->Size != sizeof(*b)) {
        memset(b, 0, sizeof(*b));
        b->Magic = H720_HANG_MAGIC;
        b->Size = sizeof(*b);
    }
    b->BootSeq++;
#if H720_WATCHDOG
    for (int i = 0; i < 16; i++)
        H720Cmos60[i] = ReadCmos((UCHAR)(0x60 + i));
    WdHbBootInit(&H720WdHb); // #763 slice 2: a cold start's block is made; a quick reboot keeps a latched record for the game to take
#endif
    UCHAR last = ReadCmos(0x70);
    b->LastMarkSeen = (last == 'P' || last == 'T' || last == 'X' || last == 'Y' || last == 'B') ? last : 0;
    b->HungSeq = b->HungRun = 0;
    memset(b->HungEip, 0, sizeof(b->HungEip));
    b->HungIrql = b->HungIdle = b->HungSamples = 0;
    b->CmosTested = 0;
    if (last == 'T') { // which title was running, and for how long
        b->HungSeq = ReadCmos(0x71);
        b->HungRun = ReadCmos(0x72);
#if H720_PROBE1
#if H720_WATCHDOG
        if (!b->HungRun)
            b->HungRun = ReadCmos(0x60); // recover HungRun if host BIOS zeroed 0x72 (#763)
#endif
        if (b->HungRun) { // the first tick (4 s) writes the samples before it writes 0x72
            UCHAR packed[7];
            for (int i = 0; i < 7; i++)
                packed[i] = ReadCmos(HANG_SAMPLE_CMOS[i]);
            b->HungEip[0] = Cmos32(0x78);
            HangUnpackSamples(packed, &b->HungEip[1], &b->HungEip[2]);
            UCHAR at = ReadCmos(0x7C);
            b->HungIrql = HangUnpackIrql(at);
            b->HungIdle = HangUnpackIdle(at);
            b->HungSamples = b->HungRun > 3 ? 3 : b->HungRun;
        }
#if H720_WATCHDOG
        else {
            UCHAR earlyTicks = ReadCmos(0x6C);
            if (earlyTicks) {
                b->HungEip[0] = Cmos32(0x68);
                b->HungSamples = 1;
                b->HungPad = earlyTicks; // 256 ms ticks before < 4 s lockup (#1476)
                WriteCmos(0x6C, 0);
            }
        }
#endif
#endif
    }
    if (last == 'P' || last == 'X' || last == 'Y' || last == 'B')
        TakeHangRecord(last);
    else
        b->CleanSince++;
#if H720_PROBE1 && H720_WATCHDOG
    { // Capture Cerbios-safe cold-reset / trap reason from CMOS 0x61..0x67 (#763 / #1476).
        UCHAR cr = ReadCmos(0x61);
        if (cr == 'E' || cr == 'F' || cr == 'S' || cr == 'G' || cr == 'R' || cr == 'P' || cr == 'W') {
            H720_HANG_RECORD r = {0};
            r.Seq = b->BootSeq;
            r.Kind = cr;
            r.W[0] = ReadCmos(0x62) | ((ULONG)ReadCmos(0x67) << 8);
            r.W[1] = Cmos32(0x63);
            ULONG slot = b->Taken ? (b->Newest ^ 1) : 0;
            b->Rec[slot] = r;
            b->Newest = slot;
            b->Taken++;
            WriteCmos(0x61, 0);
        }
    }
#endif
#if XK_DEBUG_SERIAL
    if (ReadCmos(0x70) == 'P') {
        PrevMarkFound = true;
        for (int i = 0; i < 4; i++)
            PrevMark |= (ULONG)ReadCmos((UCHAR)(0x71 + i)) << (8 * i);
        PrevMarkCount = (ULONG)(ReadCmos(0x75) | (ReadCmos(0x76) << 8));
        if (ReadCmos(0x77) == 'W') {
            PrevStallFound = true;
            for (int i = 0; i < 4; i++)
                PrevStallEip |= (ULONG)ReadCmos((UCHAR)(0x78 + i)) << (8 * i);
            PrevStallIrql = ReadCmos(0x7C);
            PrevStallSeconds = ReadCmos(0x7D);
        }
    }
#endif
    if (last != 'X' && last != 'Y' && last != 'B') // those records keep data in 0x77 until ReportLastWords has shown it
        WriteCmos(0x77, 0);                        // else a stall record of the last start ('P' or 'T') is stale now
    if (last != 'X' && last != 'Y' && last != 'B')
        BootMarksOn = TRUE; // else the fault record stays until ReportLastWords has shown it
}

void ReportPreviousBootMarks(void) {
#if XK_DEBUG_SERIAL
    if (PrevMarkFound) {
        XK_SERIAL("*** previous boot stopped in start-up: last mark %08lx (mark %lu; the address of a log line's format string in that boot's image)\n",
                  PrevMark, PrevMarkCount);
    }
    if (PrevMarkFound) {
        XK_SERIAL("*** previous boot's last mark was set from a function called at %08lx (if that boot recorded it)\n", PrevMarkCaller);
    }
    if (PrevStallFound) {
        XK_SERIAL("*** previous boot's start-up watchdog: %lu s after that mark the clock interrupt still ran, last interrupted eip %08lx at IRQL %lu\n",
                  PrevStallSeconds, PrevStallEip, PrevStallIrql);
    } else if (PrevMarkFound) {
        XK_SERIAL("*** previous boot's start-up watchdog: no record (the clock interrupt stopped, or start-up had not stalled for 3 s)\n");
    }
#endif
}
#endif // !(H720_BESPOKE && !H720_WATCHDOG)
