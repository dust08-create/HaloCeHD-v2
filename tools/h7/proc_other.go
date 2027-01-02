//go:build !windows

package main

import (
	"os"
	"syscall"
	"time"
)

func pidAliveOS(pid int) bool {
	p, err := os.FindProcess(pid)
	if err != nil {
		return false
	}
	return p.Signal(syscall.Signal(0)) == nil
}

func killTree(pid int) error {
	p, err := os.FindProcess(pid)
	if err != nil {
		return err
	}
	return p.Kill()
}

func trackTree(_ int) (func(*os.ProcessState) (time.Duration, int64), func()) {
	return func(ps *os.ProcessState) (time.Duration, int64) { return cpuOf(ps), 0 }, func() {}
}
