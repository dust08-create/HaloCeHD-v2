package ratchet

import (
	"strings"
	"testing"
)

func TestHWBankPureCPUWinNoDoubleCount(t *testing.T) {
	// Cutting 1.00 ms CPU reduces overall frame time from 16.00 ms to 15.00 ms,
	// with zero sync/wait bubble on either side (baseStall=0, headStall=0).
	// Must earn exactly 300 pts (NOT 600 pts).
	r := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:       "a30",
			BaseFrameUs: 16000, HeadFrameUs: 15000,
			BaseCPUUs: 16000, HeadCPUUs: 15000,
			BaseGPUUs: 10000, HeadGPUUs: 10000,
			BaseRAMKB: 90 * 1024, HeadRAMKB: 90 * 1024,
		}},
		BankPts: 0,
	})
	if r.Verdict != "PASS" || r.NetPts != 300 || r.Fee != 100 || r.BankDelta != 200 || r.NewBank != 200 {
		t.Fatalf("unexpected pure CPU result: %+v", r)
	}
}

func TestHWBankGenuineDoubleWinCPUPlusStall(t *testing.T) {
	// Base: frame=18ms, cpu=16ms, gpu=10ms -> baseStall = 2ms
	// Head: frame=16ms, cpu=15ms, gpu=10ms -> headStall = 1ms
	// CPU saves 1ms (+300) AND orthogonal stall saves 1ms (+300) = +600 pts!
	r := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:       "a30",
			BaseFrameUs: 18000, HeadFrameUs: 16000,
			BaseCPUUs: 16000, HeadCPUUs: 15000,
			BaseGPUUs: 10000, HeadGPUUs: 10000,
			BaseRAMKB: 90 * 1024, HeadRAMKB: 90 * 1024,
		}},
		BankPts: 0,
	})
	if r.Verdict != "PASS" || r.NetPts != 600 || r.Fee != 100 || r.BankDelta != 500 || r.NewBank != 500 {
		t.Fatalf("unexpected double-win result: %+v", r)
	}
}

func TestHWBankNoiseBandZeroCredit(t *testing.T) {
	// Every component improvement is inside its noise band -> 0 pts, fails on 100pt fee with 0 bank.
	r := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:       "b30",
			BaseFrameUs: 18000, HeadFrameUs: 17910, // stall delta 90us <= 100us band
			BaseCPUUs: 15000, HeadCPUUs: 14900, // 100us <= 100us band
			BaseGPUUs: 14000, HeadGPUUs: 13850, // 150us <= 200us GPUNoiseUs
			BaseRAMKB: 90000, HeadRAMKB: 89940, // 60KB <= 64KB band
			GPUNoiseUs: 200,
		}},
		BankPts: 0,
	})
	if r.NetPts != 0 || r.Verdict != "FAIL" || r.ShortfallPts != 100 {
		t.Fatalf("noise-clamped delta should give 0 pts and fail fee: %+v", r)
	}
}

func TestHWBankRAMTradeAndCap(t *testing.T) {
	// Trade 1 MB RAM (-300 pts) for 2 ms GPU (+600 pts) -> net +300, after 100 fee -> +200 banked.
	r := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:     "c10",
			BaseGPUUs: 14000, HeadGPUUs: 12000,
			BaseRAMKB: 100 * 1024, HeadRAMKB: 101 * 1024,
		}},
		BankPts: 500,
	})
	if r.Verdict != "PASS" || r.NetPts != 300 || r.BankDelta != 100 || r.NewBank != MaxBankPts {
		t.Fatalf("expected cap at 600: %+v", r)
	}

	// Hard 118 MB RAM cap is non-waivable even with huge GPU win and Waived=true.
	capR := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:     "c10",
			BaseGPUUs: 20000, HeadGPUUs: 10000,
			BaseRAMKB: 117 * 1024, HeadRAMKB: MaxReleaseRAMKB + 1,
		}},
		BankPts: 600,
		Waived:  true,
	})
	if capR.Verdict != "FAIL" || !capR.RAMCapExceeded || len(capR.RAMCapScenes) != 1 {
		t.Fatalf("118 MB cap must never waive: %+v", capR)
	}
	if !strings.Contains(capR.Line(), "ram-cap>") {
		t.Fatalf("expected ram-cap in Line(): %s", capR.Line())
	}
}

