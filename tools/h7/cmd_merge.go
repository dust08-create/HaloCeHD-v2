package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"os"
	P "path/filepath"
	"regexp"
	"slices"
	S "strings"
	"time"

	"halo720/tools/ratchet"
)

var (
	parentRe        = regexp.MustCompile(`(?mi)^(?:Parent|Part of):\s*#(\d+)\b`)
	closesRe        = regexp.MustCompile(`(?mi)\b(?:Closes|Fixes|Resolves)\s+#(\d+)\b`)
	rePlaytestOK    = regexp.MustCompile(`(?mi)^[ \t]*playtest-ok(?:\s+\S+)?[ \t]*$`)
	rePlaytestOKSHA = regexp.MustCompile(`(?mi)^[ \t]*playtest-ok\s+([0-9a-f]{7,40})\b`)
)

func init() {
	register(&Cmd{
		Name:  "merge",
		Short: "merge a reviewed, gated ticket branch (slice into task/<N>-* or closeout into main)",
		Usage: "h7 merge TICKET [BRANCH] [--base REF]",
		Help:  "Enforces REVIEW: OK at/after HEAD, owner playtest-ok ONLY on closeout into main, runs h7 gate --merge, judges & settles ratchet banks into v2 values.tsv, and merges.",
		Setup: func(fs *flag.FlagSet) func(*Ctx, []string) int {
			base := fs.String("base", "", "target branch (default: PR baseRefName, else main)")
			return func(c *Ctx, pos []string) int {
				if len(pos) < 1 || len(pos) > 2 {
					return exitf(c.Out, ExitRefused, "h7 merge: REFUSED  usage: h7 merge TICKET [BRANCH] [--base REF]")
				}
				root, _ := os.Getwd()
				for ; !dirExists(P.Join(root, "HaloCeHD-v2")) && !dirExists(P.Join(root, "HaloCeHD")) && P.Dir(root) != root; root = P.Dir(root) {
				}
				return (&merger{c, root, S.TrimPrefix(pos[0], "#"), S.Join(pos[1:], ""), *base, mergeRun, realGate}).do(context.Background())
			}
		},
	})
}

type merger struct {
	c                                *Ctx
	root, ticket, branch, targetBase string
	run                              func(context.Context, string, string, ...string) (string, error)
	gate                             func(context.Context, *Ctx, string, string, string) (int, error)
}

func mergeRun(ctx context.Context, dir, name string, args ...string) (string, error) {
	o, e, err := runCmd(ctx, dir, nil, name, args...)
	if err != nil {
		err = ef("%s %s: %v: %s", name, S.Join(args, " "), err, trimS(e))
	}
	return trimS(o), err
}

func realGate(ctx context.Context, c *Ctx, wt, ticket, baseRef string) (int, error) {
	os.Setenv("H7_TICKET", ticket)
	code := runVerdict(c, ModeGate, opts{dir: wt, base: baseRef, allowBase: baseRef != defaultBase, merge: true}, nil)
	if code == ExitPass {
		if out, err := mergeRun(ctx, wt, "git", "diff", "--name-only", baseRef+"..HEAD", "--", "oxos/kernel/"); err == nil && S.TrimSpace(out) != "" {
			tmp, _ := os.MkdirTemp("", "h7-oxos-*")
			defer os.RemoveAll(tmp)
			prog, env := goTool(selfStarts(wt)...)
			if res, err := runGo(ctx, wt, prog, env, "run", "./tools/oxosbuild", "kernel", "-src", P.Join(wt, "oxos"), "-out", tmp, "-probe1", "1", "-level2", "1", "-version", "0.6.9", "-stamp", "Dec 13 2026 12:00:00"); err != nil {
				xfp(c.Out, "h7 gate: FAIL oxos-kernel: %v\n%s\n", err, S.TrimSpace(string(res)))
				return ExitFail, nil
			}
		}
	}
	return code, nil
}

