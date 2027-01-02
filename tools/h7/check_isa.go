package main

import (
	"bytes"
	"cmp"
	"context"
	"debug/elf"
	_ "embed"
	"errors"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
)

//go:embed data/isa_mnemonics.tsv
var isaTableTSV string

type isaRow struct{ rule, set string }
type isaTable struct{ rows map[string]isaRow }

type fSym struct {
	Name     string
	VA, Size int64
	Type     elf.SymType
	Sec      string
	Vis      elf.SymVis
}

type fIns struct {
	VA            int64
	Text, Mn, Ops string
}

type cFacts struct {
	Syms []fSym
	Ins  []fIns
}

var (
	isaPrefixes = setOf("rep", "repz", "repnz", "repe", "repne", "lock",
		"data16", "data32", "addr16", "addr32", "cs", "ds", "es", "fs", "gs",
		"ss", "notrack", "bnd", "xacquire", "xrelease")
	cmpPred = regexp.MustCompile(`^cmp(?:eq|lt|le|unord|neq|nlt|nle|ord)([ps][sd])$`)
	wideReg = regexp.MustCompile(`%[xyz]mm\d+`)
	mmReg   = regexp.MustCompile(`%mm\d`)
	objLine = regexp.MustCompile(`^\s*([0-9a-f]+):\t(.*)$`)
)

func parseIsaTable(text string) (*isaTable, error) {
	t := &isaTable{rows: map[string]isaRow{}}
	for n, l := range strings.Split(normNL(text), "\n") {
		if l == "" || l[0] == '#' {
			continue
		}
		f := strings.Split(l, "\t")
		if len(f) != 3 || f[0] == "" || !hasWord(" bad sse1 ok mmx ", f[1]) {
			return nil, ef("isa_mnemonics.tsv:%d: bad row", n+1)
		}
		t.rows[f[0]] = isaRow{f[1], f[2]}
	}
	return t, nil
}

func isaSplit(text string) (mn, ops string) {
	if i := strings.Index(text, "#"); i >= 0 {
		text = text[:i]
	}
	f := strings.Fields(text)
	for len(f) > 1 && isaPrefixes[f[0]] {
		f = f[1:]
	}
	if len(f) == 0 {
		return "", ""
	}
	return f[0], strings.Join(f[1:], " ")
}

func (t *isaTable) judge(mn, ops string) string {
	if mn == "" {
		return ""
	}
	row, listed := t.rows[cmpPred.ReplaceAllString(mn, "cmp$1")]
	if listed {
		switch row.rule {
		case "ok":
			return ""
		case "bad":
			return row.set
		}
	}
	if strings.HasPrefix(mn, "v") && mn != "verr" && mn != "verw" {
		return "AVX/VMX (v-prefixed)"
	}
	if wideReg.MatchString(ops) && !(listed && row.rule == "sse1") {
		return "SSE2+ (xmm register on non-SSE1 instruction)"
	}
	if mmReg.MatchString(ops) && !(listed && (row.rule == "sse1" || row.rule == "mmx")) {
		return "non-P3 MMX instruction"
	}
	return ""
}

func elfSyms(b []byte) ([]fSym, error) {
	f, err := elf.NewFile(bytes.NewReader(b))
	if err != nil {
		return nil, ef("bad ELF: %v", err)
	}
	if f.Machine != elf.EM_386 || f.Class != elf.ELFCLASS32 {
		return nil, ef("expected i386 ELF32, got %v", f.Machine)
	}
	syms, err := f.Symbols()
	if err != nil && err != elf.ErrNoSymbols {
		return nil, err
	}
	out := make([]fSym, 0, len(syms))
	for _, s := range syms {
		sec := ""
		if s.Section > elf.SHN_UNDEF && s.Section < elf.SHN_LORESERVE && int(s.Section) < len(f.Sections) {
			sec = f.Sections[s.Section].Name
		}
		out = append(out, fSym{s.Name, int64(s.Value), int64(s.Size), elf.ST_TYPE(s.Info), sec, elf.ST_VISIBILITY(s.Other)})
	}
	slices.SortStableFunc(out, func(a, b fSym) int { return cmp.Or(cmp.Compare(a.VA, b.VA), strings.Compare(a.Name, b.Name)) })
	return out, nil
}

func parseDisasm(syms []fSym, dis string) *cFacts {
	cf := &cFacts{Syms: syms}
	for _, l := range strings.Split(normNL(dis), "\n") {
		if m := objLine.FindStringSubmatch(l); m != nil {
			a, _ := strconv.ParseUint(m[1], 16, 63)
			t := strings.TrimSpace(m[2])
			mn, ops := isaSplit(t)
			cf.Ins = append(cf.Ins, fIns{int64(a), t, mn, ops})
		}
	}
	slices.SortStableFunc(cf.Ins, func(a, b fIns) int { return cmp.Compare(a.VA, b.VA) })
	return cf
}

func (f *cFacts) funcs(sec string) (out []fSym) {
	for _, s := range f.Syms {
		if s.Type == elf.STT_FUNC && s.Sec == sec && s.Vis == 0 {
			out = append(out, s)
		}
	}
	return out
}

func (f *cFacts) of(s fSym) []fIns {
	at := func(va int64) int { return sort.Search(len(f.Ins), func(i int) bool { return f.Ins[i].VA >= va }) }
	return f.Ins[at(s.VA):at(s.VA+s.Size)]
}

