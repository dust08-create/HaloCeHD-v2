package main

import (
	"bufio"
	"bytes"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
)

//go:embed data/user_names.deny
var userNameDeny string

//go:embed data/commit_emails.allow
var emailAllow string

var (
	localPathRe      = regexp.MustCompile(`(?i)(?:\b[a-z]:[\\/]+(?:users)|/[a-z]/users|/mnt/[a-z]/users|(?:^|[\s"'=(])/(?:users|home))[\\/]+([^\\/\s"'<>|:*?$%{}()\[\],;]+)`)
	placeholderUsers = setOf("user", "users", "me", "you", "name", "username", "public", "default", "all", "x", "foo", "agent", "runner", "claude", "owner", "$user")
	wordRe           = regexp.MustCompile(`[A-Za-z0-9_]+`)
	textSuffixes     = []string{".md", ".tsv", ".toml", ".json", ".txt", ".c", ".h", ".py", ".rs", ".sh", ".ld", ".yml", ".go"}
)

const (
	hookPath       = "tools/hooks/pre-push"
	mapModulesJSON = "docs/modules/modules.json"
	mapEntriesTOML = "docs/modules/entries.toml"
)

func init() {
	ccInputs := make([]string, len(textSuffixes))
	for i, s := range textSuffixes {
		ccInputs[i] = "**/*" + s
	}
	registerCheck(&Check{ID: "owners", Short: "every src/ file has exactly one module owner in docs/modules/modules.json", Rule: "D-arch-2", Inputs: []string{"src/**", mapModulesJSON, mapEntriesTOML}, Run: checkOwners})
	registerCheck(&Check{ID: "push-hook", Short: "tools/hooks/pre-push refuses direct pushes to main and v1", Rule: "D-proc-42", Inputs: []string{"tools/hooks/**"}, Run: checkPushHook})
	registerCheck(&Check{ID: "exec-bit", Short: "tracked tools/**/*.sh and tools/hooks/* keep git mode 100755", Rule: "#155", Inputs: []string{"tools/**/*.sh", "tools/hooks/**"}, Run: checkExecBit})
	registerCheck(&Check{ID: "local_path", Short: "no local user folder or owner username in changed text files", Rule: "#9", Always: true, AlwaysWhy: "privacy scan on changed files", Run: checkLocalPath})
	registerCheck(&Check{ID: "emails", Short: "every commit author and committer email is on the allowlist", Rule: "D-proc-103", Always: true, AlwaysWhy: "privacy scan on commit range", Run: checkEmails})
	registerCheck(&Check{ID: "control_char", Short: "no stray ASCII control bytes in changed text files", Rule: "#209", Inputs: ccInputs, Run: checkControlChar})
	registerCheck(&Check{ID: "no-python", Short: "no .py/.pyw/.pyi files added outside oxos/", Rule: "D-proc-142", Inputs: []string{"**/*.[pP][yY]", "**/*.[pP][yY][wWiI]"}, Run: checkNoPython})
	registerCheck(&Check{ID: "gotest", Short: "go test passes for changed Go packages under tools/", Rule: "#818", Inputs: []string{"**/*.go", "go.mod", "go.sum"}, Run: checkGoTest})
}

// ---- owners ----

func fnmatch(pattern, name string) bool {
	// Python fnmatch style where '*' crosses '/'.
	var re strings.Builder
	re.WriteString("^")
	for i := 0; i < len(pattern); i++ {
		switch c := pattern[i]; c {
		case '*':
			re.WriteString(".*")
		case '?':
			re.WriteByte('.')
		default:
			re.WriteString(regexp.QuoteMeta(string(c)))
		}
	}
	re.WriteString("$")
	ok, _ := regexp.MatchString(re.String(), name)
	return ok
}

