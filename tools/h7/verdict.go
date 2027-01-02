package main

import (
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"

	"halo720/tools/ratchet"
)

const (
	VPass    = "PASS"
	VFail    = "FAIL"
	VRefused = "REFUSED"
	VTool    = "TOOL"
	VSkipped = "SKIPPED"

	ExitPass    = 0
	ExitFail    = 1
	ExitRefused = 2
	ExitTool    = 4
)

func exitFor(v string) int {
	switch v {
	case VPass:
		return ExitPass
	case VFail:
		return ExitFail
	case VTool:
		return ExitTool
	}
	return ExitRefused
}

type Finding struct {
	File string `json:"file,omitempty"`
	Line int    `json:"line,omitempty"`
	Rule string `json:"rule"`
	Msg  string `json:"msg"`
	Fix  string `json:"fix"`
}

type CheckResult struct {
	ID             string    `json:"id"`
	Verdict        string    `json:"verdict"`
	WallS          float64   `json:"wall_s"`
	CPUS           float64   `json:"cpu_s"`
	RanBecause     string    `json:"ran_because,omitempty"`
	SkippedBecause string    `json:"skipped_because,omitempty"`
	Findings       []Finding `json:"findings,omitempty"`
	ToolError      string    `json:"tool_error,omitempty"`
	Info           []string  `json:"info,omitempty"`
}

type HWBankStamp struct {
	Result ratchet.HWBankResult    `json:"result"`
	Scenes []ratchet.HWSceneSample `json:"scenes,omitempty"`
}

type KernelCategoryStamp struct {
	Category string `json:"category"`
	BaseCyc  int64  `json:"base_cyc,omitempty"`
	HeadCyc  int64  `json:"head_cyc,omitempty"`
	DeltaBps int64  `json:"delta_bps"`
	NoiseBps int64  `json:"noise_bps"`
}

type KernelBankStamp struct {
	Result        ratchet.KernelBankResult `json:"result"`
	HeadKeptBytes int64                    `json:"head_kept_bytes,omitempty"`
	Categories    []KernelCategoryStamp    `json:"categories,omitempty"`
}

type Report struct {
	Command        string                   `json:"command"`
	Verdict        string                   `json:"verdict"`
	Message        string                   `json:"message,omitempty"`
	WallS          float64                  `json:"wall_s"`
	Base           string                   `json:"base,omitempty"`
	BaseSHA        string                   `json:"base_sha,omitempty"`
	MergeBase      string                   `json:"merge_base,omitempty"`
	Merge          bool                     `json:"merge,omitempty"`
	Merged         string                   `json:"merged,omitempty"`
	Head           string                   `json:"head,omitempty"`
	ReleaseChanged bool                     `json:"release_changed,omitempty"`
	HWBank         *HWBankStamp             `json:"hw_bank,omitempty"`
	KernelBank     *KernelBankStamp         `json:"kernel_bank,omitempty"`
	ToolBanks      []ratchet.ToolBankResult `json:"tool_banks,omitempty"`
	Checks         []CheckResult            `json:"checks,omitempty"`
}

func aggregate(rs []CheckResult) string {
	v := VPass
	for _, r := range rs {
		if r.Verdict == VFail {
			return VFail
		}
		if r.Verdict == VTool {
			v = VTool
		}
	}
	return v
}

func (r *Report) Text(verbose bool) string {
	var b strings.Builder
	if r.Verdict == VRefused || (r.Verdict == VTool && len(r.Checks) == 0) || r.Message != "" {
		return xsp("h7 %s: %s  %s\n", r.Command, r.Verdict, r.Message)
	}
	skipped := 0
	for _, c := range r.Checks {
		if c.Verdict == VSkipped {
			skipped++
		}
	}
	note := ""
	if r.Merge {
		note = " (merge)"
		if r.Merged != "" {
			note = " (merge result " + short(r.Merged) + ")"
		}
	}
	xfp(&b, "h7 %s: %s  base %s head %s%s  %d ran, %d skipped  %.1fs\n",
		r.Command, r.Verdict, short(r.MergeBase), short(r.Head), note, len(r.Checks)-skipped, skipped, r.WallS)
	for _, c := range r.Checks {
		if verbose {
			why := c.RanBecause
			if c.Verdict == VSkipped {
				why = c.SkippedBecause
			}
			xfp(&b, "  %-13s %-7s %6.2fs wall %6.2fs cpu  %s\n", c.ID, c.Verdict, c.WallS, c.CPUS, why)
		}
		for _, l := range c.Info {
			xfp(&b, "  %s\n", l)
		}
		for _, f := range c.Findings {
			loc := f.File
			if f.Line > 0 {
				loc = xsp("%s:%d", f.File, f.Line)
			}
			if loc != "" {
				loc += ": "
			}
			xfp(&b, "FAIL %s %s%s  fix: %s\n", c.ID, loc, f.Msg, f.Fix)
		}
		if c.Verdict == VTool {
			xfp(&b, "TOOL %s %s  fix: install or repair the tool named\n", c.ID, c.ToolError)
		}
	}
	return b.String()
}

