package main

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
)

// kernelConfig is what `oxosbuild kernel` needs: the OXOS source tree (kernel/, shared/, sdk/, third_party/), the build folder and the switches of the
// build (kernel/Makefile: make bios_256k MCPX16=1 SELFTEST=0, without make). Every command runs in <Src>/kernel, as make's did, and takes its paths
// relative to it, so the objects (and the link's build hash) do not depend on where the tree is.
type kernelConfig struct {
	Src, Out string
	Version  string // "0.6.9" as make release VERSION=; empty: a DEV build
	LLVM     string // folder of clang, lld-link, llvm-nm, llvm-objcopy; empty: the PATH
	Probe1   string // H720_PROBE1 (0 or 1)
	Level2   string // H720_START_LEVEL2 (0 or 1)
	Watchdog string // H720_WATCHDOG (0 or 1; default 0 for release, 1 for dev/playtest)
	KProf    string // H720_KPROF (0 or 1; default 0 for release/playtest, 1 for dev)
	Bespoke  string // H720_BESPOKE (0 or 1; empty defaults to Probe1)
	Stamp    string // "Dec 13 2026 12:00:00": overrides XK_BUILD_DATE and XK_BUILD_TIME (core/system_time.h); empty: the fixed pair in the source, so the same tree and flags always give the same bytes
	Jobs     int
}

type kernelBuild struct {
	kernelConfig
	kdir string
}

func (b *kernelBuild) tool(name string) string {
	if b.LLVM == "" {
		return name
	}
	return filepath.ToSlash(filepath.Join(b.LLVM, name))
}

func (b *kernelBuild) rel(p string) string {
	abs, _ := filepath.Abs(p)
	r, err := filepath.Rel(b.kdir, abs)
	if err != nil {
		return filepath.ToSlash(abs)
	}
	return filepath.ToSlash(r)
}

func (b *kernelBuild) glob(pattern string) []string {
	m, _ := filepath.Glob(filepath.Join(b.kdir, pattern))
	r := make([]string, len(m))
	for i, f := range m {
		r[i] = b.rel(f)
	}
	slices.Sort(r)
	return r
}

// versionHeader is the generated kernel/Makefile XK_VERSION_HEADER.
func versionHeader(version string) (header, imageVersion string) {
	text, number, release := "DEV", "DEV", "0"
	imageVersion = "DEV"
	if version != "" {
		text, number, release, imageVersion = "v"+version, version, "1", version
	}
	return fmt.Sprintf("#define XK_VERSION_TEXT \"%s\"\n#define XK_VERSION_NUMBER \"%s\"\n#define XK_RELEASE_VERSION %s\n", text, number, release), imageVersion
}

