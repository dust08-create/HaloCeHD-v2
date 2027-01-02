package main

import (
	"context"
	"runtime"
	"runtime/debug"
	"time"
)

const (
	reapGrace   = 5 * time.Second
	gateTimeout = 600 * time.Second
)

// runChecks runs selected checks in three phases:
//
//	0: build dependencies (so compiles finish before checks compete for CPU)
//	1: all fast checks in parallel
//	2: gotest isolated after GC to avoid peak RSS stacking
func runChecks(ctx context.Context, e *Env, ds []Decision) []CheckResult {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	go func() {
		select {
		case <-e.Clock.After(gateTimeout):
			cancel()
		case <-ctx.Done():
		}
	}()
	rows := make([]CheckResult, len(ds))
	needed := map[string]bool{}
	for _, d := range ds {
		if d.Run && d.Check.Needs != "" {
			needed[d.Check.Needs] = true
		}
	}
	prevLim := debug.SetMemoryLimit(192 << 20)
	defer debug.SetMemoryLimit(prevLim)

	for phase := range 3 {
		if phase == 2 {
			runtime.GC()
		}
		done := make(chan struct{}, len(ds))
		n := 0
		for i, d := range ds {
			if !d.Run {
				if phase == 0 {
					rows[i] = CheckResult{ID: d.Check.ID, Verdict: VSkipped, SkippedBecause: d.Because}
				}
				continue
			}
			wantPhase := 1
			switch {
			case needed[d.Check.ID]:
				wantPhase = 0
			case d.Check.ID == "gotest":
				wantPhase = 2
			}
			if phase != wantPhase {
				continue
			}
			n++
			go func() {
				defer func() { done <- struct{}{} }()
				for j := range ds {
					if ds[j].Check.ID == d.Check.Needs && ds[j].Run && rows[j].Verdict == VTool {
						rows[i] = CheckResult{
							ID:             d.Check.ID,
							Verdict:        VSkipped,
							SkippedBecause: d.Check.Needs + " did not finish (" + VTool + ")",
						}
						return
					}
				}
				rows[i] = runOne(ctx, e, d)
			}()
		}
		for ; n > 0; n-- {
			<-done
		}
	}
	return rows
}

type checkOut struct {
	fs  []Finding
	err error
}

func runOne(parent context.Context, e *Env, d Decision) CheckResult {
	c := d.Check
	start := e.Clock.Now()
	res := CheckResult{ID: c.ID, RanBecause: d.Because}
	m := &cpuMeter{}
	ctx := withMeter(parent, m)
	done := make(chan checkOut, 1)
	go func() {
		defer func() {
			if r := recover(); r != nil {
				done <- checkOut{nil, ef("check panicked: %v", r)}
			}
		}()
		fs, err := c.Run(ctx, e)
		done <- checkOut{fs, err}
	}()
	var o checkOut
	select {
	case o = <-done:
	case <-parent.Done():
		select {
		case o = <-done:
		case <-e.Clock.After(reapGrace):
			o.err = parent.Err()
		}
	}
	switch {
	case o.err != nil && parent.Err() != nil:
		res.Verdict, res.ToolError = VTool, xsp("gate exceeded %.0fs timeout", gateTimeout.Seconds())
	case o.err != nil:
		res.Verdict, res.ToolError = VTool, capTool(o.err.Error())
	case len(o.fs) > 0:
		res.Verdict, res.Findings = VFail, o.fs
	default:
		res.Verdict = VPass
	}
	res.WallS = e.Clock.Now().Sub(start).Seconds()
	res.CPUS = m.seconds()
	res.Info = e.takeNotes(c.ID)
	return res
}