type prReview struct {
	State, Body string
	SubmittedAt time.Time
}
type prComment struct {
	Body      string
	CreatedAt time.Time
}

func hasReviewOKLine(body string) bool {
	return slices.ContainsFunc(S.Split(normNL(body), "\n"), func(l string) bool {
		t := S.ToUpper(S.TrimSpace(l))
		return t == "REVIEW: OK" || S.HasPrefix(t, "REVIEW: OK ")
	})
}

func prReviewOK(reviews []prReview, comments []prComment, since time.Time) bool {
	var latestOK, latestBlock time.Time
	for _, r := range reviews {
		if r.SubmittedAt.Before(since) {
			continue
		}
		st := S.ToUpper(r.State)
		if st == "CHANGES_REQUESTED" {
			if r.SubmittedAt.After(latestBlock) {
				latestBlock = r.SubmittedAt
			}
			continue
		}
		if st == "APPROVED" || (st != "DISMISSED" && hasReviewOKLine(r.Body)) {
			if r.SubmittedAt.After(latestOK) {
				latestOK = r.SubmittedAt
			}
		}
	}
	for _, c := range comments {
		if !c.CreatedAt.Before(since) && hasReviewOKLine(c.Body) {
			if c.CreatedAt.After(latestOK) {
				latestOK = c.CreatedAt
			}
		}
	}
	return !latestOK.IsZero() && !latestBlock.After(latestOK)
}

func isMainBranch(name string) bool {
	return name == "" || name == "main" || name == "origin/main" || name == "refs/heads/main"
}

func parentSliceWhy(msg, targetBase string) string {
	if !isMainBranch(targetBase) {
		return ""
	}
	closed := map[string]bool{}
	for _, m := range closesRe.FindAllStringSubmatch(msg, -1) {
		closed[m[1]] = true
	}
	for _, m := range parentRe.FindAllStringSubmatch(msg, -1) {
		if !closed[m[1]] {
			return "intermediate Parent: #" + m[1] + " slices must target task/" + m[1] + "-*, not main"
		}
	}
	return ""
}

func checkPlaytestGate(ctx context.Context, runGit func(string, ...string) (string, error), repo, ticket, targetBase, baseRef, headSHA, since string) string {
	if !isMainBranch(targetBase) {
		return ""
	}
	changed, err := runGit(repo, "diff", "--name-only", baseRef+"..."+headSHA)
	if err != nil {
		return xsp("playtest-ok gate failed closed: %v", err)
	}
	touches := false
	for _, f := range S.Split(S.TrimSpace(changed), "\n") {
		f = S.TrimSpace(S.ReplaceAll(f, "\\", "/"))
		if S.HasPrefix(f, "src/") || S.HasPrefix(f, "oxos/") {
			touches = true
			break
		}
	}
	if !touches {
		return ""
	}
	sinceT, err := time.Parse(time.RFC3339, S.TrimSpace(since))
	if err != nil || sinceT.IsZero() {
		return xsp("playtest-ok gate failed closed: bad HEAD time %q", since)
	}
	cs, err := ghOwnerComments(ctx, repo, ticket)
	if err != nil {
		return xsp("playtest-ok gate failed closed: %v", err)
	}
	headTree, _ := runGit(repo, "rev-parse", headSHA+"^{tree}")
	headTree = S.TrimSpace(headTree)
	for _, c := range cs {
		if !S.EqualFold(c.Login, repoOwner) || !rePlaytestOK.MatchString(normNL(c.Body)) {
			continue
		}
		if ms := rePlaytestOKSHA.FindAllStringSubmatch(normNL(c.Body), -1); len(ms) > 0 {
			for _, m := range ms {
				if sha := S.ToLower(m[1]); S.HasPrefix(S.ToLower(headSHA), sha) {
					return ""
				} else if headTree != "" {
					if t, err := runGit(repo, "rev-parse", sha+"^{tree}"); err == nil && S.TrimSpace(t) == headTree {
						return ""
					}
				}
			}
		} else if !c.CreatedAt.Before(sinceT) {
			return ""
		}
	}
	return xsp("closeout PR #%s into main touches src/ or oxos/ without owner `playtest-ok <sha>` on issue #%s", ticket, ticket)
}

