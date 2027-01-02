package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"halo720/tools/ratchet"
)

func encodeKProfBlock(blk KProfBlock) []byte {
	b := make([]byte, kprofBlockSize)
	le := binary.LittleEndian
	magic := blk.Magic
	if magic == 0 {
		magic = kprofMagic
	}
	ver := blk.Version
	if ver == 0 {
		ver = kprofVersion
	}
	sz := blk.Size
	if sz == 0 {
		sz = kprofBlockSize
	}
	sc := blk.SlotCount
	if sc == 0 {
		sc = kprofSlotCount
	}
	le.PutUint32(b[0x00:], magic)
	le.PutUint32(b[0x04:], ver)
	le.PutUint32(b[0x08:], sz)
	le.PutUint32(b[0x0C:], sc)
	le.PutUint32(b[0x10:], blk.Enabled)
	le.PutUint32(b[0x14:], blk.PmuMode)
	le.PutUint32(b[0x18:], blk.ResetSeq)
	le.PutUint32(b[0x1C:], blk.AppliedResetSeq)
	le.PutUint32(b[0x20:], blk.ActivePmuMode)
	le.PutUint32(b[0x24:], blk.PmuPresent)
	le.PutUint32(b[0x28:], blk.BenchReportAddr)
	for _, sl := range blk.Slots {
		if sl.Index < 0 || sl.Index >= kprofSlotCount {
			continue
		}
		off := kprofSlotsOff + sl.Index*kprofSlotSize
		copy(b[off:off+23], sl.Name)
		le.PutUint32(b[off+0x18:], sl.Calls)
		le.PutUint32(b[off+0x1C:], sl.Reserved)
		le.PutUint64(b[off+0x20:], sl.TotalCyc)
		le.PutUint32(b[off+0x28:], sl.MinCyc)
		le.PutUint32(b[off+0x2C:], sl.MaxCyc)
		le.PutUint64(b[off+0x30:], sl.Pmc0Sum)
		le.PutUint64(b[off+0x38:], sl.Pmc1Sum)
	}
	return b
}

func encodeKBenchReport(rep KBenchReport) []byte {
	b := make([]byte, kbenchReportSize)
	le := binary.LittleEndian
	magic := rep.Magic
	if magic == 0 {
		magic = kbenchMagic
	}
	ver := rep.Version
	if ver == 0 {
		ver = kbenchVersion
	}
	sz := rep.Size
	if sz == 0 {
		sz = kbenchReportSize
	}
	cnt := rep.Count
	if cnt == 0 && len(rep.Items) > 0 {
		cnt = uint32(len(rep.Items))
	}
	le.PutUint32(b[0x00:], magic)
	le.PutUint32(b[0x04:], ver)
	le.PutUint32(b[0x08:], sz)
	le.PutUint32(b[0x0C:], rep.PmuMode)
	le.PutUint32(b[0x10:], cnt)
	le.PutUint32(b[0x14:], rep.Status)
	le.PutUint32(b[0x18:], rep.CpuKhz)
	le.PutUint32(b[0x1C:], rep.PmuPresent)
	for i, it := range rep.Items {
		if i >= kbenchMaxItems {
			break
		}
		off := kbenchItemsOff + i*kbenchItemSize
		b[off+0x00] = it.CatId
		b[off+0x01] = it.Flags
		copy(b[off+0x04:off+0x1F], it.Name)
		le.PutUint32(b[off+0x20:], it.Iters)
		le.PutUint32(b[off+0x24:], it.BytesPerOp)
		le.PutUint64(b[off+0x28:], it.TotalCyc)
		le.PutUint32(b[off+0x30:], it.MinCyc)
		le.PutUint32(b[off+0x34:], it.MaxCyc)
		le.PutUint64(b[off+0x38:], it.Pmc0)
		le.PutUint64(b[off+0x40:], it.Pmc1)
	}
	return b
}

func TestKProfBlockDecode(t *testing.T) {
	raw := encodeKProfBlock(KProfBlock{
		Enabled:         1,
		PmuMode:         0,
		ResetSeq:        3,
		AppliedResetSeq: 3,
		ActivePmuMode:   0,
		PmuPresent:      1,
		BenchReportAddr: 0x80045000,
		Slots: []KProfSlot{
			{Index: 0, Name: "memcpy", Calls: 100, TotalCyc: 500000, MinCyc: 4200, MaxCyc: 9100, Pmc0Sum: 400000, Pmc1Sum: 1500},
			{Index: 12, Name: "KfRaiseIrql", Calls: 4000, TotalCyc: 120000, MinCyc: 22, MaxCyc: 90, Pmc0Sum: 96000, Pmc1Sum: 40},
		},
	})
	blk, err := decodeKProfBlock(raw)
	if err != nil {
		t.Fatalf("decodeKProfBlock: %v", err)
	}
	if blk.Enabled != 1 || blk.ResetSeq != 3 || blk.AppliedResetSeq != 3 || blk.PmuPresent != 1 || blk.BenchReportAddr != 0x80045000 {
		t.Fatalf("unexpected header: %+v", blk)
	}
	if s := blk.Slots[0]; s.Name != "memcpy" || s.Calls != 100 || s.TotalCyc != 500000 || s.MinCyc != 4200 || s.MaxCyc != 9100 || s.Pmc0Sum != 400000 || s.Pmc1Sum != 1500 {
		t.Fatalf("slot 0 mismatch: %+v", s)
	}
	if s := blk.Slots[12]; s.Name != "KfRaiseIrql" || s.Calls != 4000 || s.TotalCyc != 120000 {
		t.Fatalf("slot 12 mismatch: %+v", s)
	}

	// Validation rejections.
	if _, err := decodeKProfBlock(raw[:100]); err == nil {
		t.Fatal("expected short buffer error")
	}
	bad := append([]byte(nil), raw...)
	bad[0] ^= 1
	if _, err := decodeKProfBlock(bad); err == nil {
		t.Fatal("expected bad magic error")
	}
	bad = append([]byte(nil), raw...)
	binary.LittleEndian.PutUint32(bad[0x04:], 2)
	if _, err := decodeKProfBlock(bad); err == nil {
		t.Fatal("expected bad version error")
	}
	bad = append([]byte(nil), raw...)
	binary.LittleEndian.PutUint32(bad[0x08:], 0x400)
	if _, err := decodeKProfBlock(bad); err == nil {
		t.Fatal("expected bad size error")
	}
}

