package main

import (
	"bytes"
	"cmp"
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
)

type toolProbe struct {
	env     func(string) (string, bool)
	isFile  func(string) bool
	starts  []string
	windows bool
}

func realProbe() toolProbe {
	var starts []string
	if wd, err := os.Getwd(); err == nil {
		starts = append(starts, wd)
	}
	if exe, err := os.Executable(); err == nil {
		starts = append(starts, exe)
	}
	return toolProbe{env: os.LookupEnv, isFile: fileExists, starts: starts, windows: runtime.GOOS == "windows"}
}

func toolProg(kind string, p toolProbe) string {
	if v, ok := p.env("H720_" + strings.ToUpper(kind)); ok && strings.TrimSpace(v) != "" {
		return v
	}
	bare := kind
	if kind == "cc" {
		bare = "gcc"
	}
	if !p.windows {
		return bare
	}
	dir, set := p.env("H720_TOOLCHAIN")
	if !set {
		dir = defaultToolchainDir(p)
	}
	for _, prefix := range []string{"i686-elf-", "i386-elf-"} {
		if f := filepath.Join(dir, prefix+bare+".exe"); p.isFile(f) {
			return f
		}
	}
	return bare
}

func defaultToolchainDir(p toolProbe) string {
	for _, start := range p.starts {
		for a := start; ; a = filepath.Dir(a) {
			d := filepath.Join(a, "toolchain", "bin")
			if p.isFile(filepath.Join(d, "i686-elf-gcc.exe")) || p.isFile(filepath.Join(d, "i386-elf-gcc.exe")) {
				return d
			}
			if filepath.Dir(a) == a {
				break
			}
		}
	}
	return `C:\h720\toolchain\bin`
}

func toolCC(lookup func(string) (string, bool)) string {
	p := realProbe()
	p.env = lookup
	return toolProg("cc", p)
}

type toolchain struct {
	probe    toolProbe
	cc, copt string
}

func newToolchain(r *Recipe, lookup func(string) (string, bool)) *toolchain {
	p := realProbe()
	p.env = lookup
	v, _ := lookup("H720_COPT")
	return &toolchain{probe: p, cc: toolProg("cc", p), copt: cmp.Or(v, r.defaultCopt())}
}

func (t *toolchain) prog(kind string) string { return toolProg(kind, t.probe) }

func (t *toolchain) firstLine(ctx context.Context, kind string, args ...string) (string, error) {
	so, _, err := runCmd(ctx, "", nil, t.prog(kind), args...)
	if err != nil && len(so) == 0 {
		return "", ef("%s: %v", t.prog(kind), err)
	}
	l, _, _ := strings.Cut(normNL(string(so)), "\n")
	return strings.TrimSpace(l), nil
}

// goTool finds go on PATH or under an ancestor toolchain/go/bin.
func goTool(starts ...string) (prog string, env []string) {
	exe := "go"
	if runtime.GOOS == "windows" {
		exe = "go.exe"
	}
	var tc string
	for _, s := range starts {
		for a := s; a != ""; a = filepath.Dir(a) {
			if fileExists(filepath.Join(a, "toolchain", "go", "bin", exe)) {
				tc = filepath.Join(a, "toolchain")
				break
			}
			if filepath.Dir(a) == a {
				break
			}
		}
		if tc != "" {
			break
		}
	}
	if p, err := exec.LookPath("go"); err == nil {
		prog = p
	} else if tc != "" {
		prog = filepath.Join(tc, "go", "bin", exe)
	}
	env = os.Environ()
	if tc != "" && os.Getenv("GOTMPDIR") == "" {
		if d := filepath.Join(tc, "bin", "gotmp"); dirExists(d) {
			env = append(env, "GOTMPDIR="+d)
		}
	}
	return prog, env
}

func selfStarts(root string) []string {
	s := []string{root}
	if wd, err := os.Getwd(); err == nil {
		s = append(s, wd)
	}
	if exe, err := os.Executable(); err == nil {
		s = append(s, filepath.Dir(exe))
	}
	return s
}

func runGo(ctx context.Context, dir, prog string, env []string, args ...string) ([]byte, error) {
	cmd := exec.CommandContext(ctx, prog, args...)
	cmd.Dir, cmd.Env = dir, env
	var out bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &out
	err := runTracked(ctx, cmd)
	return out.Bytes(), err
}

func stockXBEName(root string) string {
	b, _ := os.ReadFile(filepath.Join(root, "src", "recipe", "image.tsv"))
	for _, l := range strings.Split(normNL(string(b)), "\n") {
		if v, ok := strings.CutPrefix(l, "stock_name\t"); ok {
			return strings.TrimSpace(v)
		}
	}
	return ""
}

func stockXBEPath(root string) string {
	if v := os.Getenv("H7_BASE_XBE"); v != "" {
		return v
	}
	name := stockXBEName(root)
	first := filepath.Join(root, "base", name)
	if fileExists(first) {
		return first
	}
	abs, err := filepath.Abs(root)
	if err != nil {
		return first
	}
	for a := filepath.Dir(abs); ; a = filepath.Dir(a) {
		for _, c := range []string{
			filepath.Join(a, "base", name),
			filepath.Join(a, "HaloCeHD-v2", "base", name),
			filepath.Join(a, "HaloCeHD", "base", name),
		} {
			if fileExists(c) {
				return c
			}
		}
		if filepath.Dir(a) == a {
			break
		}
	}
	return first
}
