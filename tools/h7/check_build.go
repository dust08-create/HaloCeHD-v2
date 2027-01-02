package main

import (
	"archive/tar"
	"bytes"
	"cmp"
	"context"
	"encoding/binary"
	"errors"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"
)

const gateTag = "gate"

var (
	buildCode   = []string{"tools/h7/build.go", "tools/h7/build_xbe.go", "tools/h7/check_build.go", "tools/h7/recipe.go", "tools/h7/kernel.go", "tools/h7/toolpath.go"}
	buildInputs = append([]string{"src/**"}, buildCode...)
)

type flavBuild struct {
	Name   string
	sp     *spec
	A      *artifacts
	Err    error
	Wall   time.Duration
	cfOnce sync.Once
	cf     *cFacts
	cfErr  error
}

type buildStage struct {
	Recipe   *Recipe
	Root     string
	Head     []*flavBuild
	Base     *flavBuild
	SameTree bool
	Stock    []byte
	StockSHA string
}

func (st *buildStage) head(name string) *flavBuild {
	for _, fb := range st.Head {
		if fb.Name == name {
			return fb
		}
	}
	return nil
}

func needStage(e *Env) (*buildStage, error) {
	if st := e.stage.Load(); st != nil {
		return st, nil
	}
	return nil, errors.New("build stage left no result")
}

func srcKey(ctx context.Context, root, rev string) (string, bool) {
	t, ok := gitLine(ctx, root, "rev-parse", rev+":src")
	if ok {
		if out, ok2 := gitLine(ctx, root, append([]string{"ls-tree", rev, "--"}, buildCode...)...); ok2 {
			t += "+" + sha256hex([]byte(out))[:12]
		}
	}
	return t, ok
}

func (e *Env) extractPaths(ctx context.Context, rev, dest string, paths ...string) error {
	out, err := e.Git(ctx, append([]string{"archive", "--format=tar", rev, "--"}, paths...)...)
	if err != nil {
		return err
	}
	tr := tar.NewReader(bytes.NewReader(out))
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		if h.Typeflag != tar.TypeReg {
			continue
		}
		name := filepath.Join(dest, filepath.FromSlash(h.Name))
		if rel, err := filepath.Rel(dest, name); err != nil || strings.HasPrefix(rel, "..") {
			return ef("tar entry outside dest: %s", h.Name)
		}
		if err := os.MkdirAll(filepath.Dir(name), 0o755); err != nil {
			return err
		}
		f, err := os.Create(name)
		if err != nil {
			return err
		}
		_, cerr := io.Copy(f, tr)
		if err := cmp.Or(cerr, f.Close()); err != nil {
			return err
		}
	}
}