type hwScene struct {
	Scene      string  `json:"scene"`
	MedianMS   float64 `json:"median_ms"`
	CPUMS      float64 `json:"cpu_ms"`
	CPUNoiseMS float64 `json:"cpu_noise_ms"`
	GPUMS      float64 `json:"gpu_ms"`
	GPUNoiseMS float64 `json:"gpu_noise_ms"`
	NoiseMS    float64 `json:"noise_ms"`
	PeakRAMMB  float64 `json:"peak_ram_mb"`
}
type hwBuild struct {
	Scenes []hwScene `json:"scenes"`
}
type hwSceneDelta struct {
	Scene      string  `json:"scene"`
	NoiseMS    float64 `json:"noise_ms"`
	CPUNoiseMS float64 `json:"cpu_noise_ms"`
	GPUNoiseMS float64 `json:"gpu_noise_ms"`
}
type hwReceipt struct {
	OK           bool           `json:"ok"`
	Mode         string         `json:"mode"`
	BaseSHA      string         `json:"base_sha"`
	HeadSHA      string         `json:"head_sha"`
	Base         *hwBuild       `json:"base"`
	Head         *hwBuild       `json:"head"`
	SceneDeltas  []hwSceneDelta `json:"scene_deltas"`
	HitBlocks    []string       `json:"hit_blocks"`
	MissedBlocks []string       `json:"missed_blocks"`
}

func readReceiptJSON[T any](prefix, g string) (r T, path string, err error) {
	path = P.Join(stateDir(), "receipts", prefix+short(g)+".json")
	b, err := os.ReadFile(path)
	if err != nil && short(g) != g {
		if b2, err2 := os.ReadFile(P.Join(stateDir(), "receipts", prefix+g+".json")); err2 == nil {
			b, err = b2, nil
		}
	}
	return r, path, errors.Join(err, json.Unmarshal(b, &r))
}

func microsOf(ms float64) int64 { return int64(ms*1000 + 0.5) }

func hwScenesFromReceipt(r *hwReceipt) []ratchet.HWSceneSample {
	if r == nil || r.Base == nil || r.Head == nil {
		return nil
	}
	baseBy, nBy, cnBy, gnBy := map[string]hwScene{}, map[string]int64{}, map[string]int64{}, map[string]int64{}
	for _, b := range r.Base.Scenes {
		baseBy[b.Scene] = b
	}
	for _, d := range r.SceneDeltas {
		if d.NoiseMS > 0 {
			nBy[d.Scene] = microsOf(d.NoiseMS)
		}
		if d.CPUNoiseMS > 0 {
			cnBy[d.Scene] = microsOf(d.CPUNoiseMS)
		}
		if d.GPUNoiseMS > 0 {
			gnBy[d.Scene] = microsOf(d.GPUNoiseMS)
		}
	}
	var out []ratchet.HWSceneSample
	for _, h := range r.Head.Scenes {
		b, ok := baseBy[h.Scene]
		if !ok || h.Scene == "" {
			continue
		}
		s := ratchet.HWSceneSample{
			Scene: h.Scene, NoiseUs: nBy[h.Scene],
			CPUNoiseUs: max(cnBy[h.Scene], microsOf(b.CPUNoiseMS), microsOf(h.CPUNoiseMS)),
			GPUNoiseUs: max(gnBy[h.Scene], microsOf(b.GPUNoiseMS), microsOf(h.GPUNoiseMS)),
		}
		both := func(bv, hv float64, mul float64, bd, hd *int64) {
			if bv > 0 && hv > 0 {
				*bd, *hd = int64(bv*mul+0.5), int64(hv*mul+0.5)
			}
		}
		both(b.MedianMS, h.MedianMS, 1000, &s.BaseFrameUs, &s.HeadFrameUs)
		both(b.CPUMS, h.CPUMS, 1000, &s.BaseCPUUs, &s.HeadCPUUs)
		both(b.GPUMS, h.GPUMS, 1000, &s.BaseGPUUs, &s.HeadGPUUs)
		both(b.PeakRAMMB, h.PeakRAMMB, 1024, &s.BaseRAMKB, &s.HeadRAMKB)
		out = append(out, s)
	}
	slices.SortFunc(out, func(a, b ratchet.HWSceneSample) int { return S.Compare(a.Scene, b.Scene) })
	return out
}

