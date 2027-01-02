package main

import (
	"bytes"
	"debug/pe"
	"encoding/binary"
	"encoding/hex"
	"flag"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
)

const (
	kernelPinFile  = "src/recipe/kernel.tsv"
	kernelSecName  = "H7KRNL"
	kernelSecFlags = 0
	kernelFix      = "run `h7 kernel FILE` (or set H7_KERNEL=FILE)"
)

type kernelPin struct {
	Size, PlaytestSize, DevSize int64
	SHA, PlaytestSHA, DevSHA    string
}

func (p *kernelPin) hasPlaytestPin() bool { return p != nil && p.PlaytestSize > 0 && p.PlaytestSHA != "" }
func (p *kernelPin) hasDevPin() bool      { return p != nil && p.DevSize > 0 && p.DevSHA != "" }

func (p *kernelPin) forFlavour(name string) *kernelPin {
	if p == nil {
		return nil
	}
	switch name {
	case "playtest":
		if p.hasPlaytestPin() {
			return &kernelPin{Size: p.PlaytestSize, SHA: p.PlaytestSHA}
		}
		if p.hasDevPin() {
			return &kernelPin{Size: p.DevSize, SHA: p.DevSHA}
		}
	case "dev":
		if p.hasDevPin() {
			return &kernelPin{Size: p.DevSize, SHA: p.DevSHA}
		}
	}
	return p
}

func parseKernelPin(text string) (*kernelPin, error) {
	t, err := parseTSV(kernelPinFile, text, []string{"key", "value"})
	if err != nil {
		return nil, err
	}
	p := &kernelPin{}
	for _, r := range t.rows {
		switch r[0] {
		case "size", "playtest_size", "dev_size":
			n, err := strconv.ParseInt(r[1], 0, 64)
			if err != nil || n <= 0 || n > 8<<20 {
				return nil, ef("%s: invalid %s %q", kernelPinFile, r[0], r[1])
			}
			switch r[0] {
			case "size":
				p.Size = n
			case "playtest_size":
				p.PlaytestSize = n
			case "dev_size":
				p.DevSize = n
			}
		case "sha256", "playtest_sha256", "dev_sha256":
			if _, err := hex.DecodeString(r[1]); len(r[1]) != 64 || err != nil {
				return nil, ef("%s: invalid %s", kernelPinFile, r[0])
			}
			lo := strings.ToLower(r[1])
			switch r[0] {
			case "sha256":
				p.SHA = lo
			case "playtest_sha256":
				p.PlaytestSHA = lo
			case "dev_sha256":
				p.DevSHA = lo
			}
		}
	}
	if p.Size == 0 || p.SHA == "" || (p.PlaytestSize == 0) != (p.PlaytestSHA == "") || (p.DevSize == 0) != (p.DevSHA == "") {
		return nil, ef("%s: incomplete pin rows", kernelPinFile)
	}
	return p, nil
}

func loadKernelPin(root string) (*kernelPin, error) {
	b, err := os.ReadFile(filepath.Join(root, filepath.FromSlash(kernelPinFile)))
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	return parseKernelPin(string(b))
}

func (p *kernelPin) matches(b []byte) bool { return int64(len(b)) == p.Size && sha256hex(b) == p.SHA }

func (p *kernelPin) findBytes() ([]byte, string, error) {
	if f := os.Getenv("H7_KERNEL"); f != "" {
		b, err := os.ReadFile(f)
		if err != nil || !p.matches(b) {
			return nil, "", ef("H7_KERNEL=%s invalid or mismatches pin (%v)", f, err)
		}
		return b, f, nil
	}
	d := kernelStoreDir()
	f := filepath.Join(d, p.SHA+".bin")
	b, err := os.ReadFile(f)
	if d == "" || err != nil || !p.matches(b) {
		return nil, "", ef("pinned kernel (%d B, sha256 %s) unavailable: %s", p.Size, short(p.SHA), kernelFix)
	}
	return b, f, nil
}

func (p *kernelPin) defines() []string {
	d := []string{"KS_SIZE=" + strconv.FormatInt(p.Size, 10)}
	raw, _ := hex.DecodeString(p.SHA)
	for i := 0; i < 8; i++ {
		d = append(d, xsp("KS_H%d=0x%08Xu", i, binary.BigEndian.Uint32(raw[4*i:])))
	}
	return d
}

type kernelSection struct {
	Flags              uint32
	VA, VS, Raw, RawSz int64
}

func findKernelSection(x []byte) (*kernelSection, error) {
	_, _, secs, err := xbeSections(x)
	if err != nil {
		return nil, err
	}
	for _, s := range secs {
		if string(s.name) == kernelSecName {
			return &kernelSection{s.words[0], int64(s.words[1]), int64(s.words[2]), int64(s.words[3]), int64(s.words[4])}, nil
		}
	}
	return nil, nil
}