func judgeOwners(srcFiles []string, modulesText, entriesText string) []Finding {
	var raw map[string][]string
	if err := json.Unmarshal([]byte(modulesText), &raw); err != nil {
		return []Finding{{File: mapModulesJSON, Rule: "owners", Msg: "unreadable JSON: " + err.Error(), Fix: "fix " + mapModulesJSON}}
	}
	var out []Finding
	for _, p := range srcFiles {
		var own []string
		for mod, globs := range raw {
			for _, g := range globs {
				if fnmatch(g, p) {
					own = append(own, mod)
					break
				}
			}
		}
		slices.Sort(own)
		if len(own) == 0 {
			out = append(out, Finding{File: p, Rule: "owners", Msg: "has 0 module owners", Fix: "add to one module in " + mapModulesJSON})
		} else if len(own) > 1 {
			out = append(out, Finding{File: p, Rule: "owners", Msg: xsp("has %d module owners (%s)", len(own), strings.Join(own, ", ")), Fix: "narrow globs in " + mapModulesJSON})
		}
	}
	for i, l := range strings.Split(normNL(entriesText), "\n") {
		l = strings.TrimSpace(l)
		if l == "" || strings.HasPrefix(l, "#") {
			continue
		}
		k, v, ok := strings.Cut(l, "=")
		k, v = strings.TrimSpace(k), strings.TrimSpace(v)
		var arr []string
		if !ok || k == "" || json.Unmarshal([]byte(v), &arr) != nil {
			out = append(out, Finding{File: mapEntriesTOML, Line: i + 1, Rule: "owners", Msg: "malformed entries.toml row", Fix: `use module = ["sym", ...]`})
			continue
		}
		if _, exists := raw[k]; !exists {
			out = append(out, Finding{File: mapEntriesTOML, Line: i + 1, Rule: "owners", Msg: "unknown module " + k, Fix: "add " + k + " to " + mapModulesJSON})
		}
	}
	return out
}

func checkOwners(ctx context.Context, e *Env) ([]Finding, error) {
	t, err := treeOf(ctx, e)
	if err != nil {
		return nil, err
	}
	mText, err := t.Text(ctx, mapModulesJSON)
	if err != nil {
		return []Finding{{File: mapModulesJSON, Rule: "owners", Msg: "missing " + mapModulesJSON, Fix: "create " + mapModulesJSON}}, nil
	}
	eText, err := t.Text(ctx, mapEntriesTOML)
	if err != nil {
		return []Finding{{File: mapEntriesTOML, Rule: "owners", Msg: "missing " + mapEntriesTOML, Fix: "create " + mapEntriesTOML}}, nil
	}
	return judgeOwners(t.Under("src", ""), mText, eText), nil
}

// ---- push-hook ----

func findShell() (string, error) {
	if p, err := exec.LookPath("sh"); err == nil {
		return p, nil
	}
	var cands []string
	if g, err := exec.LookPath("git"); err == nil {
		if r, err := filepath.EvalSymlinks(g); err == nil {
			root := filepath.Dir(filepath.Dir(r))
			cands = append(cands, fp(root, "bin", "bash.exe"), fp(root, "usr", "bin", "sh.exe"), fp(filepath.Dir(root), "bin", "bash.exe"))
		}
	}
	for _, v := range []string{"ProgramFiles", "ProgramW6432"} {
		if d := os.Getenv(v); d != "" {
			cands = append(cands, fp(d, "Git", "bin", "bash.exe"))
		}
	}
	bad := strings.ToLower(fp(os.Getenv("SystemRoot"), "System32"))
	for _, c := range cands {
		if fileExists(c) && !strings.HasPrefix(strings.ToLower(c), bad) {
			return c, nil
		}
	}
	return "", errors.New("no POSIX shell found (install Git for Windows or put sh on PATH)")
}

