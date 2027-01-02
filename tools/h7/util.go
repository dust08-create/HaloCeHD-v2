package main

import (
	"cmp"
	"context"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

const (
	repoOwner = "dust08-create"
	repoSlug  = "dust08-create/HaloCeHD-v2"
)

var (
	fp  = filepath.Join
	ef  = fmt.Errorf
	xsp = fmt.Sprintf
	xfp = fmt.Fprintf
)

// Clock abstracts time for deterministic tests.
type Clock interface {
	Now() time.Time
	After(d time.Duration) <-chan time.Time
}

type realClock struct{}

func (realClock) Now() time.Time                         { return time.Now() }
func (realClock) After(d time.Duration) <-chan time.Time { return time.After(d) }

func sha256hex(b []byte) string { return fmt.Sprintf("%x", sha256.Sum256(b)) }

func short(sha string) string {
	if len(sha) > 8 {
		return sha[:8]
	}
	return sha
}

func normNL(s string) string   { return strings.ReplaceAll(s, "\r\n", "\n") }
func trimS(b []byte) string    { return strings.TrimSpace(string(b)) }
func alignUp(v, a int64) int64 { return (v + a - 1) &^ (a - 1) }
func le32(v uint32) []byte     { return []byte{byte(v), byte(v >> 8), byte(v >> 16), byte(v >> 24)} }

func fileExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.Mode().IsRegular()
}

func dirExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.IsDir()
}

func absSlash(p string) string {
	a, _ := filepath.Abs(p)
	return filepath.ToSlash(cmp.Or(a, p))
}

func setOf(items ...string) map[string]bool {
	m := make(map[string]bool, len(items))
	for _, s := range items {
		m[s] = true
	}
	return m
}

func splitNul(b []byte) []string {
	s := strings.TrimRight(string(b), "\x00")
	if s == "" {
		return nil
	}
	return strings.Split(s, "\x00")
}

func firstLines(s string, n int) string {
	l := strings.Split(s, "\n")
	if len(l) > n {
		l = l[:n]
	}
	return strings.Join(l, " | ")
}

func isASCIIWord(c byte) bool {
	return c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '_'
}

func hasWord(list, v string) bool { return strings.Contains(list, " "+v+" ") }

func localAppDir() string {
	if d := os.Getenv("LOCALAPPDATA"); d != "" {
		return d
	}
	if h, err := os.UserHomeDir(); err == nil && h != "" {
		return filepath.Join(h, ".local", "share")
	}
	return ""
}

// kernelStoreDir is shared with xbx (%LOCALAPPDATA%/h7/kernel).
func kernelStoreDir() string {
	if d := localAppDir(); d != "" {
		return filepath.Join(d, "h7", "kernel")
	}
	return ""
}

// h7v2Local returns %LOCALAPPDATA%/h7v2/<name> for v2-isolated cache and lock files.
func h7v2Local(name string) string {
	if d := localAppDir(); d != "" {
		return filepath.Join(d, "h7v2", name)
	}
	return ""
}

// stateDir returns $H7_STATE if set, else %LOCALAPPDATA%/h7v2/state.
func stateDir() string {
	if d := os.Getenv("H7_STATE"); d != "" {
		return d
	}
	return h7v2Local("state")
}

// readValues reads key\tvalue integer pairs from <stateDir>/values.tsv.
func readValues() map[string]int64 {
	v := map[string]int64{}
	d := stateDir()
	if d == "" {
		return v
	}
	b, err := os.ReadFile(filepath.Join(d, "values.tsv"))
	if err != nil {
		return v
	}
	for _, l := range strings.Split(normNL(string(b)), "\n") {
		f := strings.Split(strings.TrimSpace(l), "\t")
		if len(f) == 2 {
			if n, err := strconv.ParseInt(f[1], 10, 64); err == nil {
				v[f[0]] = n
			}
		}
	}
	return v
}