func (fb *flavBuild) facts(ctx context.Context) (*cFacts, error) {
	fb.cfOnce.Do(func() {
		if len(fb.A.Elf) == 0 {
			fb.cfErr = errors.New("build left no occ.elf")
			return
		}
		syms, err := elfSyms(fb.A.Elf)
		if err != nil {
			fb.cfErr = err
			return
		}
		dir, err := os.MkdirTemp("", "h7-facts-")
		if err != nil {
			fb.cfErr = err
			return
		}
		defer os.RemoveAll(dir)
		elfPath := filepath.ToSlash(fp(dir, "occ.elf"))
		if err := os.WriteFile(elfPath, fb.A.Elf, 0o644); err != nil {
			fb.cfErr = err
			return
		}
		dis, err := runTool(ctx, "", fb.sp.tc.prog("objdump"), "-d", "--no-show-raw-insn", elfPath)
		if err != nil {
			fb.cfErr = err
			return
		}
		fb.cf = parseDisasm(syms, dis)
	})
	return fb.cf, fb.cfErr
}

type isaHit struct {
	addr      int64
	text, why string
	where     string
	incomp    bool
}

func (t *isaTable) scanC(cf *cFacts, fns []fSym) (n int, hits []isaHit) {
	for _, f := range fns {
		ins := cf.of(f)
		for _, in := range ins {
			if strings.HasPrefix(in.Mn, "(bad)") || in.Mn == ".byte" {
				hits = append(hits, isaHit{in.VA, in.Text, "incomplete decode", f.Name, true})
			} else if why := t.judge(in.Mn, in.Ops); why != "" {
				hits = append(hits, isaHit{in.VA, in.Text, why, f.Name, false})
			}
		}
		n += len(ins)
		if len(ins) == 0 && f.Size > 0 {
			hits = append(hits, isaHit{f.VA, "(no instruction)", "decoded nothing", f.Name, true})
		}
	}
	return n, hits
}

func init() {
	registerCheck(&Check{
		ID:     "isa",
		Short:  "every instruction in built C ELFs is Pentium III (MMX + SSE1 only), zero asm in src/",
		Rule:   "P3 = MMX + SSE1 only",
		Inputs: []string{"src/**", "tools/h7/data/isa_mnemonics.tsv"},
		Needs:  "build",
		Run:    checkIsa,
	})
	registerCheck(&Check{
		ID:     "stack",
		Short:  "C stack frames capped at 4096 B (-Werror=frame-larger-than=4096) and zero asm in src/",
		Rule:   "#44 rule 2b",
		Inputs: []string{"src/recipe/cflags.tsv", "src/**"},
		Run:    checkStack,
	})
}

const isaFix = "use Pentium III MMX/SSE1 instructions only and keep -mno-sse2 in src/recipe/cflags.tsv"

func checkIsa(ctx context.Context, e *Env) ([]Finding, error) {
	out, err := findAsmInSrc(ctx, e)
	if err != nil {
		return nil, err
	}
	st, err := needStage(e)
	if err != nil {
		return nil, err
	}
	tab, err := parseIsaTable(isaTableTSV)
	if err != nil {
		return nil, err
	}
	var mu sync.Mutex
	var firstErr error
	var wg sync.WaitGroup
	for _, fb := range st.Head {
		if fb.A == nil {
			continue
		}
		wg.Add(1)
		go func(fb *flavBuild) {
			defer wg.Done()
			cf, err := fb.facts(ctx)
			if err != nil {
				mu.Lock()
				if firstErr == nil {
					firstErr = ef("%s: %v", fb.Name, err)
				}
				mu.Unlock()
				return
			}
			fns := cf.funcs(".all")
			if len(fns) == 0 {
				mu.Lock()
				if firstErr == nil {
					firstErr = ef("%s: no C functions found in .all", fb.Name)
				}
				mu.Unlock()
				return
			}
			nc, hits := tab.scanC(cf, fns)
			mu.Lock()
			defer mu.Unlock()
			for i, h := range hits {
				if i == 12 {
					out = append(out, Finding{File: "src", Rule: "isa", Msg: xsp("%s: ... and %d more", fb.Name, len(hits)-12), Fix: isaFix})
					break
				}
				lbl := "NOT PENTIUM III"
				if h.incomp {
					lbl = "INCOMPLETE ISA SCAN"
				}
				out = append(out, Finding{
					File: "src", Rule: "isa",
					Msg: xsp("%s: %s 0x%x %s [%s] in %s", fb.Name, lbl, h.addr, h.text, h.why, h.where),
					Fix: isaFix,
				})
			}
			verdict := "all Pentium III"
			if len(hits) > 0 {
				verdict = xsp("%d violations", len(hits))
			}
			e.Note("isa", "%s: %d C insns in %d funcs (%s)", fb.Name, nc, len(fns), verdict)
		}(fb)
	}
	wg.Wait()
	if firstErr != nil {
		return nil, firstErr
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Msg < out[j].Msg })
	return out, nil
}

func checkStack(ctx context.Context, e *Env) ([]Finding, error) {
	out, err := findAsmInSrc(ctx, e)
	if err != nil {
		return nil, err
	}
	b, err := e.Read(ctx, "src/recipe/cflags.tsv")
	if err != nil {
		return nil, err
	}
	if !strings.Contains(string(b), "-Werror=frame-larger-than=4096") {
		out = append(out, Finding{
			File: "src/recipe/cflags.tsv", Rule: "stack",
			Msg: "missing -Werror=frame-larger-than=4096 in cflags.tsv",
			Fix: "keep `cflag\\t-Werror=frame-larger-than=4096` in src/recipe/cflags.tsv",
		})
	}
	return out, nil
}
