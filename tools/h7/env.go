package main

import (
	"bytes"
	"context"
	"errors"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
)

type Mode int

const (
	ModeCheck Mode = iota
	ModeGate
)

type Change struct {
	Status    byte
	Path, Old string
}

type Decision struct {
	Check   *Check
	Run     bool
	Because string
}

type Env struct {
	Root, Base, BaseSHA, MergeBase, Head string
	Mode                                 Mode
	Changes                              []Change
	Clock                                Clock
	Merged                               bool

	notesMu  sync.Mutex
	notes    map[string][]string
	stage    atomic.Pointer[buildStage]
	treeOnce sync.Once
	tree     *fileTree
	treeErr  error
}

func (e *Env) Note(id, format string, a ...any) {
	e.notesMu.Lock()
	defer e.notesMu.Unlock()
	if e.notes == nil {
		e.notes = map[string][]string{}
	}
	e.notes[id] = append(e.notes[id], xsp(format, a...))
}

func (e *Env) takeNotes(id string) []string {
	e.notesMu.Lock()
	defer e.notesMu.Unlock()
	n := e.notes[id]
	delete(e.notes, id)
	return n
}

func (e *Env) Git(ctx context.Context, args ...string) ([]byte, error) {
	return gitIn(ctx, e.Root, args...)
}

func gitIn(ctx context.Context, dir string, args ...string) ([]byte, error) {
	so, se, err := runCmd(ctx, dir, nil, "git", args...)
	if err != nil {
		if ctx.Err() != nil {
			return so, ctx.Err()
		}
		return so, ef("git %s: %w: %s", strings.Join(args, " "), err, trimS(se))
	}
	return so, nil
}

func gitLine(ctx context.Context, root string, args ...string) (string, bool) {
	b, err := gitIn(ctx, root, args...)
	return strings.TrimRight(string(b), "\r\n "), err == nil
}

func (e *Env) Read(ctx context.Context, rel string) ([]byte, error) {
	if e.Mode == ModeGate {
		return e.Git(ctx, "cat-file", "blob", "HEAD:"+rel)
	}
	return os.ReadFile(filepath.Join(e.Root, filepath.FromSlash(rel)))
}

func (e *Env) ReadMany(ctx context.Context, rels []string) ([][]byte, error) {
	out := make([][]byte, len(rels))
	if e.Mode != ModeGate {
		for i, r := range rels {
			b, err := e.Read(ctx, r)
			if err != nil {
				return nil, ef("read %s: %v", r, err)
			}
			out[i] = b
		}
		return out, nil
	}
	if len(rels) == 0 {
		return out, nil
	}
	var in bytes.Buffer
	for _, r := range rels {
		in.WriteString("HEAD:" + r + "\n")
	}
	so, se, err := runCmd(ctx, e.Root, in.Bytes(), "git", "cat-file", "--batch")
	if err != nil {
		return nil, ef("git cat-file --batch: %v: %s", err, trimS(se))
	}
	b := so
	for i, r := range rels {
		nl := bytes.IndexByte(b, '\n')
		if nl < 0 {
			return nil, ef("cat-file --batch truncated before %s", r)
		}
		f := strings.Fields(string(b[:nl]))
		n, err := strconv.Atoi(func() string {
			if len(f) == 3 && f[1] == "blob" {
				return f[2]
			}
			return ""
		}())
		if err != nil || len(b) < nl+1+n+1 {
			return nil, ef("cat-file --batch bad blob for %s", r)
		}
		out[i], b = b[nl+1:nl+1+n], b[nl+1+n+1:]
	}
	return out, nil
}

func parseNameStatus(b []byte) ([]Change, error) {
	toks := splitNul(b)
	var out []Change
	for i := 0; i < len(toks); {
		if toks[i] == "" {
			return nil, ef("empty status in name-status")
		}
		st := toks[i][0]
		if st == 'R' || st == 'C' {
			if i+3 > len(toks) {
				return nil, ef("truncated rename")
			}
			out, i = append(out, Change{st, toks[i+2], toks[i+1]}), i+3
		} else {
			if i+2 > len(toks) {
				return nil, ef("truncated entry")
			}
			out, i = append(out, Change{st, toks[i+1], ""}), i+2
		}
	}
	return out, nil
}

func matchGlob(pattern, name string) bool {
	return matchSegs(strings.Split(pattern, "/"), strings.Split(name, "/"))
}

func matchSegs(p, n []string) bool {
	for len(p) > 0 {
		if p[0] == "**" {
			for len(p) > 1 && p[1] == "**" {
				p = p[1:]
			}
			if len(p) == 1 {
				return true
			}
			for i := 0; i <= len(n); i++ {
				if matchSegs(p[1:], n[i:]) {
					return true
				}
			}
			return false
		}
		if len(n) == 0 {
			return false
		}
		if ok, err := path.Match(p[0], n[0]); err != nil || !ok {
			return false
		}
		p, n = p[1:], n[1:]
	}
	return len(n) == 0
}

func Select(checks []*Check, changes []Change, named []string, all bool) []Decision {
	isNamed := setOf(named...)
	out := make([]Decision, len(checks))
	for i, c := range checks {
		d := Decision{Check: c}
		switch {
		case isNamed[c.ID]:
			d.Run, d.Because = true, "named"
		case len(named) > 0:
			d.Because = "not named"
		case all:
			d.Run, d.Because = true, "--all"
		case c.Always:
			d.Run, d.Because = true, "always: "+c.AlwaysWhy
		default:
			for _, ch := range changes {
				if ch.Status != 'D' && slices.ContainsFunc(c.Inputs, func(g string) bool { return matchGlob(g, ch.Path) }) {
					d.Run, d.Because = true, "changed: "+ch.Path
					break
				}
			}
			if !d.Run {
				d.Because = "unchanged"
			}
		}
		out[i] = d
	}
	for _, d := range out {
		if d.Run && d.Check.Needs != "" {
			for i := range out {
				if out[i].Check.ID == d.Check.Needs && !out[i].Run {
					out[i].Run, out[i].Because = true, "needed by "+d.Check.ID
				}
			}
		}
	}
	return out
}