func TestKBenchReportDecode(t *testing.T) {
	raw := encodeKBenchReport(KBenchReport{
		PmuMode:    0,
		Status:     kbenchStatusComplete,
		CpuKhz:     733333,
		PmuPresent: 1,
		Items: []KBenchItem{
			{CatId: 0, Flags: kbenchItemOK, Name: "memcpy_64k", Iters: 64, BytesPerOp: 65536, TotalCyc: 6400000, MinCyc: 98000, MaxCyc: 105000, Pmc0: 5120000, Pmc1: 6400},
			{CatId: 3, Flags: kbenchItemSkipped, Name: "cci_lz4_64k"},
			{CatId: 4, Flags: kbenchItemOK, Name: "qpc_read", Iters: 1024, TotalCyc: 51200, MinCyc: 45, MaxCyc: 70, Pmc0: 40960, Pmc1: 12},
		},
	})
	rep, err := decodeKBenchReport(raw)
	if err != nil {
		t.Fatalf("decodeKBenchReport: %v", err)
	}
	if rep.Count != 3 || rep.Status != kbenchStatusComplete || rep.CpuKhz != 733333 || rep.PmuPresent != 1 {
		t.Fatalf("unexpected header: %+v", rep)
	}
	if it := rep.Items[0]; it.Category != "bulk_mem" || it.Name != "memcpy_64k" || it.Iters != 64 || it.BytesPerOp != 65536 || it.TotalCyc != 6400000 || it.Pmc0 != 5120000 || it.Pmc1 != 6400 {
		t.Fatalf("item 0 mismatch: %+v", it)
	}
	if it := rep.Items[1]; it.Category != "storage_fs_cci" || it.Flags != kbenchItemSkipped {
		t.Fatalf("item 1 mismatch: %+v", it)
	}
	if it := rep.Items[2]; it.Category != "hw_loader" || it.Name != "qpc_read" || it.TotalCyc != 51200 {
		t.Fatalf("item 2 mismatch: %+v", it)
	}

	// Validation rejections.
	if _, err := decodeKBenchReport(raw[:64]); err == nil {
		t.Fatal("expected short buffer error")
	}
	bad := append([]byte(nil), raw...)
	bad[0] ^= 0xFF
	if _, err := decodeKBenchReport(bad); err == nil {
		t.Fatal("expected bad magic error")
	}
	bad = append([]byte(nil), raw...)
	binary.LittleEndian.PutUint32(bad[0x10:], kbenchMaxItems+1)
	if _, err := decodeKBenchReport(bad); err == nil {
		t.Fatal("expected count > max error")
	}
}

func TestKBenchStatsAndABComparison(t *testing.T) {
	if got := kbenchMedian(xfl{30, 10, 20}); got != 20 {
		t.Fatalf("median odd = %v, want 20", got)
	}
	if got := kbenchMedian(xfl{40, 10, 30, 20}); got != 25 {
		t.Fatalf("median even = %v, want 25", got)
	}
	if got := kbenchMAD(xfl{100, 102, 104}); math.Abs(got-2.0) > 1e-9 {
		t.Fatalf("MAD = %v, want 2", got)
	}

	// Category parsing.
	if m, err := parseKBenchCats("all"); err != nil || m != 0x3F {
		t.Fatalf("all mask: %#x %v", m, err)
	}
	if m, err := parseKBenchCats("bulk_mem, hw_loader"); err != nil || m != 0x11 {
		t.Fatalf("subset mask: %#x %v", m, err)
	}
	if m, err := parseKBenchCats("game_load"); err != nil || m != 0x20 {
		t.Fatalf("game_load mask: %#x %v", m, err)
	}
	if _, err := parseKBenchCats("bulk_mem,nonexistent"); err == nil {
		t.Fatal("expected error for invalid category")
	}

	mkRep := func(m0, m1, qpc uint64) *KBenchReport {
		return &KBenchReport{
			PmuMode: 0, Status: kbenchStatusComplete, CpuKhz: 733333, PmuPresent: 1,
			Items: []KBenchItem{
				{CatId: 0, Flags: kbenchItemOK, Name: "memcpy_64k", Iters: 100, BytesPerOp: 65536, TotalCyc: m0 * 100, MinCyc: uint32(m0), MaxCyc: uint32(m0), Pmc0: m0 * 80, Pmc1: 1000},
				{CatId: 0, Flags: kbenchItemOK, Name: "memset_64k", Iters: 100, BytesPerOp: 65536, TotalCyc: m1 * 100, MinCyc: uint32(m1), MaxCyc: uint32(m1), Pmc0: m1 * 80, Pmc1: 500},
				{CatId: 4, Flags: kbenchItemOK, Name: "qpc_read", Iters: 1000, TotalCyc: qpc * 1000, MinCyc: uint32(qpc), MaxCyc: uint32(qpc), Pmc0: qpc * 500, Pmc1: 10},
			},
		}
	}

	// Base: memcpy=10000 (MAD=100 -> 1% noise), memset=5000 (MAD=0), qpc=50 (MAD=0)
	baseReps := []*KBenchReport{mkRep(9900, 5000, 50), mkRep(10000, 5000, 50), mkRep(10100, 5000, 50)}
	// Head: memcpy=9600 (+4.167% speedup), memset=5000 (0% speedup) -> geomean ratio = sqrt(10000/9600) = 1.02062 -> +206 bps!
	//       qpc=52 (-3.846% slowdown -> -385 bps)
	headReps := []*KBenchReport{mkRep(9600, 5000, 52), mkRep(9600, 5000, 52), mkRep(9600, 5000, 52)}

	cats, baseAgg, headAgg := compareKBenchAB(baseReps, headReps)
	if len(baseAgg) != 3 || len(headAgg) != 3 || len(cats) != 2 {
		t.Fatalf("unexpected counts: base=%d head=%d cats=%d", len(baseAgg), len(headAgg), len(cats))
	}
	if math.Abs(baseAgg[0].MedCycPerOp-10000) > 1e-6 || math.Abs(baseAgg[0].MADCycPerOp-100) > 1e-6 {
		t.Fatalf("baseAgg[0] med/mad wrong: %+v", baseAgg[0])
	}
	if cats[0].Category != "bulk_mem" || cats[0].DeltaBps != 206 {
		t.Fatalf("bulk_mem expected DeltaBps=+206, got %+v", cats[0])
	}
	// Noise for bulk_mem: item0 rel=0.01, item1 rel=0 -> RMS = sqrt(0.0001/2) = 0.007071 -> 71 bps.
	if cats[0].NoiseBps != 71 {
		t.Fatalf("bulk_mem expected NoiseBps=71, got %+v", cats[0])
	}
	if cats[1].Category != "hw_loader" || cats[1].DeltaBps != -385 || cats[1].NoiseBps != 0 {
		t.Fatalf("hw_loader expected DeltaBps=-385 NoiseBps=0, got %+v", cats[1])
	}
}

