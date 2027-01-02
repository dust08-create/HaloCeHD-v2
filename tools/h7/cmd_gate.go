package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"
)

const defaultBase = "origin/main"

type opts struct {
	dir, base          string
	json, verbose, all bool
	allowBase, merge   bool
}

func verdictSetup(mode Mode) func(*flag.FlagSet) func(*Ctx, []string) int {
	return func(fs *flag.FlagSet) func(*Ctx, []string) int {
		var o opts
		fs.StringVar(&o.dir, "C", "", "repository directory")
		fs.StringVar(&o.base, "base", defaultBase, "base ref")
		fs.BoolVar(&o.json, "json", false, "output JSON")
		fs.BoolVar(&o.verbose, "v", false, "verbose per-check output")
		fs.BoolVar(&o.all, "all", false, "run every check")
		fs.BoolVar(&o.allowBase, "allow-base", false, "gate: allow non-main --base")
		fs.BoolVar(&o.merge, "merge", false, "gate: judge merge into base")
		return func(c *Ctx, pos []string) int { return runVerdict(c, mode, o, pos) }
	}
}

func init() {
	register(&Cmd{
		Name:  "check",
		Short: "author pass: run checks selected by the working-tree diff",
		Usage: "h7 check [ID...] [-C DIR] [--base REF] [--all] [-v] [--json]",
		Help:  "Judges the working tree against --base. Naming check IDs runs those checks; --all runs every check.",
		Setup: verdictSetup(ModeCheck),
	})
	register(&Cmd{
		Name:  "gate",
		Short: "merge verdict on committed HEAD; stamps builds/gate/<head>.json",
		Usage: "h7 gate [--base origin/main] [--merge] [--allow-base] [-v] [--json]",
		Help:  "Judges committed HEAD (or --merge in a temp worktree) and writes builds/gate/<head>.json.",
		Setup: verdictSetup(ModeGate),
	})
}

func stampPath(root, head string) string { return filepath.Join(root, "builds", "gate", head+".json") }

func writeStamp(e *Env, rep *Report) error {
	p := stampPath(e.Root, e.Head)
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	return os.WriteFile(p, rep.JSON(), 0o644)
}

func runVerdict(c *Ctx, mode Mode, o opts, named []string) int {
	name := "check"
	if mode == ModeGate {
		name = "gate"
	}
	ctx, start := context.Background(), clk.Now()
	emit := func(r *Report) int {
		r.Command, r.WallS = name, clk.Now().Sub(start).Seconds()
		if o.json {
			_, _ = c.Out.Write(r.JSON())
		} else {
			fmt.Fprint(c.Out, r.Text(o.verbose))
		}
		return exitFor(r.Verdict)
	}
	for _, id := range named {
		if !slices.ContainsFunc(checks, func(ck *Check) bool { return ck.ID == id }) {
			return emit(&Report{Verdict: VRefused, Message: xsp("unknown check %q; available: %s", id, allIDs())})
		}
	}
	if mode == ModeGate && len(named) > 0 {
		return emit(&Report{Verdict: VRefused, Message: "gate runs full selection; use `h7 check ID...`"})
	}
	if o.merge && mode != ModeGate {
		return emit(&Report{Verdict: VRefused, Message: "--merge is for `h7 gate --merge`"})
	}
	if mode == ModeGate && o.base != defaultBase && !o.allowBase {
		return emit(&Report{Verdict: VRefused, Message: xsp("gate judges against %s; pass --allow-base for %s", defaultBase, o.base)})
	}
	e, refusal, err := prepare(ctx, o.dir, o.base, mode, clk)
	if err != nil {
		return emit(&Report{Verdict: VTool, Message: err.Error()})
	}
	if refusal != nil {
		return emit(refusal)
	}
	var rep *Report
	if o.merge {
		rep = runMerged(ctx, e, o)
	} else {
		rep = &Report{Base: o.base, BaseSHA: e.BaseSHA, MergeBase: e.MergeBase, Head: e.Head}
		rep.Checks = runChecks(ctx, e, Select(checks, e.Changes, named, o.all))
		rep.ReleaseChanged = releaseChangedFromStage(e)
		rep.Verdict = aggregate(rep.Checks)
	}
	if mode == ModeGate {
		rep.Command, rep.WallS = name, clk.Now().Sub(start).Seconds()
		if err := writeStamp(e, rep); err != nil {
			rep.Verdict, rep.Message = VTool, "gate stamp write failed: "+err.Error()
		}
	}
	return emit(rep)
}

