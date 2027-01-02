package main

import (
	"bytes"
	"context"
	"io"
	"os"
	"os/exec"
	"sync/atomic"
	"time"
)

const killGrace = 2 * time.Second

// cpuMeter tracks total process-tree CPU time (ns) and peak RSS (KB).
type cpuMeter struct {
	ns    atomic.Int64
	rssKB atomic.Int64
}

type meterKey struct{}

func withMeter(ctx context.Context, m *cpuMeter) context.Context {
	return context.WithValue(ctx, meterKey{}, m)
}

func (m *cpuMeter) seconds() float64 { return float64(m.ns.Load()) / 1e9 }

func cpuOf(ps *os.ProcessState) time.Duration { return ps.UserTime() + ps.SystemTime() }

// runTracked executes cmd inside a tracked process tree (job object on Windows).
func runTracked(ctx context.Context, cmd *exec.Cmd) error {
	cmd.Cancel = func() error { return killTree(cmd.Process.Pid) }
	cmd.WaitDelay = killGrace
	if err := cmd.Start(); err != nil {
		return err
	}
	stats, done := trackTree(cmd.Process.Pid)
	defer done()
	err := cmd.Wait()
	if m, ok := ctx.Value(meterKey{}).(*cpuMeter); ok && cmd.ProcessState != nil {
		d, kb := stats(cmd.ProcessState)
		m.ns.Add(int64(d))
		for cur := m.rssKB.Load(); kb > cur && !m.rssKB.CompareAndSwap(cur, kb); cur = m.rssKB.Load() {
		}
	}
	return err
}

func runCmd(ctx context.Context, dir string, stdin []byte, name string, args ...string) (stdout, stderr []byte, err error) {
	var so bytes.Buffer
	se, err := runCmdTo(ctx, dir, stdin, &so, name, args...)
	return so.Bytes(), se, err
}

func runCmdTo(ctx context.Context, dir string, stdin []byte, stdout io.Writer, name string, args ...string) (stderr []byte, err error) {
	cmd := exec.CommandContext(ctx, name, args...)
	cmd.Dir = dir
	if stdin != nil {
		cmd.Stdin = bytes.NewReader(stdin)
	}
	var se bytes.Buffer
	cmd.Stdout, cmd.Stderr = stdout, &se
	err = runTracked(ctx, cmd)
	return se.Bytes(), err
}
