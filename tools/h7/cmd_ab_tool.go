package main

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"flag"
	"io"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"halo720/tools/ratchet"
)

var toolWorkloads = map[string][]string{
	"h7":        {"h7_check", "check", "--all"},
	"xbx":       {"xbx_help_play", "help", "play"},
	"oxosbuild": {"oxosbuild_help", "--help"},
	"xbepack":   {"xbepack_help", "--help"},
	"re":        {"re_find", "find", "D3DDevice"},
}

type abSample struct {
	exit         int
	cpuMS, rssKB float64
}
type abRunner func(ctx context.Context, bin string, args []string) (abSample, error)

type toolReceipt struct {
	OK, ExitMatch                                        bool
	Mode, Tool, BaseSHA, HeadSHA, Workload, ArgvHash     string
	Samples                                              int
	BaseCPUMS, HeadCPUMS, DeltaCPUMS, NoiseCPUMS         float64
	BasePeakRSSKB, HeadPeakRSSKB, DeltaMemKB, NoiseMemKB float64
	BaseExeKB, HeadExeKB                                 int64
	ChangedBranches, HitBranches, BranchCovBps           int
	Bank                                                 ratchet.ToolBankResult
}

func toolArgvHash(w string, args ...string) string {
	s := sha256.Sum256([]byte(w + "\x00" + strings.Join(args, "\x00")))
	return xsp("%x", s[:8])
}

func workloadTool(pkg string) string {
	if pkg == "ratchet" {
		return "h7"
	}
	if len(toolWorkloads[pkg]) > 0 {
		return pkg
	}
	return ""
}

func medianVal(xs []float64) float64 {
	if len(xs) == 0 {
		return 0
	}
	cp := slices.Clone(xs)
	slices.Sort(cp)
	if m := len(cp) / 2; len(cp)%2 == 1 {
		return cp[m]
	} else {
		return (cp[m-1] + cp[m]) / 2
	}
}

func madVal(xs []float64) float64 {
	if len(xs) < 2 {
		return 0
	}
	med, dev := medianVal(xs), make([]float64, len(xs))
	for i, x := range xs {
		dev[i] = math.Abs(x - med)
	}
	return medianVal(dev)
}

func execABSample(ctx context.Context, bin string, args []string) (abSample, error) {
	var m cpuMeter
	cmd := exec.CommandContext(withMeter(ctx, &m), bin, args...)
	cmd.Stdout, cmd.Stderr = io.Discard, io.Discard
	err := runTracked(withMeter(ctx, &m), cmd)
	code := 0
	if ee, ok := err.(*exec.ExitError); ok {
		code, err = ee.ExitCode(), nil
	}
	return abSample{code, m.seconds() * 1000, float64(m.rssKB.Load())}, err
}

func fileSizeKB(p string) int64 {
	if st, err := os.Stat(p); err == nil {
		return (st.Size() + 1023) / 1024
	}
	return 0
}

// runToolABPass1 runs coverage-OFF ABBA pairs measuring CPU ms, peak RSS KB, and executable size KB.
func runToolABPass1(ctx context.Context, tool, baseBin, headBin, workload, baseSHA, headSHA string, samples int, args []string, run abRunner) (toolReceipt, error) {
	r := toolReceipt{
		Mode: "ab", Tool: tool, BaseSHA: baseSHA, HeadSHA: headSHA,
		Workload: workload, ArgvHash: toolArgvHash(workload, args...),
		ExitMatch: true, Samples: samples, BaseExeKB: fileSizeKB(baseBin), HeadExeKB: fileSizeKB(headBin),
	}
	bCPU, hCPU, bRSS, hRSS := make([]float64, 0, samples), make([]float64, 0, samples), make([]float64, 0, samples), make([]float64, 0, samples)
	for i := range samples {
		var bs, hs abSample
		var err error
		if i%2 == 0 {
			if bs, err = run(ctx, baseBin, args); err == nil {
				hs, err = run(ctx, headBin, args)
			}
		} else {
			if hs, err = run(ctx, headBin, args); err == nil {
				bs, err = run(ctx, baseBin, args)
			}
		}
		if err != nil {
			return r, err
		}
		if bs.exit != hs.exit {
			r.ExitMatch = false
		}
		bCPU, hCPU = append(bCPU, bs.cpuMS), append(hCPU, hs.cpuMS)
		bRSS, hRSS = append(bRSS, bs.rssKB), append(hRSS, hs.rssKB)
	}
	r.BaseCPUMS, r.HeadCPUMS = medianVal(bCPU), medianVal(hCPU)
	r.DeltaCPUMS, r.NoiseCPUMS = r.HeadCPUMS-r.BaseCPUMS, max(madVal(bCPU), madVal(hCPU))
	r.BasePeakRSSKB, r.HeadPeakRSSKB = medianVal(bRSS), medianVal(hRSS)
	r.DeltaMemKB = (r.HeadPeakRSSKB + float64(r.HeadExeKB)) - (r.BasePeakRSSKB + float64(r.BaseExeKB))
	r.NoiseMemKB = max(madVal(bRSS), madVal(hRSS))
	return r, nil
}

