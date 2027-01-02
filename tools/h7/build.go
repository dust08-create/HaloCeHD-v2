package main

import (
	"bytes"
	"cmp"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"io"
	"io/fs"
	"os"
	"os/signal"
	"path"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"
)

type buildArgs struct {
	root, recipeDir, flavour, opt, dbg, covFiles, tag, out string
	all, playtest, dev, covBranch                          bool
	optSet, dirty, force, noCache, noKernel                bool
	timeout                                                int
}

type spec struct {
	r                 *Recipe
	tc                *toolchain
	root, tag, opt    string
	fl                *Flavour
	on                map[string]bool
	defines, covFiles []string
	cave, caveRel     int64
	kern              *kernelPin
}

type v2File struct {
	Rel, ObjName  string
	IntOnly, Boot bool
}
type v2Module struct {
	Name, Dir, When string
	IntOnly         bool
	Files           []v2File
	Hooks           []BytePatch
}
type nmSym struct {
	addr uint32
	typ  byte
	name string
}
type caveOverflow struct {
	flavour    string
	used, room int64
}

func (c *caveOverflow) Error() string {
	return xsp("cave overflow on %s: 0x%x > 0x%x (+%d B)", c.flavour, c.used, c.room, c.used-c.room)
}

type refused struct{ error }

type artifacts struct {
	Xbe, Map, Syms, Nm, Elf, Deps                []byte
	CaveUsed, OccSize, ImageEnd, CaveRS, VA, Raw int64
	Boot                                         int64
}

var covBranchFlags = []string{"-fsanitize-coverage=trace-pc", "-fno-optimize-sibling-calls", "-g1", "-DDEV_COV_BRANCH"}

func dashD(defs []string) []string {
	out := make([]string, len(defs))
	for i, d := range defs {
		out[i] = "-D" + d
	}
	return out
}

func runTool(ctx context.Context, dir string, argv ...string) (string, error) {
	so, se, err := runCmd(ctx, dir, nil, argv[0], argv[1:]...)
	if err != nil {
		if ctx.Err() != nil {
			return "", ctx.Err()
		}
		return "", ef("%s failed: %v\n%s%s", filepath.Base(argv[0]), err, trimS(se), trimS(so))
	}
	return normNL(string(so)), nil
}

func runToolsParallel(ctx context.Context, cmds [][]string) error {
	cctx, cancel := context.WithCancel(ctx)
	defer cancel()
	errs := make([]error, len(cmds))
	sem := make(chan struct{}, min(max(runtime.NumCPU(), 2), 8))
	var wg sync.WaitGroup
	for i, cmd := range cmds {
		wg.Add(1)
		go func(i int, cmd []string) {
			defer wg.Done()
			sem <- struct{}{}
			defer func() { <-sem }()
			if _, errs[i] = runTool(cctx, "", cmd...); errs[i] != nil {
				cancel()
			}
		}(i, cmd)
	}
	wg.Wait()
	for _, err := range errs {
		if err != nil && !errors.Is(err, context.Canceled) {
			return err
		}
	}
	return cmp.Or(errs...)
}

func parseNm(text string) []nmSym {
	var out []nmSym
	for _, l := range strings.Split(normNL(text), "\n") {
		if f := strings.Fields(l); len(f) >= 3 && len(f[1]) == 1 {
			if v, err := strconv.ParseUint(f[0], 16, 32); err == nil {
				out = append(out, nmSym{uint32(v), f[1][0], f[2]})
			}
		}
	}
	return out
}

func occMemSize(nm string, va, blob int64) (int64, error) {
	for _, a := range parseNm(nm) {
		if a.name == "_occ_bss_end" && int64(a.addr) >= va {
			return max(blob, int64(a.addr)-va), nil
		}
	}
	return 0, errors.New("nm missing _occ_bss_end")
}

