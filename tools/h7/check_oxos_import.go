package main

import (
	"bytes"
	"context"
	_ "embed"
	"path"
	"regexp"
	"strings"
)

//go:embed data/oxos_import.allow
var oxosImportAllow string

const (
	oxosRoot    = "oxos/"
	oxosBlobMax = 64 * 1024
)

var (
	oxosHexRun   = regexp.MustCompile(`[0-9A-Fa-f]{32,}`)
	oxosByteList = regexp.MustCompile(`(?:0[xX][0-9A-Fa-f]{2}\s*,\s*){15}0[xX][0-9A-Fa-f]{2}`)
	oxosSpaced   = regexp.MustCompile(`(?:\b[0-9A-Fa-f]{2}\b[ \t]){15}\b[0-9A-Fa-f]{2}\b`)
	oxosB64      = regexp.MustCompile(`[A-Za-z0-9+/]{40,}={0,2}`)
	oxosDigit    = regexp.MustCompile(`[0-9]`)
	oxosUpper    = regexp.MustCompile(`[A-Z]`)
	oxosLower    = regexp.MustCompile(`[a-z]`)

	oxosBannedExt    = setOf(".bin", ".rom", ".xbe", ".img", ".iso", ".qcow2", ".cab", ".dll", ".elf", ".o", ".mpg", ".png", ".jpg", ".jpeg", ".gif")
	oxosBannedPrefix = []string{"spec/stock/01_boot.md", "tools/mkbios.py", "third_party/xbox_trainers/", "third_party/cromwell/",
		"tools/mcpx_dump/", "build/", "xbox_files/", "xiso/", "xemu_state/"}
)

func init() {
	registerCheck(&Check{
		ID:        "oxos-import",
		Short:     "no key pattern, binary blob, or audit-excluded path under oxos/ (GPL-2.0/public-repo boundary)",
		Rule:      "D-arch-297, #807",
		Always:    true,
		AlwaysWhy: "judges changed paths, oxos/ contents, and commit messages",
		Run:       checkOxosImport,
	})
}

func oxosAllowRules(text string) map[string]map[string]bool {
	out := map[string]map[string]bool{}
	for _, ln := range dataLines(text, strings.TrimSpace, true) {
		f := strings.Fields(ln.text)
		m := out[f[0]]
		if m == nil {
			m = map[string]bool{}
			out[f[0]] = m
		}
		for _, r := range f[1:] {
			m[r] = true
		}
	}
	return out
}

func oxosAllowed(allow map[string]map[string]bool, p, rule string) bool {
	for pre, rules := range allow {
		if (p == pre || (strings.HasSuffix(pre, "/") && strings.HasPrefix(p, pre))) && rules[rule] {
			return true
		}
	}
	return false
}

func oxosNameProblem(p string) string {
	base := path.Base(strings.ToLower(p))
	ext := path.Ext(base)
	switch {
	case base == "xboxkrnl.exe":
		return "a kernel image name"
	case strings.HasPrefix(base, "mcpx") && oxosBannedExt[ext]:
		return "an MCPX ROM or dump name"
	case strings.Contains(base, "key") && oxosBannedExt[ext], base == "eeprom.bin", base == "eeprom":
		return "a key or EEPROM dump name"
	case ext == ".rom":
		return "a ROM file type"
	}
	if strings.HasPrefix(p, oxosRoot) {
		rel := p[len(oxosRoot):]
		for _, pre := range oxosBannedPrefix {
			if rel == pre || (strings.HasSuffix(pre, "/") && strings.HasPrefix(rel, pre)) {
				return "an audit-excluded oxos/ path"
			}
		}
		switch {
		case ext == ".py":
			return "Python under oxos/ (use Go oxosbuild)"
		case oxosBannedExt[ext]:
			return "a banned binary/media file (" + ext + ")"
		case strings.Contains(base, "keys"):
			return "a *keys* filename"
		case strings.HasPrefix(base, "mcpx") && ext != ".md":
			return "an mcpx* filename"
		}
	}
	return ""
}