func prepare(ctx context.Context, dir, base string, mode Mode, clk Clock) (*Env, *Report, error) {
	name := "check"
	if mode == ModeGate {
		name = "gate"
	}
	refuse := func(f string, a ...any) (*Env, *Report, error) {
		return nil, &Report{Command: name, Verdict: VRefused, Message: xsp(f, a...)}, nil
	}
	if dir == "" {
		dir = "."
	}
	top, err := gitIn(ctx, dir, "rev-parse", "--show-toplevel")
	if err != nil {
		if errors.Is(err, exec.ErrNotFound) {
			return nil, nil, ef("git not found: %w", err)
		}
		return refuse("not inside a git repo (%v)", err)
	}
	e := &Env{Root: trimS(top), Base: base, Mode: mode, Clock: clk}
	rev := func(r string) (string, bool) {
		return gitLine(ctx, e.Root, "rev-parse", "--verify", "--quiet", r+"^{commit}")
	}
	var ok bool
	if e.Head, ok = rev("HEAD"); !ok {
		return refuse("HEAD does not resolve")
	}
	if mode == ModeGate {
		_ = os.Remove(stampPath(e.Root, e.Head))
	}
	if e.BaseSHA, ok = rev(base); !ok {
		return refuse("base %q does not resolve", base)
	}
	if e.MergeBase, ok = gitLine(ctx, e.Root, "merge-base", base, "HEAD"); !ok {
		return refuse("no merge base between %s and HEAD", base)
	}
	args := []string{"diff", "--name-status", "-z", "-M", e.MergeBase}
	if mode == ModeGate {
		if st, err := e.Git(ctx, "status", "--porcelain", "--untracked-files=no"); err != nil {
			return nil, nil, err
		} else if trimS(st) != "" {
			return refuse("tracked files modified; commit or stash before gate")
		}
		args = append(args, "HEAD")
	}
	d, err := e.Git(ctx, args...)
	if err != nil {
		return nil, nil, err
	}
	if e.Changes, err = parseNameStatus(d); err != nil {
		return nil, nil, err
	}
	if mode == ModeCheck {
		if u, err := e.Git(ctx, "ls-files", "--others", "--exclude-standard", "-z"); err == nil {
			for _, p := range splitNul(u) {
				e.Changes = append(e.Changes, Change{'A', p, ""})
			}
		}
	}
	return e, nil, nil
}

func gatePaths(ctx context.Context, e *Env) ([]string, error) {
	if e.Mode != ModeGate {
		var paths []string
		for _, ch := range e.Changes {
			if ch.Status != 'D' {
				paths = append(paths, ch.Path)
			}
		}
		return paths, nil
	}
	ls, err := e.Git(ctx, "ls-tree", "-r", "-z", "--name-only", "HEAD")
	return splitNul(ls), err
}

type fileTree struct {
	e     *Env
	files []string
	set   map[string]bool
	mu    sync.Mutex
	cache map[string]string
}

func treeOf(ctx context.Context, e *Env) (*fileTree, error) {
	e.treeOnce.Do(func() {
		var files []string
		if e.Mode == ModeGate {
			out, err := e.Git(ctx, "ls-tree", "-r", "-z", "--name-only", "HEAD")
			if err != nil {
				e.treeErr = err
				return
			}
			files = splitNul(out)
		} else {
			out, err := e.Git(ctx, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
			if err != nil {
				e.treeErr = err
				return
			}
			for _, p := range splitNul(out) {
				if fileExists(filepath.Join(e.Root, filepath.FromSlash(p))) {
					files = append(files, p)
				}
			}
		}
		slices.Sort(files)
		files = slices.Compact(files)
		e.tree = &fileTree{e: e, files: files, set: setOf(files...), cache: map[string]string{}}
	})
	return e.tree, e.treeErr
}

func (t *fileTree) Under(prefix string, exts ...string) []string {
	if prefix != "" && !strings.HasSuffix(prefix, "/") {
		prefix += "/"
	}
	var out []string
	for _, f := range t.files {
		if prefix != "" && !strings.HasPrefix(f, prefix) {
			continue
		}
		if len(exts) == 0 || (len(exts) == 1 && exts[0] == "") || slices.Contains(exts, strings.ToLower(path.Ext(f))) {
			out = append(out, f)
		}
	}
	return out
}

func (t *fileTree) Prefetch(ctx context.Context, rels []string) error {
	t.mu.Lock()
	var miss []string
	for _, r := range rels {
		if _, ok := t.cache[r]; !ok && t.set[r] {
			miss = append(miss, r)
		}
	}
	t.mu.Unlock()
	if len(miss) == 0 {
		return nil
	}
	bodies, err := t.e.ReadMany(ctx, miss)
	if err != nil {
		return err
	}
	t.mu.Lock()
	for i, r := range miss {
		t.cache[r] = normNL(string(bodies[i]))
	}
	t.mu.Unlock()
	return nil
}

func (t *fileTree) Text(ctx context.Context, rel string) (string, error) {
	t.mu.Lock()
	if s, ok := t.cache[rel]; ok {
		t.mu.Unlock()
		return s, nil
	}
	t.mu.Unlock()
	b, err := t.e.Read(ctx, rel)
	if err != nil {
		return "", err
	}
	s := normNL(string(b))
	t.mu.Lock()
	t.cache[rel] = s
	t.mu.Unlock()
	return s, nil
}