func discoverV2Modules(root string, defines []string) ([]v2Module, error) {
	entries, err := os.ReadDir(fp(root, "src"))
	if err != nil {
		return nil, err
	}
	var names []string
	for _, e := range entries {
		if e.IsDir() && fileExists(fp(root, "src", e.Name(), "module.tsv")) {
			names = append(names, e.Name())
		}
	}
	slices.Sort(names)
	if i := slices.Index(names, "core"); i > 0 {
		names = append([]string{"core"}, append(names[:i], names[i+1:]...)...)
	}
	var mods []v2Module
	for _, name := range names {
		modDir := fp(root, "src", name)
		raw, err := os.ReadFile(fp(modDir, "module.tsv"))
		if err != nil {
			return nil, err
		}
		m, skip, fileInt := v2Module{Name: name, Dir: "src/" + name, When: "all"}, map[string]bool{}, map[string]bool{}
		for ln, line := range strings.Split(normNL(string(raw)), "\n") {
			if line = strings.TrimSpace(line); line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			f := strings.Split(line, "\t")
			if len(f) < 2 {
				return nil, ef("src/%s/module.tsv:%d: bad row", name, ln+1)
			}
			switch k, v := strings.TrimSpace(f[0]), strings.TrimSpace(f[1]); k {
			case "when":
				m.When = v
			case "int_only":
				m.IntOnly = v == "1" || strings.EqualFold(v, "true")
			case "skip":
				skip[filepath.ToSlash(v)] = true
			case "file":
				if len(f) >= 3 {
					if opt := strings.TrimSpace(f[2]); opt == "int_only=1" || opt == "int_only=0" {
						fileInt[filepath.ToSlash(v)] = opt == "int_only=1"
					}
				}
			default:
				return nil, ef("src/%s/module.tsv:%d: unknown %q", name, ln+1, k)
			}
		}
		isBoot := m.When == "BOOT"
		if !isBoot && m.When != "all" && !slices.Contains(defines, m.When) {
			continue
		}
		var rels []string
		err = filepath.WalkDir(modDir, func(p string, d fs.DirEntry, werr error) error {
			if werr != nil || d.IsDir() || !strings.HasSuffix(strings.ToLower(d.Name()), ".c") {
				return werr
			}
			rel, _ := filepath.Rel(modDir, p)
			if rel = filepath.ToSlash(rel); !skip[rel] {
				rels = append(rels, rel)
			}
			return nil
		})
		if err != nil {
			return nil, err
		}
		slices.Sort(rels)
		for _, rel := range rels {
			ioFlag := m.IntOnly
			if ov, ok := fileInt[rel]; ok {
				ioFlag = ov
			}
			flat := strings.ReplaceAll(strings.TrimSuffix(rel, ".c"), "/", "__")
			obj := "mod_" + name + "__" + flat + ".o"
			if isBoot {
				obj = "__boot__" + name + "_" + flat + ".o"
			}
			m.Files = append(m.Files, v2File{"src/" + name + "/" + rel, obj, ioFlag, isBoot})
		}
		if hp := fp(modDir, "hooks.tsv"); fileExists(hp) {
			hb, err := os.ReadFile(hp)
			if err != nil {
				return nil, err
			}
			t, err := parseTSV("src/"+name+"/hooks.tsv", string(hb), []string{"key", "value"})
			if err != nil {
				return nil, err
			}
			for _, row := range t.rows {
				p, err := parsePatch(row[1], row[0])
				if err != nil {
					return nil, ef("src/%s/hooks.tsv: %w", name, err)
				}
				m.Hooks = append(m.Hooks, p)
			}
		}
		mods = append(mods, m)
	}
	return mods, nil
}

func v2CFlags(base []string, intOnly bool) []string {
	out := make([]string, 0, len(base)+6)
	for _, f := range base {
		if !(intOnly && (f == "-msse" || f == "-mfpmath=sse")) {
			out = append(out, f)
		}
	}
	out = append(out, "-ffunction-sections", "-fdata-sections")
	if intOnly {
		out = append(out, "-mgeneral-regs-only", "-mno-sse", "-mno-mmx")
	}
	return out
}