func checkPushHook(ctx context.Context, e *Env) ([]Finding, error) {
	body, err := e.Read(ctx, hookPath)
	if err != nil {
		return []Finding{{File: hookPath, Rule: "push-hook", Msg: "missing " + hookPath, Fix: "restore " + hookPath}}, nil
	}
	sh, err := findShell()
	if err != nil {
		return nil, err
	}
	dir, err := os.MkdirTemp("", "h7-hook-")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(dir)
	hook := fp(dir, "pre-push")
	if err := os.WriteFile(hook, bytes.ReplaceAll(body, []byte("\r"), nil), 0o755); err != nil {
		return nil, err
	}
	sha := strings.Repeat("a", 40)
	cases := []struct {
		name, line string
		wantExit   int
		wantErr    string
	}{
		{"push to main", "refs/heads/work " + sha + " refs/heads/main " + sha, 1, "pull request"},
		{"push to v1", "refs/heads/work " + sha + " refs/heads/v1 " + sha, 1, "pull request"},
		{"push to work branch", "refs/heads/work " + sha + " refs/heads/task-5 " + sha, 0, ""},
		{"push to main-fix", "refs/heads/work " + sha + " refs/heads/main-fix " + sha, 0, ""},
		{"delete main", "(delete) " + strings.Repeat("0", 40) + " refs/heads/main " + sha, 1, ""},
	}
	var out []Finding
	for _, tc := range cases {
		_, se, err := runCmd(ctx, dir, []byte(tc.line+"\n"), sh, filepath.ToSlash(hook), "origin", "url")
		code := 0
		var ee *exec.ExitError
		if errors.As(err, &ee) {
			code = ee.ExitCode()
		} else if err != nil {
			out = append(out, Finding{File: hookPath, Rule: "push-hook", Msg: tc.name + ": " + err.Error(), Fix: "fix " + hookPath})
			continue
		}
		if code != tc.wantExit || (tc.wantErr != "" && !strings.Contains(string(se), tc.wantErr)) {
			out = append(out, Finding{File: hookPath, Rule: "push-hook", Msg: xsp("%s: exit %d (want %d)", tc.name, code, tc.wantExit), Fix: "refuse pushes to refs/heads/main and refs/heads/v1"})
		}
	}
	return out, nil
}

// ---- exec-bit ----

func judgeModes(records string) []Finding {
	var out []Finding
	for _, rec := range strings.Split(records, "\x00") {
		meta, p, ok := strings.Cut(rec, "\t")
		if !ok || !((strings.HasPrefix(p, "tools/") && strings.HasSuffix(p, ".sh")) || strings.HasPrefix(p, "tools/hooks/")) {
			continue
		}
		mode, _, _ := strings.Cut(meta, " ")
		if mode != "120000" && mode != "100755" {
			out = append(out, Finding{File: p, Rule: "exec-bit", Msg: "git mode " + mode + " != 100755", Fix: "git update-index --chmod=+x " + p})
		}
	}
	return out
}

func checkExecBit(ctx context.Context, e *Env) ([]Finding, error) {
	args := []string{"ls-files", "-s", "-z", "--", "tools"}
	if e.Mode == ModeGate {
		args = []string{"ls-tree", "-r", "-z", "HEAD", "--", "tools"}
	}
	out, err := e.Git(ctx, args...)
	if err != nil {
		return nil, err
	}
	return judgeModes(string(out)), nil
}

// ---- privacy: local_path, emails, control_char, no-python ----

func emailDigest(s string) string { return sha256hex([]byte(strings.ToLower(s))) }

func parseAllow(text string) map[string]bool {
	out := map[string]bool{}
	for _, ln := range dataLines(text, strings.TrimSpace, true) {
		out[strings.ToLower(strings.Fields(ln.text)[0])] = true
	}
	return out
}