func TestHWBankStallGuardrailAndBugDrawdown(t *testing.T) {
	// Frame time jumped > 500us + NoiseUs -> StallScenes blocks unless waived.
	st := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:       "a50",
			BaseFrameUs: 16000, HeadFrameUs: 16700, NoiseUs: 100,
			BaseCPUUs: 12000, HeadCPUUs: 12000,
			BaseGPUUs: 10000, HeadGPUUs: 10000,
		}},
		BankPts: 600,
	})
	if st.Verdict != "FAIL" || len(st.StallScenes) != 1 {
		t.Fatalf("expected stall block: %+v", st)
	}
	stW := JudgeHWBank(HWBankInput{
		Scenes:  st.ScenesOrSame(),
		BankPts: 600,
		Waived:  true,
	})
	if stW.Verdict != "PASS" {
		t.Fatalf("expected waived stall pass: %+v", stW)
	}

	// Bug issue pays 0 fee and draws bank on minor regression.
	bug := JudgeHWBank(HWBankInput{
		Scenes: []HWSceneSample{{
			Scene:     "a50",
			BaseCPUUs: 10000, HeadCPUUs: 10500, // -150 pts
		}},
		BankPts:  200,
		BugIssue: true,
	})
	if bug.Verdict != "PASS" || bug.Fee != 0 || bug.BankDelta != -150 || bug.NewBank != 50 {
		t.Fatalf("unexpected bug drawdown: %+v", bug)
	}
}

func (r HWBankResult) ScenesOrSame() []HWSceneSample {
	return []HWSceneSample{{
		Scene:       "a50",
		BaseFrameUs: 16000, HeadFrameUs: 16700, NoiseUs: 100,
		BaseCPUUs: 12000, HeadCPUUs: 12000,
		BaseGPUUs: 10000, HeadGPUUs: 10000,
	}}
}

func TestHWBankBranchCoverageGate(t *testing.T) {
	baseIn := HWBankInput{
		Scenes: []HWSceneSample{{
			Scene: "a30", BaseCPUUs: 16000, HeadCPUUs: 15000,
		}},
		BankPts:         600,
		ChangedBranches: 20,
		BranchCovBps:    9499,
	}
	fail := JudgeHWBank(baseIn)
	if fail.Verdict != "FAIL" || !fail.BranchCovFailed || !strings.Contains(fail.Reason, "changed-branch coverage") {
		t.Fatalf("expected <95%% branch coverage fail closed: %+v", fail)
	}

	baseIn.BranchCovBps = 9500
	pass := JudgeHWBank(baseIn)
	if pass.Verdict != "PASS" || pass.BranchCovFailed {
		t.Fatalf("expected 95.00%% branch coverage pass: %+v", pass)
	}

	baseIn.BranchCovBps = 5000
	baseIn.Waived = true
	waived := JudgeHWBank(baseIn)
	if waived.Verdict != "PASS" || waived.BranchCovFailed {
		t.Fatalf("expected waived branch coverage pass: %+v", waived)
	}

	// Zero changed branches does not fail even if BranchCovBps == 0.
	baseIn.Waived = false
	baseIn.ChangedBranches = 0
	baseIn.BranchCovBps = 0
	if r := JudgeHWBank(baseIn); r.Verdict != "PASS" {
		t.Fatalf("0 changed branches should pass: %+v", r)
	}
}

func TestHWBankNoScenes(t *testing.T) {
	r := JudgeHWBank(HWBankInput{BankPts: 600})
	if r.Verdict != "FAIL" || r.Reason == "" {
		t.Fatalf("empty scenes must fail closed: %+v", r)
	}
}

