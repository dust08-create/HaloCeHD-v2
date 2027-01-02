package main

import (
	"cmp"
	"context"
	"maps"
	"os"
	"path"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"sync"
)

const allocatorsFile = "tools/h7/data/allocators.tsv"

func init() {
	registerCheck(&Check{
		ID:     "alloc-dev",
		Short:  "dev/playtest-only allocations route through dv_* (only src/dev/dv_mem.c:dv_kmem may call kernel allocators)",
		Rule:   "D-arch-237",
		Inputs: []string{"src/**", allocatorsFile},
		Run:    checkAllocDev,
	})
}

type allocRow struct{ Class, What string }

type allocList struct {
	names, members         map[string]allocRow
	slotVals, ordVals      map[uint64]allocRow
	ordcalls               map[string]bool
	regionFile, regionFunc string
}

func parseAllocators(text string) (*allocList, error) {
	t, err := parseTSV(allocatorsFile, text, []string{"kind", "token", "class", "what"})
	if err != nil {
		return nil, err
	}
	l, regRows := &allocList{
		names: map[string]allocRow{}, members: map[string]allocRow{}, ordcalls: map[string]bool{},
		slotVals: map[uint64]allocRow{}, ordVals: map[uint64]allocRow{},
	}, 0
	for i, f := range t.rows {
		row := allocRow{f[2], f[3]}
		switch f[0] {
		case "name":
			l.names[f[1]] = row
		case "member":
			l.members[f[1]] = row
		case "slot", "ordinal":
			v, ok := allocNumval(f[1])
			if !ok {
				return nil, ef("%s:%d: bad num %q", allocatorsFile, i+1, f[1])
			}
			if f[0] == "slot" {
				l.slotVals[v] = row
			} else {
				l.ordVals[v] = row
			}
		case "ordcall":
			l.ordcalls[f[1]] = true
		case "region-setup":
			regRows++
			p, fn, ok := strings.Cut(f[1], ":")
			if !ok || p == "" || fn == "" {
				return nil, ef("%s:%d: bad region-setup", allocatorsFile, i+1)
			}
			l.regionFile, l.regionFunc = p, fn
		}
	}
	if regRows != 1 {
		return nil, ef("%s: want 1 region-setup row", allocatorsFile)
	}
	return l, nil
}

func allocNumval(s string) (uint64, bool) {
	c := strings.ReplaceAll(s, "_", "")
	var v uint64
	var err error
	switch {
	case len(c) > 2 && (c[:2] == "0x" || c[:2] == "0X"):
		v, err = strconv.ParseUint(c[2:], 16, 64)
	case len(c) > 1 && (c[len(c)-1] == 'h' || c[len(c)-1] == 'H') && c[0] >= '0' && c[0] <= '9':
		v, err = strconv.ParseUint(c[:len(c)-1], 16, 64)
	default:
		v, err = strconv.ParseUint(c, 10, 64)
	}
	return v, c != "" && err == nil
}

var (
	stripCRe    = regexp.MustCompile(`(?s)/\*.*?(?:\*/|\z)|//[^\n]*|"(?:\\.|[^"\\\n])*"?|'(?:\\.|[^'\\\n])*'?`)
	allocWordRe = regexp.MustCompile(`\w+`)
	allocArgRe  = regexp.MustCompile(`^[ \t\n]*\([ \t]*(\w+)[ \t]*\)`)
	cFuncRe     = regexp.MustCompile(`(?m)\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{`)
	cKeywords   = setOf("if", "while", "for", "switch", "sizeof", "return", "else", "do", "__attribute__")
)

func stripCCode(text string) string {
	blank := func(s string) string {
		b := []byte(s)
		for i, c := range b {
			if c != '\n' {
				b[i] = ' '
			}
		}
		return string(b)
	}
	return stripCRe.ReplaceAllStringFunc(text, func(s string) string {
		if c := s[0]; c != '"' && c != '\'' {
			return blank(s)
		}
		if n := len(s); n > 1 && s[n-1] == s[0] {
			return s[:1] + blank(s[1:n-1]) + s[n-1:]
		}
		return s[:1] + blank(s[1:])
	})
}

type allocOrigin struct {
	File string
	Line int
}
type allocSiteKey struct {
	allocOrigin
	Kind, Tok string
}
type allocSite struct {
	allocSiteKey
	Func string
	Row  allocRow
	Raw  bool
}
type allocView struct {
	Text    string
	Origins []allocOrigin
}