func v2LinkScript(bootVA, caveVA int64, hasBoot bool) string {
	boot := ""
	if hasBoot && bootVA != 0 {
		boot = xsp(".boot 0x%x : { KEEP(*(.text.boot_entry)) *__boot__*(.text* .rodata* .data* .bss* COMMON) } ", bootVA)
	}
	return xsp(
		"SECTIONS { %s. = 0x%x; .all : { KEEP(*(.text.h7_entry)) KEEP(*(.h7_hooks*)) KEEP(*(.data.h7_kthunk)) __start_xlcode = .; *(xlcode) __stop_xlcode = .; *(.text*) *(.rodata*) __start_xldata = .; *(xldata) __stop_xldata = .; *(.data*) } .bss (NOLOAD) : { _cave_bss_start = .; _occ_bss_start = .; *(.bss*) *(COMMON) _cave_bss_end = .; _occ_bss_end = .; } /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) } }\n",
		boot, caveVA,
	)
}

func normalizeCovFiles(covFiles, defines []string) (map[string]bool, error) {
	if len(covFiles) == 0 {
		return nil, nil
	}
	if !slices.Contains(defines, "TELEM") {
		return nil, errors.New("--cov-branch is dev-only")
	}
	want := map[string]bool{}
	for _, f := range covFiles {
		f = path.Clean(strings.ReplaceAll(strings.TrimSpace(f), "\\", "/"))
		if f == "" || f == "." || !strings.HasSuffix(f, ".c") || strings.HasPrefix(f, "/") || strings.HasPrefix(f, "..") || strings.Contains(f, "/..") {
			return nil, ef("branch coverage: bad path %q", f)
		}
		want[f] = true
	}
	return want, nil
}

func (sp *spec) bootVA() int64 { return sp.r.Image.Org + alignUp(sp.cave, 0x1000) }
func (sp *spec) caveRS() int64 { return alignUp(sp.cave, 0x1000) }

func cDeps(root, gdir string) []byte {
	ents, _ := os.ReadDir(gdir)
	rootSlash := strings.TrimRight(absSlash(root), "/") + "/"
	rootLow := strings.ToLower(rootSlash)
	var all []string
	for _, e := range ents {
		if !strings.HasSuffix(e.Name(), ".d") {
			continue
		}
		b, err := os.ReadFile(fp(gdir, e.Name()))
		if err != nil {
			continue
		}
		s := strings.ReplaceAll(normNL(string(b)), "\\\n", " ")
		if _, after, ok := strings.Cut(s, ":"); ok {
			s = after
		}
		for _, tok := range strings.Fields(s) {
			p := filepath.ToSlash(strings.ReplaceAll(tok, `\ `, " "))
			if runtime.GOOS == "windows" && strings.HasPrefix(strings.ToLower(p), rootLow) {
				p = p[len(rootSlash):]
			} else {
				p = strings.TrimPrefix(p, rootSlash)
			}
			if p = path.Clean(p); p != "." && p != "" {
				all = append(all, p)
			}
		}
	}
	slices.Sort(all)
	if all = slices.Compact(all); len(all) == 0 {
		return nil
	}
	return []byte(strings.Join(all, "\n") + "\n")
}