func TestToolBankEqualWeightCPUMemAndExe(t *testing.T) {
	// Base: 90 ms CPU + (6 MB RSS + 4 MB Exe = 10 MB) -> baseTotal = 100 ms-equiv (100,000 us).
	// Head: 88 ms CPU + (5 MB RSS + 4 MB Exe = 9 MB) -> saves 2 ms + 1 MB = 3 ms-equiv -> 300 bps (3.00%).
	// Fee 100 -> bank +200.
	r := JudgeToolBank(ToolBankInput{
		Tool:          "h7",
		BaseCPUMs:     90,
		HeadCPUMs:     88,
		BasePeakRSSKB: 6 * 1024,
		HeadPeakRSSKB: 5 * 1024,
		BaseExeKB:     4 * 1024,
		HeadExeKB:     4 * 1024,
		CPUBandMs:     1,
		MemBandKB:     64,
		BankPts:       0,
	})
	if r.Key != "tools/bank/h7" || r.Verdict != "PASS" || r.NetPts != 300 || r.Fee != 100 || r.BankDelta != 200 || r.NewBank != 200 {
		t.Fatalf("unexpected tool bank result: %+v", r)
	}

	// Executable bloat alone (+2 MB exe on 100 ms-equiv base) costs -200 bps and fails with 0 bank.
	bloat := JudgeToolBank(ToolBankInput{
		Tool:          "h7",
		BaseCPUMs:     90,
		HeadCPUMs:     90,
		BasePeakRSSKB: 6 * 1024,
		HeadPeakRSSKB: 6 * 1024,
		BaseExeKB:     4 * 1024,
		HeadExeKB:     6 * 1024,
		BankPts:       0,
	})
	if bloat.Verdict != "FAIL" || bloat.MemDeltaKB != -2048 || bloat.NetPts != -200 || bloat.ShortfallPts != 300 {
		t.Fatalf("expected exe bloat penalty: %+v", bloat)
	}
}

func TestToolBankNoiseClamping(t *testing.T) {
	// CPU saves 10ms, but 2*NoiseCPUMs = 12ms -> clamped to 0.
	// Mem saves 800KB, but 2*NoiseMemKB = 1000KB -> clamped to 0.
	r := JudgeToolBank(ToolBankInput{
		Tool:          "xbx",
		BaseCPUMs:     200,
		HeadCPUMs:     190,
		NoiseCPUMs:    6,
		BasePeakRSSKB: 10 * 1024,
		HeadPeakRSSKB: 10*1024 - 800,
		NoiseMemKB:    500,
		BankPts:       0,
	})
	if r.CPUDeltaMs != 0 || r.MemDeltaKB != 0 || r.NetPts != 0 || r.Verdict != "FAIL" {
		t.Fatalf("deltas inside 2*noise must clamp to 0: %+v", r)
	}
}

func TestToolBankBranchCoverageGateAndValidation(t *testing.T) {
	if r := JudgeToolBank(ToolBankInput{}); r.Verdict != "FAIL" || !strings.Contains(r.Reason, "empty tool") {
		t.Fatalf("empty tool must fail: %+v", r)
	}
	if r := JudgeToolBank(ToolBankInput{Tool: "h7", BankPts: 600}); r.Verdict != "FAIL" || !strings.Contains(r.Reason, "unmeasured") {
		t.Fatalf("unmeasured baseline must fail closed: %+v", r)
	}

	in := ToolBankInput{
		Tool:            "h7",
		BaseCPUMs:       100,
		HeadCPUMs:       90,
		BasePeakRSSKB:   10 * 1024,
		HeadPeakRSSKB:   10 * 1024,
		BankPts:         300,
		ChangedBranches: 40,
		BranchCovBps:    9499,
	}
	fail := JudgeToolBank(in)
	if fail.Verdict != "FAIL" || !fail.BranchCovFailed || !strings.Contains(fail.Line(), "changed-branch coverage") {
		t.Fatalf("expected <95%% tool branch coverage fail: %+v", fail)
	}

	in.BranchCovBps = 9500
	pass := JudgeToolBank(in)
	if pass.Verdict != "PASS" || pass.BranchCovFailed {
		t.Fatalf("expected 95.00%% tool branch coverage pass: %+v", pass)
	}

	in.BranchCovBps = 1000
	in.Waived = true
	if w := JudgeToolBank(in); w.Verdict != "PASS" {
		t.Fatalf("expected waived tool pass: %+v", w)
	}
}

