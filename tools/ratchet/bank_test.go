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