func (sp *spec) compile(ctx context.Context, stock []byte) (*artifacts, error) {
	r, org := sp.r, sp.r.Image.Org
	tp, err := os.MkdirTemp("", "h7-")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(tp)
	gdir := fp(tp, "gen")
	if err := os.MkdirAll(gdir, 0o755); err != nil {
		return nil, err
	}
	mods, err := discoverV2Modules(sp.root, sp.defines)
	if err != nil {
		return nil, err
	}
	covSet, err := normalizeCovFiles(sp.covFiles, sp.defines)
	if err != nil {
		return nil, err
	}
	baseFlags := r.cflags(sp.tc.cc, sp.tc.copt, sp.opt)
	defs := append(append([]string(nil), sp.defines...),
		xsp(`BUILD_TAG="%s"`, sp.tag), xsp("CAVE_SIZE=0x%x", sp.cave), xsp("CAVE_SIZE_REL=0x%x", sp.caveRel), xsp("BOOT_VA=0x%x", sp.bootVA()),
	)
	var cmds [][]string
	var objs []string
	var hasBoot, hasCovPC bool
	var modPatches []BytePatch
	for _, m := range mods {
		modPatches = append(modPatches, m.Hooks...)
		for _, f := range m.Files {
			hasBoot, hasCovPC = hasBoot || f.Boot, hasCovPC || f.Rel == "src/dev/cov_pc.c"
			o := filepath.ToSlash(fp(gdir, f.ObjName))
			objs = append(objs, o)
			cf := v2CFlags(baseFlags, f.IntOnly)
			if covSet[f.Rel] && f.Rel != "src/dev/cov_pc.c" {
				cf = append(cf, covBranchFlags...)
			}
			cmd := append(append([]string{sp.tc.cc}, cf...), dashD(defs)...)
			if f.Boot {
				cmd = append(cmd, "-DBOOT_SEC=1")
			}
			cmds = append(cmds, append(cmd, "-I", sp.root+"/src", "-I", sp.root+"/"+m.Dir, "-I", filepath.ToSlash(gdir), "-MD", "-MF", o+".d", "-c", sp.root+"/"+f.Rel, "-o", o))
		}
	}
	if len(covSet) > 0 && !hasCovPC && fileExists(fp(sp.root, "src", "dev", "cov_pc.c")) {
		co := filepath.ToSlash(fp(gdir, "cov_pc.o"))
		objs = append(objs, co)
		cmd := append(append([]string{sp.tc.cc}, v2CFlags(baseFlags, true)...), dashD(defs)...)
		cmds = append(cmds, append(cmd, "-DDEV_COV_BRANCH", "-I", sp.root+"/src", "-I", sp.root+"/src/dev", "-c", sp.root+"/src/dev/cov_pc.c", "-o", co))
	}
	if len(objs) == 0 {
		return nil, ef("v2 build: no C sources discovered")
	}
	if err := runToolsParallel(ctx, cmds); err != nil {
		return nil, err
	}
	ldPath, elfPath, binPath := filepath.ToSlash(fp(gdir, "cave.ld")), filepath.ToSlash(fp(gdir, "occ.elf")), filepath.ToSlash(fp(gdir, "occ.bin"))
	if err := os.WriteFile(ldPath, []byte(v2LinkScript(sp.bootVA(), org, hasBoot)), 0o644); err != nil {
		return nil, err
	}
	roots := []string{"h7_entry", "h7_xbe_entry", "h7_kthunk"}
	if hasBoot {
		roots = append(roots, "boot_main")
	}
	allPatches := append(append([]BytePatch(nil), r.Image.Patches...), modPatches...)
	for _, p := range allPatches {
		if p.Sym != "" && (p.Cond == "" || slices.Contains(sp.defines, strings.TrimPrefix(p.Cond, "!")) != (p.Cond[0] == '!')) && !slices.Contains(roots, p.Sym) {
			roots = append(roots, p.Sym)
		}
	}
	ldCmd := []string{sp.tc.prog("ld"), "-m", "elf_i386", "-T", ldPath, "--gc-sections", "-o", elfPath}
	for _, sym := range roots {
		ldCmd = append(ldCmd, "-u", sym)
	}
	if _, err := runTool(ctx, "", append(ldCmd, objs...)...); err != nil {
		return nil, err
	}
	if _, err := runTool(ctx, "", sp.tc.prog("objcopy"), "-O", "binary", "-R", ".boot", "-R", ".bss", "--set-section-flags", ".all=alloc,load,contents", elfPath, binPath); err != nil {
		return nil, err
	}
	var bootBin []byte
	if hasBoot {
		bp := filepath.ToSlash(fp(gdir, "boot.bin"))
		if _, err := runTool(ctx, "", sp.tc.prog("objcopy"), "-O", "binary", "-j", ".boot", elfPath, bp); err != nil {
			return nil, err
		}
		if bootBin, err = os.ReadFile(bp); err != nil {
			return nil, err
		}
	}
	caveBytes, err := os.ReadFile(binPath)
	if err != nil {
		return nil, err
	}
	nmOut, err := runTool(ctx, "", sp.tc.prog("nm"), "-n", elfPath)
	if err != nil {
		return nil, err
	}
	syms := map[string]int64{}
	var mapBuf, symsBuf bytes.Buffer
	mapBuf.WriteString("- HaloCeHD-v2 ELF Map ---\n\n-- Symbols ---\n\n---- No Section ----\n\nValue     Name\n")
	for _, a := range parseNm(nmOut) {
		syms[a.name] = int64(a.addr)
		xfp(&mapBuf, "%08X  %s\n", a.addr, a.name)
		xfp(&symsBuf, "OCC_%s equ 0x%08x\n", a.name, a.addr)
	}
	if syms["h7_entry"] != org {
		return nil, ef("v2 link: h7_entry at 0x%x != 0x%x", syms["h7_entry"], org)
	}
	mem, err := occMemSize(nmOut, org, int64(len(caveBytes)))
	if err != nil {
		return nil, err
	}
	vs, used := sp.caveRS(), max(int64(len(caveBytes)), mem)
	if used > vs {
		return nil, &caveOverflow{sp.fl.Name, used, vs}
	}
	raw := min(vs, max(0x1000, alignUp(int64(len(bytes.TrimRight(caveBytes, "\x00"))), 0x1000)))
	x, info, err := addSectionRS(stock, ".cave", vs, raw, 7)
	if err != nil {
		return nil, err
	}
	im := &r.Image
	if info.va != im.Org {
		return nil, ef("cave VA 0x%x != ORG 0x%x", info.va, im.Org)
	}
	x[im.InitFlagsOff] &^= byte(im.InitFlagsClear)
	hook := int(im.TextRaw + im.HookVA - im.TextVA)
	if hook < 0 || hook+5 > len(x) || !bytes.Equal(x[hook:hook+5], im.HookOrig) {
		return nil, ef("stock bytes at hook 0x%x mismatch", im.HookVA)
	}
	copy(x[hook+1:], le32(uint32(int32(im.Org-(im.HookVA+5)))))
	if im.SavesDefine != "" && slices.Contains(sp.defines, im.SavesDefine) {
		at := int(im.TextRaw + im.SavesVA - im.TextVA)
		if at < 0 || at > len(x) || !bytes.HasPrefix(x[at:], im.SavesOrig) {
			return nil, ef("saves_va 0x%x mismatch", im.SavesVA)
		}
		copy(x[at:], im.SavesNew)
		if err := patchCertTitle(x); err != nil {
			return nil, err
		}
	}
	imEff := *im
	imEff.Patches = allPatches
	if err := applyBytePatchesFor(x, &imEff, sp.defines, syms); err != nil {
		return nil, err
	}
	copy(x[info.raw:info.raw+info.rs], caveBytes)
	if err := extendKernelThunks(x, info, syms); err != nil {
		return nil, err
	}
	var boot secInfo
	if hasBoot && len(bootBin) > 0 {
		if x, boot, err = addSection(x, "H7BOOT", int64(len(bootBin)), 5); err != nil {
			return nil, err
		}
		copy(x[boot.raw:], bootBin)
	}
	if sp.kern != nil {
		kb, _, err := sp.kern.findBytes()
		if err != nil {
			return nil, err
		}
		if x, _, err = addKernel(x, kb); err != nil {
			return nil, err
		}
	}
	elfBytes, err := os.ReadFile(elfPath)
	if err != nil {
		return nil, err
	}
	return &artifacts{
		x, mapBuf.Bytes(), symsBuf.Bytes(), []byte(nmOut), elfBytes, cDeps(sp.root, gdir),
		used, int64(len(caveBytes)), info.va + info.vs, info.vs, info.va, info.raw, boot.vs,
	}, nil
}