func oxosContentHits(body []byte, skip map[string]bool) (rules []string, lines []int) {
	for i, l := range strings.Split(string(body), "\n") {
		hit := ""
		switch {
		case !skip["hex"] && oxosHexRun.MatchString(l):
			hit = "hex"
		case !skip["bytes"] && (oxosByteList.MatchString(l) || oxosSpaced.MatchString(l)):
			hit = "bytes"
		case !skip["base64"]:
			for _, m := range oxosB64.FindAllString(l, -1) {
				if oxosDigit.MatchString(m) && oxosUpper.MatchString(m) && oxosLower.MatchString(m) && !strings.Contains(m, "//") && strings.ContainsAny(m, "+/=") {
					hit = "base64"
					break
				}
			}
		}
		if hit != "" {
			rules, lines = append(rules, hit), append(lines, i+1)
		}
	}
	return
}

func judgeOxosImport(paths []string, bodies [][]byte, allowText string) []Finding {
	allow := oxosAllowRules(allowText)
	var out []Finding
	for i, p := range paths {
		if why := oxosNameProblem(p); why != "" {
			out = append(out, Finding{File: p, Rule: "oxos-import", Msg: "disallowed path: " + why, Fix: "remove the file from the branch"})
			continue
		}
		if !strings.HasPrefix(p, oxosRoot) || i >= len(bodies) || bodies[i] == nil {
			continue
		}
		body := bodies[i]
		if bytes.IndexByte(body[:min(len(body), 8000)], 0) >= 0 {
			if len(body) >= oxosBlobMax && !oxosAllowed(allow, p, "blob") {
				out = append(out, Finding{File: p, Rule: "oxos-import", Msg: "binary blob >= 64 KiB under oxos/", Fix: "remove binary or allowlist with owner approval"})
			}
			continue
		}
		skip := map[string]bool{}
		for _, r := range []string{"hex", "bytes", "base64"} {
			skip[r] = oxosAllowed(allow, p, r)
		}
		if rules, lines := oxosContentHits(body, skip); len(rules) > 0 {
			out = append(out, Finding{
				File: p, Line: lines[0], Rule: "oxos-import",
				Msg: xsp("%d line(s) hold a key-like pattern (%s)", len(rules), rules[0]),
				Fix: "remove key material or allowlist public table data in tools/h7/data/oxos_import.allow",
			})
		}
	}
	return out
}

func checkOxosImport(ctx context.Context, e *Env) ([]Finding, error) {
	paths, err := gatePaths(ctx, e)
	if err != nil {
		return nil, err
	}
	var rd []string
	var idx []int
	for i, p := range paths {
		if strings.HasPrefix(p, oxosRoot) && oxosNameProblem(p) == "" {
			rd, idx = append(rd, p), append(idx, i)
		}
	}
	bodies, err := e.ReadMany(ctx, rd)
	if err != nil {
		return nil, err
	}
	all := make([][]byte, len(paths))
	for j, i := range idx {
		all[i] = bodies[j]
	}
	out := judgeOxosImport(paths, all, oxosImportAllow)
	log, err := e.Git(ctx, "log", "--format=%x01%H%x02%B", e.MergeBase+"..HEAD", "--")
	if err != nil {
		return nil, err
	}
	for _, rec := range strings.Split(string(log), "\x01") {
		sha, msg, _ := strings.Cut(rec, "\x02")
		if sha = strings.TrimSpace(sha); sha != "" {
			if rules, _ := oxosContentHits([]byte(msg), nil); len(rules) > 0 {
				out = append(out, Finding{Rule: "oxos-import", Msg: xsp("commit %s message holds key-like pattern (%s)", short(sha), rules[0]), Fix: "reword commit message"})
			}
		}
	}
	return out, nil
}