func allKernelCats(deltaBps, noiseBps int64) []KernelCategorySample {
	out := make([]KernelCategorySample, len(CanonicalKernelCategories))
	for i, c := range CanonicalKernelCategories {
		out[i] = KernelCategorySample{Category: c, DeltaBps: deltaBps, NoiseBps: noiseBps}
	}
	return out
}

func TestKernelBankContinuousSizeMath(t *testing.T) {
	// 4096 B saved = +100 pts (covers 100 pt fee exactly, 0 B noise band -> no 4 KB cliff).
	cats := allKernelCats(0, 10)
	r := JudgeKernelBank(KernelBankInput{
		Categories:    cats,
		BaseKeptBytes: 151552,
		HeadKeptBytes: 147456, // -4096 B
		BankPts:       0,
	})
	if r.Key != KernelBankKey || r.Verdict != "PASS" || r.SizeDeltaBytes != 4096 || r.SizePts != 100 || r.PerfPts != 0 || r.NetPts != 100 || r.Fee != 100 || r.BankDelta != 0 || r.NewBank != 0 {
		t.Fatalf("expected exact 4 KB = 100 pts pass: %+v", r)
	}

	// Half-page (2048 B saved) = +50 pts continuously (no boundary cliff).
	half := JudgeKernelBank(KernelBankInput{
		Categories:    cats,
		BaseKeptBytes: 151552,
		HeadKeptBytes: 149504, // -2048 B
		BankPts:       50,
	})
	if half.Verdict != "PASS" || half.SizeDeltaBytes != 2048 || half.SizePts != 50 || half.BankDelta != -50 || half.NewBank != 0 {
		t.Fatalf("expected continuous half-page = +50 pts: %+v", half)
	}

	// Small 41 B savings still earns +1 pt (41 * 100 / 4096 = 1), proving 0 B noise band.
	tiny := JudgeKernelBank(KernelBankInput{
		Categories:    cats,
		BaseKeptBytes: 150000,
		HeadKeptBytes: 149959, // -41 B
		BankPts:       0,
		BugIssue:      true,
	})
	if tiny.Verdict != "PASS" || tiny.SizePts != 1 || tiny.NewBank != 1 {
		t.Fatalf("expected 0 B noise band continuous +1 pt: %+v", tiny)
	}

	// Bloat of +2048 B costs -50 pts continuously.
	bloat := JudgeKernelBank(KernelBankInput{
		Categories:    cats,
		BaseKeptBytes: 150000,
		HeadKeptBytes: 152048, // +2048 B
		BankPts:       0,
	})
	if bloat.Verdict != "FAIL" || bloat.SizeDeltaBytes != -2048 || bloat.SizePts != -50 || bloat.ShortfallPts != 150 {
		t.Fatalf("expected -50 pts size penalty and 150 shortfall: %+v", bloat)
	}
}

func TestKernelBankPerfNoiseClamped(t *testing.T) {
	// Category 1 (bulk_mem): +250 bps > max(50, 2*20=40) -> +250.
	// Category 2 (alloc_mm): +45 bps <= 50 floor -> clamped to 0.
	// Category 3 (sched_sync): +100 bps <= 2*60=120 noise -> clamped to 0.
	// Category 4 (storage_fs_cci): +250 bps > max(50, 2*50=100) -> +250.
	// Category 5 (hw_loader): +0 bps -> 0.
	// Category 6 (game_load): +100 bps > max(50, 2*10=20) -> +100.
	// Mean = (250 + 0 + 0 + 250 + 0 + 100) / 6 = +100 pts (1.00% suite speedup = +100 pts).
	r := JudgeKernelBank(KernelBankInput{
		Categories: []KernelCategorySample{
			{Category: "bulk_mem", DeltaBps: 250, NoiseBps: 20},
			{Category: "alloc_mm", DeltaBps: 45, NoiseBps: 10},
			{Category: "sched_sync", DeltaBps: 100, NoiseBps: 60},
			{Category: "storage_fs_cci", DeltaBps: 250, NoiseBps: 50},
			{Category: "hw_loader", DeltaBps: 0, NoiseBps: 10},
			{Category: "game_load", DeltaBps: 100, NoiseBps: 10},
		},
		BaseKeptBytes: 150000,
		HeadKeptBytes: 150000,
		BankPts:       0,
	})
	if r.Verdict != "PASS" || r.PerfPts != 100 || r.NetPts != 100 || r.Fee != 100 || r.BankDelta != 0 {
		t.Fatalf("unexpected noise-clamped perf result: %+v", r)
	}
	if len(r.CategoryPts) != 6 || r.CategoryPts[0] != 250 || r.CategoryPts[1] != 0 || r.CategoryPts[2] != 0 || r.CategoryPts[3] != 250 || r.CategoryPts[4] != 0 || r.CategoryPts[5] != 100 {
		t.Fatalf("unexpected per-category clamped pts: %v", r.CategoryPts)
	}
}

