package main

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"halo720/tools/ratchet"
)

func TestABToolPass1AndPass2Coverage(t *testing.T) {
	dir := t.TempDir()
	baseBin := filepath.Join(dir, "base.exe")
	headBin := filepath.Join(dir, "head.exe")
	_ = os.WriteFile(baseBin, make([]byte, 4*1024*1024), 0o644) // 4 MB
	_ = os.WriteFile(headBin, make([]byte, 3*1024*1024), 0o644) // 3 MB

	var order []string
	runner := func(_ context.Context, bin string, _ []string) (abSample, error) {
		if bin == baseBin {
			order = append(order, "A")
			return abSample{exit: 0, cpuMS: 90, rssKB: 6 * 1024}, nil
		}
		order = append(order, "B")
		return abSample{exit: 0, cpuMS: 88, rssKB: 6 * 1024}, nil
	}
	r, err := runToolABPass1(context.Background(), "h7", baseBin, headBin, "h7_check", "aaaa1111", "bbbb2222", 4, []string{"check", "--all"}, runner)
	if err != nil {
		t.Fatalf("runToolABPass1: %v", err)
	}
	if !slices.Equal(order, []string{"A", "B", "B", "A", "A", "B", "B", "A"}) {
		t.Fatalf("expected ABBA order, got %v", order)
	}
	if r.BaseExeKB != 4096 || r.HeadExeKB != 3072 {
		t.Fatalf("exe sizes wrong: base=%d head=%d", r.BaseExeKB, r.HeadExeKB)
	}
	// Diff + Go coverprofile changed-branch math
	diff := "diff --git a/tools/h7/foo.go b/tools/h7/foo.go\n+++ b/tools/h7/foo.go\n@@ -10,0 +11,4 @@\n+line11\n+line12\n+line13\n+line14\ndiff --git a/tools/h7/foo_test.go b/tools/h7/foo_test.go\n+++ b/tools/h7/foo_test.go\n@@ -1,0 +2,2 @@\n+test\n"
	changed := parseChangedGoLines(diff)
	if len(changed) != 1 || !changed["tools/h7/foo.go"][11] || !changed["tools/h7/foo.go"][14] {
		t.Fatalf("parseChangedGoLines wrong: %+v", changed)
	}
	prof := "mode: count\nhalo720/tools/h7/foo.go:10.1,12.2 2 1\nhalo720/tools/h7/foo.go:13.1,15.2 2 0\n"
	tot, hit, bps := computeChangedBranchCov(prof, changed)
	if tot != 2 || hit != 1 || bps != 5000 {
		t.Fatalf("expected 1/2 (5000 bps), got %d/%d (%d)", hit, tot, bps)
	}
	// Same-line distinct column spans must NOT collapse (e.g. `if c { a() } else { b() }`).
	sameLineProf := "mode: count\nhalo720/tools/h7/foo.go:11.2,11.15 1 5\nhalo720/tools/h7/foo.go:11.16,11.30 1 0\n"
	if st, sh, sb := computeChangedBranchCov(sameLineProf, changed); st != 2 || sh != 1 || sb != 5000 {
		t.Fatalf("same-line column spans collapsed: got %d/%d (%d bps), want 1/2 (5000)", sh, st, sb)
	}
	r.ChangedBranches, r.HitBranches, r.BranchCovBps = tot, hit, bps
	failBank := judgeToolReceipt(&r, 0, false, false)
	if failBank.Verdict != "FAIL" || !failBank.BranchCovFailed {
		t.Fatalf("expected <95%% branch coverage fail closed: %+v", failBank)
	}

	r.HitBranches, r.BranchCovBps = 2, 10000
	passBank := judgeToolReceipt(&r, 0, false, false)
	if passBank.Verdict != "PASS" || passBank.NetPts <= 0 {
		t.Fatalf("expected PASS with 100%% cov and CPU+Exe win: %+v", passBank)
	}
}