// buildKernel compiles the kernel and its modules, links and strips them, links the modules against the kernel and writes the flat kernel:
// <Out>/oxoskrnl.exe, kernel_modules.exe, oxoskrnl.flat.exe (plus maps, the .def and the debug links). The boot parts (2BL, xcodes) and the BIOS image
// are not built here.
func buildKernel(cfg kernelConfig) error {
	b := &kernelBuild{kernelConfig: cfg}
	src, err := filepath.Abs(cfg.Src)
	if err != nil {
		return err
	}
	out, err := filepath.Abs(cfg.Out)
	if err != nil {
		return err
	}
	b.Src, b.Out, b.kdir = src, out, filepath.Join(src, "kernel")
	def0 := func(s *string) {
		if *s == "" {
			*s = "0"
		}
	}
	def0(&b.Probe1)
	def0(&b.Level2)
	def0(&b.Watchdog)
	def0(&b.KProf)
	if b.Bespoke == "" {
		b.Bespoke = b.Probe1
	}
	if b.Watchdog != "0" && b.Watchdog != "1" {
		return fmt.Errorf("-watchdog wants 0 or 1, got %q", b.Watchdog)
	}
	if b.KProf != "0" && b.KProf != "1" {
		return fmt.Errorf("-kprof wants 0 or 1, got %q", b.KProf)
	}
	if b.Bespoke != "0" && b.Bespoke != "1" {
		return fmt.Errorf("-bespoke wants 0 or 1, got %q", b.Bespoke)
	}
	if b.Jobs <= 0 {
		b.Jobs = 8
	}
	if err := os.MkdirAll(filepath.Join(out, "generated"), 0o755); err != nil {
		return err
	}
	B, ROOT := b.rel(out), ".."
	CC, LD, OBJCOPY, NM := b.tool("clang.exe"), b.tool("lld-link.exe"), b.tool("llvm-objcopy.exe"), b.tool("llvm-nm.exe")

	hdr, _ := versionHeader(b.Version)
	if err := os.WriteFile(filepath.Join(out, "generated", "xk_version.h"), []byte(hdr), 0o644); err != nil {
		return err
	}

	// Pentium III Coppermine integer-only Ring-0 target (lazy CR0.TS FPU/SSE switching forbids XMM/MMX/x87 in kernel).
	// Release (-watchdog 0) frees %ebp via -fomit-frame-pointer; dev/playtest (-watchdog 1) keeps frame pointers for crash stack walks.
	target := []string{"--target=i386-pc-win32", "-march=pentium3", "-mno-sse", "-mno-mmx", "-mno-80387"}
	fpFlag := "-fno-omit-frame-pointer"
	if b.Watchdog == "0" {
		fpFlag = "-fomit-frame-pointer"
	}
	common := []string{"-ffreestanding", "-fno-builtin", "-fno-stack-protector", fpFlag, "-nostdlib", "-Oz",
		"-ffunction-sections", "-fdata-sections",
		"-g", "-gdwarf-4", "-mllvm", "-dwarf-linkage-names=Abstract", "-mllvm", "-enable-shrink-wrap=false",
		"-fdebug-prefix-map=" + filepath.ToSlash(src) + "=/oxos",
		"-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Isrc", "-DOXOS_KERNEL", "-DH720_WATCHDOG=" + b.Watchdog, "-DH720_KPROF=" + b.KProf, "-DH720_BESPOKE=" + b.Bespoke}
	cflagsC := slices.Concat(target, []string{"-std=c11",
		"-DXK_BOOT_SELFTEST=0", "-DXK_RETAIL_MEDIA_POLICY=0", "-DXK_TRACE_IMPORTS=0", "-DXK_DEBUG_SERIAL=0", "-DXK_STATEDUMP=0", "-DXK_REBOOT_TEST=0",
		"-DXK_GDB=0", "-DXK_GDB_WAIT=0", "-I" + B + "/generated", "-I" + ROOT + "/shared",
		"-DXK_NETBOOT_IP=192,168,1,222", "-DH720_PROBE1=" + b.Probe1, "-DH720_START_LEVEL2=" + b.Level2}, common)
	if b.Stamp != "" {
		if len(b.Stamp) != 20 {
			return fmt.Errorf("-stamp wants \"Mon DD YYYY HH:MM:SS\" (DD space padded), got %q", b.Stamp)
		}
		cflagsC = append(cflagsC, `-DXK_BUILD_DATE="`+b.Stamp[:11]+`"`, `-DXK_BUILD_TIME="`+b.Stamp[12:]+`"`)
	}
	asflags := append(slices.Clone(target), "-Isrc", "-DH720_KPROF="+b.KProf)

	// Pure C11 kernel sources + minimal assembly stubs (zero C++).
	var csrcs []string
	for _, p := range []string{"src/*/*.c", "src/*/*/*.c"} {
		csrcs = append(csrcs, b.glob(p)...)
	}
	if len(b.glob("src/*/*.cpp")) > 0 || len(b.glob("src/*/*/*.cpp")) > 0 {
		return fmt.Errorf("oxosbuild: unexpected .cpp files found under kernel/src (kernel must be pure C11)")
	}
	var asm []string
	for _, f := range b.glob("src/*/*.S") {
		if f != "src/arch/trace.S" {
			asm = append(asm, f)
		}
	}
	objOf := func(f string) (string, error) {
		if strings.HasPrefix(f, "src/") {
			return B + "/" + strings.TrimSuffix(strings.TrimPrefix(f, "src/"), filepath.Ext(f)) + ".obj", nil
		}
		return "", fmt.Errorf("object of %s", f)
	}
	fast := []string{"src/crypto/crypto.c", "src/runtime/memory.c", "src/storage/virtual_disc.c"}

	type job struct {
		name string
		args []string
	}
	var jobs []job
	add := func(tool string, base []string, f string, dep bool, extra ...string) error {
		o, err := objOf(f)
		if err != nil {
			return err
		}
		if err := os.MkdirAll(filepath.Join(out, filepath.Dir(strings.TrimPrefix(o, B+"/"))), 0o755); err != nil {
			return err
		}
		a := append(slices.Clone(base), extra...)
		if dep {
			a = append(a, "-MMD", "-MP", "-MF", strings.TrimSuffix(o, ".obj")+".d")
		}
		jobs = append(jobs, job{tool, append(a, "-c", f, "-o", o)})
		return nil
	}
	for _, f := range csrcs {
		var ex []string
		if slices.Contains(fast, f) {
			ex = append(ex, "-O2")
		}
		if err := add(CC, cflagsC, f, true, ex...); err != nil {
			return err
		}
	}
	for _, f := range asm {
		if err := add(CC, asflags, f, false); err != nil {
			return err
		}
	}
	var wg sync.WaitGroup
	var mu sync.Mutex
	var firstErr error
	sem := make(chan struct{}, b.Jobs)
	for _, j := range jobs {
		wg.Add(1)
		sem <- struct{}{}
		go func(j job) {
			defer wg.Done()
			defer func() { <-sem }()
			if o, err := runIn(b.kdir, j.name, j.args...); err != nil {
				mu.Lock()
				if firstErr == nil {
					firstErr = err
				}
				mu.Unlock()
			} else if o != "" {
				mu.Lock()
				fmt.Print(o)
				mu.Unlock()
			}
		}(j)
	}
	wg.Wait()
	if firstErr != nil {
		return firstErr
	}
	fmt.Printf("compiled %d pure-C11 kernel sources, %d asm\n", len(csrcs), len(asm))

	var objs []string
	for _, f := range append(append([]string{}, csrcs...), asm...) {
		o, _ := objOf(f)
		objs = append(objs, o)
	}
	// Exports, link, strip.
	if err := genDefWithFlags(filepath.Join(b.kdir, "exports.txt"), filepath.Join(out, "oxoskrnl.def"), b.tool("llvm-nm.exe"), absAll(b.kdir, objs), b.Watchdog == "1", b.KProf == "1"); err != nil {
		return err
	}
	rsp := filepath.Join(out, "objs.rsp")
	ldArgs := []string{"/DRIVER", "/NODEFAULTLIB", "/ENTRY:KernelEntry", "/SUBSYSTEM:NATIVE", "/BASE:0x80010000", "/FIXED", "/ALIGN:0x20", "/FILEALIGN:0x20",
		"/MERGE:.rdata=.text", "/MERGE:.bss=.data", "/MERGE:.xkf_dr=.xkf_dvd", "/MERGE:.xkf_er=.xkf_exf", "/MERGE:.xkf_vr=.xkf_vdv", "/MERGE:.xkf_fr=.xkf_fat",
		"/SAFESEH:NO", "/SECTION:.xka,D", "/SECTION:.xkb,D", "/SECTION:.xkf_dvd,ER", "/SECTION:.xkf_exf,ER", "/SECTION:.xkf_vdv,ER", "/SECTION:.xkf_fat,ER",
		"/Brepro", "/MAP:" + B + "/oxoskrnl.map", "/DEBUG:DWARF", "/OPT:REF", "/OPT:ICF", "/DEF:" + B + "/oxoskrnl.def", "/OUT:" + B + "/oxoskrnl.dbg.exe"}
	link := func(list []string) error {
		if err := os.WriteFile(rsp, []byte(strings.Join(list, "\n")), 0o644); err != nil {
			return err
		}
		if _, err := runIn(b.kdir, LD, append(slices.Clone(ldArgs), "@"+b.rel(rsp))...); err != nil {
			return err
		}
		_, err := runIn(b.kdir, OBJCOPY, "--strip-all", B+"/oxoskrnl.dbg.exe", B+"/oxoskrnl.exe")
		return err
	}
	if err := link(objs); err != nil {
		return err
	}
	var xkbPad, dvdPad, exfPad, vdvPad, fatPad uint32
	hasPadObj := false
	for pass := 0; pass < 3; pass++ {
		dx, dd, de, dv, df, ok, err := xkfPadDeltas(filepath.Join(out, "oxoskrnl.exe"))
		if err != nil {
			return err
		}
		if !ok || (dx == 0 && dd == 0 && de == 0 && dv == 0 && df == 0) {
			break
		}
		xkbPad = (xkbPad + dx) & 0xFFF
		dvdPad = (dvdPad + dd) & 0xFFF
		exfPad = (exfPad + de) & 0xFFF
		vdvPad = (vdvPad + dv) & 0xFFF
		fatPad = (fatPad + df) & 0xFFF
		padSrc := formatXkfPadAsm(xkbPad, dvdPad, exfPad, vdvPad, fatPad)
		padS, padO := B+"/xkf_pad.S", B+"/xkf_pad.obj"
		if err := os.WriteFile(filepath.Join(out, "xkf_pad.S"), []byte(padSrc), 0o644); err != nil {
			return err
		}
		if _, err := runIn(b.kdir, CC, append(slices.Clone(asflags), "-c", padS, "-o", padO)...); err != nil {
			return err
		}
		if !hasPadObj {
			objs = append(objs, padO)
			hasPadObj = true
		}
		if err := link(objs); err != nil {
			return err
		}
	}
	// The checks on the link: a fault fails the build (and removes the kernel, as the Makefile did).
	lc := layoutConfig{Exe: filepath.Join(out, "oxoskrnl.exe"), Map: filepath.Join(out, "oxoskrnl.map"), Nm: NM, Dir: b.kdir, Objects: objs, KProf: b.KProf == "1"}
	if err := layoutFromTree(b.kdir, &lc); err != nil {
		os.Remove(lc.Exe)
		return err
	}
	summary, err := checkLayout(&lc)
	if err != nil {
		os.Remove(lc.Exe)
		return err
	}
	fmt.Println(summary)
	if err := checkCLibraryUse(src); err != nil {
		os.Remove(lc.Exe)
		return err
	}
	fmt.Println("kernel linked")

	// The flat kernel (zero kernel_modules.exe bloat).
	k, err := os.ReadFile(filepath.Join(out, "oxoskrnl.exe"))
	if err != nil {
		return err
	}
	flat, err := flatKernel(k, nil, defaultFlashCopy)
	if err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(out, "oxoskrnl.flat.exe"), flat, 0o644); err != nil {
		return err
	}
	h := sha256.Sum256(flat)
	fmt.Printf("oxoskrnl.flat.exe %d bytes sha256 %s\n", len(flat), hex.EncodeToString(h[:]))
	return nil
}