func (s *kernelSection) bytes(x []byte, n int64) ([]byte, error) {
	if n > s.RawSz || s.Raw < 0 || s.Raw+n > int64(len(x)) {
		return nil, ef("section %s too small for %d B", kernelSecName, n)
	}
	return x[s.Raw : s.Raw+n], nil
}

func addKernel(x, kern []byte) ([]byte, secInfo, error) {
	out, info, err := addSection(x, kernelSecName, int64(len(kern)), kernelSecFlags)
	if err == nil {
		copy(out[info.raw:], kern)
	}
	return out, info, err
}

var (
	mapStampRe     = regexp.MustCompile(`(?m)^\s*Timestamp is ([0-9A-Fa-f]{8})`)
	mapBaseRe      = regexp.MustCompile(`(?m)^\s*Preferred load address is ([0-9A-Fa-f]{8,16})\s*$`)
	mapPubRe       = regexp.MustCompile(`^\s*[0-9A-Fa-f]{4}:[0-9A-Fa-f]{8}\s+(\S+)\s+([0-9A-Fa-f]{8,16})(?:\s|$)`)
	mapSegRe       = regexp.MustCompile(`^\s*([0-9A-Fa-f]{4}):([0-9A-Fa-f]{8})\s+([0-9A-Fa-f]+)H\s+\S+\s+(?:CODE|DATA)\s*$`)
	kprofMapTokens = []string{"h720kprof", "h720kbench", "oxos_kprof", "oxos_kbench", "xkkbench"}
)

// checkKernelMapKProf verifies a release or playtest kernel map contains zero kprof/kbench symbols.
func checkKernelMapKProf(text string) error {
	var leaks []string
	seen := map[string]bool{}
	for _, line := range strings.Split(normNL(text), "\n") {
		if m := mapPubRe.FindStringSubmatch(line); m != nil {
			low := strings.ToLower(m[1])
			for _, tok := range kprofMapTokens {
				if strings.Contains(low, tok) && !seen[m[1]] {
					seen[m[1]] = true
					leaks = append(leaks, m[1])
					break
				}
			}
		}
	}
	if len(leaks) > 0 {
		slices.Sort(leaks)
		return ef("kprof/kbench symbols forbidden in release/playtest kernel map: %s", strings.Join(leaks, ", "))
	}
	return nil
}

func checkKernelMapForFlavour(image []byte, text, flavour string) (bool, error) {
	repro, err := checkKernelMap(image, text)
	if err != nil {
		return repro, err
	}
	if flavour == "release" || flavour == "playtest" {
		if err := checkKernelMapKProf(text); err != nil {
			return repro, err
		}
	}
	return repro, nil
}

func checkKernelMap(image []byte, text string) (bool, error) {
	f, err := pe.NewFile(bytes.NewReader(image))
	if err != nil {
		return false, ef("not a PE image: %v", err)
	}
	oh, ok := f.OptionalHeader.(*pe.OptionalHeader32)
	if !ok {
		return false, ef("not a PE32 image")
	}
	sm := mapStampRe.FindStringSubmatch(text)
	if sm == nil {
		return false, ef("map missing Timestamp line")
	}
	if stamp, _ := strconv.ParseUint(sm[1], 16, 32); stamp != 0 {
		if uint32(stamp) != f.TimeDateStamp {
			return false, ef("map timestamp 0x%08x != image 0x%08x", stamp, f.TimeDateStamp)
		}
		return false, nil
	}
	bm := mapBaseRe.FindStringSubmatch(text)
	if bm == nil {
		return false, ef("map missing Preferred load address")
	}
	if base, err := strconv.ParseUint(bm[1], 16, 64); err != nil || base != uint64(oh.ImageBase) {
		return false, ef("map base %s != image 0x%08x", bm[1], oh.ImageBase)
	}
	n, end := 0, map[int]uint64{}
	for _, line := range strings.Split(normNL(text), "\n") {
		if m := mapPubRe.FindStringSubmatch(line); m != nil {
			if a, err := strconv.ParseUint(m[2], 16, 64); err == nil {
				if a < uint64(oh.ImageBase) || a > uint64(oh.ImageBase)+uint64(oh.SizeOfImage) {
					return false, ef("symbol %s outside image", m[1])
				}
				n++
			}
		}
		if m := mapSegRe.FindStringSubmatch(line); m != nil {
			seg, _ := strconv.ParseUint(m[1], 16, 32)
			start, _ := strconv.ParseUint(m[2], 16, 64)
			if ln, err := strconv.ParseUint(m[3], 16, 64); err == nil && start+ln > end[int(seg)] {
				end[int(seg)] = start + ln
			}
		}
	}
	if n == 0 || len(end) == 0 {
		return false, ef("map missing symbols or segments")
	}
	for i, s := range f.Sections {
		if e, ok := end[i+1]; !ok || uint64(s.VirtualSize) < e || (uint64(s.VirtualSize)-e > 0 && (i != 0 || uint64(s.VirtualSize)-e >= 0x1000)) {
			return false, ef("section %d size mismatch", i+1)
		}
	}
	return true, nil
}