type kernelReceipt struct {
	OK              bool                  `json:"ok"`
	Mode            string                `json:"mode"`
	BaseSHA         string                `json:"base_sha"`
	HeadSHA         string                `json:"head_sha"`
	BaseKeptBytes   int64                 `json:"base_kept_bytes"`
	HeadKeptBytes   int64                 `json:"head_kept_bytes"`
	Categories      []KernelCategoryStamp `json:"categories"`
	ChangedBranches int                   `json:"changed_branches"`
	HitBranches     int                   `json:"hit_branches"`
	BranchCovBps    int                   `json:"branch_cov_bps"`
}

func kernelReceiptOK(r *kernelReceipt, base, head string) bool {
	return r != nil && r.OK && S.EqualFold(r.Mode, "ab") &&
		shaMatch(r.BaseSHA, base) && shaMatch(r.HeadSHA, head) &&
		r.BaseKeptBytes > 0 && r.HeadKeptBytes > 0 &&
		ratchet.ValidateKernelCategories(kernelCategoriesFromReceipt(r)) == nil
}

func kernelCategoriesFromReceipt(r *kernelReceipt) []ratchet.KernelCategorySample {
	if r == nil {
		return nil
	}
	var out []ratchet.KernelCategorySample
	for _, c := range r.Categories {
		if c.Category == "" {
			continue
		}
		out = append(out, ratchet.KernelCategorySample{
			Category: c.Category,
			DeltaBps: c.DeltaBps,
			NoiseBps: c.NoiseBps,
		})
	}
	slices.SortFunc(out, func(a, b ratchet.KernelCategorySample) int { return S.Compare(a.Category, b.Category) })
	return out
}

func hasWaiver(approvals []byte, prefix string) bool {
	p := S.ToLower(prefix)
	return slices.ContainsFunc(S.Split(normNL(string(approvals)), "\n"), func(l string) bool {
		s := S.ToLower(S.TrimSpace(l))
		return s == p || S.HasPrefix(s, p+" ")
	})
}