// writeValuesMap atomically writes sorted key\tvalue rows to <stateDir>/values.tsv.
func writeValuesMap(v map[string]int64) error {
	d := stateDir()
	if d == "" {
		return nil
	}
	if err := os.MkdirAll(d, 0o755); err != nil {
		return err
	}
	lines := make([]string, 0, len(v))
	for k, n := range v {
		lines = append(lines, fmt.Sprintf("%s\t%d\n", k, n))
	}
	slices.Sort(lines)
	p := filepath.Join(d, "values.tsv")
	tmp := fmt.Sprintf("%s.%d.tmp", p, os.Getpid())
	if err := os.WriteFile(tmp, []byte(strings.Join(lines, "")), 0o644); err != nil {
		return err
	}
	_ = os.Remove(p)
	return os.Rename(tmp, p)
}

type dataLine struct {
	no   int
	text string
}

// dataLines strips comments and blank lines from an allowlist or table file.
func dataLines(text string, trim func(string) string, stripInlineComment bool) []dataLine {
	var out []dataLine
	for i, raw := range strings.Split(normNL(text), "\n") {
		l := raw
		if stripInlineComment {
			if j := strings.IndexByte(l, '#'); j >= 0 {
				l = l[:j]
			}
		}
		l = trim(l)
		if l == "" || strings.HasPrefix(l, "#") {
			continue
		}
		out = append(out, dataLine{no: i + 1, text: l})
	}
	return out
}

func lineOf(text string, off int) int {
	return 1 + strings.Count(text[:min(off, len(text))], "\n")
}

// originRepo parses owner/repo from `git remote get-url origin`.
func originRepo(root string) string {
	b, err := gitIn(context.Background(), root, "remote", "get-url", "origin")
	if err != nil {
		return ""
	}
	u := strings.TrimSuffix(trimS(b), ".git")
	if i := strings.LastIndex(u, "github.com"); i >= 0 {
		u = strings.TrimLeft(u[i+len("github.com"):], ":/")
		return u
	}
	return ""
}

type ghComment struct {
	Login     string
	Body      string
	CreatedAt time.Time
}

var reApproveLine = regexp.MustCompile(`(?mi)^[ \t]*(hw-waive(?:\s+\S+)?|kernel-waive(?:\s+\S+)?|tool-waive(?:\s+\S+)?|cover-waive|playtest-ok(?:\s+\S+)?)[ \t]*$`)

// ghOwnerComments is a seam tests replace; production fetches issue comments via gh.
var ghOwnerComments = func(ctx context.Context, root, ticket string) ([]ghComment, error) {
	if ticket == "" || originRepo(root) != repoSlug {
		return nil, nil
	}
	so, _, err := runCmd(ctx, root, nil, "gh", "issue", "view", ticket, "-R", repoSlug, "--json", "comments")
	if err != nil {
		return nil, err
	}
	var v struct {
		Comments []struct {
			Author struct {
				Login string `json:"login"`
			} `json:"author"`
			Body      string    `json:"body"`
			CreatedAt time.Time `json:"createdAt"`
		} `json:"comments"`
	}
	if err := json.Unmarshal(so, &v); err != nil {
		return nil, err
	}
	out := make([]ghComment, 0, len(v.Comments))
	for _, c := range v.Comments {
		out = append(out, ghComment{Login: c.Author.Login, Body: c.Body, CreatedAt: c.CreatedAt})
	}
	return out, nil
}

// ownerApprovals returns local H7_STATE/owner.tsv plus owner-authored waiver lines on ticket.
func ownerApprovals(ctx context.Context, root, ticket string) []byte {
	var b strings.Builder
	if raw, err := os.ReadFile(filepath.Join(stateDir(), "owner.tsv")); err == nil {
		b.Write(raw)
		if len(raw) > 0 && raw[len(raw)-1] != '\n' {
			b.WriteByte('\n')
		}
	}
	if cs, err := ghOwnerComments(ctx, root, ticket); err == nil {
		for _, c := range cs {
			if !strings.EqualFold(c.Login, repoOwner) {
				continue
			}
			for _, m := range reApproveLine.FindAllStringSubmatch(normNL(c.Body), -1) {
				b.WriteString(m[1] + "\n")
			}
		}
	}
	return []byte(b.String())
}
