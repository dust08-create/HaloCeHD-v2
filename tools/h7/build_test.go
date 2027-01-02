package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

func TestLoadRecipeRealTree(t *testing.T) {
	r, err := LoadRecipe(filepath.Join("..", "..", "src", "recipe"))
	if err != nil {
		t.Fatalf("LoadRecipe failed: %v", err)
	}
	if len(r.Flavours) != 3 || r.Flavours[0].Name != "release" || r.Flavours[1].Name != "playtest" || r.Flavours[2].Name != "dev" {
		t.Fatalf("unexpected flavours: %+v", r.Flavours)
	}
	if r.DevRegionBytes != 10*1024*1024 {
		t.Fatalf("unexpected dev_region_bytes: %d", r.DevRegionBytes)
	}
	if r.Image.Org != 0x3B5000 {
		t.Fatalf("unexpected org: 0x%x", r.Image.Org)
	}
	if err := r.checkTag("t5", &r.Flavours[0]); err != nil {
		t.Fatalf("release tag rejected: %v", err)
	}
	if err := r.checkTag("t5dev", &r.Flavours[0]); err == nil {
		t.Fatal("release tag containing dev must fail")
	}
	if err := r.checkTag("t5", &r.Flavours[2]); err == nil {
		t.Fatal("dev tag without dev must fail")
	}
}

func TestDiscoverV2ModulesAndFlags(t *testing.T) {
	root := filepath.Join("..", "..")
	relMods, err := discoverV2Modules(root, nil)
	if err != nil {
		t.Fatalf("discoverV2Modules(release): %v", err)
	}
	if len(relMods) == 0 || relMods[0].Name != "core" {
		t.Fatalf("expected core first, got %+v", relMods)
	}
	for _, m := range relMods {
		if m.Name == "dev" || m.Name == "playtest" {
			t.Fatalf("release unexpectedly included module %s", m.Name)
		}
	}

	devMods, err := discoverV2Modules(root, []string{"TELEM", "PLAYTEST", "DEVBUILD"})
	if err != nil {
		t.Fatalf("discoverV2Modules(dev): %v", err)
	}
	names := make([]string, len(devMods))
	for i, m := range devMods {
		names[i] = m.Name
	}
	for _, want := range []string{"core", "boot", "playtest", "dev"} {
		if !slices.Contains(names, want) {
			t.Fatalf("dev modules missing %s: %v", want, names)
		}
	}

	base := []string{"-m32", "-msse", "-mno-sse2", "-mfpmath=sse", "-O2"}
	ioFlags := v2CFlags(base, true)
	if slices.Contains(ioFlags, "-msse") || slices.Contains(ioFlags, "-mfpmath=sse") {
		t.Fatalf("int_only must drop -msse and -mfpmath=sse: %v", ioFlags)
	}
	if !slices.Contains(ioFlags, "-mgeneral-regs-only") || !slices.Contains(ioFlags, "-ffunction-sections") {
		t.Fatalf("int_only missing required flags: %v", ioFlags)
	}
	normFlags := v2CFlags(base, false)
	if !slices.Contains(normFlags, "-msse") || slices.Contains(normFlags, "-mgeneral-regs-only") {
		t.Fatalf("non-int_only flags wrong: %v", normFlags)
	}

	ls := v2LinkScript(0x3C5000, 0x3B5000, true)
	if !strings.Contains(ls, ".boot 0x3c5000") || !strings.Contains(ls, "KEEP(*(.text.h7_entry))") || !strings.Contains(ls, "_occ_bss_end") {
		t.Fatalf("unexpected linker script: %s", ls)
	}
}

func TestNormalizeCovFiles(t *testing.T) {
	if _, err := normalizeCovFiles([]string{"src/core/entry.c"}, nil); err == nil {
		t.Fatal("cov-branch without TELEM must fail")
	}
	if _, err := normalizeCovFiles([]string{"../outside.c"}, []string{"TELEM"}); err == nil {
		t.Fatal("path traversal must fail")
	}
	m, err := normalizeCovFiles([]string{"src/dev/dev_hooks.c"}, []string{"TELEM"})
	if err != nil || !m["src/dev/dev_hooks.c"] {
		t.Fatalf("valid covFiles failed: %v %v", m, err)
	}
}

func TestKernelPinSplit(t *testing.T) {
	relSHA := strings.Repeat("a", 64)
	devSHA := strings.Repeat("b", 64)
	tsv := "# key\tvalue\nsize\t222048\nsha256\t" + relSHA + "\ndev_size\t250720\ndev_sha256\t" + devSHA + "\n"
	p, err := parseKernelPin(tsv)
	if err != nil {
		t.Fatalf("parseKernelPin: %v", err)
	}
	if !p.hasDevPin() || p.forFlavour("release").SHA != relSHA || p.forFlavour("playtest").SHA != devSHA || p.forFlavour("dev").SHA != devSHA {
		t.Fatalf("split pin routing wrong: %+v", p)
	}
	if defs := p.defines(); len(defs) != 9 || defs[0] != "KS_SIZE=222048" {
		t.Fatalf("unexpected defines: %v", defs)
	}
	if _, err := parseKernelPin("# key\tvalue\nsize\t222048\nsha256\t" + relSHA + "\ndev_size\t250720\n"); err == nil {
		t.Fatal("mismatched dev_size without dev_sha256 must fail")
	}
}

func TestPatchCertTitleAndMapCmd(t *testing.T) {
	// Synthetic XBE header with base=0x10000, certVA=0x10200.
	img := make([]byte, 0x500)
	binary.LittleEndian.PutUint32(img[0x104:], 0x10000)
	binary.LittleEndian.PutUint32(img[0x118:], 0x10200)
	if err := patchCertTitle(img); err != nil {
		t.Fatalf("patchCertTitle: %v", err)
	}
	if got := binary.LittleEndian.Uint32(img[0x208:]); got != 0x48373230 {
		t.Fatalf("expected Title ID H720 (0x48373230), got 0x%x", got)
	}

	// Minimal h7 map command test.
	dir := t.TempDir()
	_ = os.MkdirAll(filepath.Join(dir, "builds"), 0o755)
	_ = os.MkdirAll(filepath.Join(dir, "docs", "modules"), 0o755)
	_ = os.WriteFile(filepath.Join(dir, "builds", "t5dev.nm"), []byte("003b5000 T h7_entry\n003b5020 T xl_tick\n"), 0o644)
	_ = os.WriteFile(filepath.Join(dir, "builds", "t5dev.json"), []byte(`{"commit":"12345678","flags":{"flavour":"dev"}}`), 0o644)
	_ = os.WriteFile(filepath.Join(dir, "docs", "modules", "modules.json"), []byte(`{"core":["src/core/*"]}`), 0o644)
	var out, errb bytes.Buffer
	if rc := realMain([]string{"map", "t5dev", "--root", dir}, &out, &errb); rc != ExitPass {
		t.Fatalf("h7 map failed (%d): %s %s", rc, out.String(), errb.String())
	}
	if !fileExists(filepath.Join(dir, "builds", "codemap", "t5dev", "index.md")) ||
		!fileExists(filepath.Join(dir, "builds", "codemap", "t5dev", "map.json")) ||
		!fileExists(filepath.Join(dir, "builds", "codemap", "t5dev", "modules", "core.md")) {
		t.Fatal("h7 map did not write expected codemap files")
	}
}