func TestKernelBankSizeVsSpeedTradeoff(t *testing.T) {
	// Saving 1 page (+4096 B = +100 pts) while regressing >1% perf (-110 bps = -110 pts)
	// nets -10 pts -> FAILS with 0 bank (even on bug issue, and definitely with 100 pt fee).
	badTrade := JudgeKernelBank(KernelBankInput{
		Categories:    allKernelCats(-110, 10),
		BaseKeptBytes: 151552,
		HeadKeptBytes: 147456, // +100 size pts
		BankPts:       0,
	})
	if badTrade.Verdict != "FAIL" || badTrade.PerfPts != -110 || badTrade.SizePts != 100 || badTrade.NetPts != -10 || badTrade.ShortfallPts != 110 {
		t.Fatalf("saving 1 page while regressing >1%% perf must fail: %+v", badTrade)
	}
	if !strings.Contains(badTrade.Line(), "shortfall=110pts") {
		t.Fatalf("expected shortfall in Line(): %s", badTrade.Line())
	}

	// Same bad trade even with BugIssue=true (0 fee) still fails with 0 bank (-10 < 0).
	badBug := JudgeKernelBank(KernelBankInput{
		Categories:    allKernelCats(-110, 10),
		BaseKeptBytes: 151552,
		HeadKeptBytes: 147456,
		BankPts:       0,
		BugIssue:      true,
	})
	if badBug.Verdict != "FAIL" || badBug.Fee != 0 || badBug.ShortfallPts != 10 {
		t.Fatalf("net-negative bug trade with 0 bank must fail: %+v", badBug)
	}

	// Spending 1 page (-4096 B = -100 pts) for +3% speedup (+300 pts) -> net +200, fee 100 -> +100 banked.
	goodTrade := JudgeKernelBank(KernelBankInput{
		Categories:    allKernelCats(300, 15),
		BaseKeptBytes: 147456,
		HeadKeptBytes: 151552, // -100 size pts
		BankPts:       550,
	})
	if goodTrade.Verdict != "PASS" || goodTrade.NetPts != 200 || goodTrade.BankDelta != 50 || goodTrade.NewBank != MaxBankPts {
		t.Fatalf("expected cap at 600 on good speed-for-size trade: %+v", goodTrade)
	}
}