func storeKernelMap(c *Ctx, p *kernelPin, image []byte, mapPath, flavour string) int {
	raw, err := os.ReadFile(mapPath)
	if err != nil {
		return exitf(c.Err, ExitRefused, "h7 kernel: %v", err)
	}
	if _, err := checkKernelMapForFlavour(image, string(raw), flavour); err != nil {
		xfp(c.Out, "FAIL: %s: %v\n", mapPath, err)
		return ExitFail
	}
	d := kernelStoreDir()
	dst := filepath.Join(d, p.SHA+".map")
	if d == "" || os.MkdirAll(d, 0o755) != nil || os.WriteFile(dst, raw, 0o644) != nil {
		return exitf(c.Err, ExitRefused, "h7 kernel: cannot write %s", dst)
	}
	xfp(c.Out, "PASS: kernel map stored in %s\n", dst)
	return ExitPass
}

func init() {
	register(&Cmd{
		Name:  "kernel",
		Short: "register or inspect split pinned OXOS kernels (src/recipe/kernel.tsv)",
		Usage: "h7 kernel [FILE] [--map MAP] [--root DIR]",
		Help:  "Verifies FILE against src/recipe/kernel.tsv (release, playtest, or dev pin) and stores it in %LOCALAPPDATA%\\h7\\kernel\\<sha256>.bin.",
		Setup: func(fs *flag.FlagSet) func(*Ctx, []string) int {
			root := fs.String("root", "", "checkout root")
			mapFile := fs.String("map", "", "lld-link map file")
			return func(c *Ctx, pos []string) int {
				rt := absSlash(".")
				if *root != "" {
					rt = absSlash(*root)
				}
				p, err := loadKernelPin(rt)
				if err != nil || p == nil || len(pos) > 1 {
					return exitf(c.Err, ExitRefused, "h7 kernel: %v (pin=%v)", err, p != nil)
				}
				if len(pos) == 0 {
					b, from, err := p.findBytes()
					xfp(c.Out, "release pin: %d B sha256 %s (%s)\n", p.Size, p.SHA, from)
					if err != nil {
						return ExitTool
					}
					if p.hasPlaytestPin() {
						pp := p.forFlavour("playtest")
						if _, pfrom, perr := pp.findBytes(); perr != nil {
							return ExitTool
						} else {
							xfp(c.Out, "playtest pin: %d B sha256 %s (%s)\n", pp.Size, pp.SHA, pfrom)
						}
					}
					if p.hasDevPin() {
						dp := p.forFlavour("dev")
						if _, dfrom, derr := dp.findBytes(); derr != nil {
							return ExitTool
						} else {
							xfp(c.Out, "dev pin: %d B sha256 %s (%s)\n", dp.Size, dp.SHA, dfrom)
						}
					}
					if *mapFile != "" {
						return storeKernelMap(c, p, b, *mapFile, "release")
					}
					return ExitPass
				}
				b, err := os.ReadFile(pos[0])
				if err != nil {
					return exitf(c.Err, ExitRefused, "h7 kernel: %v", err)
				}
				target, mapFlavour := p, "release"
				if !target.matches(b) {
					if pp := p.forFlavour("playtest"); p.hasPlaytestPin() && pp.matches(b) {
						target, mapFlavour = pp, "playtest"
					} else if dp := p.forFlavour("dev"); p.hasDevPin() && dp.matches(b) {
						target, mapFlavour = dp, "dev"
						if !p.hasPlaytestPin() {
							// Playtest falls back to dev pin when unsplit: still forbid kprof/kbench symbols.
							mapFlavour = "playtest"
						}
					} else {
						xfp(c.Out, "FAIL: %s mismatches release, playtest, and dev pins\n", pos[0])
						return ExitFail
					}
				}
				if *mapFile != "" {
					if raw, err := os.ReadFile(*mapFile); err != nil {
						return exitf(c.Err, ExitRefused, "h7 kernel: %v", err)
					} else if _, err := checkKernelMapForFlavour(b, string(raw), mapFlavour); err != nil {
						xfp(c.Out, "FAIL: %v\n", err)
						return ExitFail
					}
				}
				d := kernelStoreDir()
				dst := filepath.Join(d, target.SHA+".bin")
				if d == "" || os.MkdirAll(d, 0o755) != nil || os.WriteFile(dst, b, 0o644) != nil {
					return exitf(c.Err, ExitRefused, "h7 kernel: cannot store %s", dst)
				}
				xfp(c.Out, "PASS: kernel (%d B, sha256 %s) stored in %s\n", target.Size, short(target.SHA), dst)
				if *mapFile != "" {
					return storeKernelMap(c, target, b, *mapFile, mapFlavour)
				}
				return ExitPass
			}
		},
	})
}