// TestKernelReceiptSchemaCompatibility verifies that xbx kbench's saved receipt JSON
// unmarshals cleanly into tools/h7/cmd_merge.go's exact kernelReceipt schema.
func TestKernelReceiptSchemaCompatibility(t *testing.T) {
	state := t.TempDir()
	t.Setenv("H7_STATE", state)

	cats := []KBenchCategoryResult{
		{Category: "bulk_mem", BaseCyc: 10000, HeadCyc: 9700, DeltaBps: 309, NoiseBps: 12, Items: 12},
		{Category: "alloc_mm", BaseCyc: 800, HeadCyc: 790, DeltaBps: 126, NoiseBps: 10, Items: 6},
		{Category: "sched_sync", BaseCyc: 500, HeadCyc: 495, DeltaBps: 101, NoiseBps: 8, Items: 7},
		{Category: "storage_fs_cci", BaseCyc: 2000, HeadCyc: 1960, DeltaBps: 204, NoiseBps: 15, Items: 8},
		{Category: "hw_loader", BaseCyc: 600, HeadCyc: 594, DeltaBps: 101, NoiseBps: 8, Items: 4},
		{Category: "game_load", BaseCyc: 5000000, HeadCyc: 4900000, DeltaBps: 204, NoiseBps: 18, Items: 2},
	}
	bank := ratchet.JudgeKernelBank(ratchet.KernelBankInput{
		Categories:    kernelBankSamples(cats),
		BaseKeptBytes: 151552,
		HeadKeptBytes: 147456, // -4096 B = +100 size pts
		BankPts:       50,
	})
	rec := KBenchABReceipt{
		OK:            bank.Verdict == "PASS",
		Mode:          "ab",
		BaseTag:       "tbase",
		HeadTag:       "thead",
		BaseSHA:       "1111111122222222",
		HeadSHA:       "abcdef1234567890",
		Samples:       3,
		PmuMode:       0,
		BaseKeptBytes: 151552,
		HeadKeptBytes: 147456,
		Categories:    cats,
		Bank:          bank,
	}
	p, err := saveKernelReceipt(rec.HeadSHA, rec)
	if err != nil {
		t.Fatalf("saveKernelReceipt: %v", err)
	}
	wantPath := filepath.Join(state, "receipts", "kernel_ab_abcdef12.json")
	if p != wantPath {
		t.Fatalf("receipt path = %q, want %q", p, wantPath)
	}

	// Exact mirror of tools/h7/cmd_merge.go kernelReceipt + tools/h7/verdict.go KernelCategoryStamp.
	type h7CatStamp struct {
		Category string `json:"category"`
		BaseCyc  int64  `json:"base_cyc,omitempty"`
		HeadCyc  int64  `json:"head_cyc,omitempty"`
		DeltaBps int64  `json:"delta_bps"`
		NoiseBps int64  `json:"noise_bps"`
	}
	type h7KernelReceipt struct {
		OK              bool         `json:"ok"`
		Mode            string       `json:"mode"`
		BaseSHA         string       `json:"base_sha"`
		HeadSHA         string       `json:"head_sha"`
		BaseKeptBytes   int64        `json:"base_kept_bytes"`
		HeadKeptBytes   int64        `json:"head_kept_bytes"`
		Categories      []h7CatStamp `json:"categories"`
		ChangedBranches int          `json:"changed_branches"`
		HitBranches     int          `json:"hit_branches"`
		BranchCovBps    int          `json:"branch_cov_bps"`
	}
	raw, err := os.ReadFile(p)
	if err != nil {
		t.Fatalf("read receipt: %v", err)
	}
	var got h7KernelReceipt
	if err := json.Unmarshal(raw, &got); err != nil {
		t.Fatalf("unmarshal into h7 kernelReceipt: %v\n%s", err, raw)
	}
	if !got.OK || got.Mode != "ab" || got.BaseSHA != rec.BaseSHA || got.HeadSHA != rec.HeadSHA ||
		got.BaseKeptBytes != 151552 || got.HeadKeptBytes != 147456 || len(got.Categories) != 6 {
		t.Fatalf("h7 schema mismatch: %+v", got)
	}
	if got.Categories[0].Category != "bulk_mem" || got.Categories[0].BaseCyc != 10000 || got.Categories[0].HeadCyc != 9700 ||
		got.Categories[0].DeltaBps != 309 || got.Categories[0].NoiseBps != 12 {
		t.Fatalf("h7 category[0] mismatch: %+v", got.Categories[0])
	}

	// Verify LOCALAPPDATA fallback resolves to h7v2/state/receipts.
	la := t.TempDir()
	t.Setenv("H7_STATE", "")
	t.Setenv("LOCALAPPDATA", la)
	p2, err := saveKernelReceipt("deadbeef99", rec)
	want2 := filepath.Join(la, "h7v2", "state", "receipts", "kernel_ab_deadbeef.json")
	if err != nil || p2 != want2 {
		t.Fatalf("LOCALAPPDATA fallback = %q (%v), want %q", p2, err, want2)
	}
	if _, err := saveKernelReceipt("../escape", rec); err == nil {
		t.Fatal("expected unsafe SHA to fail")
	}
}

