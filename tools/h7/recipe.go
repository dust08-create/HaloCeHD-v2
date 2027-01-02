package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"slices"
	"strconv"
	"strings"
)

type tsv struct {
	file string
	cols []string
	rows [][]string
}

func parseTSV(file, text string, want []string) (*tsv, error) {
	t := &tsv{file: file}
	lines := strings.Split(normNL(text), "\n")
	if len(lines) == 0 || !strings.HasPrefix(lines[0], "#") {
		return nil, ef("%s: line 1 must start with #", file)
	}
	t.cols = strings.Split(strings.Trim(lines[0], "# "), "\t")
	if !slices.Equal(t.cols, want) {
		return nil, ef("%s: header %v != %v", file, t.cols, want)
	}
	for i, l := range lines[1:] {
		if l == "" || strings.HasPrefix(l, "#") {
			continue
		}
		f := strings.Split(l, "\t")
		if len(f) != len(t.cols) {
			return nil, ef("%s:%d: got %d fields, want %d", file, i+2, len(f), len(t.cols))
		}
		for j := range f {
			if f[j] == "" || f[j] != strings.TrimSpace(f[j]) {
				return nil, ef("%s:%d: empty/padded field %s", file, i+2, t.cols[j])
			}
		}
		t.rows = append(t.rows, f)
	}
	return t, nil
}

type rowErr struct {
	file string
	err  error
}

func (r *rowErr) num(s string) int64 {
	v, err := strconv.ParseInt(s, 0, 64)
	if err != nil && r.err == nil {
		r.err = ef("%s: %q is not a number", r.file, s)
	}
	return v
}

func tsvList(s string) []string {
	if s == "-" {
		return nil
	}
	return strings.Split(s, ",")
}

type Flavour struct {
	Name, Switch, Implies string
	CDefines              []string
	CaveO2, CaveO3        int64
	TagSuffix             string
}

type Image struct {
	StockSHA                                  string
	Org, HookVA, InitFlagsOff, InitFlagsClear int64
	TextVA, TextRaw, SavesVA                  int64
	HookOrig, SavesOrig, SavesNew             []byte
	SavesDefine                               string
	Patches                                   []BytePatch
}

type BytePatch struct {
	VA         int64
	Stock, New []byte
	Sym, Cond  string
	Abs        bool
}

type CFlag struct {
	Flag             string
	OptSlot, GCCOnly bool
}

type Recipe struct {
	Flavours       []Flavour
	Image          Image
	CFlags         []CFlag
	OptLevels      []string
	DevRegionBytes int64
	SHA            string
}

func parsePatch(s, kind string) (p BytePatch, err error) {
	var ok bool
	if kind, p.Cond, ok = strings.Cut(kind, "@"); ok && !hasWord(" TELEM PLAYTEST DETCTR ", strings.TrimPrefix(p.Cond, "!")) {
		return p, ef("hooks/image: cond %q", p.Cond)
	}
	f := strings.Split(s, ":")
	if len(f) != 3 || (kind != "patch" && f[2] == "") {
		return p, ef("hooks/image: %q needs 3 colon fields", s)
	}
	if p.VA, err = strconv.ParseInt(f[0], 0, 64); err != nil {
		return p, ef("hooks/image: bad VA %q", f[0])
	}
	if kind != "patch" {
		orig, e := strconv.ParseInt(f[1], 0, 64)
		if e != nil || (kind != "rel32" && (orig < 0 || orig > 0xffffffff)) {
			return p, ef("hooks/image: bad orig dword %q", f[1])
		}
		if kind == "rel32" {
			orig -= p.VA + 4
		}
		return BytePatch{p.VA, le32(uint32(orig)), nil, f[2], p.Cond, kind == "abs32"}, nil
	}
	for i, dst := range []*[]byte{&p.Stock, &p.New} {
		if b, e := hex.DecodeString(strings.ReplaceAll(f[i+1], ",", "")); e != nil {
			return p, ef("hooks/image: bad hex in %q", s)
		} else {
			*dst = b
		}
	}
	if len(p.Stock) != len(p.New) || len(p.Stock) == 0 {
		return p, ef("hooks/image: patch %q length mismatch", s)
	}
	return p, nil
}