func resolve(a *buildArgs, r *Recipe, root, flavour, tag string) (*spec, error) {
	tc := newToolchain(r, os.LookupEnv)
	fl, on, err := r.resolveFlavour(flavour, a.playtest && !a.all, a.dev && !a.all)
	if err != nil {
		return nil, err
	}
	opt := a.opt
	if !a.optSet {
		opt = strings.TrimPrefix(tc.copt, "-")
	}
	if !slices.Contains(r.OptLevels, opt) {
		return nil, ef("unsupported --opt %s", opt)
	}
	if err := r.checkTag(tag, fl); err != nil {
		return nil, err
	}
	if (a.dbg != "" || a.covBranch || a.covFiles != "") && fl.Name != "dev" {
		return nil, ef("--dbg/--cov-branch are dev-only")
	}
	dbg, err := parseDbgProbes(a.dbg)
	if err != nil {
		return nil, err
	}
	var covFiles []string
	if a.covBranch || a.covFiles != "" {
		for _, f := range strings.Split(a.covFiles, ",") {
			if f = strings.TrimSpace(filepath.ToSlash(f)); f != "" {
				covFiles = append(covFiles, f)
			}
		}
		if len(covFiles) == 0 {
			return nil, ef("--cov-branch requires --cov-files")
		}
	}
	sp := &spec{r, tc, root, tag, opt, fl, on, append(r.cDefines(fl), dbg...), covFiles, r.caveSize(fl, opt), r.caveSize(&r.Flavours[0], opt), nil}
	if len(covFiles) > 0 {
		sp.defines = append(sp.defines, "DEV_COV_BRANCH")
	}
	if !a.noKernel {
		if sp.kern, err = loadKernelPin(root); err != nil {
			return nil, err
		}
		if sp.kern != nil {
			sp.kern = sp.kern.forFlavour(fl.Name)
			sp.defines = append(sp.defines, sp.kern.defines()...)
		}
	}
	return sp, nil
}