func localPathHitsWith(body []byte, deny, memo map[string]bool) (lines []int, kinds []string) {
	if bytes.IndexByte(body[:min(len(body), 8000)], 0) >= 0 {
		return nil, nil
	}
	low := bytes.ToLower(body)
	mayPath := bytes.Contains(low, []byte("users")) || bytes.Contains(low, []byte("home"))
	for i, l := range strings.Split(string(body), "\n") {
		hit := ""
		if mayPath {
			for _, m := range localPathRe.FindAllStringSubmatch(l, -1) {
				if !placeholderUsers[strings.ToLower(m[1])] {
					hit = "a local user folder"
				}
			}
		}
		if hit == "" && len(deny) > 0 {
			for _, w := range wordRe.FindAllString(l, -1) {
				d, ok := memo[w]
				if !ok {
					d = deny[emailDigest(w)]
					memo[w] = d
				}
				if d {
					hit = "the owner's username"
					break
				}
			}
		}
		if hit != "" {
			lines, kinds = append(lines, i+1), append(kinds, hit)
		}
	}
	return
}

func checkLocalPath(ctx context.Context, e *Env) ([]Finding, error) {
	paths, err := gatePaths(ctx, e)
	if err != nil {
		return nil, err
	}
	bodies, err := e.ReadMany(ctx, paths)
	if err != nil {
		return nil, err
	}
	deny := parseAllow(userNameDeny)
	type hit struct {
		lines []int
		kinds []string
	}
	hits := make([]hit, len(bodies))
	workers := min(max(runtime.NumCPU(), 1), 8)
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			memo := map[string]bool{}
			for i := w; i < len(bodies); i += workers {
				hits[i].lines, hits[i].kinds = localPathHitsWith(bodies[i], deny, memo)
			}
		}(w)
	}
	wg.Wait()
	var out []Finding
	for i, h := range hits {
		if len(h.lines) > 0 {
			out = append(out, Finding{
				File: paths[i], Line: h.lines[0], Rule: "local_path",
				Msg: xsp("%d line(s) hold %s", len(h.lines), h.kinds[0]),
				Fix: "replace with a placeholder path (e.g. C:/Users/USER/...)",
			})
		}
	}
	return out, nil
}

func judgeEmails(log, allowText string) ([]Finding, error) {
	allow := parseAllow(allowText)
	var out []Finding
	for _, line := range strings.Split(normNL(log), "\n") {
		if line == "" {
			continue
		}
		f := strings.Split(line, "\t")
		if len(f) != 3 {
			return nil, ef("unreadable git log line %q", line)
		}
		for i, role := range []string{"author", "committer"} {
			if !allow[emailDigest(f[i+1])] {
				out = append(out, Finding{
					Rule: "emails",
					Msg:  xsp("commit %s %s email %q not on allowlist", short(f[0]), role, f[i+1]),
					Fix:  "use an allowlisted git user.email and amend/rebase",
				})
			}
		}
	}
	return out, nil
}

func checkEmails(ctx context.Context, e *Env) ([]Finding, error) {
	if len(parseAllow(emailAllow)) == 0 {
		return []Finding{{File: "tools/h7/data/commit_emails.allow", Rule: "emails", Msg: "allowlist is empty", Fix: "restore commit_emails.allow"}}, nil
	}
	out, err := e.Git(ctx, "log", "--format=%H%x09%ae%x09%ce", e.MergeBase+"..HEAD", "--")
	if err != nil {
		return nil, err
	}
	return judgeEmails(string(out), emailAllow)
}

func controlChars(text []byte) (line, col []int, val []byte) {
	l, c := 1, 0
	for _, b := range text {
		c++
		if b == '\n' {
			l, c = l+1, 0
		} else if b < 0x20 && b != '\t' && b != '\r' {
			line, col, val = append(line, l), append(col, c), append(val, b)
		}
	}
	return
}

func checkControlChar(ctx context.Context, e *Env) ([]Finding, error) {
	var paths []string
	for _, ch := range e.Changes {
		if ch.Status != 'D' && slices.Contains(textSuffixes, path.Ext(ch.Path)) {
			paths = append(paths, ch.Path)
		}
	}
	bodies, err := e.ReadMany(ctx, paths)
	if err != nil {
		return nil, err
	}
	var out []Finding
	for i, body := range bodies {
		if line, col, val := controlChars(body); len(val) > 0 {
			out = append(out, Finding{
				File: paths[i], Line: line[0], Rule: "control_char",
				Msg: xsp("%d control byte(s); first 0x%02x col %d", len(val), val[0], col[0]),
				Fix: "remove stray ASCII control bytes",
			})
		}
	}
	return out, nil
}

