package main

import (
	"strings"
	"testing"
)

func TestIsaJudge(t *testing.T) {
	tab, err := parseIsaTable(isaTableTSV)
	if err != nil {
		t.Fatalf("parseIsaTable: %v", err)
	}
	if why := tab.judge("addps", "%xmm0,%xmm1"); why != "" {
		t.Fatalf("SSE1 addps wrongly rejected: %s", why)
	}
	if why := tab.judge("paddw", "%mm0,%mm1"); why != "" {
		t.Fatalf("MMX paddw wrongly rejected: %s", why)
	}
	if why := tab.judge("addpd", "%xmm0,%xmm1"); why == "" {
		t.Fatal("SSE2 addpd must be rejected")
	}
	if why := tab.judge("vaddps", "%xmm0,%xmm1,%xmm2"); why == "" {
		t.Fatal("AVX vaddps must be rejected")
	}
	if why := tab.judge("movnti", "%eax,(%edx)"); why == "" {
		t.Fatal("SSE2 movnti must be rejected")
	}
}

func TestCLILoopsScanner(t *testing.T) {
	badUnclosed := "void f(void) {\n  __asm__ volatile(\"cli\");\n  int x = 1;\n}\n"
	if hits := scanCLILoops("src/core/test.c", badUnclosed); len(hits) == 0 || !strings.Contains(hits[0], "unclosed cli") {
		t.Fatalf("expected unclosed cli finding, got %v", hits)
	}
	badLoop := "void f(void) {\n  save_flags_cli();\n  while (1) {}\n  restore_flags();\n}\n"
	if hits := scanCLILoops("src/core/test.c", badLoop); len(hits) == 0 || !strings.Contains(hits[0], "unbounded loop") {
		t.Fatalf("expected unbounded loop finding, got %v", hits)
	}
	badMMIO := "void f(void) {\n  volatile unsigned *p = (volatile unsigned *)0xFD400100u;\n}\n"
	if hits := scanCLILoops("src/core/test.c", badMMIO); len(hits) == 0 || !strings.Contains(hits[0], "MMIO") {
		t.Fatalf("expected live MMIO finding, got %v", hits)
	}
	safe := "void f(void) {\n  volatile unsigned *p = (volatile unsigned *)0xFD400100u; /* mmio-safe: init */\n  save_flags_cli(); /* cli-bounded: leaf */\n  restore_flags();\n}\n"
	if hits := scanCLILoops("src/core/test.c", safe); len(hits) != 0 {
		t.Fatalf("expected clean scan, got %v", hits)
	}
}

func TestAllocDevScanner(t *testing.T) {
	tsv := "# kind\ttoken\tclass\twhat\nregion-setup\tsrc/dev/dv_mem.c:dv_kmem\t-\tsetup\nname\tExAllocatePool\tkernel\tpool\nslot\t0x1D66A0\tkernel\tpool\nmember\tCreateTexture\td3d\td3d\nordcall\tkx_export\t-\texport\nordinal\t165\tkernel\tcontig\n"
	al, err := parseAllocators(tsv)
	if err != nil {
		t.Fatalf("parseAllocators: %v", err)
	}
	code := "static void dv_kmem(void) {\n  void *p = (*(void **(*)(int))0x1D66A0)(64);\n}\nstatic void bad_dev(void) {\n  ExAllocatePool(64);\n  IDirect3DDevice8_CreateTexture();\n  kx_export(165);\n}\n"
	v := &allocView{Text: code}
	for i := 1; i <= 10; i++ {
		v.Origins = append(v.Origins, allocOrigin{"src/dev/dv_mem.c", i})
	}
	sites := al.sites(v)
	if len(sites) != 4 {
		t.Fatalf("expected 4 allocator sites, got %d: %+v", len(sites), sites)
	}
	if sites[0].Func != "dv_kmem" || sites[1].Func != "bad_dev" || sites[2].Kind != "member" || sites[3].Kind != "ordinal" {
		t.Fatalf("unexpected site classification: %+v", sites)
	}
}

