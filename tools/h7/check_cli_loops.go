package main

import (
	"context"
	P "path/filepath"
	"regexp"
	S "strings"
)

var (
	reCLI        = regexp.MustCompile(`\bcli\b|\bsave_flags_cli\s*\(|\bK[ef]RaiseIrql\s*\(\s*(?:HIGH_LEVEL|CLOCK_LEVEL|PROFILE_LEVEL|POWER_LEVEL|2[6-9]|3[01])\b`)
	reCLIEnd     = regexp.MustCompile(`\b(sti|popfd|popfl|iretd|iret|hlt|restore_flags|K[ef]LowerIrql)\b`)
	reAsmLbl     = regexp.MustCompile(`^\s*([A-Za-z_.][A-Za-z0-9_.$]*)\s*:`)
	reAsmBr      = regexp.MustCompile(`\b(j[a-z]{1,3}|loop[a-z]{0,2})\s+([A-Za-z_.][A-Za-z0-9_.$]*)`)
	reAsmCall    = regexp.MustCompile(`\bcall\b`)
	reInlineCall = regexp.MustCompile(`"[^"]*(?:\\t|[\s;"])call\s+[A-Za-z_.$]`)
	reInlineBr   = regexp.MustCompile(`"[^"]*(?:\\t|[\s;"])(?:jmp|j[a-z]{1,2}|loop[a-z]{0,2})\s+(?:[A-Za-z_.$][A-Za-z0-9_.$]*|\d+[bf])`)
	reAsmCounter = regexp.MustCompile(`\b(mov\s+e?cx\s*,\s*(?:0x[0-9a-fA-F]+|\d+))\b`)
	reCLoop      = regexp.MustCompile(`\b(for|while)\s*\(`)
	reCInf       = regexp.MustCompile(`\bwhile\s*\(\s*(?:1|true)\s*\)|\bfor\s*\(\s*;\s*;\s*\)`)
	reCCall      = regexp.MustCompile(`\b([A-Za-z_][A-Za-z0-9_]*)\s*\(`)
	reCMaskHex   = regexp.MustCompile(`[&|]\s*0x[0-9a-fA-F]+\b`)
	reCBound     = regexp.MustCompile(`(--|-\s*1|<|<=|sizeof)`)
	reLiveMMIO   = regexp.MustCompile(`(?i)0x(?:FD400[0-9a-f]{3}|FD0032[0-9a-f]{2}|FEF00[0-9a-f]{3}|FE80[0-9a-f]{4}|C00[0-9a-f])[ul]*\b`)
)

var cliSafeCalls = setOf(
	"if", "for", "while", "switch", "return", "sizeof", "typeof",
	"__asm__", "asm", "volatile", "cli", "sti", "save_flags_cli",
	"restore_flags", "inb", "inw", "inl", "outb", "outw", "outl",
	"kio_in8", "kio_in16", "kio_in32", "kio_out8", "kio_out16", "kio_out32",
	"read_cr0", "write_cr0", "read_cr2", "read_cr3", "rdmsr", "wrmsr",
	"post", "KeLowerIrql", "KfLowerIrql",
)

var cliLoopAllow = setOf(
	"src/core/kern.c:23", "src/core/kern.c:102",
	"src/boot/swap_hw.c:182",
	"src/dev/dev_link.c:36", "src/dev/dev_link.c:253",
	"oxos/kernel/src/arch/entry.S:34", "oxos/kernel/src/arch/kernel_from_disk.S:80",
	"oxos/kernel/src/arch/quick_reboot.S:7",
)

var mmioAllow = setOf(
	"src/core/kern.c", "src/boot/swap_hw.c",
	"src/dev/dev_link.c", "src/dev/ep_wd_gpu.h", "src/dev/rl.c",
)

func init() {
	registerCheck(&Check{
		ID:    "cli-loops",
		Short: "no unbounded loops, calls, unclosed cli windows, or unallowlisted live NV2A/NIC MMIO",
		Rule:  "#763",
		Inputs: []string{
			"src/**/*.c", "src/**/*.h",
			"oxos/kernel/src/**/*.c", "oxos/kernel/src/**/*.h", "oxos/kernel/src/**/*.S",
		},
		Run: checkCLILoops,
	})
}

func checkCLILoops(ctx context.Context, e *Env) ([]Finding, error) {
	var paths []string
	for _, ch := range e.Changes {
		if ch.Status != 'D' {
			paths = append(paths, ch.Path)
		}
	}
	if len(paths) == 0 {
		t, err := treeOf(ctx, e)
		if err != nil {
			return nil, err
		}
		paths = append(t.Under("src", ".c", ".h"), t.Under("oxos/kernel/src", ".c", ".h", ".s")...)
	}
	bodies, err := e.ReadMany(ctx, paths)
	if err != nil {
		return nil, err
	}
	var out []Finding
	for i, p := range paths {
		np, ext := P.ToSlash(p), S.ToLower(P.Ext(p))
		if len(bodies[i]) == 0 || (!S.HasPrefix(np, "src/") && !S.HasPrefix(np, "oxos/kernel/src/")) ||
			(ext != ".c" && ext != ".h" && ext != ".s") {
			continue
		}
		if S.HasPrefix(np, "oxos/kernel/src/arch/arch.h") {
			continue
		}
		for _, msg := range scanCLILoops(p, string(bodies[i])) {
			out = append(out, Finding{
				File: p, Rule: "#763", Msg: msg,
				Fix: "bound loops/calls under cli (or annotate cli-bounded:), close cli windows, and avoid unallowlisted live MMIO (or annotate mmio-safe:)",
			})
		}
	}
	return out, nil
}