func resolveFlavours(r *Recipe, a *buildArgs, root, baseTag string, tc *toolchain) ([]*spec, error) {
	specs := make([]*spec, len(r.Flavours))
	for i, f := range r.Flavours {
		b := *a
		b.flavour = f.Name
		sp, err := resolve(&b, r, root, f.Name, r.flavourTag(baseTag, &f))
		if err != nil {
			return nil, ef("%s: %w", f.Name, err)
		}
		if tc != nil {
			sp.tc = tc
		}
		specs[i] = sp
	}
	return specs, nil
}

func (sp *spec) buildOne(ctx context.Context, a *buildArgs, w io.Writer) error {
	commit, _ := gitLine(ctx, sp.root, "rev-parse", "HEAD")
	st, err := gitIn(ctx, sp.root, "status", "--porcelain", "--", "src", "tools", "docs")
	dirty := commit == "" || (err == nil && trimS(st) != "")
	if dirty && !a.dirty {
		return refused{ef("working tree dirty (commit or pass --dirty)")}
	}
	if err := os.MkdirAll(sp.root+"/builds", 0o755); err != nil {
		return err
	}
	out := absSlash(cmp.Or(a.out, sp.root+"/builds/"+sp.tag+".xbe"))
	stem := strings.TrimSuffix(out, filepath.Ext(out))
	finals := []string{stem + ".map", stem + ".syms", stem + ".nm", stem + ".json", out}
	if len(sp.covFiles) > 0 {
		finals = append(finals, stem+".elf")
	}
	if !a.force {
		for _, f := range finals {
			if fileExists(f) {
				return refused{ef("refusing to overwrite %s (--force)", f)}
			}
		}
	}
	stock, err := os.ReadFile(stockXBEPath(sp.root))
	if err != nil {
		return err
	}
	if baseSHA := sha256hex(stock); baseSHA != sp.r.Image.StockSHA {
		return ef("base xbe sha256 %s != stock NTSC 1.0", baseSHA)
	}
	arts, err := sp.compile(ctx, stock)
	if err != nil {
		return err
	}
	outSHA := sha256hex(arts.Xbe)
	gccV, _ := sp.tc.firstLine(ctx, "cc", "--version")
	ldV, _ := sp.tc.firstLine(ctx, "ld", "--version")
	manifest, _ := json.MarshalIndent(map[string]any{
		"tag": sp.tag, "commit": commit, "dirty": dirty,
		"flags":       map[string]any{"flavour": sp.fl.Name, "dev": sp.fl.Name == "dev", "playtest": sp.on["playtest"], "opt": sp.opt, "out": out},
		"toolchain":   map[string]string{"gcc": gccV, "ld": ldV},
		"base_sha256": sp.r.Image.StockSHA, "xbe_sha256": outSHA,
		"cave_used": arts.CaveUsed, "cave_size": arts.CaveRS, "occ_size": arts.OccSize, "image_end": arts.ImageEnd,
		"built_utc": time.Now().UTC().Format("2006-01-02T15:04:05Z"),
	}, "", "  ")
	blobs := [][]byte{arts.Map, arts.Syms, arts.Nm, append(manifest, '\n'), arts.Xbe}
	if len(sp.covFiles) > 0 {
		blobs = append(blobs, arts.Elf)
	}
	for i, f := range finals {
		if blobs[i] == nil {
			continue
		}
		tmp := xsp("%s.%d.part", f, os.Getpid())
		if err := os.WriteFile(tmp, blobs[i], 0o644); err != nil {
			return err
		}
		_ = os.Remove(f)
		if err := os.Rename(tmp, f); err != nil {
			_ = os.Remove(tmp)
			return err
		}
	}
	xfp(w, "-%s %s  sha256 %s  cave 0x%x/0x%x (%.1f%%)\n",
		sp.opt, out, outSHA, arts.CaveUsed, arts.CaveRS, 100*float64(arts.CaveUsed)/float64(arts.CaveRS))
	return nil
}