func TestMergeGatesSliceVsCloseout(t *testing.T) {
	t0 := time.Date(2027, 1, 2, 0, 0, 0, 0, time.UTC)
	// Independent REVIEW: OK at or after commit time.
	if prReviewOK([]prReview{{State: "APPROVED", SubmittedAt: t0.Add(-time.Minute)}}, nil, t0) {
		t.Fatal("stale review before HEAD commit time must fail")
	}
	if !prReviewOK(nil, []prComment{{Body: "Looks solid.\nREVIEW: OK deadbeef\n", CreatedAt: t0}}, t0) {
		t.Fatal("REVIEW: OK <sha> comment at HEAD time must pass")
	}
	if prReviewOK([]prReview{{State: "CHANGES_REQUESTED", Body: "REVIEW: OK", SubmittedAt: t0}}, nil, t0) {
		t.Fatal("CHANGES_REQUESTED must fail even if body mentions REVIEW: OK")
	}
	if prReviewOK([]prReview{{State: "APPROVED", SubmittedAt: t0}, {State: "CHANGES_REQUESTED", SubmittedAt: t0.Add(time.Minute)}}, nil, t0) {
		t.Fatal("subsequent CHANGES_REQUESTED after APPROVED must block")
	}
	if !prReviewOK([]prReview{{State: "CHANGES_REQUESTED", SubmittedAt: t0}, {State: "APPROVED", SubmittedAt: t0.Add(time.Minute)}}, nil, t0) {
		t.Fatal("newer APPROVED after earlier CHANGES_REQUESTED must pass")
	}

	// Parent: #5 slice routing: refused on main, allowed on task/5-lean-go-gate.
	if why := parentSliceWhy("Parent: #5\nSlice 1", "main"); why == "" {
		t.Fatal("Parent: #5 slice without Closes #5 must be refused on main")
	}
	if why := parentSliceWhy("Parent: #5\nSlice 1", "task/5-lean-go-gate"); why != "" {
		t.Fatalf("Parent: #5 slice should be allowed on task/5-lean-go-gate: %s", why)
	}
	if why := parentSliceWhy("Parent: #5\nCloses #5", "main"); why != "" {
		t.Fatalf("Closeout Closes #5 should be allowed on main: %s", why)
	}

	// Owner playtest-ok gate: required ONLY on closeout into main touching src/ or oxos/.
	fakeGit := func(_ string, args ...string) (string, error) {
		if len(args) > 0 && args[0] == "diff" {
			return "src/core/entry.c\n", nil
		}
		return "tree123", nil
	}
	origGH := ghOwnerComments
	t.Cleanup(func() { ghOwnerComments = origGH })
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: "other-user", Body: "playtest-ok deadbeef", CreatedAt: t0}}, nil
	}
	// Intermediate slice into task/5-* must NOT require playtest-ok!
	if why := checkPlaytestGate(context.Background(), fakeGit, ".", "5", "task/5-lean-go-gate", "origin/task/5-lean-go-gate", "deadbeef1234", t0.Format(time.RFC3339)); why != "" {
		t.Fatalf("intermediate slice into task/5-* must NOT require playtest-ok: %s", why)
	}
	// Closeout into main WITHOUT owner playtest-ok must be refused!
	if why := checkPlaytestGate(context.Background(), fakeGit, ".", "5", "main", "origin/main", "deadbeef1234", t0.Format(time.RFC3339)); why == "" {
		t.Fatal("closeout into main touching src/ without owner playtest-ok must fail")
	}
	// Owner posting playtest-ok deadbeef on issue #5 passes!
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: repoOwner, Body: "playtest-ok deadbeef", CreatedAt: t0}}, nil
	}
	if why := checkPlaytestGate(context.Background(), fakeGit, ".", "5", "main", "origin/main", "deadbeef1234", t0.Format(time.RFC3339)); why != "" {
		t.Fatalf("owner playtest-ok matching HEAD should pass: %s", why)
	}
}