func (r *Report) JSON() []byte {
	b, _ := json.MarshalIndent(r, "", "  ")
	return append(b, '\n')
}

func capTool(s string) string {
	lines := strings.Split(strings.TrimRight(s, "\r\n"), "\n")
	if len(lines) <= 12 && len(s) <= 2000 {
		return s
	}
	var keep []string
	for _, l := range lines {
		ll := strings.ToLower(l)
		if strings.Contains(ll, "error") || strings.Contains(ll, "undefined reference") ||
			strings.Contains(ll, "fatal") || strings.Contains(ll, "cannot") || strings.HasPrefix(ll, "ld:") {
			keep = append(keep, l)
		}
		if len(keep) == 12 {
			break
		}
	}
	if len(keep) == 0 {
		keep = lines[:min(12, len(lines))]
	}
	out := strings.Join(keep, "\n")
	if len(out) > 2000 {
		out = out[:2000]
	}
	return xsp("%s\n... (%d of %d lines shown)", out, len(keep), len(lines))
}

// ---- gate lock ----

const (
	gateLockStale = 30 * time.Minute
	gateLockWait  = 3 * time.Hour
	gateLockTell  = 30 * time.Second
)

var (
	heavyCmds = setOf("check", "gate", "merge")
	pidRe     = regexp.MustCompile(`\bpid (\d+)\b`)
	pidAlive  = pidAliveOS
)

func gateLockDir() string {
	if v := os.Getenv("H7_GATE_LOCK"); v != "" {
		return v
	}
	return h7v2Local("gate.lock")
}

func lockHolderPID(dir string) int {
	who, err := os.ReadFile(filepath.Join(dir, "owner"))
	if err != nil {
		return 0
	}
	m := pidRe.FindStringSubmatch(string(who))
	if m == nil {
		return 0
	}
	n, _ := strconv.Atoi(m[1])
	return n
}

func acquireGateLock(errw io.Writer, cmdName string) func() {
	nop := func() {}
	dir := gateLockDir()
	if dir == "" || dir == "off" || os.Getenv("H7_GATE_LOCKED") != "" {
		return nop
	}
	if err := os.MkdirAll(filepath.Dir(dir), 0o755); err != nil {
		return nop
	}
	cwd, _ := os.Getwd()
	deadline := time.Now().Add(gateLockWait)
	lastTold := time.Time{}
	waitStart := time.Now()
	for {
		if err := os.Mkdir(dir, 0o755); err == nil {
			_ = os.WriteFile(filepath.Join(dir, "owner"),
				[]byte(xsp("h7 %s, pid %d, dir %s, since %s\n", cmdName, os.Getpid(), filepath.Base(cwd), time.Now().Format("15:04:05"))), 0o644)
			os.Setenv("H7_GATE_LOCKED", "1")
			return func() { _ = os.RemoveAll(dir) }
		}
		st, serr := os.Stat(dir)
		if serr != nil {
			continue
		}
		if time.Since(st.ModTime()) > gateLockStale {
			_ = os.RemoveAll(dir)
			continue
		}
		if pid := lockHolderPID(dir); pid > 0 && pid != os.Getpid() && !pidAlive(pid) && lockHolderPID(dir) == pid {
			xfp(errw, "h7 %s: reclaiming stale gate.lock from exited pid %d\n", cmdName, pid)
			_ = os.RemoveAll(dir)
			continue
		}
		if time.Now().After(deadline) {
			xfp(errw, "h7 %s: waited %v for PC seat; proceeding unlocked\n", cmdName, gateLockWait)
			return nop
		}
		if time.Since(lastTold) >= gateLockTell {
			who, _ := os.ReadFile(filepath.Join(dir, "owner"))
			xfp(errw, "h7 %s: PC seat held by [%s]; waiting %s\n", cmdName, trimS(who), time.Since(waitStart).Round(time.Second))
			lastTold = time.Now()
		}
		time.Sleep(2 * time.Second)
	}
}