func runStage(ctx context.Context, e *Env) (*buildStage, error) {
	root := absSlash(e.Root)
	r, err := LoadRecipe(fp(root, "src", "recipe"))
	if err != nil {
		return nil, ef("recipe load failed: %v", err)
	}
	stock, err := os.ReadFile(stockXBEPath(root))
	if err != nil {
		return nil, ef("stock XBE missing: %v", err)
	}
	st := &buildStage{Recipe: r, Root: root, Stock: stock, StockSHA: sha256hex(stock)}
	if st.StockSHA != r.Image.StockSHA {
		return nil, ef("base xbe sha256 %s != stock NTSC 1.0", st.StockSHA)
	}
	tc := newToolchain(r, os.LookupEnv)
	specs, err := resolveFlavours(r, &buildArgs{}, root, gateTag, tc)
	if err != nil {
		return nil, err
	}
	for _, sp := range specs {
		st.Head = append(st.Head, &flavBuild{Name: sp.fl.Name, sp: sp})
	}
	headTree, _ := srcKey(ctx, root, "HEAD")
	mbTree, hasMB := srcKey(ctx, root, e.MergeBase)
	dirtyOut, _ := gitIn(ctx, root, "status", "--porcelain", "--", "src")
	if hasMB && trimS(dirtyOut) == "" && mbTree == headTree {
		st.SameTree = true
	} else if hasMB {
		baseTmp, err := os.MkdirTemp("", "h7-base-")
		if err != nil {
			return nil, err
		}
		defer os.RemoveAll(baseTmp)
		st.Base = &flavBuild{Name: "release@main"}
		if err := e.extractPaths(ctx, e.MergeBase, baseTmp, "src"); err != nil {
			st.Base.Err = err
		} else {
			_ = e.extractPaths(ctx, e.MergeBase, baseTmp, "oxos/kernel/src/diagnostics")
			if br, err := LoadRecipe(fp(baseTmp, "src", "recipe")); err != nil {
				st.Base.Err = err
			} else if sp, err := resolve(&buildArgs{}, br, absSlash(baseTmp), "release", gateTag); err != nil {
				st.Base.Err = err
			} else {
				sp.tc = newToolchain(br, os.LookupEnv)
				st.Base.sp = sp
			}
		}
	}
	var wg sync.WaitGroup
	compileFB := func(fb *flavBuild) {
		defer wg.Done()
		t0 := e.Clock.Now()
		fb.A, fb.Err = fb.sp.compile(ctx, stock)
		fb.Wall = e.Clock.Now().Sub(t0)
	}
	for _, fb := range st.Head {
		wg.Add(1)
		go compileFB(fb)
	}
	if st.Base != nil && st.Base.Err == nil && st.Base.sp != nil {
		wg.Add(1)
		go compileFB(st.Base)
	}
	wg.Wait()
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	return st, nil
}

func init() {
	registerCheck(&Check{ID: "build", Short: "all 3 flavours build cleanly (pure C, zero asm in src/, cave fit + release delta)", Rule: "v2 pure-C build", Inputs: buildInputs, Run: checkBuild})
	registerCheck(&Check{ID: "modularity", Short: "deleting src/dev keeps release+playtest building; deleting src/dev+src/playtest yields bit-identical release", Rule: "v2 compile-time isolation", Inputs: buildInputs, Needs: "build", Run: checkModularity})
	registerCheck(&Check{ID: "dev-cap", Short: "DV_CAP is enforced in playtest/dev images and holds static dev cave delta", Rule: "D-arch-237", Inputs: buildInputs, Needs: "build", Run: checkDevCap})
	registerCheck(&Check{ID: "folders", Short: "release build -MD dependencies open neither src/dev nor src/playtest", Rule: "D-arch-238", Inputs: buildInputs, Needs: "build", Run: checkFolders})
	registerCheck(&Check{ID: "kernel-pair", Short: "every flavour carries its pinned split OXOS kernel in H7KRNL (flags 0); zero kernel bytes in git", Rule: "D-arch-296/299", Inputs: buildInputs, Needs: "build", Run: checkKernelPair})
}

func findAsmInSrc(ctx context.Context, e *Env) ([]Finding, error) {
	t, err := treeOf(ctx, e)
	if err != nil {
		return nil, err
	}
	var out []Finding
	for _, p := range t.Under("src", ".asm", ".inc", ".s") {
		out = append(out, Finding{File: p, Rule: "zero-asm", Msg: "assembly file under src/ (v2 is pure C)", Fix: "rewrite in C and remove " + p})
	}
	return out, nil
}

