// Package ratchet implements HaloCeHD-v2's unified exchange-rate efficiency banks.
//
// Console release XBE (HWBankKey = "hw/bank"):
//   - Equal weighting: 1 ms = 1 MB = 300 pts (FeePts = 100, MaxBankPts = 600, MaxReleaseRAMKB = 118 MB).
//   - Measures CPU, GPU, orthogonal stall time (max(0, frame - max(cpu, gpu))), and release RAM.
//   - Zero credit inside each component's noise band (bandClamp).
//   - Enforces >= 95.00% changed-branch coverage (MinBranchCovBps = 9500) fail-closed unless waived.
//
// Kernel (KernelBankKey = "kernel/bank"):
//   - Covers oxos/ (and release src/recipe/kernel.tsv) changes only; zero cross-borrowing with hw/bank or tools/bank/*.
//   - Performance term: mean of noise-clamped per-category speedup in bps (+1.00% = +100 pts, 50 bps floor or 2*MAD).
//   - Size term: 4096 B = 100 pts (PtsPerKernelPage = 100), continuous on BaseKeptBytes - HeadKeptBytes with 0 B noise band.
//   - Enforces >= 95.00% changed-branch coverage (MinBranchCovBps = 9500) fail-closed unless waived.
//
// PC tools (ToolBankPrefix + tool = "tools/bank/<tool>"):
//   - Zero LOC metric: measures CPU time (ms) + peak memory inclusive of executable (PeakRSSKB + ExeKB)
//     at equal 1 ms = 1 MB weighting, scored in basis points (100 bps = 1% = FeePts, MaxBankPts = 600).
//   - Zero credit inside CPU/Mem noise bands (bandClamp).
//   - Enforces >= 95.00% changed-branch coverage (MinBranchCovBps = 9500) fail-closed unless waived.
//   - No borrowing between tools or between tools and console.
package ratchet

import (
	"fmt"
	"strings"
)

const (
	HWBankKey      = "hw/bank"
	KernelBankKey  = "kernel/bank"
	ToolBankPrefix = "tools/bank/"
	Best           = "best/"

	PtsPerMs         = 300
	PtsPerMB         = 300
	PtsPerKernelPage = 100 // 4096 B = 100 pts
	FeePts           = 100 // 1% issue-close fee
	MaxBankPts       = 600 // two full 1 ms / 1 MB steps = six fees

	MaxReleaseRAMKB = 118 * 1024 // 120832 KB hard non-waivable cap

	DefaultHWCPUBandUs   = 100 // 0.10 ms
	DefaultHWGPUBandUs   = 100 // 0.10 ms
	DefaultHWStallBandUs = 100 // 0.10 ms
	DefaultHWRAMBandKB   = 64
	DefaultHWFrameBandUs = 500 // 0.50 ms stall guardrail

	DefaultKernelPerfBandBps = 50 // 0.50% minimum noise floor

	DefaultToolCPUBandMs = 5   // 5 ms minimum noise floor
	DefaultToolMemBandKB = 512 // 512 KB minimum noise floor

	MinBranchCovBps = 9500 // 95.00% changed-branch coverage gate
)

func bankAbs(x int64) int64 {
	if x < 0 {
		return -x
	}
	return x
}

func bankOr(v, def int64) int64 {
	if v == 0 {
		return def
	}
	return v
}

// bandClamp returns 0 when |delta| <= band, else delta (noise never mints or drains points).
func bandClamp(delta, band int64) int64 {
	if band < 0 {
		band = 0
	}
	if bankAbs(delta) <= band {
		return 0
	}
	return delta
}

func settleFee(bug, waived bool) int64 {
	if bug || waived {
		return 0
	}
	return FeePts
}

// settle applies fee, cap, and drawdown. blocked marks a non-bankable failure
// (hard cap, stall guardrail, unmeasured baseline, or <95% changed-branch coverage).
func settle(net, bank int64, bug, waived, blocked bool) (verdict string, fee, delta, shortfall int64) {
	fee = settleFee(bug, waived)
	if blocked {
		return "FAIL", fee, 0, 0
	}
	after := net - fee
	if after >= 0 {
		d := min(after, MaxBankPts-bank)
		if d < 0 {
			d = 0
		}
		return "PASS", fee, d, 0
	}
	short := -after
	if bank >= short {
		return "PASS", fee, -short, 0
	}
	if waived {
		return "PASS", fee, 0, 0
	}
	return "FAIL", fee, 0, short
}