var (
	diffHunkRe  = regexp.MustCompile(`^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@`)
	coverLineRe = regexp.MustCompile(`^(.+):(\d+)\.(\d+),(\d+)\.(\d+)\s+\d+\s+(\d+)$`)
)

func parseChangedGoLines(diff string) map[string]map[int]bool {
	out, cur := map[string]map[int]bool{}, ""
	for _, l := range strings.Split(normNL(diff), "\n") {
		if strings.HasPrefix(l, "+++ b/") {
			if f := strings.TrimPrefix(l, "+++ b/"); strings.HasSuffix(f, ".go") && !strings.HasSuffix(f, "_test.go") {
				cur = f
			} else {
				cur = ""
			}
		} else if cur != "" {
			if m := diffHunkRe.FindStringSubmatch(l); m != nil {
				start, _ := strconv.Atoi(m[1])
				cnt := 1
				if m[2] != "" {
					cnt, _ = strconv.Atoi(m[2])
				}
				for ln := start; ln < start+cnt; ln++ {
					if out[cur] == nil {
						out[cur] = map[int]bool{}
					}
					out[cur][ln] = true
				}
			}
		}
	}
	return out
}

func computeChangedBranchCov(coverProfile string, changed map[string]map[int]bool) (total, hit, bps int) {
	if len(changed) == 0 {
		return 0, 0, 10000
	}
	type bk struct {
		f                      string
		sLine, sCol, eLine, eCol int
	}
	seen := map[bk]int{}
	for _, l := range strings.Split(normNL(coverProfile), "\n") {
		m := coverLineRe.FindStringSubmatch(strings.TrimSpace(l))
		if m == nil {
			continue
		}
		f := strings.TrimPrefix(m[1], "halo720/")
		lines := changed[f]
		if len(lines) == 0 {
			continue
		}
		sLine, _ := strconv.Atoi(m[2])
		sCol, _ := strconv.Atoi(m[3])
		eLine, _ := strconv.Atoi(m[4])
		eCol, _ := strconv.Atoi(m[5])
		cnt, _ := strconv.Atoi(m[6])
		for ln := sLine; ln <= eLine; ln++ {
			if lines[ln] {
				k := bk{f, sLine, sCol, eLine, eCol}
				if cur, ok := seen[k]; !ok || cnt > cur {
					seen[k] = cnt
				}
				break
			}
		}
	}
	for _, cnt := range seen {
		total++
		if cnt > 0 {
			hit++
		}
	}
	if total == 0 {
		return 0, 0, 10000
	}
	return total, hit, (hit * 10000) / total
}