func judgeMergeBanks(ctx context.Context, runGit func(string, ...string) (string, error), repo, ticket, baseRef, headSHA string, rep *Report, bug bool) string {
	vals, appr := readValues(), ownerApprovals(ctx, repo, ticket)
	changedOut, err := runGit(repo, "diff", "--name-only", rep.MergeBase+".."+headSHA)
	if err != nil {
		return xsp("merge bank check failed closed: git diff: %v", err)
	}
	var srcOtherChanged, oxosChanged, kernelPinChanged bool
	var tools []string
	for _, l := range S.Split(normNL(changedOut), "\n") {
		p := S.TrimSpace(S.ReplaceAll(l, "\\", "/"))
		if p == "" {
			continue
		}
		switch {
		case p == kernelPinFile:
			kernelPinChanged = true
		case S.HasPrefix(p, "src/dev/") || S.HasPrefix(p, "src/playtest/"):
			// Dev/playtest-only modules compile to 0 B in release and never trigger hw/bank.
		case S.HasPrefix(p, "src/"):
			srcOtherChanged = true
		case S.HasPrefix(p, "oxos/"):
			oxosChanged = true
		case S.HasPrefix(p, "tools/") && S.HasSuffix(p, ".go") && !S.HasSuffix(p, "_test.go"):
			if d := S.Split(p, "/"); len(d) >= 3 {
				if wt := workloadTool(d[1]); wt != "" {
					tools = append(tools, wt)
				}
			}
		}
	}
	kernelChanged := oxosChanged || (kernelPinChanged && rep.ReleaseChanged)
	hwChanged := rep.ReleaseChanged && (!kernelChanged || srcOtherChanged)

	if hwChanged {
		waived := hasWaiver(appr, "hw-waive")
		r, path, err := readReceiptJSON[hwReceipt]("", headSHA)
		if err != nil || !r.OK || !S.EqualFold(r.Mode, "ab") || !shaMatch(r.HeadSHA, headSHA) || !shaMatch(r.BaseSHA, rep.MergeBase) {
			if !waived {
				return xsp("release XBE changed: missing/stale xbx bench AB receipt %s (%v)", path, err)
			}
		} else {
			scenes, totalB, covBps := hwScenesFromReceipt(&r), len(r.HitBlocks)+len(r.MissedBlocks), 10000
			if totalB > 0 {
				covBps = (len(r.HitBlocks) * 10000) / totalB
			}
			res := ratchet.JudgeHWBank(ratchet.HWBankInput{
				Scenes: scenes, BankPts: vals[ratchet.HWBankKey], BugIssue: bug, Waived: waived,
				ChangedBranches: totalB, BranchCovBps: covBps,
			})
			rep.HWBank = &HWBankStamp{res, scenes}
			if res.Verdict != "PASS" {
				return "hw/bank FAIL: " + res.Line()
			}
		}
	}
	if kernelChanged {
		waived := hasWaiver(appr, "kernel-waive")
		r, path, err := readReceiptJSON[kernelReceipt]("kernel_ab_", headSHA)
		if err != nil || !kernelReceiptOK(&r, rep.MergeBase, headSHA) {
			if !waived {
				return xsp("kernel changed: missing/stale xbx kbench AB receipt %s (%v)", path, err)
			}
		} else {
			cats := kernelCategoriesFromReceipt(&r)
			covBps := r.BranchCovBps
			if r.ChangedBranches > 0 && covBps == 0 && r.HitBranches > 0 {
				covBps = (r.HitBranches * 10000) / r.ChangedBranches
			}
			res := ratchet.JudgeKernelBank(ratchet.KernelBankInput{
				Categories:      cats,
				BaseKeptBytes:   r.BaseKeptBytes,
				HeadKeptBytes:   r.HeadKeptBytes,
				BankPts:         vals[ratchet.KernelBankKey],
				BugIssue:        bug,
				Waived:          waived,
				ChangedBranches: r.ChangedBranches,
				BranchCovBps:    covBps,
			})
			rep.KernelBank = &KernelBankStamp{
				Result:        res,
				HeadKeptBytes: r.HeadKeptBytes,
				Categories:    r.Categories,
			}
			if res.Verdict != "PASS" {
				return "kernel/bank FAIL: " + res.Line()
			}
		}
	}
	slices.Sort(tools)
	for _, tool := range slices.Compact(tools) {
		waived := hasWaiver(appr, "tool-waive "+tool)
		r, path, err := readReceiptJSON[toolReceipt]("tool_ab_"+tool+"_", headSHA)
		if err != nil || !toolReceiptOK(&r, tool, rep.MergeBase, headSHA) {
			if !waived {
				return xsp("tool %s changed: missing/invalid ab-tool receipt %s (%v)", tool, path, err)
			}
			continue
		}
		res := judgeToolReceipt(&r, vals[ratchet.ToolBankPrefix+tool], bug, waived)
		rep.ToolBanks = append(rep.ToolBanks, res)
		if res.Verdict != "PASS" {
			return "tool bank FAIL: " + res.Line()
		}
	}
	return ""
}

