package main

import (
	"bytes"
	"context"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// build_v2.go: HaloCeHD-v2 pure-C modular cave compiler & linker.
//
// Zero NASM, zero unity-build root:
//   1. Auto-discovers modules via src/<mod>/module.tsv (core first, then alphabetical).
//   2. Compiles every active .c file to its own .o in parallel with -ffunction-sections -fdata-sections.
//   3. Applies -mgeneral-regs-only -mno-sse -mno-mmx per-TU only where module.tsv marks int_only=1.
//   4. Merges each active module's optional src/<mod>/hooks.tsv into the build-time XBE patch list.
//   5. Links directly via `ld -m elf_i386 -T cave.ld --gc-sections` at VA = im.Org (0x3B5000),
//      placing h7_entry at byte 0 and automatically garbage-collecting all unreferenced code/data.

type v2File struct {
	Rel     string // relative to repo root, forward slashes (e.g. src/core/entry.c)
	IntOnly bool
	Boot    bool
	ObjName string
}

type v2Module struct {
	Name    string
	Dir     string // relative to repo root (src/<name>)
	When    string // all | PLAYTEST | TELEM | BOOT
	IntOnly bool
	Files   []v2File
	Hooks   []BytePatch
}

func isV2Tree(root string) bool {
	return fileExists(fp(root, "src", "core", "module.tsv"))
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
	// Always place core first so its entry section and base symbols come first in link order.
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
		m := v2Module{Name: name, Dir: "src/" + name, When: "all"}
		skip := map[string]bool{}
		fileInt := map[string]bool{}
		for ln, line := range strings.Split(strings.ReplaceAll(string(raw), "\r\n", "\n"), "\n") {
			line = strings.TrimSpace(line)
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			f := strings.Split(line, "\t")
			if len(f) < 2 {
				return nil, ef("src/%s/module.tsv:%d: expected tab-separated key/value", name, ln+1)
			}
			k, v := strings.TrimSpace(f[0]), strings.TrimSpace(f[1])
			switch k {
			case "when":
				m.When = v
			case "int_only":
				m.IntOnly = v == "1" || strings.EqualFold(v, "true")
			case "skip":
				skip[filepath.ToSlash(v)] = true
			case "file":
				if len(f) >= 3 {
					opt := strings.TrimSpace(f[2])
					if opt == "int_only=1" {
						fileInt[filepath.ToSlash(v)] = true
					} else if opt == "int_only=0" {
						fileInt[filepath.ToSlash(v)] = false
					}
				}
			default:
				return nil, ef("src/%s/module.tsv:%d: unknown key %q", name, ln+1, k)
			}
		}

		isBoot := m.When == "BOOT"
		if !isBoot && m.When != "all" && !slices.Contains(defines, m.When) {
			continue
		}

		// Collect all .c files under src/<name>/ recursively.
		var rels []string
		err = filepath.WalkDir(modDir, func(p string, d fs.DirEntry, werr error) error {
			if werr != nil || d.IsDir() {
				return werr
			}
			if !strings.HasSuffix(strings.ToLower(d.Name()), ".c") {
				return nil
			}
			rel, err := filepath.Rel(modDir, p)
			if err != nil {
				return err
			}
			rel = filepath.ToSlash(rel)
			if skip[rel] {
				return nil
			}
			rels = append(rels, rel)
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
			m.Files = append(m.Files, v2File{
				Rel:     "src/" + name + "/" + rel,
				IntOnly: ioFlag,
				Boot:    isBoot,
				ObjName: obj,
			})
		}

		// Load optional per-module hooks.tsv.
		hooksPath := fp(modDir, "hooks.tsv")
		if fileExists(hooksPath) {
			hb, err := os.ReadFile(hooksPath)
			if err != nil {
				return nil, err
			}
			t, err := parseTSV("src/"+name+"/hooks.tsv", string(hb), []string{"key", "value"})
			if err != nil {
				return nil, err
			}
			for _, row := range t.rows {
				k, v := row[0], row[1]
				if k == "patch" || strings.HasPrefix(k, "patch@") ||
					k == "rel32" || strings.HasPrefix(k, "rel32@") ||
					k == "d32" || strings.HasPrefix(k, "d32@") ||
					k == "abs32" || strings.HasPrefix(k, "abs32@") {
					p, err := parsePatch(v, k)
					if err != nil {
						return nil, ef("src/%s/hooks.tsv: %w", name, err)
					}
					m.Hooks = append(m.Hooks, p)
				} else {
					return nil, ef("src/%s/hooks.tsv: unsupported row kind %q", name, k)
				}
			}
		}

		mods = append(mods, m)
	}
	return mods, nil
}

func v2CFlags(base []string, intOnly bool) []string {
	out := make([]string, 0, len(base)+6)
	for _, f := range base {
		if intOnly && (f == "-msse" || f == "-mfpmath=sse") {
			continue
		}
		out = append(out, f)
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

func (sp *spec) assembleCaveV2(ctx context.Context, tp string) (*caveOut, error) {
	r := sp.r
	org := r.Image.Org
	gdir := fp(tp, "gen")
	if err := os.MkdirAll(gdir, 0o755); err != nil {
		return nil, err
	}
	mods, err := discoverV2Modules(sp.root, sp.defines)
	if err != nil {
		return nil, err
	}

	baseFlags := r.cflags(sp.tc.cc, sp.tc.copt, nil, sp.opt)
	defs := append([]string(nil), sp.defines...)
	defs = append(defs,
		xsp(`BUILD_TAG="%s"`, sp.tag),
		xsp("CAVE_SIZE=0x%x", sp.cave),
		xsp("CAVE_SIZE_REL=0x%x", sp.caveRel),
	)
	if bva := sp.bootVA(); bva != 0 {
		defs = append(defs, xsp("BOOT_VA=0x%x", bva))
	}

	var cmds [][]string
	var objs []string
	var hasBoot bool
	var modPatches []BytePatch
	for _, m := range mods {
		modPatches = append(modPatches, m.Hooks...)
		for _, f := range m.Files {
			if f.Boot {
				hasBoot = true
			}
			o := genPath(gdir, f.ObjName)
			objs = append(objs, o)
			cf := v2CFlags(baseFlags, f.IntOnly)
			cmd := append([]string{sp.tc.cc}, cf...)
			cmd = append(cmd, dashD(defs)...)
			if f.Boot {
				cmd = append(cmd, "-DBOOT_SEC=1")
			}
			cmd = append(cmd,
				"-I", sp.root+"/src",
				"-I", sp.root+"/"+m.Dir,
				"-I", gdir,
				"-MD", "-MF", o+".d",
				"-c", sp.root+"/"+f.Rel,
				"-o", o,
			)
			cmds = append(cmds, cmd)
		}
	}
	if len(objs) == 0 {
		return nil, ef("v2 build: no C sources discovered under src/*/module.tsv")
	}

	// Compile all module translation units in parallel.
	if err := runToolsParallel(ctx, cmds); err != nil {
		return nil, err
	}

	ldPath := genPath(gdir, "cave.ld")
	if err := os.WriteFile(ldPath, []byte(v2LinkScript(sp.bootVA(), org, hasBoot)), 0o644); err != nil {
		return nil, err
	}

	// Link roots: entry, XBE thunk trampoline, kernel thunk table, boot entry, plus every active hooks.tsv symbol.
	roots := []string{"h7_entry", "h7_xbe_entry", "h7_kthunk"}
	if hasBoot {
		roots = append(roots, "boot_main")
	}
	allPatches := append(append([]BytePatch(nil), r.Image.Patches...), modPatches...)
	for _, p := range allPatches {
		if p.Sym == "" {
			continue
		}
		if c := p.Cond; c != "" && slices.Contains(sp.defines, strings.TrimPrefix(c, "!")) == (c[0] == '!') {
			continue
		}
		if !slices.Contains(roots, p.Sym) {
			roots = append(roots, p.Sym)
		}
	}

	elf := genPath(gdir, "occ.elf") // keep filename so downstream ISA/codemap consumers find it seamlessly
	binf := genPath(gdir, "occ.bin")
	ldCmd := []string{sp.tc.prog("ld"), "-m", "elf_i386", "-T", ldPath, "--gc-sections", "-o", elf}
	for _, sym := range roots {
		ldCmd = append(ldCmd, "-u", sym)
	}
	ldCmd = append(ldCmd, objs...)
	if _, err := runTool(ctx, "", ldCmd...); err != nil {
		return nil, err
	}

	if _, err := runTool(ctx, "", sp.tc.prog("objcopy"), "-O", "binary", "-R", ".boot", "-R", ".bss", "--set-section-flags", ".all=alloc,load,contents", elf, binf); err != nil {
		return nil, err
	}
	if hasBoot {
		if _, err := runTool(ctx, "", sp.tc.prog("objcopy"), "-O", "binary", "-j", ".boot", elf, genPath(gdir, "boot.bin")); err != nil {
			return nil, err
		}
	}

	caveBytes, err := os.ReadFile(binf)
	if err != nil {
		return nil, err
	}
	nmOut, err := runTool(ctx, "", sp.tc.prog("nm"), "-n", elf)
	if err != nil {
		return nil, err
	}

	// Build nasmMap & NASM-compatible map text from ELF symbols so xbx & build_xbe work seamlessly.
	nmMap := nasmMap{Equ: map[string]int64{}}
	var mapBuf, symsBuf bytes.Buffer
	mapBuf.WriteString("- HaloCeHD-v2 ELF Map ---\n\n-- Symbols ---\n\n---- No Section ----\n\nValue     Name\n")
	for _, a := range mapParseNm(nmOut) {
		va := int64(a.addr)
		nmMap.Equ[a.name] = va
		nmMap.Labels = append(nmMap.Labels, fSym{Name: a.name, VA: va})
		xfp(&mapBuf, "%08X  %s\n", uint32(va), a.name)
		xfp(&symsBuf, "OCC_%s equ 0x%08x\n", a.name, uint32(va))
	}
	entryVA, ok := nmMap.sym("h7_entry")
	if !ok || entryVA != org {
		return nil, ef("v2 link: h7_entry at 0x%x (want cave ORG 0x%x)", entryVA, org)
	}

	mem, err := occMemSize(nmOut, org, int64(len(caveBytes)))
	if err != nil {
		return nil, err
	}
	if err := os.WriteFile(genPath(gdir, "occ_syms.inc"), symsBuf.Bytes(), 0o644); err != nil {
		return nil, err
	}
	raw := caveRawSize(caveBytes, sp.caveRS())
	used := max(int64(len(caveBytes)), mem)
	return &caveOut{
		Cave:       caveBytes,
		Map:        mapBuf.String(),
		Nasm:       nmMap,
		AsmUsed:    0,
		Raw:        raw,
		Used:       used,
		ModPatches: modPatches,
	}, nil
}

func runToolsParallel(ctx context.Context, cmds [][]string) error {
	if len(cmds) == 0 {
		return nil
	}
	type res struct{ err error }
	ch := make(chan res, len(cmds))
	sem := make(chan struct{}, 8)
	for _, cmd := range cmds {
		cmd := cmd
		go func() {
			sem <- struct{}{}
			defer func() { <-sem }()
			_, err := runTool(ctx, "", cmd...)
			ch <- res{err}
		}()
	}
	var first error
	for range cmds {
		if r := <-ch; r.err != nil && first == nil {
			first = r.err
		}
	}
	return first
}