func init() {
	register(&Cmd{
		Name:  "build",
		Short: "build pure-C v2 XBE image(s) from src/*/module.tsv + src/recipe",
		Usage: "h7 build [TAG] [--flavour F | --playtest | --dev | --all] [--opt O2|Os|O3] [--cov-branch --cov-files f.c] [--dirty] [--force]",
		Help:  "Compiles modular C sources in parallel, links with --gc-sections, and packs .cave + H7BOOT + split H7KRNL.",
		Setup: func(fs *flag.FlagSet) func(*Ctx, []string) int {
			var a buildArgs
			fs.IntVar(&a.timeout, "timeout", 300, "timeout seconds")
			fs.StringVar(&a.flavour, "flavour", "", "release, playtest, or dev")
			fs.BoolVar(&a.playtest, "playtest", false, "alias for --flavour playtest")
			fs.BoolVar(&a.dev, "dev", false, "alias for --flavour dev")
			fs.BoolVar(&a.all, "all", false, "build all three flavours in parallel")
			fs.StringVar(&a.dbg, "dbg", "", "dev Tier-2 probes")
			fs.BoolVar(&a.covBranch, "cov-branch", false, "dev only: -fsanitize-coverage=trace-pc")
			fs.StringVar(&a.covFiles, "cov-files", "", "dev only: comma-separated .c files")
			fs.BoolVar(&a.noKernel, "no-kernel", false, "omit H7KRNL")
			fs.Func("opt", "O2|Os|O3", func(s string) error { a.opt, a.optSet = s, true; return nil })
			fs.StringVar(&a.root, "root", "", "checkout root")
			fs.StringVar(&a.recipeDir, "recipe", "", "recipe directory")
			fs.StringVar(&a.out, "out", "", "output .xbe path")
			fs.BoolVar(&a.dirty, "dirty", false, "allow dirty tree")
			fs.BoolVar(&a.force, "force", false, "overwrite existing outputs")
			fs.BoolVar(&a.noCache, "no-cache", false, "compatibility no-op")
			fs.StringVar(&a.tag, "tag", "", "build tag")
			return func(c *Ctx, pos []string) int {
				if len(pos) > 1 || (len(pos) == 1 && a.tag != "") {
					return exitf(c.Err, ExitRefused, "h7 build: expected at most one tag")
				}
				if len(pos) == 1 {
					a.tag = pos[0]
				}
				if a.tag == "" {
					if !a.all {
						return exitf(c.Err, ExitRefused, "h7 build: tag required")
					}
					if sha, ok := gitLine(context.Background(), cmp.Or(a.root, "."), "rev-parse", "--short=8", "HEAD"); ok && sha != "" {
						a.tag = "m" + sha
					} else {
						a.tag = "build"
					}
				}
				if a.all && (a.flavour != "" || a.playtest || a.dev || a.out != "") {
					return exitf(c.Err, ExitRefused, "h7 build: --all conflicts with flavour/out flags")
				}
				return runBuild(c, &a)
			}
		},
	})
}