func isPython(p string) bool {
	ext := strings.ToLower(path.Ext(p))
	return ext == ".py" || ext == ".pyw" || ext == ".pyi"
}

func judgeNoPython(changes []Change) []Finding {
	var out []Finding
	for _, c := range changes {
		if !isPython(c.Path) || strings.HasPrefix(c.Path, "oxos/") {
			continue
		}
		if c.Status == 'A' || c.Status == 'C' || (c.Status == 'R' && !isPython(c.Old)) {
			out = append(out, Finding{File: c.Path, Rule: "no-python", Msg: "added Python file", Fix: "write PC tooling in Go under tools/"})
		}
	}
	return out
}

func checkNoPython(_ context.Context, e *Env) ([]Finding, error) {
	return judgeNoPython(e.Changes), nil
}

// ---- gotest ----

func goTestTargets(changes []Change, whole bool) []string {
	dirs := map[string]bool{}
	touched := false
	for _, c := range changes {
		for _, p := range []string{c.Path, c.Old} {
			if p == "" {
				continue
			}
			if p == "go.mod" || p == "go.sum" {
				touched, whole = true, true
				continue
			}
			if path.Ext(p) != ".go" {
				continue
			}
			d := path.Dir(p)
			if (d != "tools" && !strings.HasPrefix(d, "tools/")) || strings.Contains(d+"/", "/testdata/") {
				continue
			}
			touched = true
			dirs[d] = true
		}
	}
	if !touched {
		if whole {
			return []string{"./tools/..."}
		}
		return nil
	}
	if whole {
		return []string{"./tools/..."}
	}
	var out []string
	for d := range dirs {
		out = append(out, "./"+d)
	}
	slices.Sort(out)
	return out
}

func checkGoTest(ctx context.Context, e *Env) ([]Finding, error) {
	args := goTestTargets(e.Changes, len(e.Changes) == 0)
	if len(args) == 0 {
		return nil, nil
	}
	prog, env := goTool(selfStarts(e.Root)...)
	if prog == "" {
		return nil, ef("go toolchain not found")
	}
	cmdArgs := append([]string{"test", "-short", "-trimpath", "-ldflags=-s -w", "-count=1"}, args...)
	out, err := runGo(ctx, e.Root, prog, env, cmdArgs...)
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	if err == nil {
		for _, l := range strings.Split(normNL(string(out)), "\n") {
			if f := strings.Split(l, "\t"); len(f) >= 3 && strings.TrimSpace(f[0]) == "ok" {
				if sec, ok := strings.CutSuffix(strings.TrimSpace(f[2]), "s"); ok {
					if v, perr := strconv.ParseFloat(sec, 64); perr == nil {
						e.Note("gotest", "%s: %.2fs", strings.TrimSpace(f[1]), v)
					}
				}
			}
		}
		return nil, nil
	}
	var fs []Finding
	sc := bufio.NewScanner(bytes.NewReader(out))
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		l := strings.TrimRight(sc.Text(), "\r")
		if strings.HasPrefix(l, "--- FAIL") || strings.HasPrefix(l, "FAIL\t") || strings.HasPrefix(l, "panic:") {
			fs = append(fs, Finding{Rule: "gotest", Msg: l, Fix: "run `go test " + strings.Join(args, " ") + "` and fix failing tests"})
			if len(fs) >= 12 {
				break
			}
		}
	}
	if len(fs) == 0 {
		msg := trimS(out)
		if len(msg) > 600 {
			msg = msg[:600] + " ..."
		}
		fs = append(fs, Finding{Rule: "gotest", Msg: "go test failed: " + msg, Fix: "run `go test " + strings.Join(args, " ") + "`"})
	}
	return fs, nil
}