func settleBanks(rep *Report) error {
	v := readValues()
	setMin := func(k string, n int64) {
		if cur, ok := v[k]; !ok || n < cur {
			v[k] = n
		}
	}
	if hb := rep.HWBank; hb != nil && hb.Result.Verdict == "PASS" {
		v[ratchet.HWBankKey] = hb.Result.NewBank
		for _, s := range hb.Scenes {
			for _, m := range []struct {
				k string
				n int64
			}{{"cpu_us", s.HeadCPUUs}, {"gpu_us", s.HeadGPUUs}, {"ram_kb", s.HeadRAMKB}, {"frame_us", s.HeadFrameUs}} {
				if m.n > 0 {
					setMin(ratchet.Best+"hw/"+m.k+"/"+s.Scene, m.n)
				}
			}
		}
	}
	if kb := rep.KernelBank; kb != nil && kb.Result.Verdict == "PASS" {
		v[ratchet.KernelBankKey] = kb.Result.NewBank
		if kb.HeadKeptBytes > 0 {
			setMin(ratchet.Best+"kernel/kept_bytes", kb.HeadKeptBytes)
		}
		for _, c := range kb.Categories {
			if c.Category != "" && c.HeadCyc > 0 {
				setMin(ratchet.Best+"kernel/cat/"+c.Category, c.HeadCyc)
			}
		}
	}
	for _, tb := range rep.ToolBanks {
		if tb.Verdict == "PASS" && tb.Key != "" {
			v[tb.Key] = tb.NewBank
		}
	}
	return writeValuesMap(v)
}

func (m *merger) install(ctx context.Context, repo, name string) error {
	p := func(sfx string) string { return P.Join(m.root, "toolchain", "bin", name+sfx) }
	prog, env := goTool(selfStarts(repo)...)
	if out, err := runGo(ctx, repo, prog, env, "build", "-o", p(".new.exe"), "./tools/"+name); err != nil {
		return ef("go build %s: %v\n%s", name, err, out)
	}
	old, exe := p(".old.exe"), p(".exe")
	_ = os.Remove(old)
	if err := os.Rename(exe, old); err != nil && !os.IsNotExist(err) {
		return err
	}
	if err := os.Rename(p(".new.exe"), exe); err != nil {
		_ = os.Rename(old, exe)
		return err
	}
	return nil
}