func checkBuild(ctx context.Context, e *Env) ([]Finding, error) {
	out, err := findAsmInSrc(ctx, e)
	if err != nil {
		return nil, err
	}
	st, err := runStage(ctx, e)
	if err != nil {
		return nil, err
	}
	e.stage.Store(st)
	for _, fb := range st.Head {
		if fb.Err != nil {
			var co *caveOverflow
			if errors.As(fb.Err, &co) {
				out = append(out, Finding{File: "src/recipe/flavours.tsv", Rule: "cave", Msg: co.Error(), Fix: "grow cave_o2/cave_o3 for " + fb.Name})
			} else {
				out = append(out, Finding{File: "src", Rule: "build", Msg: fb.Name + " failed: " + firstLines(fb.Err.Error(), 6), Fix: "fix compile/link error"})
			}
			continue
		}
		e.Note("build", "%s: sha256 %s, cave 0x%x/0x%x (%.1fs)", fb.Name, short(sha256hex(fb.A.Xbe)), fb.A.CaveUsed, fb.A.CaveRS, fb.Wall.Seconds())
	}
	if rel := st.head("release"); rel != nil && rel.A != nil {
		hsha := sha256hex(rel.A.Xbe)
		if st.SameTree || (st.Base != nil && st.Base.A != nil && sha256hex(st.Base.A.Xbe) == hsha) {
			e.Note("build", "release: identical to main (sha256 %s)", short(hsha))
		} else if st.Base != nil && st.Base.A != nil {
			e.Note("build", "release: %+d B vs main (sha256 %s -> %s)", rel.A.OccSize-st.Base.A.OccSize, short(sha256hex(st.Base.A.Xbe)), short(hsha))
		}
	}
	return out, nil
}

func copyTree(src, dst string) error {
	return filepath.WalkDir(src, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(src, p)
		target := filepath.Join(dst, rel)
		if d.IsDir() {
			return os.MkdirAll(target, 0o755)
		}
		b, err := os.ReadFile(p)
		if err != nil {
			return err
		}
		return os.WriteFile(target, b, 0o644)
	})
}

func stageIsolatedCopy(srcRoot string, removeDirs ...string) (string, error) {
	tmp, err := os.MkdirTemp("", "h7-mod-")
	if err != nil {
		return "", err
	}
	if err := copyTree(fp(srcRoot, "src"), fp(tmp, "src")); err != nil {
		os.RemoveAll(tmp)
		return "", err
	}
	if diag := fp(srcRoot, "oxos", "kernel", "src", "diagnostics"); dirExists(diag) {
		_ = copyTree(diag, fp(tmp, "oxos", "kernel", "src", "diagnostics"))
	}
	for _, rm := range removeDirs {
		_ = os.RemoveAll(fp(tmp, filepath.FromSlash(rm)))
	}
	return tmp, nil
}

func checkModularity(ctx context.Context, e *Env) ([]Finding, error) {
	st, err := needStage(e)
	if err != nil {
		return nil, err
	}
	relFull := st.head("release")
	if relFull == nil || relFull.A == nil {
		return nil, nil
	}
	fullSHA := sha256hex(relFull.A.Xbe)
	tmpNoDev, err := stageIsolatedCopy(st.Root, "src/dev")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(tmpNoDev)
	tmpRelOnly, err := stageIsolatedCopy(st.Root, "src/dev", "src/playtest")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(tmpRelOnly)

	type job struct {
		label, root, flav string
		a                 *artifacts
		err               error
	}
	jobs := []*job{
		{"no-dev release", absSlash(tmpNoDev), "release", nil, nil},
		{"no-dev playtest", absSlash(tmpNoDev), "playtest", nil, nil},
		{"release-only", absSlash(tmpRelOnly), "release", nil, nil},
	}
	var wg sync.WaitGroup
	for _, j := range jobs {
		wg.Add(1)
		go func(j *job) {
			defer wg.Done()
			r, err := LoadRecipe(fp(j.root, "src", "recipe"))
			if err != nil {
				j.err = err
				return
			}
			var fl *Flavour
			for i := range r.Flavours {
				if r.Flavours[i].Name == j.flav {
					fl = &r.Flavours[i]
				}
			}
			sp, err := resolve(&buildArgs{}, r, j.root, j.flav, r.flavourTag(gateTag, fl))
			if err != nil {
				j.err = err
				return
			}
			j.a, j.err = sp.compile(ctx, st.Stock)
		}(j)
	}
	wg.Wait()
	var out []Finding
	for _, j := range jobs {
		if j.err != nil {
			out = append(out, Finding{File: "src", Rule: "modularity", Msg: xsp("isolated %s failed: %s", j.label, firstLines(j.err.Error(), 4)), Fix: "decouple via weak hooks and module.tsv"})
		}
	}
	if jobs[2].err == nil && jobs[2].a != nil {
		if isoSHA := sha256hex(jobs[2].a.Xbe); isoSHA != fullSHA {
			out = append(out, Finding{File: "src", Rule: "modularity", Msg: xsp("release XBE changed when src/dev+src/playtest deleted (%s != %s)", short(isoSHA), short(fullSHA)), Fix: "ensure release is 0-byte decoupled from dev/playtest"})
		} else {
			e.Note("modularity", "no-dev (release+playtest) PASS; release-only bit-identical (sha256 %s)", short(isoSHA))
		}
	}
	return out, nil
}