func setupKProfEnv(t *testing.T) (*cmdEnv, map[string]uint32) {
	t.Helper()
	oldSettle, oldWarm := kbenchSettleFrames, kbenchWarmupPasses
	oldGP, oldGPPoll := kbenchDefaultGameplayFrames, kbenchGameplayPoll
	oldZC, oldZAddr, oldZStride := zcacheClearEnabled, zcacheTableAddr, zcacheSlotStride
	kbenchSettleFrames, kbenchWarmupPasses = 0, 0
	kbenchDefaultGameplayFrames, kbenchGameplayPoll = 0, 5*time.Millisecond
	t.Cleanup(func() {
		kbenchSettleFrames, kbenchWarmupPasses = oldSettle, oldWarm
		kbenchDefaultGameplayFrames, kbenchGameplayPoll = oldGP, oldGPPoll
		zcacheClearEnabled, zcacheTableAddr, zcacheSlotStride = oldZC, oldZAddr, oldZStride
	})
	e := newCmdEnv(t)
	e.f.mem = make([]byte, 0x4000)

	const (
		aKProfPtr   = fakeBase + 0x100
		aKBenchPtr  = fakeBase + 0x104
		aKBenchReq  = fakeBase + 0x108
		aKBenchCat  = fakeBase + 0x10C
		aKBenchPmu  = fakeBase + 0x110
		aKBenchSeq  = fakeBase + 0x114
		aKBenchRc   = fakeBase + 0x118
		aKProfBlk   = fakeBase + 0x1000 // 0x840 B -> ends at 0x1840
		aKBenchRep  = fakeBase + 0x2000 // 0xB60 B -> ends at 0x2B60
	)
	syms := rlSyms(map[string]uint32{
		"xl_tick":      fakeBase + 0x50,
		"g_kprof_ptr":  aKProfPtr,
		"g_kbench_ptr": aKBenchPtr,
		"g_kbench_req": aKBenchReq,
		"g_kbench_cat": aKBenchCat,
		"g_kbench_pmu": aKBenchPmu,
		"g_kbench_seq": aKBenchSeq,
		"g_kbench_rc":  aKBenchRc,
	})
	e.nm("tfake", syms)
	e.nm("tbase", syms)
	e.nm("thead", syms)

	le := binary.LittleEndian
	le.PutUint32(e.f.mem[aKProfPtr-fakeBase:], aKProfBlk)
	le.PutUint32(e.f.mem[aKBenchPtr-fakeBase:], aKBenchRep)

	blk := encodeKProfBlock(KProfBlock{
		Enabled:         1,
		PmuMode:         0,
		ResetSeq:        1,
		AppliedResetSeq: 1,
		ActivePmuMode:   0,
		PmuPresent:      1,
		BenchReportAddr: aKBenchRep,
		Slots: []KProfSlot{
			{Index: 0, Name: "memcpy", Calls: 50, TotalCyc: 250000, MinCyc: 4000, MaxCyc: 6000, Pmc0Sum: 200000, Pmc1Sum: 500},
			{Index: 25, Name: "CciLz4Decode", Calls: 10, TotalCyc: 900000, MinCyc: 80000, MaxCyc: 100000, Pmc0Sum: 720000, Pmc1Sum: 1200},
		},
	})
	copy(e.f.mem[aKProfBlk-fakeBase:], blk)

	return e, syms
}

func TestCmdKProfEndToEnd(t *testing.T) {
	oldWait, oldGap := kprofResetWait, kprofPollGap
	kprofResetWait, kprofPollGap = 200*time.Millisecond, 10*time.Millisecond
	t.Cleanup(func() { kprofResetWait, kprofPollGap = oldWait, oldGap })

	e, syms := setupKProfEnv(t)
	const aKProfBlk uint32 = fakeBase + 0x1000

	// 1. Read active slots sorted descending by TotalCyc (CciLz4Decode before memcpy).
	out := e.prints(0, "CciLz4Decode|memcpy|IPC|L2Miss/op", "kprof")
	if strings.Index(out, "CciLz4Decode") > strings.Index(out, "memcpy") {
		t.Fatalf("expected CciLz4Decode sorted before memcpy:\n%s", out)
	}

	// 2. Apply --pmu 1 --reset --enable 1 and verify kernel reset/mode sync.
	e.f.onPoke = func(addr uint32, d []byte) {
		le := binary.LittleEndian
		if addr == aKProfBlk+kprofOffPmuMode && len(d) >= 4 {
			le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x20:], le.Uint32(d)) // ActivePmuMode
		}
		if addr == aKProfBlk+kprofOffResetSeq && len(d) >= 4 {
			seq := le.Uint32(d)
			le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x1C:], seq) // AppliedResetSeq
			for i := range kprofSlotCount {
				off := int(aKProfBlk-fakeBase) + kprofSlotsOff + i*kprofSlotSize
				le.PutUint32(e.f.mem[off+0x18:], 0)
				le.PutUint64(e.f.mem[off+0x20:], 0)
			}
		}
	}
	code, jout, errs := e.run("kprof", "--pmu", "1", "--reset", "--enable", "1", "--json")
	if code != ExitOK {
		t.Fatalf("kprof --reset failed: %d\n%s\n%s", code, jout, errs)
	}
	var got struct {
		OK              bool   `json:"ok"`
		Enabled         bool   `json:"enabled"`
		ActivePmuMode   uint32 `json:"active_pmu_mode"`
		ResetSeq        uint32 `json:"reset_seq"`
		AppliedResetSeq uint32 `json:"applied_reset_seq"`
		Slots           []any  `json:"slots"`
	}
	if err := json.Unmarshal([]byte(jout), &got); err != nil || !got.OK || !got.Enabled || got.ActivePmuMode != 1 || got.ResetSeq != 2 || got.AppliedResetSeq != 2 || len(got.Slots) != 0 {
		t.Fatalf("unexpected kprof json: %+v (err=%v)\n%s", got, err, jout)
	}

	// 3. g_kprof_ptr == 0 fails cleanly.
	binary.LittleEndian.PutUint32(e.f.mem[syms["g_kprof_ptr"]-fakeBase:], 0)
	e.warns(1, "ordinal 453", "kprof")

	// 4. Flag validation refusals (exit 2).
	e.warns(2, "--enable", "kprof", "--enable", "2")
	e.warns(2, "--pmu", "kprof", "--pmu", "9")
	e.warns(2, "flags only", "kprof", "extra")
}