// ---------------------------------------------------------------- console

// HWSceneSample is one measured console scene, base (main) vs head (branch).
type HWSceneSample struct {
	Scene                    string
	BaseCPUUs, HeadCPUUs     int64
	BaseGPUUs, HeadGPUUs     int64
	BaseRAMKB, HeadRAMKB     int64
	BaseFrameUs, HeadFrameUs int64
	NoiseUs                  int64
	CPUNoiseUs               int64
	GPUNoiseUs               int64
}

// HWBankInput is the console release XBE judgement input.
type HWBankInput struct {
	Scenes          []HWSceneSample
	BankPts         int64 // current hw/bank balance
	BugIssue        bool  // fee = 0
	Waived          bool  // owner hw-waive (never waives 118 MB hard cap)
	CPUBandUs       int64 // 0 = default
	GPUBandUs       int64 // 0 = default
	StallBandUs     int64 // 0 = default
	RAMBandKB       int64 // 0 = default
	FrameBandUs     int64 // 0 = default
	ChangedBranches int   // changed branches in diff
	BranchCovBps    int   // 0..10000 (9500 = 95.00%)
}

// HWBankResult is the console judgement.
type HWBankResult struct {
	Verdict         string // PASS or FAIL
	NetPts          int64  // integer mean over scenes
	Fee             int64
	BankDelta       int64
	NewBank         int64
	ShortfallPts    int64
	ScenePts        []int64
	RAMCapExceeded  bool
	RAMCapScenes    []string
	StallScenes     []string
	BranchCovFailed bool
	Reason          string
}

// JudgeHWBank settles the console release XBE exchange-rate bank.
func JudgeHWBank(in HWBankInput) HWBankResult {
	r := HWBankResult{NewBank: in.BankPts}
	if len(in.Scenes) == 0 {
		r.Verdict = "FAIL"
		r.Fee = settleFee(in.BugIssue, in.Waived)
		r.Reason = "no scenes measured"
		return r
	}
	cpuBand := bankOr(in.CPUBandUs, DefaultHWCPUBandUs)
	gpuBand := bankOr(in.GPUBandUs, DefaultHWGPUBandUs)
	stallBand := bankOr(in.StallBandUs, DefaultHWStallBandUs)
	ramBand := bankOr(in.RAMBandKB, DefaultHWRAMBandKB)
	frameBand := bankOr(in.FrameBandUs, DefaultHWFrameBandUs)

	var sum int64
	for _, s := range in.Scenes {
		if s.HeadRAMKB > MaxReleaseRAMKB {
			r.RAMCapExceeded = true
			r.RAMCapScenes = append(r.RAMCapScenes, s.Scene)
		}
		if s.BaseFrameUs > 0 && s.HeadFrameUs > s.BaseFrameUs+max(s.NoiseUs, 0)+frameBand {
			r.StallScenes = append(r.StallScenes, s.Scene)
		}
		cpu := bandClamp(s.BaseCPUUs-s.HeadCPUUs, max(cpuBand, s.CPUNoiseUs)) * PtsPerMs / 1000
		gpu := bandClamp(s.BaseGPUUs-s.HeadGPUUs, max(gpuBand, s.GPUNoiseUs)) * PtsPerMs / 1000
		var stall int64
		if s.BaseFrameUs > 0 && s.HeadFrameUs > 0 {
			baseStall := max(0, s.BaseFrameUs-max(s.BaseCPUUs, s.BaseGPUUs))
			headStall := max(0, s.HeadFrameUs-max(s.HeadCPUUs, s.HeadGPUUs))
			stall = bandClamp(baseStall-headStall, max(stallBand, s.NoiseUs)) * PtsPerMs / 1000
		}
		ram := bandClamp(s.BaseRAMKB-s.HeadRAMKB, ramBand) * PtsPerMB / 1024
		p := cpu + gpu + stall + ram
		r.ScenePts = append(r.ScenePts, p)
		sum += p
	}
	r.NetPts = sum / int64(len(in.Scenes))

	if in.ChangedBranches > 0 && in.BranchCovBps < MinBranchCovBps && !in.Waived {
		r.BranchCovFailed = true
		r.Reason = fmt.Sprintf("changed-branch coverage %.2f%% < 95.00%% (%d changed branches)",
			float64(in.BranchCovBps)/100, in.ChangedBranches)
	}

	blocked := r.RAMCapExceeded || (len(r.StallScenes) > 0 && !in.Waived) || r.BranchCovFailed
	r.Verdict, r.Fee, r.BankDelta, r.ShortfallPts = settle(r.NetPts, in.BankPts, in.BugIssue, in.Waived, blocked)
	r.NewBank = in.BankPts + r.BankDelta
	return r
}