func applyBytePatchesFor(x []byte, im *Image, defs []string, syms map[string]int64) error {
	if len(im.Patches) == 0 {
		return nil
	}
	base, _, secs, err := xbeSections(x)
	if err != nil {
		return err
	}
	hdr, _ := u32At(x, 0x108)
	base += int64(hdr)
	th, y, seen := int64(xbeOrigThunkVA), slices.Clone(x), map[int64][]string{}
	for _, p := range im.Patches {
		for _, q := range seen[p.VA] {
			if q != "!"+p.Cond && p.Cond != "!"+q {
				return ef("patch 0x%x conflicting cond %q/%q", p.VA, q, p.Cond)
			}
		}
		seen[p.VA] = append(seen[p.VA], p.Cond)
		if c := p.Cond; c != "" && slices.Contains(defs, strings.TrimPrefix(c, "!")) == (c[0] == '!') {
			continue
		}
		at, n, end := -1, len(p.Stock), p.VA+int64(len(p.Stock))
		if p.VA >= base && (end <= th || p.VA >= th+(xbeOrigThunkCnt+1)*4) {
			for _, s := range secs {
				if va := int64(s.words[1]); p.VA >= va && end <= va+min(int64(s.words[2]), int64(s.words[4])) && !hasWord(" .cave H7BOOT H7KRNL ", string(s.name)) {
					at = int(int64(s.words[3]) + p.VA - va)
					break
				}
			}
		}
		if at < 0 || at+n > len(y) || !bytes.Equal(y[at:at+n], p.Stock) {
			return ef("patch 0x%x invalid or stock mismatch", p.VA)
		}
		newB := p.New
		if p.Sym != "" {
			sym, ok := syms[p.Sym]
			if !ok {
				return ef("patch 0x%x: missing symbol %q", p.VA, p.Sym)
			}
			if !p.Abs {
				sym -= p.VA + 4
			}
			newB = le32(uint32(sym))
		}
		copy(y[at:], newB)
	}
	copy(x, y)
	return nil
}

func LoadRecipe(dir string) (*Recipe, error) {
	r, h := &Recipe{}, sha256.New()
	var err error
	rd := func(name string, cols ...string) *tsv {
		if err != nil {
			return nil
		}
		b, e := os.ReadFile(fp(dir, name))
		if e != nil {
			err = e
			return nil
		}
		xfp(h, "%s\n%s", name, b)
		t, e := parseTSV(name, string(b), cols)
		err = e
		return t
	}
	if t := rd("flavours.tsv", "flavour", "switch", "implies", "c_defines", "asm_defines", "occ_when", "occ_prio", "occ_off", "cave_o2", "cave_o3", "tag_suffix"); err == nil {
		re, seen := &rowErr{file: t.file}, map[string]bool{}
		for _, f := range t.rows {
			fl := Flavour{f[0], f[1], f[2], tsvList(f[3]), re.num(f[8]), re.num(f[9]), f[10]}
			if !hasWord(" - --playtest --dev ", fl.Switch) || seen[fl.Name] || fl.CaveO2 <= 0 || fl.CaveO3 < fl.CaveO2 || (fl.CaveO2|fl.CaveO3)%4096 != 0 {
				return nil, ef("flavours.tsv: invalid flavour %s", fl.Name)
			}
			seen[fl.Name] = true
			r.Flavours = append(r.Flavours, fl)
		}
		if re.err != nil || len(r.Flavours) == 0 || r.Flavours[0].Switch != "-" {
			return nil, ef("flavours.tsv: invalid (%v)", re.err)
		}
	}
	if t := rd("image.tsv", "key", "value"); err == nil {
		m, im := map[string]string{}, &r.Image
		for _, f := range t.rows {
			if k, _, _ := strings.Cut(f[0], "@"); hasWord(" patch rel32 d32 abs32 ", k) {
				p, pe := parsePatch(f[1], f[0])
				if pe != nil {
					return nil, pe
				}
				im.Patches = append(im.Patches, p)
			} else {
				m[f[0]] = f[1]
			}
		}
		re := &rowErr{file: t.file}
		im.StockSHA, im.Org, im.HookVA = m["stock_sha"], re.num(m["org"]), re.num(m["hook_va"])
		im.InitFlagsOff, im.InitFlagsClear, im.TextVA, im.TextRaw = re.num(m["init_flags_off"]), re.num(m["init_flags_clear"]), re.num(m["text_va"]), re.num(m["text_raw"])
		hb := func(k string) (o []byte) {
			for _, x := range strings.Split(m[k], ",") {
				o = append(o, byte(re.num("0x"+x)))
			}
			return
		}
		im.HookOrig = hb("hook_orig")
		if sv := m["saves_va"]; sv != "" {
			im.SavesVA, im.SavesDefine, im.SavesOrig, im.SavesNew = re.num(sv), m["saves_define"], hb("saves_orig"), hb("saves_new")
		}
		if re.err != nil || len(im.StockSHA) != 64 || len(im.HookOrig) != 5 {
			return nil, ef("image.tsv: invalid (%v)", re.err)
		}
	}
	if t := rd("cflags.tsv", "set", "flag"); err == nil {
		for _, f := range t.rows {
			if hasWord(" cflag cflag-gcc-only cflag-opt ", f[0]) {
				r.CFlags = append(r.CFlags, CFlag{f[1], f[0] == "cflag-opt", f[0] == "cflag-gcc-only"})
			} else if f[0] == "opt-level" {
				r.OptLevels = append(r.OptLevels, f[1])
			}
		}
	}
	if t := rd("memory.tsv", "key", "value"); err == nil {
		re := &rowErr{file: t.file}
		for _, f := range t.rows {
			if f[0] == "dev_region_bytes" {
				r.DevRegionBytes = re.num(f[1])
			}
		}
		if re.err != nil || r.DevRegionBytes <= 0 {
			return nil, ef("memory.tsv: invalid dev_region_bytes")
		}
	}
	if err != nil {
		return nil, err
	}
	r.SHA = hex.EncodeToString(h.Sum(nil))
	return r, nil
}