func runBuild(c *Ctx, a *buildArgs) int {
	root := absSlash(cmp.Or(a.root, "."))
	r, err := LoadRecipe(cmp.Or(a.recipeDir, fp(root, "src", "recipe")))
	if err != nil {
		return exitf(c.Err, ExitRefused, "h7 build: %v", err)
	}
	var specs []*spec
	if a.all {
		if specs, err = resolveFlavours(r, a, root, a.tag, nil); err != nil {
			return exitf(c.Err, ExitRefused, "h7 build: %v", err)
		}
	} else {
		sp, err := resolve(a, r, root, a.flavour, a.tag)
		if err != nil {
			return exitf(c.Err, ExitRefused, "h7 build: %v", err)
		}
		specs = []*spec{sp}
	}
	pctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	if a.timeout > 0 {
		var cancel context.CancelFunc
		pctx, cancel = context.WithTimeout(pctx, time.Duration(a.timeout)*time.Second)
		defer cancel()
	}
	ctx, cancel := context.WithCancel(pctx)
	defer cancel()
	outs, errs := make([]bytes.Buffer, len(specs)), make([]error, len(specs))
	var wg sync.WaitGroup
	for i, sp := range specs {
		wg.Add(1)
		go func(i int, sp *spec) {
			defer wg.Done()
			if errs[i] = sp.buildOne(ctx, a, &outs[i]); errs[i] != nil {
				cancel()
			}
		}(i, sp)
	}
	wg.Wait()
	code := ExitPass
	for i, sp := range specs {
		if len(specs) > 1 {
			xfp(c.Out, "== %s\n", sp.fl.Name)
		}
		_, _ = io.Copy(c.Out, &outs[i])
		if errs[i] != nil && (!errors.Is(errs[i], context.Canceled) || pctx.Err() != nil) {
			xfp(c.Err, "h7 build: %s: %v\n", sp.fl.Name, errs[i])
			var rf refused
			if errors.As(errs[i], &rf) {
				code = max(code, ExitRefused)
			} else if code == ExitPass {
				code = ExitFail
			}
		}
	}
	return code
}