// Line is a one-line human summary.
func (r HWBankResult) Line() string {
	var b strings.Builder
	fmt.Fprintf(&b, "%s net=%dpts fee=%d bank%+d->%d", r.Verdict, r.NetPts, r.Fee, r.BankDelta, r.NewBank)
	if r.ShortfallPts > 0 {
		fmt.Fprintf(&b, " shortfall=%dpts (~%.2fms or ~%.2fMB)", r.ShortfallPts,
			float64(r.ShortfallPts)/PtsPerMs, float64(r.ShortfallPts)/PtsPerMB)
	}
	if len(r.StallScenes) > 0 {
		fmt.Fprintf(&b, " stall=%s", strings.Join(r.StallScenes, ","))
	}
	if r.RAMCapExceeded {
		fmt.Fprintf(&b, " ram-cap>%dKB=%s", MaxReleaseRAMKB, strings.Join(r.RAMCapScenes, ","))
	}
	if r.Reason != "" {
		fmt.Fprintf(&b, " (%s)", r.Reason)
	}
	return b.String()
}

// ------------------------------------------------------------------ tools

// ToolBankInput is one PC tool executable judgement input (zero LOC: CPU ms + PeakRSSKB + ExeKB at 1 ms = 1 MB).
type ToolBankInput struct {
	Tool                         string
	BaseCPUMs, HeadCPUMs         int64
	BasePeakRSSKB, HeadPeakRSSKB int64
	BaseExeKB, HeadExeKB         int64
	NoiseCPUMs, NoiseMemKB       int64
	BankPts                      int64
	BugIssue, Waived             bool
	CPUBandMs                    int64 // 0 = default DefaultToolCPUBandMs
	MemBandKB                    int64 // 0 = default DefaultToolMemBandKB
	ChangedBranches              int   // changed branches in diff
	BranchCovBps                 int   // 0..10000 (9500 = 95.00%)
}

// ToolBankResult is the per-tool judgement.
type ToolBankResult struct {
	Tool            string
	Key             string // tools/bank/<tool>
	Verdict         string
	CPUDeltaMs      int64
	MemDeltaKB      int64
	CPUPts          int64
	MemPts          int64
	NetPts          int64
	Fee             int64
	BankDelta       int64
	NewBank         int64
	ShortfallPts    int64
	BranchCovFailed bool
	Reason          string
}