func TestJudgeAndSettleMergeBanks(t *testing.T) {
	state := t.TempDir()
	t.Setenv("H7_STATE", state)
	_ = os.MkdirAll(filepath.Join(state, "receipts"), 0o755)
	_ = writeValuesMap(map[string]int64{ratchet.HWBankKey: 100, ratchet.ToolBankPrefix + "h7": 50})

	head := "abcdef1234567890"
	mb := "1111111122222222"
	// Write a passing HW receipt (CPU saves 1 ms -> +300 pts, fee 100 -> bank 100 + 200 = 300).
	hwR := hwReceipt{
		OK: true, Mode: "ab", BaseSHA: mb, HeadSHA: head,
		Base:      &hwBuild{Scenes: []hwScene{{Scene: "a30", MedianMS: 16.0, CPUMS: 16.0, GPUMS: 10.0, PeakRAMMB: 90.0}}},
		Head:      &hwBuild{Scenes: []hwScene{{Scene: "a30", MedianMS: 15.0, CPUMS: 15.0, GPUMS: 10.0, PeakRAMMB: 90.0}}},
		HitBlocks: []string{"src/core/entry.c:10"},
	}
	b, _ := json.Marshal(hwR)
	_ = os.WriteFile(filepath.Join(state, "receipts", short(head)+".json"), b, 0o644)

	// Write a passing non-canonical h7 ab-tool receipt (saves 10 ms + 1 MB -> >100 bps, fee 100).
	tR := toolReceipt{
		OK: true, Mode: "ab", Tool: "h7", BaseSHA: mb, HeadSHA: head,
		Workload: "custom_changed_branches", ArgvHash: toolArgvHash("custom_changed_branches", "check", "isa"),
		ExitMatch: true, Samples: 3,
		BaseCPUMS: 90, HeadCPUMS: 80, BasePeakRSSKB: 6 * 1024, HeadPeakRSSKB: 5 * 1024,
		BaseExeKB: 4 * 1024, HeadExeKB: 4 * 1024,
		ChangedBranches: 20, HitBranches: 20, BranchCovBps: 10000,
	}
	tb, _ := json.Marshal(tR)
	_ = os.WriteFile(filepath.Join(state, "receipts", "tool_ab_h7_"+short(head)+".json"), tb, 0o644)

	origGH := ghOwnerComments
	t.Cleanup(func() { ghOwnerComments = origGH })
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) { return nil, nil }

	// Fail closed when git diff tools/ errors.
	errGit := func(_ string, _ ...string) (string, error) { return "", os.ErrPermission }
	if why := judgeMergeBanks(context.Background(), errGit, ".", "5", "origin/main", head, &Report{MergeBase: mb, Head: head}, false); !strings.Contains(why, "failed closed") {
		t.Fatalf("expected fail-closed on git diff error, got: %q", why)
	}
	// Reject hwReceipt with mismatched BaseSHA or non-ab Mode.
	badHW := hwR
	badHW.BaseSHA = "99999999"
	badB, _ := json.Marshal(badHW)
	_ = os.WriteFile(filepath.Join(state, "receipts", short(head)+".json"), badB, 0o644)
	fakeGit := func(_ string, _ ...string) (string, error) { return "tools/h7/main.go\n", nil }
	if why := judgeMergeBanks(context.Background(), fakeGit, ".", "5", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("expected hwReceipt BaseSHA mismatch to fail closed")
	}
	_ = os.WriteFile(filepath.Join(state, "receipts", short(head)+".json"), b, 0o644)

	rep := &Report{ReleaseChanged: true, MergeBase: mb, Head: head}
	if why := judgeMergeBanks(context.Background(), fakeGit, ".", "5", "origin/main", head, rep, false); why != "" {
		t.Fatalf("judgeMergeBanks unexpectedly failed: %s", why)
	}
	if err := settleBanks(rep); err != nil {
		t.Fatalf("settleBanks: %v", err)
	}
	vals := readValues()
	if vals[ratchet.HWBankKey] != 300 {
		t.Fatalf("expected hw/bank=300, got %d", vals[ratchet.HWBankKey])
	}
	if vals[ratchet.ToolBankPrefix+"h7"] <= 50 {
		t.Fatalf("expected tools/bank/h7 to grow above 50, got %d", vals[ratchet.ToolBankPrefix+"h7"])
	}
	if vals[ratchet.Best+"hw/cpu_us/a30"] != 15000 {
		t.Fatalf("expected best/hw/cpu_us/a30=15000, got %d", vals[ratchet.Best+"hw/cpu_us/a30"])
	}

	// Missing HW receipt must fail closed without owner hw-waive, and pass ONLY when owner posts hw-waive.
	noHWHead := "fedcba0987654321"
	noToolsGit := func(_ string, _ ...string) (string, error) { return "", nil }
	if why := judgeMergeBanks(context.Background(), noToolsGit, ".", "11", "origin/main", noHWHead, &Report{ReleaseChanged: true, MergeBase: mb, Head: noHWHead}, false); why == "" {
		t.Fatal("missing HW receipt without hw-waive must fail closed")
	}
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: "other-user", Body: "hw-waive"}}, nil
	}
	if why := judgeMergeBanks(context.Background(), noToolsGit, ".", "11", "origin/main", noHWHead, &Report{ReleaseChanged: true, MergeBase: mb, Head: noHWHead}, false); why == "" {
		t.Fatal("non-owner hw-waive must fail closed")
	}
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: repoOwner, Body: "hw-waive"}}, nil
	}
	if why := judgeMergeBanks(context.Background(), noToolsGit, ".", "11", "origin/main", noHWHead, &Report{ReleaseChanged: true, MergeBase: mb, Head: noHWHead}, false); why != "" {
		t.Fatalf("owner hw-waive during bootstrap should bypass missing HW receipt: %s", why)
	}
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) { return nil, nil }

	// Verify CLI help smoke test works cleanly.
	var out, errb bytes.Buffer
	if rc := realMain([]string{"help"}, &out, &errb); rc != ExitPass || !strings.Contains(out.String(), "modularity") {
		t.Fatalf("h7 help failed: %d %s", rc, out.String())
	}
}