func (m *merger) do(ctx context.Context) int {
	repoName, wtDir := "HaloCeHD-v2", "wt-v2"
	if !dirExists(P.Join(m.root, repoName)) {
		repoName, wtDir = "HaloCeHD", "wt"
	}
	T, repo, W := m.ticket, P.Join(m.root, repoName), P.Join(m.root, wtDir, m.ticket)
	say := func(f string, a ...any) { xfp(m.c.Out, "h7 merge: "+f+"\n", a...) }
	refuse := func(f string, a ...any) int { say("REFUSED  "+f, a...); return ExitRefused }
	fail := func(err error) int { say("TOOL  %v", err); return ExitTool }
	gh := func(args ...string) (string, error) { return m.run(ctx, m.root, "gh", append(args, "-R", repoSlug)...) }
	git := func(dir string, args ...string) (string, error) { return m.run(ctx, dir, "git", args...) }
	if !dirExists(W) {
		return refuse("worktree %s missing", W)
	}
	if m.branch == "" {
		b, err := git(W, "rev-parse", "--abbrev-ref", "HEAD")
		if err != nil {
			return fail(err)
		}
		m.branch = b
	}
	B, targetBase := m.branch, m.targetBase
	if targetBase == "" {
		if b, err := gh("pr", "view", B, "--json", "baseRefName", "-q", ".baseRefName"); err == nil && b != "" {
			targetBase = b
		} else {
			targetBase = "main"
		}
	}
	baseRef := "origin/" + S.TrimPrefix(targetBase, "origin/")
	if _, err := git(repo, "fetch", "-q", "origin"); err != nil {
		return fail(err)
	}
	G, err := git(repo, "rev-parse", "origin/"+B)
	if h, err2 := git(W, "rev-parse", "HEAD"); err != nil || err2 != nil || h != G {
		return refuse("%s is not at origin/%s (%s); push first", W, B, G)
	}
	msgs, _ := git(repo, "log", "--format=%B", baseRef+".."+G)
	if prBody, err := gh("pr", "view", B, "--json", "body", "-q", ".body"); err == nil && prBody != "" {
		msgs += "\n" + prBody
	}
	if why := parentSliceWhy(msgs, targetBase); why != "" {
		return refuse("%s", why)
	}
	since, _ := git(repo, "log", "-1", "--format=%cI", G)
	sinceT, err := time.Parse(time.RFC3339, since)
	prOut, prErr := gh("pr", "view", B, "--json", "reviews,comments")
	var pv struct {
		Reviews  []prReview  `json:"reviews"`
		Comments []prComment `json:"comments"`
	}
	if err != nil || prErr != nil || json.Unmarshal([]byte(prOut), &pv) != nil || !prReviewOK(pv.Reviews, pv.Comments, sinceT) {
		return refuse("no independent REVIEW: OK / APPROVED on PR for #%s at/after %s", T, since)
	}
	if why := checkPlaytestGate(ctx, git, repo, T, targetBase, baseRef, G, since); why != "" {
		return refuse("%s", why)
	}
	if code, err := m.gate(ctx, m.c, W, T, baseRef); err != nil || code != ExitPass {
		say("gate did not PASS (exit %d %v)", code, err)
		return max(code, 1)
	}
	var rep Report
	sb, err := os.ReadFile(stampPath(W, G))
	if err = errors.Join(err, json.Unmarshal(sb, &rep)); err != nil {
		return refuse("unreadable stamp for %s: %v", short(G), err)
	}
	baseSHA, _ := git(repo, "rev-parse", baseRef)
	mb, _ := git(repo, "merge-base", baseRef, G)
	if rep.Verdict != VPass || !rep.Merge || rep.Head != G || rep.BaseSHA != baseSHA || rep.MergeBase != mb {
		return refuse("stale or mismatched gate stamp")
	}
	isCloseout := isMainBranch(targetBase)
	if isCloseout {
		if why := judgeMergeBanks(ctx, git, repo, T, baseRef, G, &rep, os.Getenv("H7_BUG") == "1"); why != "" {
			return refuse("%s", why)
		}
	}
	if st, _ := gh("pr", "view", B, "--json", "state", "-q", ".state"); st != "OPEN" {
		title, _ := gh("issue", "view", T, "--json", "title", "-q", ".title")
		if _, err := gh("pr", "create", "--head", B, "--base", S.TrimPrefix(targetBase, "origin/"), "--title", title, "--body", "Closes #"+T); err != nil {
			return fail(err)
		}
	}
	if _, err := gh("pr", "merge", B, "--merge", "--match-head-commit", G); err != nil {
		return fail(err)
	}
	if isCloseout {
		_, _ = git(repo, "pull", "--ff-only", "-q")
		for _, n := range []string{"h7", "xbx"} {
			if err := m.install(ctx, repo, n); err != nil {
				say("INSTALL WARN (%s): %v", n, err)
			}
		}
		if err := settleBanks(&rep); err != nil {
			say("BANK SETTLE WARN: %v", err)
		}
	}
	_, _ = git(repo, "worktree", "remove", "--force", W)
	_, _ = git(repo, "worktree", "prune")
	_, _ = git(repo, "branch", "-D", B)
	_, _ = git(repo, "push", "-q", "origin", "--delete", B)
	if isCloseout {
		if st, _ := gh("issue", "view", T, "--json", "state", "-q", ".state"); st == "OPEN" {
			_, _ = gh("issue", "close", T, "-c", "Merged by h7 merge into main ("+short(G)+").")
		}
	}
	say("#%s merged into %s (%s)", T, targetBase, short(G))
	return ExitPass
}
