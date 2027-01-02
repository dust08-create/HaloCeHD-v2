package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"
)

// TestXbeCompactPatchHost compiles and runs a real C11 host test directly
// against oxos/kernel/src/titles/xbe_compact_patch.h covering:
//  1. BLOCKER 1: ApplyPatches spanning H7MAP dead pages (zero dead-page writes)
//     + raw-offset SizeOfRawData > VirtualSize clamping & 32-bit wrap guard.
//  2. BLOCKER 2: XkProtectCompactedRange skipping dead pages and protecting
//     every contiguous live run (rejecting any call touching a dead page).
//  3. BLOCKER 3: XkValidateXbeSectionBounds & XkH7MapRangeHasDead 32-bit wrap,
//     out-of-image bounds, and 0-live-page edge cases.
func TestXbeCompactPatchHost(t *testing.T) {
	cc, err := exec.LookPath("gcc")
	if err != nil {
		cc, err = exec.LookPath("clang")
	}
	if err != nil {
		t.Fatalf("no host C compiler (gcc/clang) found in PATH: %v", err)
	}

	incDir, err := filepath.Abs(filepath.Join("..", "..", "oxos", "kernel", "src"))
	if err != nil {
		t.Fatal(err)
	}
	tmp := t.TempDir()
	src := filepath.Join(tmp, "test_xbe_compact_patch.c")
	bin := filepath.Join(tmp, "test_xbe_compact_patch")
	if runtime.GOOS == "windows" {
		bin += ".exe"
	}

	const harness = `#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <titles/xbe_compact_patch.h>

#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); return 1; } } while (0)

typedef struct {
    uint8_t *buf;
    uint32_t baseVa;
    uint32_t size;
    const uint8_t *h7map;
    uint32_t h7mapPages;
    int faults;
    int oob;
} SimMem;

static void simWrite(uint32_t dstVa, const uint8_t *src, uint32_t len, void *ctx) {
    SimMem *m = (SimMem *)ctx;
    if (dstVa < m->baseVa || len > m->size || dstVa - m->baseVa > m->size - len) {
        m->oob++;
        return;
    }
    for (uint32_t i = 0; i < len; i++) {
        uint32_t va = dstVa + i;
        uint32_t p = (va - XK_H7MAP_XBE_BASE) >> 12;
        if (XkH7MapPageDead(m->h7map, m->h7mapPages, p)) {
            m->faults++;
            return;
        }
    }
    memcpy(m->buf + (dstVa - m->baseVa), src, len);
}

typedef struct {
    uint8_t protectedPages[16];
    const uint8_t *h7map;
    uint32_t h7mapPages;
    int deadTouches;
    int calls;
} SimProt;

static void simProtect(uint32_t startVa, uint32_t size, void *ctx) {
    SimProt *sp = (SimProt *)ctx;
    sp->calls++;
    uint32_t p0 = (startVa - XK_H7MAP_XBE_BASE) >> 12;
    uint32_t p1 = ((startVa + size - 1u) - XK_H7MAP_XBE_BASE) >> 12;
    for (uint32_t p = p0; p <= p1; p++) {
        if (XkH7MapPageDead(sp->h7map, sp->h7mapPages, p)) {
            sp->deadTouches++;
            return;
        }
        if (p < 16)
            sp->protectedPages[p]++;
    }
}

int main(void) {
    // 8-page image starting at XBE_BASE (0x10000..0x18000):
    // pages 0,1 live; page 2 dead; pages 3,4 live; page 5 dead; page 6 live; page 7 dead.
    uint8_t h7map[1] = { (uint8_t)((1u << 2) | (1u << 5) | (1u << 7)) };
    uint32_t h7pages = 8;

    // 1. Bounds & wrap tests (BLOCKER 3)
    CHECK(XkValidateXbeSectionBounds(0x11000u, 0x3000u, 0x8000u), "valid section");
    CHECK(!XkValidateXbeSectionBounds(0x0F000u, 0x1000u, 0x8000u), "below XBE_BASE rejected");
    CHECK(!XkValidateXbeSectionBounds(0x17000u, 0x2000u, 0x8000u), "past image end rejected");
    CHECK(!XkValidateXbeSectionBounds(0xFFFFF001u, 0x2000u, 0x8000u), "VA+Size wrap rejected");
    CHECK(!XkValidateXbeSectionBounds(0x11000u, 0x1000u, 0xFFFF8000u), "sizeOfImage wrap rejected");
    CHECK(XkValidateXbeSectionBounds(0x0u, 0x0u, 0x8000u), "zero-size section allowed");

    CHECK(XkH7MapRangeHasDead(h7map, h7pages, 0x11000u, 0x3000u), "range spanning dead p2 detected");
    CHECK(!XkH7MapRangeHasDead(h7map, h7pages, 0x10000u, 0x2000u), "live-only range");
    CHECK(!XkH7MapRangeHasDead(h7map, h7pages, 0xFFFFF000u, 0x2000u), "startVa+size wrap returns false safely");

    // 2. ApplyPatches spanning dead page 2 + raw-offset clamping (SizeOfRawData > VirtualSize) + wrap (BLOCKER 1)
    uint8_t secMem[0x4000];
    memset(secMem, 0xAA, sizeof(secMem));
    SimMem sim = { secMem, 0x11000u, 0x3200u, h7map, h7pages, 0, 0 }; // section 0x11000..0x14200 (p1 live, p2 dead, p3 live, p4 live partial)
    uint8_t patchData[0x2200];
    memset(patchData, 0x55, sizeof(patchData));

    XK_COMPACT_PATCH_REC recs[3] = {
        // Record 0 (VA): spans p1 tail (0x11FF0..0x12000), ALL of dead p2 (0x12000..0x13000), and p3 head (0x13000..0x13010)
        { 0x11FF0u, 0x1020u, XK_H7MAP_REC_VA, 0u, 0u },
        // Record 1 (raw): section has SizeOfRawData=0x4000 > VirtualSize=0x3200; patch targets raw 0x1000+0x31F0..0x1000+0x3400
        // Must clamp strictly to VirtualSize (0x141F0..0x14200), ZERO OOB writes past 0x3200!
        { 0x41F0u, 0x210u, 0u, 0u, 0u },
        // Record 2 (raw wrap): PointerToRawData overflow guard check via huge offset
        { 0xFFFFFFF0u, 0x20u, 0u, 0u, 0u }
    };
    uint32_t applied = XkApplySectionPatches(
        0x11000u, 0x3200u, 0x1000u, 0x4000u,
        recs, 3, patchData, sizeof(patchData),
        h7map, h7pages, simWrite, &sim
    );
    CHECK(applied == 2, "2 valid records applied");
    CHECK(sim.faults == 0, "zero Ring-0 #PF writes to dead H7MAP page 2");
    CHECK(sim.oob == 0, "zero OOB writes past VirtualSize when SizeOfRawData > VirtualSize");
    CHECK(secMem[0x0FF0] == 0x55 && secMem[0x0FFF] == 0x55, "p1 tail patched");
    CHECK(secMem[0x1000] == 0xAA && secMem[0x1FFF] == 0xAA, "dead p2 untouched");
    CHECK(secMem[0x2000] == 0x55 && secMem[0x200F] == 0x55, "p3 head patched");
    CHECK(secMem[0x31F0] == 0x55 && secMem[0x31FF] == 0x55, "clamped raw tail patched");
    CHECK(secMem[0x3200] == 0xAA, "byte immediately past VirtualSize untouched");

    // 3. Compacted RO protection skipping dead pages 2, 5, 7 (BLOCKER 2)
    SimProt sp;
    memset(&sp, 0, sizeof(sp));
    sp.h7map = h7map;
    sp.h7mapPages = h7pages;
    XkProtectCompactedRange(0x11000u, 0x18000u, h7map, h7pages, simProtect, &sp);
    CHECK(sp.deadTouches == 0, "NtProtectVirtualMemory never called on dead pages");
    CHECK(sp.calls == 3, "exact 3 contiguous live runs: [p1], [p3..p4], [p6]");
    CHECK(sp.protectedPages[1] == 1 && sp.protectedPages[2] == 0 &&
          sp.protectedPages[3] == 1 && sp.protectedPages[4] == 1 &&
          sp.protectedPages[5] == 0 && sp.protectedPages[6] == 1 && sp.protectedPages[7] == 0,
          "every live page protected once and every dead page skipped");

    // 4. All-dead range (0 live pages)
    uint8_t allDead[1] = { 0xFFu };
    memset(&sp, 0, sizeof(sp));
    sp.h7map = allDead;
    sp.h7mapPages = 8;
    XkProtectCompactedRange(0x11000u, 0x14000u, allDead, 8, simProtect, &sp);
    CHECK(sp.calls == 0 && sp.deadTouches == 0, "all-dead RO section issues 0 protect calls");

    return 0;
}
`
	if err := os.WriteFile(src, []byte(harness), 0644); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command(cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I"+incDir, src, "-o", bin).CombinedOutput(); err != nil {
		t.Fatalf("compile host test (%s): %v\n%s", cc, err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("host test failed: %v\n%s", err, out)
	}
}
