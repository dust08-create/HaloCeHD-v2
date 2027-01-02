// h7: the lean HaloCeHD-v2 build, gate, ab-tool, and merge CLI (stdlib-only).
package main

import (
	"cmp"
	"context"
	"flag"
	"fmt"
	"io"
	"maps"
	"os"
	"slices"
	"strings"
)

func main() {
	args := os.Args[1:]
	if len(args) > 0 && heavyCmds[args[0]] && registry[args[0]] != nil && (len(args) == 1 || args[1] != "--help" && args[1] != "-h") {
		release := acquireGateLock(os.Stderr, args[0])
		code := realMain(args, os.Stdout, os.Stderr)
		release()
		os.Exit(code)
	}
	os.Exit(realMain(args, os.Stdout, os.Stderr))
}

// clk is the process clock; tests replace it.
var clk Clock = realClock{}

func realMain(args []string, out, errw io.Writer) int {
	c := &Ctx{Out: out, Err: errw}
	switch {
	case len(args) == 0 || args[0] == "--help" || args[0] == "-h" || (len(args) == 1 && args[0] == "help"):
		printRootHelp(out)
		return ExitPass
	case args[0] == "help":
		return printHelpFor(out, errw, args[1])
	}
	cmd := registry[args[0]]
	if cmd == nil {
		return exitf(errw, ExitRefused, "h7: unknown command %q\n(see: h7 help)", args[0])
	}
	fs := newCmdFlags(cmd)
	run := cmd.Run
	if cmd.Setup != nil {
		run = cmd.Setup(fs)
	}
	pos, err := parseIntermixed(fs, args[1:])
	switch {
	case err == flag.ErrHelp:
		printCmdHelp(out, cmd, fs)
		return ExitPass
	case err != nil:
		return exitf(errw, ExitRefused, "h7 %s: %v\n(see: h7 help %s)", cmd.Name, err, cmd.Name)
	}
	return run(c, pos)
}

// Ctx carries command I/O streams.
type Ctx struct {
	Out io.Writer
	Err io.Writer
}

func exitf(w io.Writer, code int, format string, a ...any) int {
	fmt.Fprintf(w, format+"\n", a...)
	return code
}

// Cmd is one registered h7 subcommand.
type Cmd struct {
	Name  string
	Short string
	Usage string
	Help  string
	Setup func(fs *flag.FlagSet) func(c *Ctx, pos []string) int
	Run   func(c *Ctx, pos []string) int
}

var registry = map[string]*Cmd{}

func register(c *Cmd) {
	if _, dup := registry[c.Name]; dup {
		panic("h7: command registered twice: " + c.Name)
	}
	registry[c.Name] = c
}

// Check is one registered gate check.
type Check struct {
	ID        string
	Short     string
	Rule      string
	Inputs    []string
	Always    bool
	AlwaysWhy string
	Needs     string
	Run       func(ctx context.Context, e *Env) ([]Finding, error)
}

var checks []*Check

func registerCheck(c *Check) {
	for _, o := range checks {
		if o.ID == c.ID {
			panic("h7: check registered twice: " + c.ID)
		}
	}
	if !c.Always && len(c.Inputs) == 0 {
		panic("h7: check selected by nothing: " + c.ID)
	}
	checks = append(checks, c)
	slices.SortFunc(checks, func(a, b *Check) int { return cmp.Compare(a.ID, b.ID) })
}

func allIDs() string {
	ids := make([]string, len(checks))
	for i, c := range checks {
		ids[i] = c.ID
	}
	return strings.Join(ids, " ")
}

func parseIntermixed(fs *flag.FlagSet, args []string) ([]string, error) {
	var pos, tail []string
	if i := slices.Index(args, "--"); i >= 0 {
		args, tail = args[:i], args[i+1:]
	}
	for {
		if err := fs.Parse(args); err != nil {
			return nil, err
		}
		args = fs.Args()
		if len(args) == 0 {
			return append(pos, tail...), nil
		}
		pos = append(pos, args[0])
		args = args[1:]
	}
}

const exitHelp = "Exit: 0 PASS, 1 FAIL, 2 REFUSED (nothing judged), 4 TOOL (missing/broken tool or timeout)."

func printRootHelp(w io.Writer) {
	fmt.Fprintf(w, "h7 - HaloCeHD-v2 build, gate, ab-tool, and merge tool.\n%s\n\ncommands\n", exitHelp)
	for _, n := range slices.Sorted(maps.Keys(registry)) {
		fmt.Fprintf(w, "  %-9s %s\n", n, registry[n].Short)
	}
	fmt.Fprintln(w, "\nchecks (h7 checks lists rules and inputs)")
	for _, c := range checks {
		fmt.Fprintf(w, "  %-13s %s\n", c.ID, c.Short)
	}
	fmt.Fprintln(w, "\nflags (check and gate): -C DIR, --base REF (default origin/main), --json, -v, --all.")
}

func newCmdFlags(cmd *Cmd) *flag.FlagSet {
	fs := flag.NewFlagSet(cmd.Name, flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	return fs
}

func printHelpFor(out, errw io.Writer, name string) int {
	cmd := registry[name]
	if cmd == nil {
		return exitf(errw, ExitRefused, "h7: unknown command %q (see: h7 help)", name)
	}
	fs := newCmdFlags(cmd)
	if cmd.Setup != nil {
		cmd.Setup(fs)
	}
	printCmdHelp(out, cmd, fs)
	return ExitPass
}

func printCmdHelp(w io.Writer, c *Cmd, fs *flag.FlagSet) {
	fmt.Fprintf(w, "%s\n\n%s\n", c.Usage, strings.TrimSpace(c.Help))
	var flags []string
	fs.VisitAll(func(f *flag.Flag) {
		def := ""
		if f.DefValue != "" && f.DefValue != "false" {
			def = " (default " + f.DefValue + ")"
		}
		flags = append(flags, fmt.Sprintf("  --%-12s %s%s", f.Name, f.Usage, def))
	})
	if len(flags) > 0 {
		fmt.Fprintf(w, "\nflags\n%s\n", strings.Join(flags, "\n"))
	}
	fmt.Fprintf(w, "\n%s\n", exitHelp)
}

func init() {
	register(&Cmd{
		Name:  "checks",
		Short: "list every registered check with its rule and input globs",
		Usage: "h7 checks",
		Help:  "Lists every gate check in alphabetical order.",
		Run: func(c *Ctx, _ []string) int {
			for _, ck := range checks {
				in := strings.Join(ck.Inputs, ", ")
				if ck.Always {
					in = "always"
				}
				fmt.Fprintf(c.Out, "%-13s %-22s %s  [%s]\n", ck.ID, ck.Rule, ck.Short, in)
			}
			return ExitPass
		},
	})
}