func xkfPadDeltas(exePath string) (dx, dd, de, dv, df uint32, ok bool, err error) {
	d, err := os.ReadFile(exePath)
	if err != nil {
		return 0, 0, 0, 0, 0, false, err
	}
	p, err := parsePE(exePath, d)
	if err != nil {
		return 0, 0, 0, 0, 0, false, err
	}
	var xkb, dvd, exf, vdv, fat *peSection
	for i := range p.sections {
		switch p.sections[i].name {
		case ".xkb":
			xkb = &p.sections[i]
		case ".xkf_dvd":
			dvd = &p.sections[i]
		case ".xkf_exf":
			exf = &p.sections[i]
		case ".xkf_vdv":
			vdv = &p.sections[i]
		case ".xkf_fat":
			fat = &p.sections[i]
		}
	}
	if xkb == nil || dvd == nil || exf == nil || vdv == nil || fat == nil {
		return 0, 0, 0, 0, 0, false, nil
	}
	pad := func(v uint32) uint32 { return (0x1000 - (v & 0xFFF)) & 0xFFF }
	// Use dvd.va directly (actual aligned start of .xkf_dvd after .xkb + /ALIGN:0x20)
	// so any 0x20 rounding between .xkb end and .xkf_dvd start converges in <= 2 passes.
	return pad(dvd.va), pad(dvd.vsize), pad(exf.vsize), pad(vdv.vsize), pad(fat.vsize), true, nil
}

func formatXkfPadAsm(xkbPad, dvdPad, exfPad, vdvPad, fatPad uint32) string {
	var sb strings.Builder
	if xkbPad > 0 {
		fmt.Fprintf(&sb, ".section .xkb$z,\"xr\"\n.space %d\n", xkbPad)
	}
	for _, s := range []struct {
		sec string
		n   uint32
	}{
		{".xkf_dr$y", dvdPad},
		{".xkf_er$y", exfPad},
		{".xkf_vr$y", vdvPad},
		{".xkf_fr$y", fatPad},
	} {
		if s.n > 0 {
			fmt.Fprintf(&sb, ".section %s,\"r\"\n.space %d\n", s.sec, s.n)
		}
	}
	return sb.String()
}

func absAll(dir string, rel []string) []string {
	r := make([]string, len(rel))
	for i, p := range rel {
		r[i] = filepath.ToSlash(filepath.Join(dir, p))
	}
	return r
}
