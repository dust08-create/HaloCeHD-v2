//go:build windows

package main

import (
	"os"
	"os/exec"
	"strconv"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

var (
	k32        = syscall.NewLazyDLL("kernel32.dll")
	pCreateJob = k32.NewProc("CreateJobObjectW")
	pAssignJob = k32.NewProc("AssignProcessToJobObject")
	pQueryJob  = k32.NewProc("QueryInformationJobObject")
	pSetJob    = k32.NewProc("SetInformationJobObject")
	pTermJob   = k32.NewProc("TerminateJobObject")
	jobs       sync.Map
)

func pidAliveOS(pid int) bool {
	h, err := syscall.OpenProcess(0x1000, false, uint32(pid))
	if err != nil {
		return err == syscall.ERROR_ACCESS_DENIED
	}
	defer syscall.CloseHandle(h)
	var code uint32
	if syscall.GetExitCodeProcess(h, &code) != nil {
		return true
	}
	return code == 259 // STILL_ACTIVE
}

func killTree(pid int) error {
	if j, ok := jobs.Load(pid); ok {
		if r, _, _ := pTermJob.Call(j.(uintptr), 1); r != 0 {
			return nil
		}
	}
	err := exec.Command("taskkill", "/T", "/F", "/PID", strconv.Itoa(pid)).Run()
	if err != nil {
		if p, e := os.FindProcess(pid); e == nil {
			return p.Kill()
		}
	}
	return err
}

func trackTree(pid int) (stats func(*os.ProcessState) (time.Duration, int64), done func()) {
	fallback := func(ps *os.ProcessState) (time.Duration, int64) { return cpuOf(ps), 0 }
	job, _, _ := pCreateJob.Call(0, 0)
	if job == 0 {
		return fallback, func() {}
	}
	done = func() { jobs.Delete(pid); syscall.CloseHandle(syscall.Handle(job)) }
	var lim [144]byte
	*(*uint32)(unsafe.Pointer(&lim[16])) = 0x2000 // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
	h, err := syscall.OpenProcess(0x0100|0x0001, false, uint32(pid))
	if err != nil {
		return fallback, done
	}
	defer syscall.CloseHandle(h)
	set, _, _ := pSetJob.Call(job, 9, uintptr(unsafe.Pointer(&lim)), unsafe.Sizeof(lim))
	if r, _, _ := pAssignJob.Call(job, uintptr(h)); set == 0 || r == 0 {
		return fallback, done
	}
	jobs.Store(pid, job)
	return func(ps *os.ProcessState) (time.Duration, int64) {
		var t [6]int64
		d := cpuOf(ps)
		if r, _, _ := pQueryJob.Call(job, 1, uintptr(unsafe.Pointer(&t)), unsafe.Sizeof(t), 0); r != 0 {
			d = time.Duration(t[0]+t[1]) * 100
		}
		var ext [144]byte
		var kb int64
		if r, _, _ := pQueryJob.Call(job, 9, uintptr(unsafe.Pointer(&ext)), unsafe.Sizeof(ext), 0); r != 0 {
			peak := *(*uintptr)(unsafe.Pointer(&ext[136]))
			if peak == 0 {
				peak = *(*uintptr)(unsafe.Pointer(&ext[128]))
			}
			kb = int64(peak / 1024)
		}
		return d, kb
	}, done
}