func (l *allocList) sites(v *allocView) []allocSite {
	t := stripCCode(v.Text)
	type fl struct {
		at   int
		name string
	}
	var labels []fl
	for _, m := range cFuncRe.FindAllStringSubmatchIndex(t, -1) {
		if name := t[m[2]:m[3]]; !cKeywords[name] {
			labels = append(labels, fl{m[0], name})
		}
	}
	funcAt := func(off int) string {
		name := "<top>"
		for _, lb := range labels {
			if lb.at > off {
				break
			}
			name = lb.name
		}
		return name
	}
	var out []allocSite
	for _, m := range allocWordRe.FindAllStringIndex(t, -1) {
		i, j, tok := m[0], m[1], t[m[0]:m[1]]
		add := func(kind, tok string, r allocRow) {
			if ln := lineOf(t, i); ln <= len(v.Origins) {
				out = append(out, allocSite{allocSiteKey{v.Origins[ln-1], kind, tok}, funcAt(i), r, false})
			}
		}
		if tok[0] <= '9' {
			if val, ok := allocNumval(strings.TrimRight(tok, "uUlL")); ok && (i == 0 || t[i-1] != '.') && (j == len(t) || t[j] != '.') {
				if r, ok := l.slotVals[val]; ok {
					add("slot", tok, r)
				} else if r, ok := l.slotVals[val>>8]; ok && val&0xFF == 0x15 {
					add("slot-call", tok, r)
				}
			}
			continue
		}
		if r, ok := l.names[tok]; ok {
			add("name", tok, r)
		} else if r, ok := l.names[strings.TrimPrefix(tok, "ptr_")]; ok {
			add("name", tok, r)
		}
		if strings.Contains(tok, "Create") {
			for mem, r := range l.members {
				if tok == mem || strings.HasSuffix(tok, "_"+mem) {
					add("member", tok, r)
					break
				}
			}
		}
		if l.ordcalls[tok] {
			if a := allocArgRe.FindStringSubmatch(t[j:]); a != nil {
				if val, ok := allocNumval(strings.TrimRight(a[1], "uUlL")); ok {
					if r, ok := l.ordVals[val]; ok {
						add("ordinal", tok+"("+a[1]+")", r)
					}
				}
			}
		}
	}
	return out
}