func (r *Recipe) resolveFlavour(name string, playtest, dev bool) (*Flavour, map[string]bool, error) {
	fl := &r.Flavours[0]
	for i, f := range r.Flavours {
		if (f.Switch == "--playtest" && playtest) || (f.Switch == "--dev" && dev) {
			fl = &r.Flavours[i]
		}
	}
	if name != "" {
		var want *Flavour
		for i := range r.Flavours {
			if r.Flavours[i].Name == name {
				want = &r.Flavours[i]
			}
		}
		if want == nil || (fl.Switch != "-" && want != fl) {
			return nil, nil, ef("--flavour %s invalid or contradicts switch", name)
		}
		fl = want
	}
	on := map[string]bool{}
	for cur := *fl; ; {
		on[cur.Name] = true
		if cur.Implies == "-" {
			break
		}
		for _, g := range r.Flavours {
			if g.Name == cur.Implies {
				cur = g
				break
			}
		}
	}
	return fl, on, nil
}

func (r *Recipe) cDefines(f *Flavour) []string {
	d := append([]string(nil), f.CDefines...)
	if slices.Contains(f.CDefines, "PLAYTEST") || slices.Contains(f.CDefines, "TELEM") {
		d = append(d, "DV_CAP="+strconv.FormatInt(r.DevRegionBytes, 10))
	}
	return d
}

func (r *Recipe) defaultCopt() string {
	for _, c := range r.CFlags {
		if c.OptSlot {
			return c.Flag
		}
	}
	return "-O2"
}

func (r *Recipe) caveSize(f *Flavour, opt string) int64 {
	if opt == "O3" {
		return f.CaveO3
	}
	return f.CaveO2
}

func (r *Recipe) cflags(cc, copt, opt string) []string {
	var out []string
	clang := strings.HasPrefix(cc, "clang")
	for _, c := range r.CFlags {
		if c.OptSlot {
			if opt != "" {
				out = append(out, "-"+opt)
			} else {
				out = append(out, copt)
			}
		} else if !(c.GCCOnly && clang) {
			out = append(out, c.Flag)
		}
	}
	return out
}

func (r *Recipe) flavourTag(t string, fl *Flavour) string {
	if fl.TagSuffix != "-" {
		return t + fl.TagSuffix
	}
	return t
}

func (r *Recipe) checkTag(tag string, fl *Flavour) error {
	if strings.Contains(tag, "dev") != (fl.Name == "dev") {
		return ef("tag %q dev-marker mismatches flavour %s", tag, fl.Name)
	}
	return nil
}

func parseDbgProbes(s string) (out []string, _ error) {
	const all = "arena,d3d,flight,memguard,nv2a,stack"
	if s == "" {
		return nil, nil
	}
	if s == "all" {
		s = all
	}
	for _, p := range strings.Split(s, ",") {
		if !strings.Contains(","+all+",", ","+p+",") {
			return nil, ef("--dbg: unknown probe %q", p)
		}
		out = append(out, "H7_DBG_"+strings.ToUpper(p))
	}
	slices.Sort(out)
	return slices.Compact(out), nil
}