func releaseChangedFromStage(e *Env) bool {
	st := e.stage.Load()
	if st == nil || st.SameTree {
		return false
	}
	rel := st.head("release")
	if rel == nil || rel.A == nil {
		return false
	}
	return st.Base == nil || st.Base.A == nil || sha256hex(rel.A.Xbe) != sha256hex(st.Base.A.Xbe)
}

func runMerged(ctx context.Context, e *Env, o opts) *Report {
	rep := &Report{Base: o.base, BaseSHA: e.BaseSHA, MergeBase: e.MergeBase, Head: e.Head, Merge: true}
	tool := func(f string, a ...any) *Report { rep.Verdict, rep.Message = VTool, xsp(f, a...); return rep }
	idOut, err := e.Git(ctx, "log", "-1", "--format=%an%x00%ae", "HEAD")
	if err != nil {
		return tool("%v", err)
	}
	id := strings.SplitN(strings.TrimRight(string(idOut), "\r\n"), "\x00", 2)
	if len(id) != 2 || id[1] == "" {
		return tool("cannot read author of HEAD")
	}
	dir := filepath.Join(e.Root, "builds", "merge", xsp("%s-%d-%d", short(e.Head), os.Getpid(), time.Now().UnixNano()%1000000))
	if err := os.MkdirAll(filepath.Dir(dir), 0o755); err != nil {
		return tool("%v", err)
	}
	if _, err := e.Git(ctx, "-c", "core.autocrlf=false", "worktree", "add", "-q", "--detach", dir, e.BaseSHA); err != nil {
		return tool("%v", err)
	}
	defer func() {
		_, _ = gitIn(context.Background(), e.Root, "worktree", "remove", "--force", dir)
		_ = os.RemoveAll(dir)
		_, _ = gitIn(context.Background(), e.Root, "worktree", "prune")
	}()
	if _, err := gitIn(ctx, dir, "-c", "user.name="+id[0], "-c", "user.email="+id[1], "-c", "commit.gpgsign=false",
		"-c", "core.autocrlf=false", "merge", "-q", "--no-edit", "-m", "h7 gate --merge", e.Head); err != nil {
		u, _ := gitIn(ctx, dir, "diff", "--name-only", "--diff-filter=U")
		r := CheckResult{ID: "merge", Verdict: VFail}
		for _, p := range strings.Split(trimS(u), "\n") {
			if p = strings.TrimSpace(p); p != "" {
				r.Findings = append(r.Findings, Finding{File: p, Rule: "merge", Msg: "conflicts with " + o.base, Fix: "rebase onto " + o.base})
			}
		}
		if len(r.Findings) == 0 {
			return tool("merge failed: %v", err)
		}
		rep.Checks, rep.Verdict = []CheckResult{r}, VFail
		return rep
	}
	e2, refusal, err := prepare(ctx, dir, o.base, ModeGate, clk)
	if err != nil {
		return tool("%v", err)
	}
	if refusal != nil {
		return tool("merge worktree refused: %s", refusal.Message)
	}
	rep.Merged = e2.Head
	e2.Merged = true
	rep.Checks = runChecks(ctx, e2, Select(checks, e2.Changes, nil, o.all))
	rep.ReleaseChanged = releaseChangedFromStage(e2)
	rep.Verdict = aggregate(rep.Checks)
	return rep
}