func checkDevCap(ctx context.Context, e *Env) ([]Finding, error) {
	st, err := needStage(e)
	if err != nil {
		return nil, err
	}
	capB, rel := st.Recipe.DevRegionBytes, st.head("release")
	var out []Finding
	bad := func(msg, fix string) {
		out = append(out, Finding{File: "src/recipe/memory.tsv", Rule: "dev-cap", Msg: msg, Fix: fix})
	}
	for _, fb := range st.Head {
		if !fb.sp.on["playtest"] || fb.A == nil {
			continue
		}
		a, sp := fb.A, fb.sp
		if want := xsp("DV_CAP=%d", capB); !slices.Contains(sp.defines, want) {
			bad(fb.Name+" missing -D"+want, "check cDefines")
		}
		img := sp.cave
		if rel != nil && rel.sp != nil {
			img -= rel.sp.cave
		}
		if img > capB || (rel != nil && rel.A != nil && a.CaveUsed-rel.A.CaveUsed > capB) {
			bad(xsp("%s exceeds DV_CAP %d B", fb.Name, capB), "shrink dev cave")
		}
		if sp.on["dev"] {
			for _, s := range []string{"dv_img", "dv_mem", "dv_refused"} {
				if !bytes.Contains(a.Syms, []byte("OCC_"+s+" equ ")) {
					bad(fb.Name+" missing "+s, "keep "+s+" in src/dev/dv_mem.c")
				}
			}
			cf, err := fb.facts(ctx)
			if err != nil {
				return nil, err
			}
			var needle [4]byte
			binary.LittleEndian.PutUint32(needle[:], uint32(capB))
			found := false
			for _, f := range cf.funcs(".all") {
				if strings.HasPrefix(f.Name, "dv_") {
					if lo := a.Raw + (f.VA - sp.r.Image.Org); lo >= 0 && lo+f.Size <= int64(len(a.Xbe)) && bytes.Contains(a.Xbe[lo:lo+f.Size], needle[:]) {
						found = true
						break
					}
				}
			}
			if !found {
				bad(xsp("%s: DV_CAP 0x%x not found in dv_* code", fb.Name, capB), "check dv_take in src/dev/dv_mem.c")
			}
		}
		e.Note("dev-cap", "%s: DV_CAP %d B, static dev %d B (%.1f%%)", fb.Name, capB, img, 100*float64(img)/float64(capB))
	}
	return out, nil
}