func runToolCovPass2(ctx context.Context, root, tool, baseSHA, headSHA, profilePath string, args []string) (int, int, int, error) {
	coverPkg := "./tools/" + tool
	paths := []string{"tools/" + tool}
	if tool == "h7" {
		coverPkg = "./tools/h7,./tools/ratchet"
		paths = []string{"tools/h7", "tools/ratchet"}
	}
	diffOut, err := gitIn(ctx, root, append([]string{"diff", "-U0", baseSHA + ".." + headSHA, "--"}, paths...)...)
	if err != nil {
		return 0, 0, 0, err
	}
	changed := parseChangedGoLines(string(diffOut))
	if len(changed) == 0 {
		return 0, 0, 10000, nil
	}
	var profBytes []byte
	if profilePath != "" {
		profBytes, err = os.ReadFile(profilePath)
	} else {
		tmp, merr := os.MkdirTemp("", "h7-cov-")
		if merr != nil {
			return 0, 0, 0, merr
		}
		defer os.RemoveAll(tmp)
		covBin := fp(tmp, tool+"_cov.exe")
		covDir := fp(tmp, "covdata")
		prof := fp(tmp, "cover.out")
		if merr := os.MkdirAll(covDir, 0o755); merr != nil {
			return 0, 0, 0, merr
		}
		prog, env := goTool(selfStarts(root)...)
		if prog == "" {
			return 0, 0, 0, ef("go toolchain not found")
		}
		if out, gerr := runGo(ctx, root, prog, env, "build", "-cover", "-covermode=count", "-coverpkg="+coverPkg, "-o", covBin, "./tools/"+tool); gerr != nil {
			return 0, 0, 0, ef("go build -cover failed: %v\n%s", gerr, firstLines(string(out), 8))
		}
		cmd := exec.CommandContext(ctx, covBin, args...)
		cmd.Dir = root
		cmd.Env = append(os.Environ(), "GOCOVERDIR="+covDir)
		cmd.Stdout, cmd.Stderr = io.Discard, io.Discard
		if err := cmd.Run(); err != nil {
			if _, ok := err.(*exec.ExitError); !ok {
				return 0, 0, 0, ef("pass2 workload exec failed: %v", err)
			}
		}
		if out, gerr := runGo(ctx, root, prog, env, "tool", "covdata", "textfmt", "-i="+covDir, "-o="+prof); gerr != nil {
			return 0, 0, 0, ef("go tool covdata textfmt failed: %v\n%s", gerr, firstLines(string(out), 8))
		}
		profBytes, err = os.ReadFile(prof)
	}
	if err != nil {
		return 0, 0, 0, err
	}
	tot, hit, bps := computeChangedBranchCov(string(profBytes), changed)
	return tot, hit, bps, nil
}

func judgeToolReceipt(r *toolReceipt, bankPts int64, bug, waived bool) ratchet.ToolBankResult {
	return ratchet.JudgeToolBank(ratchet.ToolBankInput{
		Tool: r.Tool, BaseCPUMs: int64(math.Round(r.BaseCPUMS)), HeadCPUMs: int64(math.Round(r.HeadCPUMS)),
		BasePeakRSSKB: int64(math.Round(r.BasePeakRSSKB)), HeadPeakRSSKB: int64(math.Round(r.HeadPeakRSSKB)),
		BaseExeKB: r.BaseExeKB, HeadExeKB: r.HeadExeKB,
		NoiseCPUMs: int64(math.Round(r.NoiseCPUMS)), NoiseMemKB: int64(math.Round(r.NoiseMemKB)),
		BankPts: bankPts, BugIssue: bug, Waived: waived,
		ChangedBranches: r.ChangedBranches, BranchCovBps: r.BranchCovBps,
	})
}

func shaMatch(got, want string) bool {
	return want != "" && got != "" && (got == want || got == short(want))
}

func toolReceiptOK(r *toolReceipt, tool, base, head string) bool {
	return r != nil && r.OK && r.ExitMatch && r.Samples >= 3 && strings.EqualFold(r.Mode, "ab") &&
		tool != "" && r.Tool == tool && r.Workload != "" && r.ArgvHash != "" &&
		shaMatch(r.BaseSHA, base) && shaMatch(r.HeadSHA, head) && (r.BaseCPUMS > 0 || r.BasePeakRSSKB+float64(r.BaseExeKB) > 0)
}