func TestJudgeAndSettleKernelBank(t *testing.T) {
	state := t.TempDir()
	t.Setenv("H7_STATE", state)
	_ = os.MkdirAll(filepath.Join(state, "receipts"), 0o755)
	_ = writeValuesMap(map[string]int64{
		ratchet.HWBankKey:           200,
		ratchet.KernelBankKey:       50,
		ratchet.ToolBankPrefix + "h7": 150,
	})

	origGH := ghOwnerComments
	t.Cleanup(func() { ghOwnerComments = origGH })
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) { return nil, nil }

	mb := "1111111122222222"
	head := "9988776655443322"
	kernelOnlyGit := func(_ string, _ ...string) (string, error) {
		return "oxos/kernel/src/core/sched.c\nsrc/recipe/kernel.tsv\n", nil
	}

	// 1. Kernel-only PR (oxos/ + src/recipe/kernel.tsv, ReleaseChanged=true) with NO HW receipt and NO kernel receipt
	//    must complain ONLY about missing kernel receipt (NOT hw/bank).
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); !strings.Contains(why, "kernel_ab_") || strings.Contains(why, "release XBE") {
		t.Fatalf("kernel-only PR should require kernel_ab_ receipt only, got: %q", why)
	}

	// 2. Non-owner kernel-waive must fail closed; owner kernel-waive bypasses missing kernel receipt (and does NOT require hw-waive!).
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: "other-user", Body: "kernel-waive"}}, nil
	}
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("non-owner kernel-waive must fail closed")
	}
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) {
		return []ghComment{{Login: repoOwner, Body: "kernel-waive"}}, nil
	}
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why != "" {
		t.Fatalf("owner kernel-waive on kernel-only PR should pass without hw receipt: %s", why)
	}
	ghOwnerComments = func(context.Context, string, string) ([]ghComment, error) { return nil, nil }

	// 3. Stale/mismatched BaseSHA, non-ab Mode, partial categories, or duplicate categories must be rejected fail-closed.
	validKR := kernelReceipt{
		OK: true, Mode: "ab", BaseSHA: mb, HeadSHA: head,
		BaseKeptBytes: 151552, HeadKeptBytes: 147456, // -4096 B = +100 size pts
		Categories: []KernelCategoryStamp{
			{Category: "bulk_mem", BaseCyc: 1000, HeadCyc: 980, DeltaBps: 200, NoiseBps: 15},
			{Category: "alloc_mm", BaseCyc: 800, HeadCyc: 790, DeltaBps: 150, NoiseBps: 10},
			{Category: "sched_sync", BaseCyc: 500, HeadCyc: 495, DeltaBps: 100, NoiseBps: 10},
			{Category: "storage_fs_cci", BaseCyc: 2000, HeadCyc: 1970, DeltaBps: 150, NoiseBps: 15},
			{Category: "hw_loader", BaseCyc: 600, HeadCyc: 591, DeltaBps: 150, NoiseBps: 10},
			{Category: "game_load", BaseCyc: 5000000, HeadCyc: 4925000, DeltaBps: 150, NoiseBps: 20},
		}, // mean perf = (200+150+100+150+150+150)/6 = +150 pts; total net = +250 pts; fee 100 -> bank +150 (50 -> 200)
		ChangedBranches: 20, HitBranches: 20, BranchCovBps: 10000,
	}
	writeKR := func(kr kernelReceipt) {
		b, _ := json.Marshal(kr)
		_ = os.WriteFile(filepath.Join(state, "receipts", "kernel_ab_"+short(head)+".json"), b, 0o644)
	}

	partialKR := validKR
	partialKR.Categories = validKR.Categories[:2]
	writeKR(partialKR)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("partial-category kernel receipt must fail closed")
	}

	missingGameLoad := validKR
	missingGameLoad.Categories = validKR.Categories[:5]
	if kernelReceiptOK(&missingGameLoad, mb, head) {
		t.Fatal("kernelReceiptOK must reject receipt missing game_load")
	}
	writeKR(missingGameLoad)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("kernel receipt missing game_load must fail closed")
	}

	dupKR := validKR
	dupKR.Categories = append(append([]KernelCategoryStamp{}, validKR.Categories...), KernelCategoryStamp{Category: "bulk_mem", DeltaBps: 900, NoiseBps: 10})
	writeKR(dupKR)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("duplicate-category kernel receipt must fail closed")
	}

	badBase := validKR
	badBase.BaseSHA = "deadbeef"
	writeKR(badBase)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("mismatched BaseSHA kernel receipt must fail closed")
	}

	badMode := validKR
	badMode.Mode = "single"
	writeKR(badMode)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); why == "" {
		t.Fatal("non-ab Mode kernel receipt must fail closed")
	}

	badCov := validKR
	badCov.HitBranches, badCov.BranchCovBps = 18, 9000
	writeKR(badCov)
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); !strings.Contains(why, "kernel/bank FAIL") {
		t.Fatalf("expected <95%% branch cov kernel/bank FAIL, got: %q", why)
	}

	// 4. Valid kernel_ab_ receipt passes kernel-only PR WITHOUT any HW receipt and settles values.tsv cleanly.
	writeKR(validKR)
	rep := &Report{ReleaseChanged: true, MergeBase: mb, Head: head}
	if why := judgeMergeBanks(context.Background(), kernelOnlyGit, ".", "9", "origin/main", head, rep, false); why != "" {
		t.Fatalf("valid kernel_ab_ receipt on kernel-only PR failed: %s", why)
	}
	if rep.HWBank != nil || rep.KernelBank == nil {
		t.Fatalf("expected KernelBank only (HWBank nil), got HWBank=%v KernelBank=%v", rep.HWBank, rep.KernelBank)
	}
	if err := settleBanks(rep); err != nil {
		t.Fatalf("settleBanks: %v", err)
	}
	vals := readValues()
	if vals[ratchet.KernelBankKey] != 200 {
		t.Fatalf("expected kernel/bank=200 (50 + 250 - 100), got %d", vals[ratchet.KernelBankKey])
	}
	if vals[ratchet.Best+"kernel/kept_bytes"] != 147456 {
		t.Fatalf("expected best/kernel/kept_bytes=147456, got %d", vals[ratchet.Best+"kernel/kept_bytes"])
	}
	if vals[ratchet.Best+"kernel/cat/bulk_mem"] != 980 || vals[ratchet.Best+"kernel/cat/sched_sync"] != 495 || vals[ratchet.Best+"kernel/cat/game_load"] != 4925000 {
		t.Fatalf("expected best/kernel/cat/* settled, got bulk_mem=%d sched_sync=%d game_load=%d",
			vals[ratchet.Best+"kernel/cat/bulk_mem"], vals[ratchet.Best+"kernel/cat/sched_sync"], vals[ratchet.Best+"kernel/cat/game_load"])
	}
	// hw/bank and tools/bank/h7 must remain completely untouched.
	if vals[ratchet.HWBankKey] != 200 || vals[ratchet.ToolBankPrefix+"h7"] != 150 {
		t.Fatalf("non-kernel banks were modified: hw=%d tool=%d", vals[ratchet.HWBankKey], vals[ratchet.ToolBankPrefix+"h7"])
	}

	// 5. Release kernel.tsv-only pin change triggers kernel/bank only; dev-only kernel.tsv (ReleaseChanged=false) triggers neither.
	pinOnlyGit := func(_ string, _ ...string) (string, error) { return "src/recipe/kernel.tsv\n", nil }
	repPinRel := &Report{ReleaseChanged: true, MergeBase: mb, Head: head}
	if why := judgeMergeBanks(context.Background(), pinOnlyGit, ".", "9", "origin/main", head, repPinRel, false); why != "" || repPinRel.KernelBank == nil || repPinRel.HWBank != nil {
		t.Fatalf("release kernel.tsv-only change should trigger kernel/bank only: why=%q hw=%v kb=%v", why, repPinRel.HWBank, repPinRel.KernelBank)
	}
	repPinDev := &Report{ReleaseChanged: false, MergeBase: mb, Head: head}
	if why := judgeMergeBanks(context.Background(), pinOnlyGit, ".", "9", "origin/main", head, repPinDev, false); why != "" || repPinDev.KernelBank != nil || repPinDev.HWBank != nil {
		t.Fatalf("dev-only kernel.tsv change should trigger neither bank: why=%q hw=%v kb=%v", why, repPinDev.HWBank, repPinDev.KernelBank)
	}

	// 6. Kernel PR also touching dev-only src/dev/* (0 B in release) must STILL require kernel/bank ONLY (NOT hw/bank).
	kernelPlusDevGit := func(_ string, _ ...string) (string, error) {
		return "oxos/kernel/src/diagnostics/kprof.c\nsrc/recipe/kernel.tsv\nsrc/dev/kprof_dev.c\n", nil
	}
	repKDev := &Report{ReleaseChanged: true, MergeBase: mb, Head: head}
	if why := judgeMergeBanks(context.Background(), kernelPlusDevGit, ".", "9", "origin/main", head, repKDev, false); why != "" || repKDev.KernelBank == nil || repKDev.HWBank != nil {
		t.Fatalf("oxos/+kernel.tsv+src/dev/ PR should trigger kernel/bank only (not hw/bank): why=%q hw=%v kb=%v", why, repKDev.HWBank, repKDev.KernelBank)
	}

	// 7. Mixed PR touching release src/ game code AND oxos/ MUST require BOTH hw/bank and kernel/bank.
	mixedGit := func(_ string, _ ...string) (string, error) {
		return "src/core/entry.c\noxos/kernel/src/core/sched.c\n", nil
	}
	if why := judgeMergeBanks(context.Background(), mixedGit, ".", "9", "origin/main", head, &Report{ReleaseChanged: true, MergeBase: mb, Head: head}, false); !strings.Contains(why, "release XBE changed") {
		t.Fatalf("mixed src/+oxos/ PR without hw receipt must fail on hw/bank, got: %q", why)
	}
}