func checkFolders(_ context.Context, e *Env) ([]Finding, error) {
	st, err := needStage(e)
	if err != nil {
		return nil, err
	}
	fb := st.head("release")
	if fb == nil || fb.A == nil {
		return nil, nil
	}
	if len(fb.A.Deps) == 0 {
		return nil, errors.New("release build left no -MD deps")
	}
	var out []Finding
	n, inSrc := 0, 0
	for _, l := range strings.Split(trimS(fb.A.Deps), "\n") {
		n++
		p := path.Clean(l)
		if strings.HasPrefix(p, "src/") {
			inSrc++
		}
		if strings.HasPrefix(p, "src/dev/") || strings.HasPrefix(p, "src/playtest/") {
			out = append(out, Finding{File: p, Rule: "folders", Msg: "release opens " + p, Fix: "keep dev/playtest out of release"})
		}
	}
	if inSrc == 0 {
		return nil, ef("none of %d release deps under src/", n)
	}
	e.Note("folders", "release: %d deps (%d under src/), 0 in dev/playtest", n, inSrc)
	return out, nil
}

func checkKernelPair(ctx context.Context, e *Env) ([]Finding, error) {
	st, err := needStage(e)
	if err != nil {
		return nil, err
	}
	b, err := e.Read(ctx, kernelPinFile)
	if err != nil {
		return nil, nil
	}
	pin, err := parseKernelPin(string(b))
	if err != nil {
		return []Finding{{File: kernelPinFile, Rule: "kernel-pair", Msg: err.Error(), Fix: "fix src/recipe/kernel.tsv"}}, nil
	}
	if _, _, err := pin.findBytes(); err != nil {
		return nil, err
	}
	var out []Finding
	bad := func(msg, fix string) {
		out = append(out, Finding{File: kernelPinFile, Rule: "kernel-pair", Msg: msg, Fix: fix})
	}
	for _, fb := range st.Head {
		if fb.Err != nil || fb.A == nil {
			continue
		}
		sec, err := findKernelSection(fb.A.Xbe)
		if err != nil {
			return nil, err
		}
		fpPin := pin.forFlavour(fb.Name)
		if sec == nil || sec.Flags != kernelSecFlags || sec.VA < fb.A.VA+fb.A.CaveRS {
			bad(fb.Name+": invalid or missing H7KRNL section", "rebuild without --no-kernel")
			continue
		}
		raw, err := sec.bytes(fb.A.Xbe, fpPin.Size)
		if err != nil || sha256hex(raw) != fpPin.SHA {
			bad(fb.Name+": H7KRNL bytes mismatch pin "+short(fpPin.SHA), "register kernel via h7 kernel FILE")
			continue
		}
		if fb.Name == "release" || fb.Name == "playtest" {
			if kd := kernelStoreDir(); kd != "" {
				if mp, merr := os.ReadFile(filepath.Join(kd, fpPin.SHA+".map")); merr == nil {
					if kerr := checkKernelMapKProf(string(mp)); kerr != nil {
						bad(fb.Name+": "+kerr.Error(), "rebuild with -kprof 0 and re-register kernel via h7 kernel")
					}
				}
			}
		}
		e.Note("kernel-pair", "%s: H7KRNL 0x%x (%d B, flags 0, sha256 %s)", fb.Name, sec.VA, fpPin.Size, short(fpPin.SHA))
	}
	ls, err := e.Git(ctx, "ls-tree", "-r", "-l", "HEAD")
	if err != nil {
		return nil, err
	}
	for _, l := range strings.Split(string(ls), "\n") {
		meta, p, ok := strings.Cut(l, "\t")
		if !ok {
			continue
		}
		f := strings.Fields(meta)
		if len(f) < 4 {
			continue
		}
		if n, err := strconv.ParseInt(f[3], 10, 64); err == nil && (n == pin.Size || n == pin.PlaytestSize || n == pin.DevSize) {
			if blob, err := e.Git(ctx, "cat-file", "blob", f[2]); err == nil &&
				(pin.matches(blob) ||
					(pin.hasPlaytestPin() && pin.forFlavour("playtest").matches(blob)) ||
					(pin.hasDevPin() && pin.forFlavour("dev").matches(blob))) {
				out = append(out, Finding{File: p, Rule: "kernel-pair", Msg: "pinned kernel binary tracked in git", Fix: "git rm " + p})
			}
		}
	}
	return out, nil
}