func init() {
	register(&Cmd{
		Name:  "ab-tool",
		Short: "two-pass ABBA benchmark (CPU + PeakRSS + ExeKB) and >=95% changed-branch coverage",
		Usage: "h7 ab-tool --tool NAME --base-bin A --head-bin B --workload W [--samples 3] [--out FILE] -- [args...]",
		Help:  "Pass 1 (coverage OFF): ABBA CPU ms + PeakRSS KB + ExeKB. Pass 2 (coverage ON): >=95% changed-branch coverage. Judged by ratchet.JudgeToolBank.",
		Setup: func(fs *flag.FlagSet) func(*Ctx, []string) int {
			tool := fs.String("tool", "", "tool name")
			baseBin := fs.String("base-bin", "", "base (A) binary")
			headBin := fs.String("head-bin", "", "head (B) binary")
			workload := fs.String("workload", "", "workload ID")
			baseSHA := fs.String("base-sha", "", "base SHA")
			headSHA := fs.String("head-sha", "", "head SHA")
			samples := fs.Int("samples", 3, "interleaved pairs (>= 3)")
			outPath := fs.String("out", "", "receipt path")
			covProf := fs.String("cover-profile", "", "optional coverprofile")
			bug := fs.Bool("bug", os.Getenv("H7_BUG") == "1", "bug issue (fee = 0)")
			return func(c *Ctx, pos []string) int {
				return runABToolCmd(c, *tool, *baseBin, *headBin, *workload, *baseSHA, *headSHA, *outPath, *covProf, *samples, *bug, pos, execABSample)
			}
		},
	})
}

func runABToolCmd(c *Ctx, tool, baseBin, headBin, workload, baseSHA, headSHA, outPath, covProf string, samples int, bug bool, args []string, run abRunner) int {
	if tool == "" || strings.ContainsAny(tool, "/\\.") || baseBin == "" || headBin == "" || workload == "" || samples < 3 {
		return exitf(c.Err, ExitRefused, "h7 ab-tool: --tool, --base-bin, --head-bin, --workload required and --samples >= 3")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Minute)
	defer cancel()
	wd, _ := os.Getwd()
	if headSHA == "" {
		headSHA, _ = gitLine(ctx, wd, "rev-parse", "HEAD")
	}
	if baseSHA == "" {
		baseSHA, _ = gitLine(ctx, wd, "merge-base", defaultBase, "HEAD")
	}
	if baseSHA == "" || headSHA == "" {
		return exitf(c.Err, ExitRefused, "h7 ab-tool: could not resolve --base-sha/--head-sha")
	}
	r, err := runToolABPass1(ctx, tool, baseBin, headBin, workload, baseSHA, headSHA, samples, args, run)
	if err != nil {
		return exitf(c.Err, ExitTool, "h7 ab-tool pass1: %v", err)
	}
	if r.ChangedBranches, r.HitBranches, r.BranchCovBps, err = runToolCovPass2(ctx, wd, tool, baseSHA, headSHA, covProf, args); err != nil {
		return exitf(c.Err, ExitTool, "h7 ab-tool pass2: %v", err)
	}
	r.Bank = judgeToolReceipt(&r, readValues()[ratchet.ToolBankPrefix+tool], bug, false)
	r.OK = r.ExitMatch && samples >= 3 && r.Bank.Verdict == "PASS"
	if outPath == "" {
		outPath = filepath.Join(stateDir(), "receipts", "tool_ab_"+tool+"_"+short(headSHA)+".json")
	}
	if err := os.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
		return exitf(c.Err, ExitTool, "h7 ab-tool: %v", err)
	}
	b, _ := json.MarshalIndent(r, "", "  ")
	if err := os.WriteFile(outPath, append(b, '\n'), 0o644); err != nil {
		return exitf(c.Err, ExitTool, "h7 ab-tool: %v", err)
	}
	xfp(c.Out, "ab-tool %s/%s (%s): %s cov=%d/%d(%.2f%%) -> %s\n",
		tool, workload, short(headSHA), r.Bank.Line(), r.HitBranches, r.ChangedBranches, float64(r.BranchCovBps)/100, outPath)
	if !r.OK {
		return ExitFail
	}
	return ExitPass
}