func TestCmdKBenchSingleAndABBAEndToEnd(t *testing.T) {
	oldTO, oldGap := kbenchRunTimeout, kbenchPollGap
	oldWait, oldPGap := kprofResetWait, kprofPollGap
	kbenchRunTimeout, kbenchPollGap = 2*time.Second, 10*time.Millisecond
	kprofResetWait, kprofPollGap = 200*time.Millisecond, 5*time.Millisecond
	t.Cleanup(func() {
		kbenchRunTimeout, kbenchPollGap = oldTO, oldGap
		kprofResetWait, kprofPollGap = oldWait, oldPGap
	})

	e, syms := setupKProfEnv(t)
	fq := newFakeQ(e.f)
	const (
		aKProfBlk  uint32 = fakeBase + 0x1000
		aKBenchRep uint32 = fakeBase + 0x2000
	)
	var boots []string
	headFaster := true

	mulFor := func(tag string) uint64 {
		if tag == "thead" {
			if headFaster {
				return 95 // ~5.26% faster
			}
			return 110 // ~9.09% slower
		}
		return 100
	}

	writeReport := func(tag string, catMask, pmu uint32) {
		mul := mulFor(tag)
		var items []KBenchItem
		if catMask&(1<<0) != 0 {
			items = append(items, KBenchItem{CatId: 0, Flags: kbenchItemOK, Name: "memcpy_64k", Iters: 64, BytesPerOp: 65536, TotalCyc: 64 * mul * 1000, MinCyc: uint32(mul * 980), MaxCyc: uint32(mul * 1020), Pmc0: 64 * mul * 800, Pmc1: 640})
		}
		if catMask&(1<<1) != 0 {
			items = append(items, KBenchItem{CatId: 1, Flags: kbenchItemOK, Name: "pool_4kb", Iters: 128, BytesPerOp: 4096, TotalCyc: 128 * mul * 20, MinCyc: uint32(mul * 18), MaxCyc: uint32(mul * 22), Pmc0: 128 * mul * 15, Pmc1: 32})
		}
		if catMask&(1<<2) != 0 {
			items = append(items, KBenchItem{CatId: 2, Flags: kbenchItemOK, Name: "event_set_wait", Iters: 512, TotalCyc: 512 * mul * 5, MinCyc: uint32(mul * 4), MaxCyc: uint32(mul * 6), Pmc0: 512 * mul * 4, Pmc1: 16})
		}
		if catMask&(1<<3) != 0 {
			items = append(items, KBenchItem{CatId: 3, Flags: kbenchItemOK, Name: "cci_lz4_64kb", Iters: 16, BytesPerOp: 65536, TotalCyc: 16 * mul * 1500, MinCyc: uint32(mul * 1450), MaxCyc: uint32(mul * 1550), Pmc0: 16 * mul * 1800, Pmc1: 16})
		}
		if catMask&(1<<4) != 0 {
			items = append(items, KBenchItem{CatId: 4, Flags: kbenchItemOK, Name: "qpc_read", Iters: 1000, TotalCyc: 1000 * mul, MinCyc: uint32(mul), MaxCyc: uint32(mul), Pmc0: 1000 * mul, Pmc1: 10})
		}
		rep := encodeKBenchReport(KBenchReport{
			PmuMode: pmu, Status: kbenchStatusComplete, CpuKhz: 733333, PmuPresent: 1, Items: items,
		})
		copy(e.f.mem[aKBenchRep-fakeBase:], rep)
	}

	fq.onScene = func(_ *fakeQ, _ qEntry) {
		e.f.mapName = "b30"
		mul := mulFor(e.f.tag)
		// Simulate Ring-0 kprof accumulation during level load + gameplay.
		le := binary.LittleEndian
		if le.Uint32(e.f.mem[aKProfBlk-fakeBase+kprofOffEnabled:]) != 0 {
			s0 := int(aKProfBlk-fakeBase) + kprofSlotsOff + 0*kprofSlotSize
			le.PutUint32(e.f.mem[s0+0x18:], 500)
			le.PutUint64(e.f.mem[s0+0x20:], mul*20000)
			le.PutUint64(e.f.mem[s0+0x30:], mul*16000)
			le.PutUint64(e.f.mem[s0+0x38:], mul*50)
			s25 := int(aKProfBlk-fakeBase) + kprofSlotsOff + 25*kprofSlotSize
			le.PutUint32(e.f.mem[s25+0x18:], 120)
			le.PutUint64(e.f.mem[s25+0x20:], mul*80000)
			le.PutUint64(e.f.mem[s25+0x30:], mul*64000)
			le.PutUint64(e.f.mem[s25+0x38:], mul*150)
		}
		if e.f.tag == "tbase" {
			time.Sleep(15 * time.Millisecond)
		} else if headFaster {
			time.Sleep(5 * time.Millisecond)
		} else {
			time.Sleep(30 * time.Millisecond)
		}
	}

	e.f.onPoke = func(addr uint32, d []byte) {
		le := binary.LittleEndian
		switch addr {
		case aKProfBlk + kprofOffPmuMode:
			if len(d) >= 4 {
				le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x20:], le.Uint32(d))
			}
		case aKProfBlk + kprofOffResetSeq:
			if len(d) >= 4 {
				seq := le.Uint32(d)
				le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x1C:], seq)
				for i := range kprofSlotCount {
					off := int(aKProfBlk-fakeBase) + kprofSlotsOff + i*kprofSlotSize
					le.PutUint32(e.f.mem[off+0x18:], 0)
					le.PutUint64(e.f.mem[off+0x20:], 0)
					le.PutUint64(e.f.mem[off+0x30:], 0)
					le.PutUint64(e.f.mem[off+0x38:], 0)
				}
			}
		case syms["g_kbench_req"]:
			if len(d) >= 4 && le.Uint32(d) != 0 {
				catMask := le.Uint32(e.f.mem[syms["g_kbench_cat"]-fakeBase:])
				pmu := le.Uint32(e.f.mem[syms["g_kbench_pmu"]-fakeBase:])
				writeReport(e.f.tag, catMask, pmu)
				le.PutUint32(e.f.mem[syms["g_kbench_rc"]-fakeBase:], 0)
				seq := le.Uint32(e.f.mem[syms["g_kbench_seq"]-fakeBase:]) + 1
				le.PutUint32(e.f.mem[syms["g_kbench_seq"]-fakeBase:], seq)
				le.PutUint32(e.f.mem[syms["g_kbench_req"]-fakeBase:], 0)
			}
		case rlCell(3):
			if len(d) >= 4 && le.Uint32(d) == 1 {
				name := string(bytes.TrimRight(e.f.mem[rlCell(0)-fakeBase:rlCell(0)-fakeBase+48], "\x00"))
				if strings.Contains(name, "kbench_base") {
					e.f.tag = "tbase"
				} else if strings.Contains(name, "kbench_head") {
					e.f.tag = "thead"
				}
				boots = append(boots, e.f.tag)
				e.f.boot++
			}
		}
	}

	// 1. Single-build mode.
	code, out, errs := e.run("kbench", "--cats", "bulk_mem,hw_loader", "--samples", "3", "--pmu", "0", "--json")
	if code != ExitOK {
		t.Fatalf("kbench single failed: %d\n%s\n%s", code, out, errs)
	}
	var single struct {
		OK    bool            `json:"ok"`
		Mode  string          `json:"mode"`
		Items []KBenchItemAgg `json:"items"`
	}
	if err := json.Unmarshal([]byte(out), &single); err != nil || !single.OK || single.Mode != "single" || len(single.Items) != 2 {
		t.Fatalf("unexpected single json: %+v (err=%v)\n%s", single, err, out)
	}
	e.prints(0, "kbench single|memcpy_64k|qpc_read|MB/s|IPC", "kbench", "--cats", "bulk_mem,hw_loader", "--samples", "2")

	// 2. ABBA mode with --save-receipt (PASS) across all 6 canonical categories (including game_load).
	state := t.TempDir()
	t.Setenv("H7_STATE", state)
	baseFile := locFile(t, "tbase.xbe", []byte("base-xbe"))
	headFile := locFile(t, "thead.xbe", []byte("head-xbe"))

	code, out, errs = e.run("kbench", "--cats", "all", "--samples", "2",
		"--base", baseFile, "--head", headFile,
		"--base-kept-bytes", "151552", "--head-kept-bytes", "147456",
		"--base-sha", "1111111122222222", "--head-sha", "abcdef1234567890",
		"--save-receipt", "--json")
	if code != ExitOK {
		t.Fatalf("kbench AB failed: %d\n%s\n%s", code, out, errs)
	}
	if strings.Join(boots, ",") != "tbase,thead,thead,tbase" {
		t.Fatalf("expected ABBA boot order, got %v", boots)
	}
	var ab KBenchABReceipt
	if err := json.Unmarshal([]byte(out), &ab); err != nil || !ab.OK || ab.Mode != "ab" || ab.Bank.Verdict != "PASS" || len(ab.Categories) != 6 || ab.Scene != kbenchDefaultScene {
		t.Fatalf("unexpected AB json: %+v (err=%v)\n%s", ab, err, out)
	}
	if ab.Categories[5].Category != "game_load" || ab.Categories[5].Items != 2 {
		t.Fatalf("expected 6th category game_load with 2 items, got %+v", ab.Categories[5])
	}
	if len(fq.Scenes) != 4 {
		t.Fatalf("expected 4 scene loads across ABBA samples=2, got %d", len(fq.Scenes))
	}
	wantReceipt := filepath.Join(state, "receipts", "kernel_ab_abcdef12.json")
	if ab.ReceiptPath != wantReceipt {
		t.Fatalf("receipt_path = %q, want %q", ab.ReceiptPath, wantReceipt)
	}
	if _, err := os.Stat(wantReceipt); err != nil {
		t.Fatalf("saved receipt missing: %v", err)
	}

	// 3. ABBA regression -> kernel/bank FAIL -> exit 1.
	headFaster = false
	code, out, _ = e.run("kbench", "--cats", "all", "--samples", "1",
		"--base", baseFile, "--head", headFile,
		"--base-kept-bytes", "151552", "--head-kept-bytes", "155648",
		"--base-sha", "11111111", "--head-sha", "22222222")
	if code != ExitFailed || !strings.Contains(out, "FAIL kernel/bank") {
		t.Fatalf("expected FAIL kernel/bank (exit 1), got exit %d:\n%s", code, out)
	}

	// 4. Refusals before touching the console (including partial --cats missing game_load with --save-receipt).
	beforeRx := e.f.rx.Load()
	e.warns(2, "unknown kbench category", "kbench", "--cats", "bogus")
	e.warns(2, "--samples", "kbench", "--samples", "0")
	e.warns(2, "--pmu", "kbench", "--pmu", "7")
	e.warns(2, "--gameplay-frames", "kbench", "--gameplay-frames", "-1")
	e.warns(2, "no-level", "kbench", "--cats", "game_load", "--scene", "bad scene!")
	e.warns(2, "bad-name", "kbench", "--cats", "game_load", "--scene", "b30_bad scene!")
	e.warns(2, "both --base and --head", "kbench", "--base", baseFile)
	e.warns(2, "--save-receipt requires A/B", "kbench", "--save-receipt", "--head-sha", "abcdef12")
	e.warns(2, "--save-receipt requires --cats all", "kbench", "--cats", "bulk_mem,alloc_mm,sched_sync,storage_fs_cci,hw_loader", "--base", baseFile, "--head", headFile, "--head-sha", "abcdef12", "--save-receipt")
	relFile := locFile(t, "trel.xbe", []byte("rel"))
	e.nm("trel", map[string]uint32{"other": 0x1000})
	e.warns(2, "no-link", "kbench", "--base", relFile, "--head", relFile)
	if e.f.rx.Load() != beforeRx {
		t.Fatalf("refused kbench commands sent %d datagrams", e.f.rx.Load()-beforeRx)
	}
}

