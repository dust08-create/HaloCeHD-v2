// SPDX-License-Identifier: MIT
// tools/kbuild - Build and flatten XboxDev/roswell (xboxkrnl.exe) into a RAM-laid-out
// PE32 image ready for H7KRNL hot-loading (matching boot/nxldr/pe.c::PeLoad).
package main

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

func flattenPE(src []byte) ([]byte, uint32, uint32, error) {
	if len(src) < 0x200 || src[0] != 'M' || src[1] != 'Z' {
		return nil, 0, 0, fmt.Errorf("missing MZ header")
	}
	peOff := binary.LittleEndian.Uint32(src[0x3C:])
	if int(peOff)+0xF8 > len(src) || binary.LittleEndian.Uint32(src[peOff:]) != 0x00004550 {
		return nil, 0, 0, fmt.Errorf("missing PE signature at 0x%x", peOff)
	}
	nsec := int(binary.LittleEndian.Uint16(src[peOff+6:]))
	optSz := int(binary.LittleEndian.Uint16(src[peOff+20:]))
	oh := int(peOff) + 24
	if binary.LittleEndian.Uint16(src[oh:]) != 0x010B {
		return nil, 0, 0, fmt.Errorf("not PE32")
	}
	entryRVA := binary.LittleEndian.Uint32(src[oh+0x10:])
	imageBase := binary.LittleEndian.Uint32(src[oh+0x1C:])
	sizeOfImage := binary.LittleEndian.Uint32(src[oh+0x38:])
	sizeOfHeaders := binary.LittleEndian.Uint32(src[oh+0x3C:])
	if imageBase != 0x84000000 && imageBase != 0x80010000 {
		return nil, 0, 0, fmt.Errorf("unexpected ImageBase 0x%08x", imageBase)
	}
	sizeAligned := (sizeOfImage + 0xFFF) &^ 0xFFF
	flat := make([]byte, sizeAligned)
	if int(sizeOfHeaders) > len(src) || int(sizeOfHeaders) > len(flat) {
		return nil, 0, 0, fmt.Errorf("invalid SizeOfHeaders 0x%x", sizeOfHeaders)
	}
	copy(flat[:sizeOfHeaders], src[:sizeOfHeaders])
	// Update SizeOfImage & FileAlignment in the flat image so kfile_check and debug/pe both match len(flat).
	binary.LittleEndian.PutUint32(flat[oh+0x24:], 0x1000)      // FileAlignment
	binary.LittleEndian.PutUint32(flat[oh+0x38:], sizeAligned) // SizeOfImage

	sh := oh + optSz
	for i := 0; i < nsec; i++ {
		o := sh + i*40
		if o+40 > len(src) {
			return nil, 0, 0, fmt.Errorf("section header %d truncated", i)
		}
		vsize := binary.LittleEndian.Uint32(src[o+8:])
		vaddr := binary.LittleEndian.Uint32(src[o+12:])
		rsize := binary.LittleEndian.Uint32(src[o+16:])
		roff := binary.LittleEndian.Uint32(src[o+20:])
		if uint64(vaddr)+uint64(vsize) > uint64(len(flat)) {
			return nil, 0, 0, fmt.Errorf("section %d exceeds SizeOfImage", i)
		}
		if rsize > 0 && roff > 0 {
			if uint64(roff)+uint64(rsize) > uint64(len(src)) {
				return nil, 0, 0, fmt.Errorf("section %d raw range exceeds file", i)
			}
			n := rsize
			if vsize > 0 && vsize < n {
				n = vsize
			}
			copy(flat[vaddr:vaddr+n], src[roff:roff+n])
		}
		// Match flat layout in section headers for PE tools.
		span := (vsize + 0xFFF) &^ 0xFFF
		if span == 0 {
			span = (rsize + 0xFFF) &^ 0xFFF
		}
		binary.LittleEndian.PutUint32(flat[o+16:], span)
		binary.LittleEndian.PutUint32(flat[o+20:], vaddr)
	}
	return flat, imageBase, entryRVA, nil
}