func scanCLILoops(path, text string) []string {
	np, ext := P.ToSlash(path), S.ToLower(P.Ext(path))
	isAsm := ext == ".s"
	checkMMIO := S.HasPrefix(np, "src/") && !mmioAllow[np]
	var out []string
	inCLI, cliLine, cliAllowed, inBlk, hasCtr := false, 0, false, false, false
	var labels map[string]bool
	for i, raw := range S.Split(normNL(text), "\n") {
		ln := i + 1
		key, bounded := xsp("%s:%d", np, ln), S.Contains(raw, "cli-bounded:")
		l := raw
		if isAsm {
			l, _, _ = S.Cut(l, ";")
			l, _, _ = S.Cut(l, "//")
		} else {
			l, inBlk = stripCComments(l, inBlk)
		}
		if S.TrimSpace(l) == "" || (!isAsm && S.HasPrefix(S.TrimSpace(l), "#")) {
			continue
		}
		if checkMMIO && !S.Contains(raw, "mmio-safe:") && reLiveMMIO.MatchString(l) {
			out = append(out, xsp("%s:%d: unallowlisted live NV2A/NIC MMIO access (annotate mmio-safe: or use RAM notifier)", path, ln))
		}
		if reCLI.MatchString(l) {
			if cliLoopAllow[key] {
				inCLI = false
				continue
			}
			inCLI, cliLine, cliAllowed, hasCtr, labels = !reCLIEnd.MatchString(l), ln, bounded, false, map[string]bool{}
			continue
		}
		if !inCLI {
			continue
		}
		if !isAsm && S.TrimRight(raw, "\r") == "}" && cliAllowed {
			inCLI = false
			continue
		}
		if reCLIEnd.MatchString(l) {
			inCLI = false
			continue
		}
		if cliLoopAllow[key] || bounded {
			continue
		}
		if isAsm {
			if m := reAsmLbl.FindStringSubmatch(l); m != nil {
				labels[m[1]] = true
			}
			if reAsmCounter.MatchString(l) {
				hasCtr = true
			}
			if reAsmCall.MatchString(l) {
				out = append(out, xsp("%s:%d: call inside cli window (cli at line %d)", path, ln, cliLine))
			}
			if m := reAsmBr.FindStringSubmatch(l); m != nil && labels[m[2]] && !(S.HasPrefix(m[1], "loop") && hasCtr) {
				out = append(out, xsp("%s:%d: backward branch %s %s inside cli window (cli at line %d)", path, ln, m[1], m[2], cliLine))
			}
		} else {
			if reInlineCall.MatchString(l) {
				out = append(out, xsp("%s:%d: inline-asm call inside cli window (cli at line %d)", path, ln, cliLine))
			}
			if reInlineBr.MatchString(l) {
				out = append(out, xsp("%s:%d: inline-asm branch inside cli window (cli at line %d)", path, ln, cliLine))
			}
			c := reCMaskHex.ReplaceAllString(l, "")
			if reCInf.MatchString(c) {
				out = append(out, xsp("%s:%d: unbounded loop inside cli window (cli at line %d)", path, ln, cliLine))
			} else if reCLoop.MatchString(c) && !reCBound.MatchString(c) {
				out = append(out, xsp("%s:%d: potentially unbounded loop inside cli window (cli at line %d)", path, ln, cliLine))
			} else {
				for _, m := range reCCall.FindAllStringSubmatch(c, -1) {
					if fn := m[1]; !cliSafeCalls[fn] && !S.HasPrefix(fn, "__builtin_") {
						out = append(out, xsp("%s:%d: C call %s() inside cli window (cli at line %d; annotate cli-bounded: if verified leaf)", path, ln, fn, cliLine))
						break
					}
				}
			}
		}
	}
	if inCLI && !cliAllowed {
		out = append(out, xsp("%s:%d: unclosed cli window (no matching sti/popfd/popfl/iretd/iret/hlt)", path, cliLine))
	}
	return out
}

func stripCComments(line string, inBlock bool) (string, bool) {
	var b S.Builder
	b.Grow(len(line))
	var q byte
	for i, esc := 0, false; i < len(line); i++ {
		c, nx := line[i], byte(0)
		if i+1 < len(line) {
			nx = line[i+1]
		}
		if inBlock {
			if c == '*' && nx == '/' {
				inBlock = false
				b.WriteByte(' ')
				i++
			}
			continue
		}
		if q != 0 {
			b.WriteByte(c)
			if esc {
				esc = false
			} else if c == '\\' {
				esc = true
			} else if c == q {
				q = 0
			}
			continue
		}
		if c == '/' && nx == '/' {
			break
		}
		if c == '/' && nx == '*' {
			inBlock = true
			b.WriteByte(' ')
			i++
			continue
		}
		if c == '"' || c == '\'' {
			q = c
		}
		b.WriteByte(c)
	}
	return b.String(), inBlock
}