func TestKernelBankBranchCovWaiveBugAndIsolation(t *testing.T) {
	// Empty, partial, unknown, and duplicate categories must all fail closed unless waived.
	empty := JudgeKernelBank(KernelBankInput{BankPts: 600})
	if empty.Verdict != "FAIL" || !strings.Contains(empty.Reason, "no kernel categories") {
		t.Fatalf("empty categories must fail closed: %+v", empty)
	}
	partial := JudgeKernelBank(KernelBankInput{
		Categories:    []KernelCategorySample{{Category: "bulk_mem", DeltaBps: 500, NoiseBps: 10}},
		BaseKeptBytes: 150000, HeadKeptBytes: 150000, BankPts: 600,
	})
	if partial.Verdict != "FAIL" || !strings.Contains(partial.Reason, "incomplete kernel categories") {
		t.Fatalf("partial categories must fail closed: %+v", partial)
	}
	dup := JudgeKernelBank(KernelBankInput{
		Categories: append(allKernelCats(200, 10), KernelCategorySample{Category: "bulk_mem", DeltaBps: 900, NoiseBps: 10}),
		BaseKeptBytes: 150000, HeadKeptBytes: 150000, BankPts: 600,
	})
	if dup.Verdict != "FAIL" || !strings.Contains(dup.Reason, "duplicate kernel category") {
		t.Fatalf("duplicate category must fail closed: %+v", dup)
	}
	unk := JudgeKernelBank(KernelBankInput{
		Categories: append(allKernelCats(200, 10), KernelCategorySample{Category: "bogus", DeltaBps: 900, NoiseBps: 10}),
		BaseKeptBytes: 150000, HeadKeptBytes: 150000, BankPts: 600,
	})
	if unk.Verdict != "FAIL" || !strings.Contains(unk.Reason, "unknown kernel category") {
		t.Fatalf("unknown category must fail closed: %+v", unk)
	}
	emptyWaived := JudgeKernelBank(KernelBankInput{BankPts: 250, Waived: true})
	if emptyWaived.Verdict != "PASS" || emptyWaived.Fee != 0 || emptyWaived.NewBank != 250 {
		t.Fatalf("waived empty categories should pass with 0 fee: %+v", emptyWaived)
	}

	// <95% changed-branch coverage fails closed even with max bank & huge speedup.
	in := KernelBankInput{
		Categories:      allKernelCats(500, 10),
		BaseKeptBytes:   151552,
		HeadKeptBytes:   147456,
		BankPts:         600,
		ChangedBranches: 20,
		BranchCovBps:    9499,
	}
	covFail := JudgeKernelBank(in)
	if covFail.Verdict != "FAIL" || !covFail.BranchCovFailed || !strings.Contains(covFail.Line(), "changed-branch coverage") {
		t.Fatalf("expected <95%% branch coverage fail closed: %+v", covFail)
	}
	in.BranchCovBps = 9500
	if covPass := JudgeKernelBank(in); covPass.Verdict != "PASS" || covPass.BranchCovFailed {
		t.Fatalf("expected 95.00%% branch coverage pass: %+v", covPass)
	}
	in.BranchCovBps = 1000
	in.Waived = true
	if covWaive := JudgeKernelBank(in); covWaive.Verdict != "PASS" || covWaive.BranchCovFailed || covWaive.Fee != 0 {
		t.Fatalf("expected kernel-waive to bypass branch cov & fee: %+v", covWaive)
	}

	// Bug issue pays 0 fee and draws down kernel/bank only.
	bug := JudgeKernelBank(KernelBankInput{
		Categories:    allKernelCats(-80, 10),
		BaseKeptBytes: 150000,
		HeadKeptBytes: 150000,
		BankPts:       200,
		BugIssue:      true,
	})
	if bug.Verdict != "PASS" || bug.Fee != 0 || bug.BankDelta != -80 || bug.NewBank != 120 {
		t.Fatalf("unexpected bug drawdown: %+v", bug)
	}

	// Domain key isolation: kernel/bank is distinct from hw/bank and tools/bank/<tool>.
	if KernelBankKey == HWBankKey || strings.HasPrefix(KernelBankKey, ToolBankPrefix) {
		t.Fatalf("kernel bank key %q collides with other domains", KernelBankKey)
	}
	// Rich hw/bank and tools/bank/h7 cannot rescue an empty kernel/bank.
	vals := map[string]int64{HWBankKey: 600, ToolBankPrefix + "h7": 600, KernelBankKey: 0}
	kr := JudgeKernelBank(KernelBankInput{
		Categories:    allKernelCats(0, 5),
		BaseKeptBytes: 150000,
		HeadKeptBytes: 150000,
		BankPts:       vals[KernelBankKey],
	})
	if kr.Verdict != "FAIL" || kr.ShortfallPts != FeePts || vals[HWBankKey] != 600 || vals[ToolBankPrefix+"h7"] != 600 {
		t.Fatalf("kernel/bank must not cross-borrow from hw/bank or tools/bank: %+v", kr)
	}
}