func TestOxosImportAndHygieneChecks(t *testing.T) {
	// oxos-import
	fs := judgeOxosImport(
		[]string{"xboxkrnl.exe", "oxos/tools/mkbios.py", "oxos/kernel/secret.c"},
		[][]byte{nil, nil, []byte("const char *k = \"0123456789abcdef0123456789abcdef\";\n")},
		"",
	)
	if len(fs) != 3 {
		t.Fatalf("expected 3 oxos-import findings, got %d: %+v", len(fs), fs)
	}

	// owners
	ownF := judgeOwners(
		[]string{"src/core/a.c", "src/orphan/b.c", "src/both/c.c"},
		`{"core":["src/core/*","src/both/*"],"dev":["src/both/*"]}`,
		`core = ["h7_entry"]`+"\n"+`ghost = ["x"]`,
	)
	if len(ownF) != 3 {
		t.Fatalf("expected 3 owner findings (orphan, dup, ghost), got %d: %+v", len(ownF), ownF)
	}

	// local_path
	sample := "ok C:/Users/USER/foo\nbad C:\\Use" + "rs\\alice\\secret\n"
	lines, _ := localPathHitsWith([]byte(sample), map[string]bool{emailDigest("mysecretuser"): true}, map[string]bool{})
	if len(lines) != 1 || lines[0] != 2 {
		t.Fatalf("expected line 2 local_path hit, got %v", lines)
	}
	lines2, _ := localPathHitsWith([]byte("token mysecretuser here\n"), map[string]bool{emailDigest("mysecretuser"): true}, map[string]bool{})
	if len(lines2) != 1 {
		t.Fatalf("expected denied username hit, got %v", lines2)
	}

	// emails
	allow := emailDigest("agent@halo720.local") + " # ok\n"
	ef1, err := judgeEmails("11111111\tagent@halo720.local\tagent@halo720.local\n", allow)
	if err != nil || len(ef1) != 0 {
		t.Fatalf("allowlisted email failed: %v %v", ef1, err)
	}
	ef2, _ := judgeEmails("11111111\tbad@example.com\tagent@halo720.local\n", allow)
	if len(ef2) != 1 {
		t.Fatalf("unknown email must fail: %v", ef2)
	}

	// control_char, no-python, exec-bit
	cl, _, cv := controlChars([]byte("ok\tline\r\nbad\x07byte"))
	if len(cv) != 1 || cl[0] != 2 || cv[0] != 0x07 {
		t.Fatalf("controlChars mismatch: %v %v", cl, cv)
	}
	if np := judgeNoPython([]Change{{Status: 'A', Path: "tools/foo.py"}, {Status: 'A', Path: "oxos/tools/a.py"}, {Status: 'M', Path: "tools/old.py"}}); len(np) != 1 {
		t.Fatalf("expected 1 no-python finding, got %v", np)
	}
	if eb := judgeModes("100644 blob 1\ttools/hooks/pre-push\x00100755 blob 2\ttools/ok.sh\x00"); len(eb) != 1 {
		t.Fatalf("expected 1 exec-bit finding, got %v", eb)
	}

	// Select & matchGlob
	if !matchGlob("src/**/*.c", "src/dev/xl/xl.c") || matchGlob("src/*.c", "src/dev/a.c") {
		t.Fatal("matchGlob failed")
	}
	cBuild := &Check{ID: "build", Inputs: []string{"src/**"}}
	cMod := &Check{ID: "modularity", Inputs: []string{"src/**"}, Needs: "build"}
	ds := Select([]*Check{cBuild, cMod}, nil, []string{"modularity"}, false)
	if !ds[0].Run || !ds[1].Run {
		t.Fatalf("Needs dependency build was not pulled in: %+v", ds)
	}
}