func runFlat(inPath, outPath string) error {
	src, err := os.ReadFile(inPath)
	if err != nil {
		return err
	}
	flat, base, ep, err := flattenPE(src)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
		return err
	}
	if err := os.WriteFile(outPath, flat, 0o644); err != nil {
		return err
	}
	sum := sha256.Sum256(flat)
	fmt.Printf("flat=%s\nsize=%d\nsha256=%s\nbase=0x%08x\nentry=0x%08x\n",
		outPath, len(flat), hex.EncodeToString(sum[:]), base, base+ep)
	return nil
}

func runBuild(srcDir, buildDir, outPath string, watchdog bool) error {
	wdArg := "-DH720_WATCHDOG=OFF"
	if watchdog {
		wdArg = "-DH720_WATCHDOG=ON"
	}
	cmake := `C:\msys64\ucrt64\bin\cmake.exe`
	ninja := `C:\msys64\mingw32\bin\ninja.exe`
	pyDir := `C:\Halo720Project\roswell-upstream\.tmp-bin`
	env := append([]string{}, os.Environ()...)
	var clean []string
	for _, kv := range env {
		up := strings.ToUpper(kv)
		if strings.HasPrefix(up, "PATH=") || strings.HasPrefix(up, "NM=") ||
			strings.HasPrefix(up, "OBJDUMP=") || strings.HasPrefix(up, "AR=") {
			continue
		}
		clean = append(clean, kv)
	}
	clean = append(clean,
		`PATH=`+pyDir+`;C:\msys64\mingw32\bin;C:\msys64\usr\bin;C:\Windows\System32;C:\Windows`,
		"NM=C:/msys64/mingw32/bin/nm.exe",
		"OBJDUMP=C:/msys64/mingw32/bin/objdump.exe",
		"AR=C:/msys64/mingw32/bin/ar.exe",
	)
	cfg := exec.Command(cmake, "-G", "Ninja", "-S", srcDir, "-B", buildDir,
		"-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
		"-DSARCH=xbox", "-DARCH=i386", "-DCMAKE_TOOLCHAIN_FILE=toolchain-gcc.cmake",
		"-DCMAKE_BUILD_TYPE=Release", wdArg,
		"-DCMAKE_MAKE_PROGRAM=C:/msys64/mingw32/bin/ninja.exe")
	cfg.Env = clean
	cfg.Stdout, cfg.Stderr = os.Stdout, os.Stderr
	if err := cfg.Run(); err != nil {
		return fmt.Errorf("cmake configure failed: %w", err)
	}
	bld := exec.Command(ninja, "-C", buildDir, "ntoskrnl")
	bld.Env = clean
	bld.Stdout, bld.Stderr = os.Stdout, os.Stderr
	if err := bld.Run(); err != nil {
		return fmt.Errorf("ninja ntoskrnl failed: %w", err)
	}
	exe := filepath.Join(buildDir, "ntoskrnl", "xboxkrnl.exe")
	return runFlat(exe, outPath)
}

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: kbuild flat -in FILE -out FILE | kbuild build -src DIR -build DIR -out FILE [-watchdog 0|1]")
		os.Exit(2)
	}
	sub := os.Args[1]
	fs := flag.NewFlagSet(sub, flag.ExitOnError)
	switch sub {
	case "flat":
		in := fs.String("in", "", "input xboxkrnl.exe")
		out := fs.String("out", "", "output flat PE")
		fs.Parse(os.Args[2:])
		if err := runFlat(*in, *out); err != nil {
			fmt.Fprintln(os.Stderr, "kbuild flat:", err)
			os.Exit(1)
		}
	case "build":
		src := fs.String("src", "roswell", "roswell source dir")
		bld := fs.String("build", "", "cmake build dir")
		out := fs.String("out", "", "output flat PE")
		wd := fs.Int("watchdog", 0, "0=release, 1=watchdog")
		fs.Parse(os.Args[2:])
		if err := runBuild(*src, *bld, *out, *wd != 0); err != nil {
			fmt.Fprintln(os.Stderr, "kbuild build:", err)
			os.Exit(1)
		}
	default:
		fmt.Fprintf(os.Stderr, "unknown subcommand %q\n", sub)
		os.Exit(2)
	}
}