// JudgeToolBank settles one PC tool's isolated bank.
func JudgeToolBank(in ToolBankInput) ToolBankResult {
	r := ToolBankResult{Tool: in.Tool, NewBank: in.BankPts}
	if in.Tool == "" {
		r.Verdict = "FAIL"
		r.Fee = settleFee(in.BugIssue, in.Waived)
		r.Reason = "empty tool name"
		return r
	}
	r.Key = ToolBankPrefix + in.Tool

	baseMemKB := in.BasePeakRSSKB + in.BaseExeKB
	headMemKB := in.HeadPeakRSSKB + in.HeadExeKB
	baseTotalUs := in.BaseCPUMs*1000 + baseMemKB*1000/1024
	if baseTotalUs <= 0 && !in.Waived {
		r.Verdict = "FAIL"
		r.Fee = settleFee(in.BugIssue, in.Waived)
		r.Reason = "unmeasured baseline (cpu=0, mem=0)"
		return r
	}

	cpuBandMs := max(bankOr(in.CPUBandMs, DefaultToolCPUBandMs), 2*max(in.NoiseCPUMs, 0))
	memBandKB := max(bankOr(in.MemBandKB, DefaultToolMemBandKB), 2*max(in.NoiseMemKB, 0))
	r.CPUDeltaMs = bandClamp(in.BaseCPUMs-in.HeadCPUMs, cpuBandMs)
	r.MemDeltaKB = bandClamp(baseMemKB-headMemKB, memBandKB)

	if baseTotalUs > 0 {
		cpuUs := r.CPUDeltaMs * 1000
		memUs := r.MemDeltaKB * 1000 / 1024
		deltaUs := cpuUs + memUs
		r.CPUPts = (cpuUs * 10000) / baseTotalUs
		r.MemPts = (memUs * 10000) / baseTotalUs
		r.NetPts = (deltaUs * 10000) / baseTotalUs
	}

	if in.ChangedBranches > 0 && in.BranchCovBps < MinBranchCovBps && !in.Waived {
		r.BranchCovFailed = true
		r.Reason = fmt.Sprintf("changed-branch coverage %.2f%% < 95.00%% (%d changed branches)",
			float64(in.BranchCovBps)/100, in.ChangedBranches)
	}

	r.Verdict, r.Fee, r.BankDelta, r.ShortfallPts = settle(r.NetPts, in.BankPts, in.BugIssue, in.Waived, r.BranchCovFailed)
	r.NewBank = in.BankPts + r.BankDelta
	return r
}

// Line is a one-line human summary.
func (r ToolBankResult) Line() string {
	key := r.Key
	if key == "" {
		key = ToolBankPrefix + "?"
	}
	s := fmt.Sprintf("%s %s cpu=%+dms(%+dpts) mem=%+dKB(%+dpts) net=%dpts fee=%d bank%+d->%d",
		r.Verdict, key, r.CPUDeltaMs, r.CPUPts, r.MemDeltaKB, r.MemPts, r.NetPts, r.Fee, r.BankDelta, r.NewBank)
	if r.ShortfallPts > 0 {
		s += fmt.Sprintf(" shortfall=%dpts (~%.2f%%)", r.ShortfallPts, float64(r.ShortfallPts)/100)
	}
	if r.Reason != "" {
		s += " (" + r.Reason + ")"
	}
	return s
}

// ----------------------------------------------------------------- kernel

// KernelCategorySample is one measured kernel benchmark category, base vs head.
// Positive DeltaBps means head is faster than base (e.g. +100 = 1.00% speedup).
type KernelCategorySample struct {
	Category string
	DeltaBps int64
	NoiseBps int64
}

// KernelBankInput is the isolated OXOS kernel judgement input.
type KernelBankInput struct {
	Categories      []KernelCategorySample
	BaseKeptBytes   int64
	HeadKeptBytes   int64
	BankPts         int64 // current kernel/bank balance
	BugIssue        bool  // fee = 0
	Waived          bool  // owner kernel-waive (bootstrap only)
	PerfBandBps     int64 // 0 = default DefaultKernelPerfBandBps
	ChangedBranches int   // changed branches in diff
	BranchCovBps    int   // 0..10000 (9500 = 95.00%)
}

// KernelBankResult is the isolated kernel/bank judgement.
type KernelBankResult struct {
	Key             string // "kernel/bank"
	Verdict         string // PASS or FAIL
	CategoryPts     []int64
	PerfPts         int64
	SizeDeltaBytes  int64 // BaseKeptBytes - HeadKeptBytes (positive = smaller)
	SizePts         int64 // (SizeDeltaBytes * PtsPerKernelPage) / 4096
	NetPts          int64 // PerfPts + SizePts
	Fee             int64
	BankDelta       int64
	NewBank         int64
	ShortfallPts    int64
	BranchCovFailed bool
	Reason          string
}

