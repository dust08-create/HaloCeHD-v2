package main

import (
	"encoding/json"
	"flag"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

var mapTagRe = regexp.MustCompile(`^[A-Za-z0-9._-]+$`)

func init() {
	register(&Cmd{
		Name:  "map",
		Short: "write a minimal code map for a built tag (builds/codemap/TAG/) for xbx codemap",
		Usage: "h7 map TAG [--root DIR] [--out DIR]",
		Help:  "Reads builds/TAG.nm + builds/TAG.json + docs/modules/modules.json and writes builds/codemap/TAG/{index.md,SYMBOLS.tsv,map.json,modules/*.md}.",
		Setup: func(fs *flag.FlagSet) func(*Ctx, []string) int {
			root := fs.String("root", "", "checkout root")
			out := fs.String("out", "", "output directory")
			return func(c *Ctx, pos []string) int {
				if len(pos) != 1 || !mapTagRe.MatchString(pos[0]) {
					return exitf(c.Err, ExitRefused, "h7 map: valid TAG required")
				}
				tag := pos[0]
				rt := absSlash(".")
				if *root != "" {
					rt = absSlash(*root)
				}
				nmPath := fp(rt, "builds", tag+".nm")
				nmRaw, err := os.ReadFile(nmPath)
				if err != nil {
					return exitf(c.Err, ExitRefused, "h7 map: %v", err)
				}
				var man struct {
					Commit string `json:"commit"`
					Flags  struct {
						Flavour string `json:"flavour"`
					} `json:"flags"`
				}
				if jb, err := os.ReadFile(fp(rt, "builds", tag+".json")); err == nil {
					_ = json.Unmarshal(jb, &man)
				}
				outDir := fp(rt, "builds", "codemap", tag)
				if *out != "" {
					outDir = absSlash(*out)
				}
				if err := os.MkdirAll(fp(outDir, "modules"), 0o755); err != nil {
					return exitf(c.Err, ExitFail, "h7 map: %v", err)
				}
				syms := parseNm(string(nmRaw))
				var tsv, idx strings.Builder
				tsv.WriteString("addr\ttype\tname\n")
				xfp(&idx, "# Code Map: %s\n\n- Flavour: `%s`\n- Commit: `%s`\n- Symbols: %d\n\n## Modules\n",
					tag, man.Flags.Flavour, short(man.Commit), len(syms))
				for _, s := range syms {
					xfp(&tsv, "0x%08x\t%c\t%s\n", s.addr, s.typ, s.name)
				}
				if rawMods, err := os.ReadFile(fp(rt, "docs", "modules", "modules.json")); err == nil {
					var m map[string][]string
					if json.Unmarshal(rawMods, &m) == nil {
						var names []string
						for k := range m {
							names = append(names, k)
						}
						slices.Sort(names)
						for _, k := range names {
							xfp(&idx, "- [%s](modules/%s.md)\n", k, k)
							var mb strings.Builder
							xfp(&mb, "# Module: %s (%s)\n\nGlobs:\n", k, tag)
							for _, g := range m[k] {
								xfp(&mb, "- `%s`\n", g)
							}
							_ = os.WriteFile(fp(outDir, "modules", k+".md"), []byte(mb.String()), 0o644)
						}
					}
				}
				meta, _ := json.MarshalIndent(map[string]any{
					"tag": tag, "commit": man.Commit, "source": filepath.ToSlash(nmPath), "symbols": len(syms),
				}, "", "  ")
				if err := os.WriteFile(fp(outDir, "SYMBOLS.tsv"), []byte(tsv.String()), 0o644); err != nil {
					return exitf(c.Err, ExitFail, "h7 map: %v", err)
				}
				if err := os.WriteFile(fp(outDir, "map.json"), append(meta, '\n'), 0o644); err != nil {
					return exitf(c.Err, ExitFail, "h7 map: %v", err)
				}
				if err := os.WriteFile(fp(outDir, "index.md"), []byte(idx.String()), 0o644); err != nil {
					return exitf(c.Err, ExitFail, "h7 map: %v", err)
				}
				xfp(c.Out, "map %s: %d symbols -> %s\n", tag, len(syms), filepath.ToSlash(fp(outDir, "index.md")))
				return ExitPass
			}
		},
	})
}