func TestKBenchGameLoadKProfAndZCache(t *testing.T) {
	oldWait, oldPGap := kprofResetWait, kprofPollGap
	kprofResetWait, kprofPollGap = 200*time.Millisecond, 5*time.Millisecond
	t.Cleanup(func() { kprofResetWait, kprofPollGap = oldWait, oldPGap })

	testData(t, "", "")
	e, _ := setupKProfEnv(t)
	fq := newFakeQ(e.f)

	// Start on ui with active main menu widget so EnsureMenu + SceneLoad follow the exact ui->b30 path.
	le := binary.LittleEndian
	e.f.mapName = "ui"
	le.PutUint32(e.f.mem[fakeTopCell-fakeBase:], fakeWidget)
	e.f.mem[fakeActiveCell-fakeBase] = 1
	le.PutUint32(e.f.mem[fakeWidget-fakeBase+4:], fakeNameStr)
	copy(e.f.mem[fakeNameStr-fakeBase:], "the_main_menu\x00")

	// Place the 6-slot Halo CE Z: cache table inside fakeXL memory to verify slot invalidation.
	const (
		aKProfBlk   uint32 = fakeBase + 0x1000
		aZCacheBase uint32 = fakeBase + 0x3000
		zStride     uint32 = 0x10
	)
	zcacheClearEnabled = true
	zcacheTableAddr = aZCacheBase
	zcacheSlotStride = zStride
	slotNames := [6]string{"a30", "b30", "ui", "bloodgulch", "wizard", "hangemhigh"}
	seedZCache := func() {
		for i, nm := range slotNames {
			off := int(aZCacheBase-fakeBase) + i*int(zStride)
			copy(e.f.mem[off:off+int(zStride)], make([]byte, zStride))
			copy(e.f.mem[off:], nm)
		}
	}
	seedZCache()

	var enableSeq []uint32
	fq.onScene = func(_ *fakeQ, _ qEntry) {
		e.f.mapName = "b30"
		// Populate 2 Ring-0 kprof slots while Enabled == 1.
		if le.Uint32(e.f.mem[aKProfBlk-fakeBase+kprofOffEnabled:]) != 0 {
			s0 := int(aKProfBlk-fakeBase) + kprofSlotsOff + 0*kprofSlotSize
			le.PutUint32(e.f.mem[s0+0x18:], 100)
			le.PutUint64(e.f.mem[s0+0x20:], 1200000)
			le.PutUint64(e.f.mem[s0+0x30:], 960000)
			le.PutUint64(e.f.mem[s0+0x38:], 300)
			s25 := int(aKProfBlk-fakeBase) + kprofSlotsOff + 25*kprofSlotSize
			le.PutUint32(e.f.mem[s25+0x18:], 40)
			le.PutUint64(e.f.mem[s25+0x20:], 3800000)
			le.PutUint64(e.f.mem[s25+0x30:], 3040000)
			le.PutUint64(e.f.mem[s25+0x38:], 900)
		}
		time.Sleep(5 * time.Millisecond)
	}
	e.f.onPoke = func(addr uint32, d []byte) {
		switch addr {
		case aKProfBlk + kprofOffPmuMode:
			if len(d) >= 4 {
				le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x20:], le.Uint32(d))
			}
		case aKProfBlk + kprofOffResetSeq:
			if len(d) >= 4 {
				seq := le.Uint32(d)
				le.PutUint32(e.f.mem[aKProfBlk-fakeBase+0x1C:], seq)
				for i := range kprofSlotCount {
					off := int(aKProfBlk-fakeBase) + kprofSlotsOff + i*kprofSlotSize
					le.PutUint32(e.f.mem[off+0x18:], 0)
					le.PutUint64(e.f.mem[off+0x20:], 0)
					le.PutUint64(e.f.mem[off+0x30:], 0)
					le.PutUint64(e.f.mem[off+0x38:], 0)
				}
			}
		case aKProfBlk + kprofOffEnabled:
			if len(d) >= 4 {
				enableSeq = append(enableSeq, le.Uint32(d))
			}
		}
	}

	// Run 2 single-build samples of game_load with 14 gameplay Presents:
	// Sample 1 starts on ui -> SceneLoad(b30_warthog, levels\b30\b30).
	// Sample 2 starts on b30 -> DirectMap(b30) + SceneLoad(b30_warthog, "") to force a fresh full reload.
	code, out, errs := e.run("kbench", "--cats", "game_load", "--scene", "b30_warthog", "--gameplay-frames", "14", "--samples", "2", "--pmu", "0", "--json")
	if code != ExitOK {
		t.Fatalf("kbench game_load failed: %d\n%s\n%s", code, out, errs)
	}

	// Verify Z: cache slots 0, 1, 3, 4, 5 were invalidated (first byte == 0) while slot 2 ("ui") stayed intact.
	for i := range 6 {
		off := int(aZCacheBase-fakeBase) + i*int(zStride)
		if i == 2 {
			if got := cstr(e.f.mem[off : off+int(zStride)]); got != "ui" {
				t.Fatalf("Z: cache slot 2 (ui) was modified: got %q, want %q", got, "ui")
			}
		} else if e.f.mem[off] != 0 {
			t.Fatalf("Z: cache slot %d was not invalidated (first byte = 0x%02x)", i, e.f.mem[off])
		}
	}

	// Verify kprof enable -> disable sequence across both samples.
	if len(enableSeq) != 4 || enableSeq[0] != 1 || enableSeq[1] != 0 || enableSeq[2] != 1 || enableSeq[3] != 0 {
		t.Fatalf("expected kprof enable/disable sequence [1 0 1 0], got %v", enableSeq)
	}
	// Verify Sample 1 loaded via SceneLoad(levels\b30\b30) and Sample 2 forced DirectMap(b30) + SceneLoad("").
	if len(fq.Scenes) != 2 || len(fq.Maps) != 1 {
		t.Fatalf("expected 2 SceneLoads and 1 DirectMap (sample 2 reload), got scenes=%d maps=%d", len(fq.Scenes), len(fq.Maps))
	}

	var res struct {
		OK             bool            `json:"ok"`
		Mode           string          `json:"mode"`
		Scene          string          `json:"scene"`
		GameplayFrames uint32          `json:"gameplay_frames"`
		Items          []KBenchItemAgg `json:"items"`
	}
	if err := json.Unmarshal([]byte(out), &res); err != nil {
		t.Fatalf("unmarshal game_load json: %v\n%s", err, out)
	}
	if !res.OK || res.Mode != "single" || res.Scene != "b30_warthog" || res.GameplayFrames != 14 || len(res.Items) != 2 {
		t.Fatalf("unexpected game_load json: %+v\n%s", res, out)
	}
	wall, kprofIt := res.Items[0], res.Items[1]
	if wall.Category != "game_load" || wall.CatId != 5 || wall.Name != "game_load_wall" || wall.Status != "ok" || wall.Samples != 2 || wall.MedCycPerOp <= 0 {
		t.Fatalf("unexpected game_load_wall item: %+v", wall)
	}
	if kprofIt.Category != "game_load" || kprofIt.CatId != 5 || kprofIt.Name != "game_load_kprof_cyc" || kprofIt.Status != "ok" || kprofIt.Samples != 2 ||
		kprofIt.MedCycPerOp != 5000000 || kprofIt.MedPmc0PerOp != 4000000 || kprofIt.MedPmc1PerOp != 1200 {
		t.Fatalf("unexpected game_load_kprof_cyc item: %+v", kprofIt)
	}

	// Verify direct runGameLoadPass call, zcacheClearEnabled=false skip, zero-cycle kprof failure,
	// and kprof reset timeout + cleanup disable path.
	ctx := &Ctx{Ticket: "630", Timeout: 2 * time.Second, Out: &bytes.Buffer{}, Err: &bytes.Buffer{}}
	if rc := ctx.withSession(func(s *Session) int {
		seedZCache()
		zcacheClearEnabled = false
		if items, err := runGameLoadPass(s, "b30_warthog", 0, 0); err != nil || len(items) != 2 || items[1].TotalCyc != 5000000 {
			t.Fatalf("direct runGameLoadPass failed: items=%+v err=%v", items, err)
		}
		if e.f.mem[aZCacheBase-fakeBase] == 0 {
			t.Fatal("zcacheClearEnabled=false should not poke Z: cache slots")
		}
		// Bad scene name fails inside runGameLoadPass and runKBenchFullPass (covers try3 error path).
		if _, err := runGameLoadPass(s, "bad scene!", 0, 0); err == nil {
			t.Fatal("expected bad scene error from runGameLoadPass")
		}
		if _, err := s.runKBenchFullPass(kbenchCatGameLoadMask, 0, "bad scene!", 0); err == nil {
			t.Fatal("expected bad scene error from runKBenchFullPass")
		}
		// Zero-cycle kprof marks game_load_kprof_cyc failed.
		origOnScene := fq.onScene
		fq.onScene = func(_ *fakeQ, _ qEntry) { e.f.mapName = "b30" }
		if items, err := runGameLoadPass(s, "b30_warthog", 0, 0); err != nil || len(items) != 2 || items[1].Flags != kbenchItemFailed {
			t.Fatalf("expected kbenchItemFailed on 0 kprof cycles: items=%+v err=%v", items, err)
		}
		fq.onScene = origOnScene
		// kprof reset timeout fails cleanly and disables kprof via defer cleanup.
		oldOnPoke := e.f.onPoke
		e.f.onPoke = func(addr uint32, d []byte) {
			if addr == aKProfBlk+kprofOffResetSeq {
				return // do not advance AppliedResetSeq
			}
			oldOnPoke(addr, d)
		}
		kprofResetWait = 25 * time.Millisecond
		if _, err := runGameLoadPass(s, "b30_warthog", 0, 0); err == nil || !strings.Contains(err.Error(), "kprof reset timed out") {
			t.Fatalf("expected kprof reset timeout error, got %v", err)
		}
		if le.Uint32(e.f.mem[aKProfBlk-fakeBase+kprofOffEnabled:]) != 0 {
			t.Fatal("expected defer cleanup to disable kprof on reset timeout")
		}
		// pollStatusUntil returns ok=false cleanly on timeout.
		if _, ok, err := s.pollStatusUntil("timeout test", 10*time.Millisecond, func(StatusInfo) bool { return false }); err != nil || ok {
			t.Fatalf("expected pollStatusUntil timeout ok=false err=nil, got ok=%v err=%v", ok, err)
		}
		// Frozen Presents during gameplayFrames times out cleanly.
		e.f.onPoke = oldOnPoke
		kprofResetWait = 200 * time.Millisecond
		oldGPLim, oldGPBud := kbenchGameplayLimit, kbenchGameplayFrameBudget
		kbenchGameplayLimit, kbenchGameplayFrameBudget = 40*time.Millisecond, 0
		defer func() { kbenchGameplayLimit, kbenchGameplayFrameBudget = oldGPLim, oldGPBud }()
		fq.onScene = func(_ *fakeQ, _ qEntry) {
			e.f.mapName = "b30"
			go func() {
				time.Sleep(15 * time.Millisecond)
				e.f.freeze.Store(true)
			}()
		}
		if _, err := runGameLoadPass(s, "b30_warthog", 0, 5000); err == nil || !strings.Contains(err.Error(), "gameplay Presents") {
			t.Fatalf("expected gameplay timeout error, got %v", err)
		}
		e.f.freeze.Store(false)
		fq.onScene = origOnScene
		// Protected address refusal in invalidateHaloZCache (status 1 at fakeBase+0x800).
		zcacheClearEnabled = true
		zcacheTableAddr = fakeBase + 0x800
		if err := invalidateHaloZCache(s); err == nil || !strings.Contains(err.Error(), "refused") {
			t.Fatalf("expected zcache protected poke refusal, got %v", err)
		}
		return ExitOK
	}); rc != ExitOK {
		t.Fatalf("withSession failed: rc=%d", rc)
	}
}