func allocFlatten(cpp string) *allocView {
	v, file, line, keep := &allocView{}, "", 0, false
	var sb strings.Builder
	for _, l := range strings.Split(normNL(cpp), "\n") {
		if strings.HasPrefix(l, "# ") && len(l) > 2 && l[2] >= '0' && l[2] <= '9' {
			if f, q, e := strings.Fields(l), strings.Index(l, `"`), strings.LastIndex(l, `"`); len(f) >= 3 && q > 0 && e > q {
				file = path.Clean(strings.ReplaceAll(l[q+1:e], `\`, "/"))
				line, _ = strconv.Atoi(f[1])
				keep = strings.HasPrefix(file, "src/")
			}
			continue
		}
		if keep {
			sb.WriteString(l + "\n")
			v.Origins = append(v.Origins, allocOrigin{file, line})
		}
		line++
	}
	v.Text = sb.String()
	return v
}

func checkAllocDev(ctx context.Context, e *Env) ([]Finding, error) {
	t, err := treeOf(ctx, e)
	if err != nil {
		return nil, err
	}
	allocText, err := t.Text(ctx, allocatorsFile)
	if err != nil {
		return []Finding{{File: allocatorsFile, Rule: "alloc-dev", Msg: "missing " + allocatorsFile, Fix: "restore " + allocatorsFile}}, nil
	}
	l, err := parseAllocators(allocText)
	if err != nil {
		return []Finding{{File: allocatorsFile, Rule: "alloc-dev", Msg: err.Error(), Fix: "fix " + allocatorsFile}}, nil
	}
	r, err := LoadRecipe(fp(e.Root, "src", "recipe"))
	if err != nil {
		return []Finding{{File: "src/recipe", Rule: "alloc-dev", Msg: err.Error(), Fix: "fix src/recipe"}}, nil
	}
	cc, flags := toolCC(os.LookupEnv), r.cflags(toolCC(os.LookupEnv), "-O2", "")
	pin, _ := loadKernelPin(e.Root)

	type job struct {
		dev            bool
		modDir, srcRel string
		defines        []string
	}
	var jobs []job
	for i, fl := range r.Flavours {
		defs := append(r.cDefines(&fl), "BOOT_VA=0x3F5000", "CAVE_SIZE=0x40000", "CAVE_SIZE_REL=0x10000", `BUILD_TAG="alloc"`)
		if pin != nil {
			defs = append(defs, pin.forFlavour(fl.Name).defines()...)
		} else {
			defs = append(defs, "KS_SIZE=1", "KS_H0=0", "KS_H1=0", "KS_H2=0", "KS_H3=0", "KS_H4=0", "KS_H5=0", "KS_H6=0", "KS_H7=0")
		}
		mods, err := discoverV2Modules(e.Root, defs)
		if err != nil {
			return nil, err
		}
		for _, m := range mods {
			for _, f := range m.Files {
				d := append([]string(nil), defs...)
				if f.Boot {
					d = append(d, "BOOT_SEC=1")
				}
				jobs = append(jobs, job{i > 0, m.Dir, f.Rel, d})
			}
		}
	}
	results, errs := make([][]allocSite, len(jobs)), make([]error, len(jobs))
	var wg sync.WaitGroup
	sem := make(chan struct{}, 8)
	for i, j := range jobs {
		wg.Add(1)
		go func(i int, j job) {
			defer wg.Done()
			sem <- struct{}{}
			defer func() { <-sem }()
			args := append(append(append([]string{"-E"}, flags...), dashD(j.defines)...), "-I", "src", "-I", j.modDir, j.srcRel)
			so, se, err := runCmd(ctx, e.Root, nil, cc, args...)
			if err != nil {
				errs[i] = ef("%s -E %s: %v: %s", cc, j.srcRel, err, firstLines(string(se), 4))
				return
			}
			results[i] = l.sites(allocFlatten(string(so)))
		}(i, j)
	}
	wg.Wait()
	if err := cmp.Or(errs...); err != nil {
		return nil, err
	}
	release, dev := map[allocSiteKey]bool{}, map[allocSiteKey]allocSite{}
	for i, ss := range results {
		for _, s := range ss {
			if jobs[i].dev {
				if _, ok := dev[s.allocSiteKey]; !ok {
					dev[s.allocSiteKey] = s
				}
			} else {
				release[s.allocSiteKey] = true
			}
		}
	}
	for k := range release {
		delete(dev, k)
	}
	var raw []string
	for _, p := range t.Under("src", ".c", ".h") {
		if strings.HasPrefix(p, "src/dev/") || strings.HasPrefix(p, "src/playtest/") {
			raw = append(raw, p)
		}
	}
	if err := t.Prefetch(ctx, raw); err != nil {
		return nil, err
	}
	for _, p := range raw {
		body, _ := t.Text(ctx, p)
		v := &allocView{Text: body}
		for i := 0; i <= strings.Count(body, "\n"); i++ {
			v.Origins = append(v.Origins, allocOrigin{p, i + 1})
		}
		for _, s := range l.sites(v) {
			s.Raw = true
			if !dev[s.allocSiteKey].Raw {
				dev[s.allocSiteKey] = s
			}
		}
	}
	var out []Finding
	regionHeld := 0
	for _, k := range slices.SortedFunc(maps.Keys(dev), func(a, b allocSiteKey) int {
		return cmp.Or(cmp.Compare(a.File, b.File), cmp.Compare(a.Line, b.Line), cmp.Compare(a.Tok, b.Tok))
	}) {
		if s := dev[k]; s.Row.Class == "kernel" && k.File == l.regionFile && s.Func == l.regionFunc {
			regionHeld++
		} else {
			out = append(out, Finding{File: k.File, Line: k.Line, Rule: "alloc-dev", Msg: xsp("%s `%s` (%s) in %s", k.Kind, k.Tok, s.Row.Class, s.Func), Fix: "use dv_pool_alloc/dv_contig_alloc"})
		}
	}
	if regionHeld == 0 {
		out = append(out, Finding{File: allocatorsFile, Rule: "alloc-dev", Msg: "region-setup holds no kernel allocator", Fix: "check " + allocatorsFile})
	}
	return out, nil
}