// CanonicalKernelCategories lists the exact 6 required unique kernel benchmark categories.
var CanonicalKernelCategories = []string{
	"alloc_mm",
	"bulk_mem",
	"game_load",
	"hw_loader",
	"sched_sync",
	"storage_fs_cci",
}

// ValidateKernelCategories enforces that all 6 canonical kernel benchmark categories are present exactly once.
func ValidateKernelCategories(cats []KernelCategorySample) error {
	if len(cats) == 0 {
		return fmt.Errorf("no kernel categories measured")
	}
	allowed := make(map[string]bool, len(CanonicalKernelCategories))
	for _, c := range CanonicalKernelCategories {
		allowed[c] = true
	}
	seen := make(map[string]bool, len(cats))
	for _, cat := range cats {
		if !allowed[cat.Category] {
			return fmt.Errorf("unknown kernel category %q", cat.Category)
		}
		if seen[cat.Category] {
			return fmt.Errorf("duplicate kernel category %q", cat.Category)
		}
		seen[cat.Category] = true
	}
	var missing []string
	for _, req := range CanonicalKernelCategories {
		if !seen[req] {
			missing = append(missing, req)
		}
	}
	if len(missing) > 0 {
		return fmt.Errorf("incomplete kernel categories: missing %s", strings.Join(missing, ","))
	}
	return nil
}

// JudgeKernelBank settles the isolated OXOS kernel exchange-rate bank.
func JudgeKernelBank(in KernelBankInput) KernelBankResult {
	r := KernelBankResult{Key: KernelBankKey, NewBank: in.BankPts}
	if err := ValidateKernelCategories(in.Categories); err != nil && !in.Waived {
		r.Verdict = "FAIL"
		r.Fee = settleFee(in.BugIssue, in.Waived)
		r.Reason = err.Error()
		return r
	}

	perfBand := bankOr(in.PerfBandBps, DefaultKernelPerfBandBps)
	if len(in.Categories) > 0 {
		var sum int64
		for _, cat := range in.Categories {
			band := max(perfBand, 2*max(cat.NoiseBps, 0))
			p := bandClamp(cat.DeltaBps, band)
			r.CategoryPts = append(r.CategoryPts, p)
			sum += p
		}
		r.PerfPts = sum / int64(len(in.Categories))
	}

	r.SizeDeltaBytes = in.BaseKeptBytes - in.HeadKeptBytes
	r.SizePts = (r.SizeDeltaBytes * PtsPerKernelPage) / 4096
	r.NetPts = r.PerfPts + r.SizePts

	if in.ChangedBranches > 0 && in.BranchCovBps < MinBranchCovBps && !in.Waived {
		r.BranchCovFailed = true
		r.Reason = fmt.Sprintf("changed-branch coverage %.2f%% < 95.00%% (%d changed branches)",
			float64(in.BranchCovBps)/100, in.ChangedBranches)
	}

	r.Verdict, r.Fee, r.BankDelta, r.ShortfallPts = settle(r.NetPts, in.BankPts, in.BugIssue, in.Waived, r.BranchCovFailed)
	r.NewBank = in.BankPts + r.BankDelta
	return r
}

// Line is a one-line human summary.
func (r KernelBankResult) Line() string {
	var b strings.Builder
	fmt.Fprintf(&b, "%s %s perf=%+dpts size=%+dB(%+dpts) net=%dpts fee=%d bank%+d->%d",
		r.Verdict, KernelBankKey, r.PerfPts, r.SizeDeltaBytes, r.SizePts, r.NetPts, r.Fee, r.BankDelta, r.NewBank)
	if r.ShortfallPts > 0 {
		fmt.Fprintf(&b, " shortfall=%dpts (~%.2f%% or ~%dB)", r.ShortfallPts,
			float64(r.ShortfallPts)/100, (r.ShortfallPts*4096+PtsPerKernelPage-1)/PtsPerKernelPage)
	}
	if r.Reason != "" {
		fmt.Fprintf(&b, " (%s)", r.Reason)
	}
	return b.String()
}
