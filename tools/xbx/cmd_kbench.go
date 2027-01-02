package main

import (
	"encoding/json"
	"errors"
	"math"
	"os"
	"slices"
	"strconv"

	"halo720/tools/ratchet"
)

// xbx kprof & xbx kbench: dev-only OXOS Ring-0 profiler (ordinal 453 oxos_kprof)
// and in-kernel microbenchmark suite (ordinal 454 oxos_kbench) (#9 Slice C).

const (
	kprofMagic             = 0x50524B37 // "7KRP"
	kprofVersion           = 1
	kprofBlockSize         = 0x840
	kprofSlotCount         = 32
	kprofSlotSize          = 0x40
	kprofSlotsOff          = 0x40
	kprofOffEnabled        = 0x10
	kprofOffPmuMode        = 0x14
	kprofOffResetSeq       = 0x18
	kprofOffBenchReportVA  = 0x28
	kprofPmuDisabled       = 0xFF
	kbenchMagic            = 0x424B3748 // "H7KB"
	kbenchVersion          = 1
	kbenchReportSize       = 0xB60
	kbenchMaxItems         = 40
	kbenchItemSize         = 0x48
	kbenchItemsOff         = 0x20
	kbenchKernelCatMask    = 0x1F
	kbenchCatGameLoad      = 5
	kbenchCatGameLoadMask  = 1 << kbenchCatGameLoad
	kbenchCatAllMask       = 0x3F
	kbenchItemOK           = 0x01
	kbenchItemSkipped      = 0x02
	kbenchItemFailed       = 0x04
	kbenchStatusIdle       = 0
	kbenchStatusRunning    = 1
	kbenchStatusComplete   = 2
	kbenchStatusError      = 3
	kbenchDefaultCPUKhz    = 733333
	kbenchDefaultScene     = "b30_warthog"
	haloZCacheDefaultAddr  = uint32(0x002DFCC4)
	haloZCacheDefaultStrid = uint32(0x80C)
)

var (
	kbenchRunTimeout            = 90 * xsec
	kbenchPollGap               = 100 * xms
	kprofResetWait              = 500 * xms
	kprofPollGap                = 25 * xms
	kbenchSettleFrames          = uint32(520) // wait past second intro Bink (~frame 479) to quiet ui menu (0 in unit tests)
	kbenchSettleLimit           = 20 * xsec
	kbenchWarmupPasses          = 1 // discarded microbenchmark warm-up pass after each ABBA relaunch (0 in unit tests)
	kbenchDefaultGameplayFrames = uint32(90)
	kbenchGameplayPoll          = 50 * xms
	kbenchGameplayLimit         = 30 * xsec
	kbenchGameplayFrameBudget   = 100 * xms
	zcacheClearEnabled          = true
	zcacheTableAddr             = haloZCacheDefaultAddr
	zcacheSlotStride            = haloZCacheDefaultStrid
	zcacheClearSlots            = [...]uint32{0, 1, 3, 4, 5} // skip slot 2 (currently loaded ui map)

	kbenchCatNames = [6]string{
		"bulk_mem",
		"alloc_mm",
		"sched_sync",
		"storage_fs_cci",
		"hw_loader",
		"game_load",
	}

	kbenchGitBaseSHA = func() string {
		if b, err := xex("git", "merge-base", "origin/main", "HEAD").Output(); err == nil {
			return xtrim(string(b))
		}
		return ""
	}
)

type pmuModeMeta struct {
	Name      string
	Col0      string
	Col1      string
	Col0IsIPC bool
}

func pmuMeta(mode uint32) pmuModeMeta {
	switch mode {
	case 0:
		return pmuModeMeta{"INST_RETIRED+L2_LINES_IN", "IPC", "L2Miss/op", true}
	case 1:
		return pmuModeMeta{"DCU_LINES_IN+BR_MISS_PRED", "L1DMiss/op", "BrMiss/op", false}
	case 2:
		return pmuModeMeta{"DATA_MEM_REFS+BUS_TRAN_BURST", "MemRef/op", "BusBurst/op", false}
	case 3:
		return pmuModeMeta{"INST_RETIRED+L2_RQSTS", "IPC", "L2Req/op", true}
	case kprofPmuDisabled:
		return pmuModeMeta{"RDTSC_ONLY", "PMC0/op", "PMC1/op", false}
	default:
		return pmuModeMeta{xsp("MODE_%d", mode), "PMC0/op", "PMC1/op", false}
	}
}

func validPmuMode(m int) bool { return (m >= 0 && m <= 3) || m == kprofPmuDisabled }

func kbenchCatName(id uint8) string {
	if int(id) < len(kbenchCatNames) {
		return kbenchCatNames[id]
	}
	return xsp("cat_%d", id)
}

func parseKBenchCats(spec string) (uint32, error) {
	s := xtrim(spec)
	if s == "" || xeq(s, "all") {
		return kbenchCatAllMask, nil
	}
	var mask uint32
	for _, raw := range xsplit(s, ",") {
		tok := xlow(xtrim(raw))
		if tok == "" {
			continue
		}
		if tok == "all" {
			return kbenchCatAllMask, nil
		}
		found := false
		for i, nm := range kbenchCatNames {
			if tok == nm {
				mask |= 1 << uint(i)
				found = true
				break
			}
		}
		if !found {
			return 0, xef("unknown kbench category %q (valid: all, %s)", tok, xjoin(kbenchCatNames[:], ", "))
		}
	}
	if mask == 0 {
		return 0, xef("give at least one category in --cats (valid: all, %s)", xjoin(kbenchCatNames[:], ", "))
	}
	return mask, nil
}

func le64(b xbs, o int) uint64 { return le.Uint64(b[o:]) }

// KProfSlot mirrors XK_KPROF_SLOT (0x40 B) from oxos/kernel/src/diagnostics/kprof.h.
type KProfSlot struct {
	Index    int    `json:"slot"`
	Name     string `json:"name"`
	Calls    uint32 `json:"calls"`
	Reserved uint32 `json:"-"`
	TotalCyc uint64 `json:"total_cyc"`
	MinCyc   uint32 `json:"min_cyc"`
	MaxCyc   uint32 `json:"max_cyc"`
	Pmc0Sum  uint64 `json:"pmc0_sum"`
	Pmc1Sum  uint64 `json:"pmc1_sum"`
}

// KProfBlock mirrors XK_KPROF_BLOCK (0x840 B) from oxos/kernel/src/diagnostics/kprof.h.
type KProfBlock struct {
	Magic           uint32      `json:"-"`
	Version         uint32      `json:"version"`
	Size            uint32      `json:"size"`
	SlotCount       uint32      `json:"slot_count"`
	Enabled         uint32      `json:"enabled"`
	PmuMode         uint32      `json:"pmu_mode"`
	ResetSeq        uint32      `json:"reset_seq"`
	AppliedResetSeq uint32      `json:"applied_reset_seq"`
	ActivePmuMode   uint32      `json:"active_pmu_mode"`
	PmuPresent      uint32      `json:"pmu_present"`
	BenchReportAddr uint32      `json:"bench_report_addr"`
	Slots           []KProfSlot `json:"slots"`
}

func decodeKProfBlock(b xbs) (*KProfBlock, error) {
	if len(b) < kprofBlockSize {
		return nil, xef("XK_KPROF_BLOCK short read: %d bytes (want %d)", len(b), kprofBlockSize)
	}
	magic := le32(b, 0x00)
	if magic != kprofMagic {
		return nil, xef("XK_KPROF_BLOCK bad magic 0x%08x (want 0x%08x)", magic, kprofMagic)
	}
	ver, sz, cnt := le32(b, 0x04), le32(b, 0x08), le32(b, 0x0C)
	if ver != kprofVersion {
		return nil, xef("XK_KPROF_BLOCK unsupported version %d (want %d)", ver, kprofVersion)
	}
	if sz != kprofBlockSize || cnt != kprofSlotCount {
		return nil, xef("XK_KPROF_BLOCK layout mismatch: size=0x%x slots=%d (want 0x%x, %d)", sz, cnt, kprofBlockSize, kprofSlotCount)
	}
	blk := &KProfBlock{
		Magic:           magic,
		Version:         ver,
		Size:            sz,
		SlotCount:       cnt,
		Enabled:         le32(b, 0x10),
		PmuMode:         le32(b, 0x14),
		ResetSeq:        le32(b, 0x18),
		AppliedResetSeq: le32(b, 0x1C),
		ActivePmuMode:   le32(b, 0x20),
		PmuPresent:      le32(b, 0x24),
		BenchReportAddr: le32(b, 0x28),
		Slots:           make([]KProfSlot, kprofSlotCount),
	}
	for i := range kprofSlotCount {
		off := kprofSlotsOff + i*kprofSlotSize
		blk.Slots[i] = KProfSlot{
			Index:    i,
			Name:     cstr(b[off : off+24]),
			Calls:    le32(b, off+0x18),
			Reserved: le32(b, off+0x1C),
			TotalCyc: le64(b, off+0x20),
			MinCyc:   le32(b, off+0x28),
			MaxCyc:   le32(b, off+0x2C),
			Pmc0Sum:  le64(b, off+0x30),
			Pmc1Sum:  le64(b, off+0x38),
		}
	}
	return blk, nil
}

// KBenchItem mirrors XK_KBENCH_ITEM (0x48 B) from oxos/kernel/src/diagnostics/kbench.h.
type KBenchItem struct {
	CatId      uint8  `json:"cat_id"`
	Category   string `json:"category"`
	Flags      uint8  `json:"flags"`
	Name       string `json:"name"`
	Iters      uint32 `json:"iters"`
	BytesPerOp uint32 `json:"bytes_per_op"`
	TotalCyc   uint64 `json:"total_cyc"`
	MinCyc     uint32 `json:"min_cyc"`
	MaxCyc     uint32 `json:"max_cyc"`
	Pmc0       uint64 `json:"pmc0"`
	Pmc1       uint64 `json:"pmc1"`
}

// KBenchReport mirrors XK_KBENCH_REPORT (0xB60 B) from oxos/kernel/src/diagnostics/kbench.h.
type KBenchReport struct {
	Magic      uint32       `json:"-"`
	Version    uint32       `json:"version"`
	Size       uint32       `json:"size"`
	PmuMode    uint32       `json:"pmu_mode"`
	Count      uint32       `json:"count"`
	Status     uint32       `json:"status"`
	CpuKhz     uint32       `json:"cpu_khz"`
	PmuPresent uint32       `json:"pmu_present"`
	Items      []KBenchItem `json:"items"`
}

func decodeKBenchReport(b xbs) (*KBenchReport, error) {
	if len(b) < kbenchReportSize {
		return nil, xef("XK_KBENCH_REPORT short read: %d bytes (want %d)", len(b), kbenchReportSize)
	}
	magic := le32(b, 0x00)
	if magic != kbenchMagic {
		return nil, xef("XK_KBENCH_REPORT bad magic 0x%08x (want 0x%08x)", magic, kbenchMagic)
	}
	ver, sz := le32(b, 0x04), le32(b, 0x08)
	if ver != kbenchVersion {
		return nil, xef("XK_KBENCH_REPORT unsupported version %d (want %d)", ver, kbenchVersion)
	}
	if sz != kbenchReportSize {
		return nil, xef("XK_KBENCH_REPORT size mismatch: 0x%x (want 0x%x)", sz, kbenchReportSize)
	}
	cnt := le32(b, 0x10)
	if cnt > kbenchMaxItems {
		return nil, xef("XK_KBENCH_REPORT item count %d exceeds max %d", cnt, kbenchMaxItems)
	}
	cpuKhz := le32(b, 0x18)
	if cpuKhz == 0 {
		cpuKhz = kbenchDefaultCPUKhz
	}
	rep := &KBenchReport{
		Magic:      magic,
		Version:    ver,
		Size:       sz,
		PmuMode:    le32(b, 0x0C),
		Count:      cnt,
		Status:     le32(b, 0x14),
		CpuKhz:     cpuKhz,
		PmuPresent: le32(b, 0x1C),
		Items:      make([]KBenchItem, cnt),
	}
	for i := range int(cnt) {
		off := kbenchItemsOff + i*kbenchItemSize
		cat := b[off+0x00]
		rep.Items[i] = KBenchItem{
			CatId:      cat,
			Category:   kbenchCatName(cat),
			Flags:      b[off+0x01],
			Name:       cstr(b[off+0x04 : off+0x20]),
			Iters:      le32(b, off+0x20),
			BytesPerOp: le32(b, off+0x24),
			TotalCyc:   le64(b, off+0x28),
			MinCyc:     le32(b, off+0x30),
			MaxCyc:     le32(b, off+0x34),
			Pmc0:       le64(b, off+0x38),
			Pmc1:       le64(b, off+0x40),
		}
	}
	return rep, nil
}

// ---- statistics & aggregation ----

func kbenchMedian(xs xfl) float64 {
	if len(xs) == 0 {
		return 0
	}
	cp := slices.Clone(xs)
	slices.Sort(cp)
	m := len(cp) / 2
	if len(cp)%2 == 1 {
		return cp[m]
	}
	return (cp[m-1] + cp[m]) / 2
}

func kbenchMAD(xs xfl) float64 {
	if len(xs) < 2 {
		return 0
	}
	med := kbenchMedian(xs)
	dev := make(xfl, len(xs))
	for i, x := range xs {
		dev[i] = math.Abs(x - med)
	}
	return kbenchMedian(dev)
}

// KBenchItemAgg is one benchmark item aggregated across samples.
type KBenchItemAgg struct {
	CatId        uint8   `json:"cat_id"`
	Category     string  `json:"category"`
	Name         string  `json:"name"`
	Status       string  `json:"status"`
	Samples      int     `json:"samples"`
	Iters        uint32  `json:"iters"`
	BytesPerOp   uint32  `json:"bytes_per_op,omitempty"`
	MedCycPerOp  float64 `json:"med_cyc_per_op"`
	MADCycPerOp  float64 `json:"mad_cyc_per_op"`
	MedUsPerOp   float64 `json:"med_us_per_op"`
	MedMBps      float64 `json:"med_mb_s,omitempty"`
	MinCyc       uint32  `json:"min_cyc"`
	MaxCyc       uint32  `json:"max_cyc"`
	MedIPC       float64 `json:"med_ipc,omitempty"`
	MedPmc0PerOp float64 `json:"med_pmc0_per_op,omitempty"`
	MedPmc1PerOp float64 `json:"med_pmc1_per_op,omitempty"`
}

func kbenchItemStatus(flags uint8) string {
	switch flags {
	case kbenchItemOK:
		return "ok"
	case kbenchItemSkipped:
		return "skipped"
	case kbenchItemFailed:
		return "failed"
	default:
		return xsp("0x%02x", flags)
	}
}

func aggregateKBenchSamples(reps []*KBenchReport) []KBenchItemAgg {
	type key struct {
		cat  uint8
		name string
	}
	type acc struct {
		cat        uint8
		name       string
		flags      uint8
		iters      uint32
		bytesPerOp uint32
		minCyc     uint32
		maxCyc     uint32
		hasMin     bool
		cyc        xfl
		us         xfl
		mbps       xfl
		ipc        xfl
		p0         xfl
		p1         xfl
	}
	var order []key
	byKey := map[key]*acc{}
	for _, rep := range reps {
		if rep == nil {
			continue
		}
		cpuKhz := float64(rep.CpuKhz)
		if cpuKhz <= 0 {
			cpuKhz = kbenchDefaultCPUKhz
		}
		meta := pmuMeta(rep.PmuMode)
		for _, it := range rep.Items {
			k := key{it.CatId, it.Name}
			a, ok := byKey[k]
			if !ok {
				a = &acc{cat: it.CatId, name: it.Name, flags: it.Flags, iters: it.Iters, bytesPerOp: it.BytesPerOp}
				byKey[k] = a
				order = append(order, k)
			}
			if it.Flags == kbenchItemOK && it.Iters > 0 {
				a.flags = kbenchItemOK
				a.iters = it.Iters
				a.bytesPerOp = it.BytesPerOp
				if !a.hasMin || it.MinCyc < a.minCyc {
					a.minCyc, a.hasMin = it.MinCyc, true
				}
				if it.MaxCyc > a.maxCyc {
					a.maxCyc = it.MaxCyc
				}
				cyc := float64(it.TotalCyc) / float64(it.Iters)
				us := cyc * 1000.0 / cpuKhz
				a.cyc = append(a.cyc, cyc)
				a.us = append(a.us, us)
				if it.BytesPerOp > 0 && us > 0 {
					a.mbps = append(a.mbps, float64(it.BytesPerOp)/us)
				}
				if rep.PmuPresent != 0 && rep.PmuMode != kprofPmuDisabled {
					a.p0 = append(a.p0, float64(it.Pmc0)/float64(it.Iters))
					a.p1 = append(a.p1, float64(it.Pmc1)/float64(it.Iters))
					if meta.Col0IsIPC && it.TotalCyc > 0 {
						a.ipc = append(a.ipc, float64(it.Pmc0)/float64(it.TotalCyc))
					}
				}
			}
		}
	}
	out := make([]KBenchItemAgg, 0, len(order))
	for _, k := range order {
		a := byKey[k]
		agg := KBenchItemAgg{
			CatId:        a.cat,
			Category:     kbenchCatName(a.cat),
			Name:         a.name,
			Status:       kbenchItemStatus(a.flags),
			Samples:      len(a.cyc),
			Iters:        a.iters,
			BytesPerOp:   a.bytesPerOp,
			MedCycPerOp:  kbenchMedian(a.cyc),
			MADCycPerOp:  kbenchMAD(a.cyc),
			MedUsPerOp:   kbenchMedian(a.us),
			MedMBps:      kbenchMedian(a.mbps),
			MinCyc:       a.minCyc,
			MaxCyc:       a.maxCyc,
			MedIPC:       kbenchMedian(a.ipc),
			MedPmc0PerOp: kbenchMedian(a.p0),
			MedPmc1PerOp: kbenchMedian(a.p1),
		}
		out = append(out, agg)
	}
	return out
}

// KBenchCategoryResult matches tools/h7/verdict.go KernelCategoryStamp JSON fields 100% exactly.
type KBenchCategoryResult struct {
	Category string `json:"category"`
	BaseCyc  int64  `json:"base_cyc,omitempty"`
	HeadCyc  int64  `json:"head_cyc,omitempty"`
	DeltaBps int64  `json:"delta_bps"`
	NoiseBps int64  `json:"noise_bps"`
	Items    int    `json:"items,omitempty"`
}

// KBenchABReceipt matches tools/h7/cmd_merge.go kernelReceipt JSON fields 100% exactly.
type KBenchABReceipt struct {
	OK              bool                     `json:"ok"`
	Mode            string                   `json:"mode"`
	BaseTag         string                   `json:"base_tag,omitempty"`
	HeadTag         string                   `json:"head_tag,omitempty"`
	BaseSHA         string                   `json:"base_sha"`
	HeadSHA         string                   `json:"head_sha"`
	Samples         int                      `json:"samples"`
	PmuMode         uint32                   `json:"pmu_mode"`
	Scene           string                   `json:"scene,omitempty"`
	GameplayFrames  uint32                   `json:"gameplay_frames,omitempty"`
	BaseKeptBytes   int64                    `json:"base_kept_bytes"`
	HeadKeptBytes   int64                    `json:"head_kept_bytes"`
	Categories      []KBenchCategoryResult   `json:"categories"`
	ChangedBranches int                      `json:"changed_branches"`
	HitBranches     int                      `json:"hit_branches"`
	BranchCovBps    int                      `json:"branch_cov_bps"`
	Bank            ratchet.KernelBankResult `json:"bank"`
	BaseItems       []KBenchItemAgg          `json:"base_items,omitempty"`
	HeadItems       []KBenchItemAgg          `json:"head_items,omitempty"`
	ReceiptPath     string                   `json:"receipt_path,omitempty"`
}

// compareKBenchAB computes per-category geometric-mean DeltaBps and RMS NoiseBps across matched OK items.
func compareKBenchAB(baseReps, headReps []*KBenchReport) ([]KBenchCategoryResult, []KBenchItemAgg, []KBenchItemAgg) {
	baseItems := aggregateKBenchSamples(baseReps)
	headItems := aggregateKBenchSamples(headReps)

	type itemKey struct {
		cat  uint8
		name string
	}
	baseMap := make(map[itemKey]KBenchItemAgg, len(baseItems))
	for _, b := range baseItems {
		if b.Status == "ok" && b.MedCycPerOp > 0 {
			baseMap[itemKey{b.CatId, b.Name}] = b
		}
	}

	type catAcc struct {
		count      int
		sumLnBase  float64
		sumLnHead  float64
		sumLnRatio float64
		sumSqNoise float64
	}
	var cats [len(kbenchCatNames)]catAcc
	for _, h := range headItems {
		if h.Status != "ok" || h.MedCycPerOp <= 0 || int(h.CatId) >= len(cats) {
			continue
		}
		b, ok := baseMap[itemKey{h.CatId, h.Name}]
		if !ok {
			continue
		}
		ca := &cats[h.CatId]
		ca.count++
		ca.sumLnBase += math.Log(b.MedCycPerOp)
		ca.sumLnHead += math.Log(h.MedCycPerOp)
		ca.sumLnRatio += math.Log(b.MedCycPerOp / h.MedCycPerOp)
		bRel := b.MADCycPerOp / b.MedCycPerOp
		hRel := h.MADCycPerOp / h.MedCycPerOp
		rel := math.Hypot(bRel, hRel)
		ca.sumSqNoise += rel * rel
	}

	var out []KBenchCategoryResult
	for i := range cats {
		ca := &cats[i]
		if ca.count == 0 {
			continue
		}
		n := float64(ca.count)
		baseGeo := math.Exp(ca.sumLnBase / n)
		headGeo := math.Exp(ca.sumLnHead / n)
		ratio := math.Exp(ca.sumLnRatio / n)
		deltaBps := int64(math.Round((ratio - 1.0) * 10000.0))
		noiseBps := int64(math.Round(math.Sqrt(ca.sumSqNoise/n) * 10000.0))
		out = append(out, KBenchCategoryResult{
			Category: kbenchCatName(uint8(i)),
			BaseCyc:  int64(math.Round(baseGeo)),
			HeadCyc:  int64(math.Round(headGeo)),
			DeltaBps: deltaBps,
			NoiseBps: noiseBps,
			Items:    ca.count,
		})
	}
	return out, baseItems, headItems
}

func kernelBankSamples(cats []KBenchCategoryResult) []ratchet.KernelCategorySample {
	out := make([]ratchet.KernelCategorySample, 0, len(cats))
	for _, c := range cats {
		out = append(out, ratchet.KernelCategorySample{
			Category: c.Category,
			DeltaBps: c.DeltaBps,
			NoiseBps: c.NoiseBps,
		})
	}
	return out
}

// ---- H7 v2 state dir & receipt persistence ----

func h7StateDir() (string, error) {
	if d := xenv("H7_STATE"); d != "" {
		return d, nil
	}
	if la := xenv("LOCALAPPDATA"); la != "" {
		return pjoin(la, "h7v2", "state"), nil
	}
	if h, err := os.UserHomeDir(); err == nil && h != "" {
		return pjoin(h, ".local", "share", "h7v2", "state"), nil
	}
	return "", xef("no H7_STATE, LOCALAPPDATA, or home directory")
}

func readH7BankPts(key string) int64 {
	d, err := h7StateDir()
	if err != nil {
		return 0
	}
	b, err := xrf(pjoin(d, "values.tsv"))
	if err != nil {
		return 0
	}
	for _, raw := range xsplit(xrall(string(b), "\r\n", "\n"), "\n") {
		f := xsplit(xtrim(raw), "\t")
		if len(f) == 2 && f[0] == key {
			if n, perr := strconv.ParseInt(f[1], 10, 64); perr == nil {
				return n
			}
		}
	}
	return 0
}

// saveKernelReceipt atomically writes v as indented JSON to
// <h7StateDir>/receipts/kernel_ab_<sha[:min(8,len)]>.json matching tools/h7/cmd_merge.go.
func saveKernelReceipt(sha string, v any) (p string, err error) {
	defer catch(&err)
	if sha == "" || sha == "." || sha == ".." || xany(sha, "/\\:\x00 \t\r\n\v\f") {
		bail("head_sha %q is not a file name", sha)
	}
	dir := pjoin(try(h7StateDir()), "receipts")
	b := try(json.MarshalIndent(v, "", "  "))
	tryOK(xmk(dir, 0o755))
	f := try(os.CreateTemp(dir, ".kreceipt-*.tmp"))
	defer xrm(f.Name())
	_ = f.Chmod(0o644)
	_, err = f.Write(append(b, '\n'))
	tryOK(errors.Join(err, f.Close()))
	shortSHA := sha[:min(8, len(sha))]
	p = pjoin(dir, "kernel_ab_"+shortSHA+".json")
	return p, xrn(f.Name(), p)
}

// ---- console helpers ----

func (s *Session) readKProfPtr(sym symLookup) (uint32, error) {
	a, err := sym("g_kprof_ptr")
	if err != nil {
		return 0, xef("g_kprof_ptr missing from symbols (deploy a dev build with src/dev/kprof_dev.c): %w", err)
	}
	ptr, ok, err := s.peekU32(a)
	if err != nil {
		return 0, err
	}
	if !ok {
		return 0, xef("g_kprof_ptr peek failed at %#x", a)
	}
	if ptr == 0 {
		return 0, xef("g_kprof_ptr is 0: running kernel has no oxos_kprof export (ordinal 453); deploy a dev -kprof 1 build")
	}
	return ptr, nil
}

func (s *Session) readKProfBlock(addr uint32) (*KProfBlock, error) {
	raw, err := s.X.peekMust(addr, kprofBlockSize, s.Soon(), xsp("XK_KPROF_BLOCK peek failed at %#x", addr))
	if err != nil {
		return nil, err
	}
	return decodeKProfBlock(raw)
}

func (s *Session) waitKBenchQuiet(boot uint32) error {
	if kbenchSettleFrames == 0 {
		return nil
	}
	end := xnow().Add(kbenchSettleLimit)
	for xnow().Before(end) {
		st, _, err := s.X.Status(stepDeadline(end))
		if err == nil {
			if st.Boot != boot {
				return xef("console rebooted during kbench settle (boot %08x -> %08x)", boot, st.Boot)
			}
			if st.Presents >= kbenchSettleFrames {
				return nil
			}
		} else if !xis(err, errTimeout) {
			return err
		}
		xslp(100 * xms)
	}
	return nil
}

func (s *Session) runKBenchPass(catMask, pmu uint32) (*KBenchReport, error) {
	t, err := s.Symbols()
	if err != nil {
		return nil, err
	}
	sym := tableLookup(t)
	kprofAddr, err := s.readKProfPtr(sym)
	if err != nil {
		return nil, err
	}
	names := xfields("g_kbench_ptr g_kbench_req g_kbench_cat g_kbench_pmu g_kbench_seq g_kbench_rc")
	var addrs [6]uint32
	for i, nm := range names {
		if addrs[i], err = sym(nm); err != nil {
			return nil, xef("%s missing from symbols (deploy a dev build with src/dev/kprof_dev.c): %w", nm, err)
		}
	}
	ptrA, reqA, catA, pmuA, seqA, rcA := addrs[0], addrs[1], addrs[2], addrs[3], addrs[4], addrs[5]

	seq0, ok, err := s.peekU32(seqA)
	if err != nil {
		return nil, err
	}
	if !ok {
		return nil, xef("g_kbench_seq peek failed at %#x", seqA)
	}

	// Write cat, pmu, then req=1 last in one atomic poke datagram.
	pokeNames := xfields("g_kbench_cat g_kbench_pmu g_kbench_req")
	sts, err := s.X.Poke(xpw{
		{Addr: catA, Data: appendU32(nil, catMask)},
		{Addr: pmuA, Data: appendU32(nil, pmu)},
		{Addr: reqA, Data: appendU32(nil, 1)},
	}, s.Soon())
	if err != nil {
		return nil, err
	}
	for i, st := range sts {
		if st != 0 {
			return nil, xef("kbench poke %s refused: %s", pokeNames[i], pokeStatusText(st))
		}
	}

	// Poll g_kbench_seq until it advances (transient timeouts allowed while kernel runs synchronously).
	deadline := xnow().Add(kbenchRunTimeout)
	done := false
	for xnow().Before(deadline) {
		pollDL := stepDeadline(deadline)
		b, ok, perr := s.X.peek1(seqA, 4, pollDL)
		if perr == nil && ok && len(b) == 4 && le32(b, 0) != seq0 {
			done = true
			break
		}
		if perr != nil && !xis(perr, errTimeout) {
			return nil, perr
		}
		xslp(kbenchPollGap)
	}
	if !done {
		return nil, xef("kbench timed out after %v waiting for g_kbench_seq to advance past %d", kbenchRunTimeout, seq0)
	}

	rcU, ok, err := s.peekU32(rcA)
	if err != nil {
		return nil, err
	}
	if !ok {
		return nil, xef("g_kbench_rc peek failed at %#x", rcA)
	}
	if rc := int32(rcU); rc < 0 {
		return nil, xef("XkKBenchRun failed with NTSTATUS 0x%08x", uint32(rc))
	}

	benchPtr, ok, err := s.peekU32(ptrA)
	if err != nil {
		return nil, err
	}
	if !ok || benchPtr == 0 {
		benchPtr, ok, err = s.peekU32(kprofAddr + kprofOffBenchReportVA)
		if err != nil {
			return nil, err
		}
		if !ok || benchPtr == 0 {
			return nil, xef("g_kbench_ptr is 0 after kbench completion")
		}
	}

	raw, err := s.X.peekMust(benchPtr, kbenchReportSize, s.Soon(), xsp("XK_KBENCH_REPORT peek failed at %#x", benchPtr))
	if err != nil {
		return nil, err
	}
	rep, err := decodeKBenchReport(raw)
	if err != nil {
		return nil, err
	}
	if rep.Status != kbenchStatusComplete {
		return nil, xef("XK_KBENCH_REPORT status=%d (want %d COMPLETE)", rep.Status, kbenchStatusComplete)
	}
	return rep, nil
}

// invalidateHaloZCache zeros the first ASCII map-name byte of Halo CE's Z: cache slots
// 0, 1, 3, 4, 5 (at 0x002DFCC4 + slot*0x80C; slot 2 is skipped so ui stays intact) so the
// next map load always performs a full D:\maps\ -> Z:\cache00*.map recache + loading screen.
func invalidateHaloZCache(s *Session) (err error) {
	defer catch(&err)
	if !zcacheClearEnabled {
		return nil
	}
	pokes := make(xpw, 0, len(zcacheClearSlots))
	for _, slot := range zcacheClearSlots {
		pokes = append(pokes, PokeReq{Addr: zcacheTableAddr + slot*zcacheSlotStride, Data: xbs{0}})
	}
	for i, st := range try(s.X.Poke(pokes, s.Soon())) {
		// Status 2 = out of bounds (skip gracefully in unit tests with small fakeXL buffers).
		if st != 0 && st != 2 {
			bail("zcache invalidate poke slot %d refused: %s", zcacheClearSlots[i], pokeStatusText(st))
		}
	}
	return nil
}

func (s *Session) pollStatusUntil(during string, limit xdur, pred func(StatusInfo) bool) (st StatusInfo, ok bool, err error) {
	defer catch(&err)
	for end := xnow().Add(limit); xnow().Before(end); xslp(kbenchGameplayPoll) {
		cur, _, perr := s.X.Status(stepDeadline(end))
		if perr == nil {
			tryOK(s.checkBoot(cur.Boot, during))
			if pred(cur) {
				return cur, true, nil
			}
		} else if !xis(perr, errTimeout) {
			return StatusInfo{}, false, perr
		}
	}
	return StatusInfo{}, false, nil
}

// runGameLoadPass triggers a real Halo CE level loading screen + live gameplay window while
// profiling Ring-0 kernel cycles and PMU counters via XK_KPROF_BLOCK, returning 2 KBenchItem
// entries for category 5 (game_load): game_load_wall and game_load_kprof_cyc.
func runGameLoadPass(s *Session, scene string, pmu uint32, gameplayFrames uint32) ([]KBenchItem, error) {
	items, _, _, err := runGameLoadPassDetail(s, scene, pmu, gameplayFrames)
	return items, err
}

func runGameLoadPassDetail(s *Session, scene string, pmu uint32, gameplayFrames uint32) (items []KBenchItem, cpuKhz uint32, pmuPresent uint32, err error) {
	defer catch(&err)
	rows := try(loadScenes())
	level, diff, code, msg := resolveScene(rows, scene, "", "")
	if code != "" {
		bail("%s: %s", code, msg)
	}
	pm := try(loadPads())
	kprofAddr := try(s.readKProfPtr(tableLookup(try(s.Symbols()))))

	// Step 1: Check current map, ensure UI menu is ready if on ui, and invalidate Z: cache slots.
	st0, _ := try2(s.status())
	tryOK(s.checkBoot(st0.Boot, "kbench game_load"))
	if xeq(st0.Map, "ui") {
		try(s.EnsureMenu(pm, ""))
	}
	tryOK(invalidateHaloZCache(s))

	// Step 2: Reset and enable Ring-0 kprof, then wait for AppliedResetSeq == ResetSeq.
	blk := try(s.readKProfBlock(kprofAddr))
	cpuKhz = uint32(kbenchDefaultCPUKhz)
	if blk.BenchReportAddr != 0 {
		if v, ok, perr := s.peekU32(blk.BenchReportAddr + 0x18); perr == nil && ok && v > 0 {
			cpuKhz = v
		}
	}
	wantResetSeq := blk.ResetSeq + 1
	for i, st := range try(s.X.Poke(xpw{
		{Addr: kprofAddr + kprofOffPmuMode, Data: appendU32(nil, pmu)},
		{Addr: kprofAddr + kprofOffResetSeq, Data: appendU32(nil, wantResetSeq)},
		{Addr: kprofAddr + kprofOffEnabled, Data: appendU32(nil, 1)},
	}, s.Soon())) {
		if st != 0 {
			bail("kprof game_load enable poke #%d refused: %s", i, pokeStatusText(st))
		}
	}
	kprofOn := true
	defer func() {
		if kprofOn {
			_ = s.pokeU32(kprofAddr+kprofOffEnabled, 0, "kprof game_load cleanup")
		}
	}()

	resetApplied := false
	for end := xnow().Add(kprofResetWait); xnow().Before(end); xslp(kprofPollGap) {
		if cur, perr := s.readKProfBlock(kprofAddr); perr == nil {
			blk = cur
			if blk.AppliedResetSeq == wantResetSeq {
				resetApplied = true
				break
			}
		} else if !xis(perr, errTimeout) {
			return nil, 0, 0, perr
		}
	}
	if !resetApplied {
		bail("kprof reset timed out after %v waiting for applied_reset_seq=%d (got %d)", kprofResetWait, wantResetSeq, blk.AppliedResetSeq)
	}

	// Step 3: Record t0, trigger a full Halo CE level load + scene restore, wait until target map
	// is active and Presents advances.
	t0 := xnow()
	if xeq(st0.Map, level) {
		// Already on target map (e.g. single-build multi-sample pass 2+): DirectMap forces a
		// fresh map load screen (xq.c: e->kind == XQ_MAP), then SceneLoad restores Z:\core.bin.
		try(s.DirectMap(level, diff))
		try(s.SceneLoad(scene, "", diff))
	} else {
		try(s.SceneLoad(scene, mapPathOf(level), diff))
	}

	var pBase uint32
	haveBase := false
	loadWait := kbenchGameplayLimit
	if w, werr := s.jobWait(); werr == nil && w > loadWait {
		loadWait = w
	}
	readySt, ready := try2(s.pollStatusUntil("kbench game_load confirm", loadWait, func(cur StatusInfo) bool {
		if !xeq(cur.Map, level) {
			return false
		}
		if !haveBase {
			pBase, haveBase = cur.Presents, true
			return false
		}
		return int32(cur.Presents-pBase) > 0
	}))
	if !ready {
		bail("kbench game_load: target map %q did not become active with advancing Presents within %v", level, loadWait)
	}
	tLoad := xsince(t0)

	// Step 4: Wait for gameplayFrames additional Presents on the live loaded level.
	if gameplayFrames > 0 {
		targetPresents := readySt.Presents + gameplayFrames
		gpLimit := max(kbenchGameplayLimit, xdur(gameplayFrames)*kbenchGameplayFrameBudget)
		_, reached := try2(s.pollStatusUntil("kbench game_load gameplay", gpLimit, func(cur StatusInfo) bool {
			return int32(cur.Presents-targetPresents) >= 0
		}))
		if !reached {
			bail("kbench game_load timed out after %v waiting for %d gameplay Presents on %s", gpLimit, gameplayFrames, level)
		}
	}

	// Step 5: Disable kprof and read XK_KPROF_BLOCK to sum cycles & PMU across all 32 slots.
	tryOK(s.pokeU32(kprofAddr+kprofOffEnabled, 0, "kprof game_load disable"))
	kprofOn = false

	blk = try(s.readKProfBlock(kprofAddr))
	var totalKProfCyc, totalPmc0, totalPmc1 uint64
	for _, sl := range blk.Slots {
		totalKProfCyc += sl.TotalCyc
		totalPmc0 += sl.Pmc0Sum
		totalPmc1 += sl.Pmc1Sum
	}

	// Step 6: Emit 2 KBenchItem entries for category 5 (game_load).
	wallCyc := max(uint64(1), uint64(math.Round(tLoad.Seconds()*float64(cpuKhz)*1000.0)))
	wallU32 := uint32(min(wallCyc, math.MaxUint32))
	kprofU32 := uint32(min(totalKProfCyc, math.MaxUint32))
	kprofFlags := uint8(kbenchItemOK)
	if totalKProfCyc == 0 {
		kprofFlags = kbenchItemFailed
	}
	items = []KBenchItem{
		{
			CatId:    kbenchCatGameLoad,
			Category: kbenchCatName(kbenchCatGameLoad),
			Flags:    kbenchItemOK,
			Name:     "game_load_wall",
			Iters:    1,
			TotalCyc: wallCyc,
			MinCyc:   wallU32,
			MaxCyc:   wallU32,
		},
		{
			CatId:    kbenchCatGameLoad,
			Category: kbenchCatName(kbenchCatGameLoad),
			Flags:    kprofFlags,
			Name:     "game_load_kprof_cyc",
			Iters:    1,
			TotalCyc: totalKProfCyc,
			MinCyc:   kprofU32,
			MaxCyc:   kprofU32,
			Pmc0:     totalPmc0,
			Pmc1:     totalPmc1,
		},
	}
	return items, cpuKhz, blk.PmuPresent, nil
}

func (s *Session) runKBenchFullPass(catMask, pmu uint32, scene string, gameplayFrames uint32) (rep *KBenchReport, err error) {
	defer catch(&err)
	if kernelMask := catMask & kbenchKernelCatMask; kernelMask != 0 {
		rep = try(s.runKBenchPass(kernelMask, pmu))
	}
	if catMask&kbenchCatGameLoadMask != 0 {
		glItems, cpuKhz, pmuPresent := try3(runGameLoadPassDetail(s, scene, pmu, gameplayFrames))
		if rep == nil {
			rep = &KBenchReport{
				Version:    kbenchVersion,
				Size:       kbenchReportSize,
				PmuMode:    pmu,
				Status:     kbenchStatusComplete,
				CpuKhz:     cpuKhz,
				PmuPresent: pmuPresent,
			}
		}
		rep.Items = append(rep.Items, glItems...)
		rep.Count = uint32(len(rep.Items))
	}
	return rep, nil
}

func try3[T, U, V any](a T, b U, c V, err error) (T, U, V) {
	if err != nil {
		panic(tryErr{err})
	}
	return a, b, c
}

// ---- formatting ----

type kprofSlotJSON struct {
	Slot      int     `json:"slot"`
	Name      string  `json:"name"`
	Calls     uint32  `json:"calls"`
	TotalCyc  uint64  `json:"total_cyc"`
	TotalMS   float64 `json:"total_ms"`
	AvgCyc    float64 `json:"avg_cyc"`
	AvgUs     float64 `json:"avg_us"`
	MinCyc    uint32  `json:"min_cyc"`
	MaxCyc    uint32  `json:"max_cyc"`
	Pmc0Sum   uint64  `json:"pmc0_sum"`
	Pmc1Sum   uint64  `json:"pmc1_sum"`
	IPC       float64 `json:"ipc,omitempty"`
	Pmc0PerOp float64 `json:"pmc0_per_op,omitempty"`
	Pmc1PerOp float64 `json:"pmc1_per_op,omitempty"`
}

func formatKProf(tag string, addr uint32, blk *KProfBlock, tscPerUs float64) (string, []kprofSlotJSON) {
	if tscPerUs <= 0 {
		tscPerUs = float64(kbenchDefaultCPUKhz) / 1000.0
	}
	meta := pmuMeta(blk.ActivePmuMode)
	active := make([]KProfSlot, 0, len(blk.Slots))
	for _, sl := range blk.Slots {
		if sl.Calls > 0 {
			active = append(active, sl)
		}
	}
	slices.SortStableFunc(active, func(a, b KProfSlot) int {
		if a.TotalCyc > b.TotalCyc {
			return -1
		}
		if a.TotalCyc < b.TotalCyc {
			return 1
		}
		return a.Index - b.Index
	})

	var b xsb
	xfp(&b, "kprof (tag=%s, addr=0x%08x, enabled=%d, pmu=%d [%s, present=%d], reset=%d/%d, bench=0x%08x, tsc=%.1f MHz):\n",
		tag, addr, blk.Enabled, blk.ActivePmuMode, meta.Name, blk.PmuPresent,
		blk.ResetSeq, blk.AppliedResetSeq, blk.BenchReportAddr, tscPerUs)

	rows := make([]kprofSlotJSON, 0, len(active))
	if len(active) == 0 {
		xfp(&b, "  (no active slots recorded; enable with --enable 1)\n")
		return b.String(), rows
	}

	xfp(&b, "%-22s %10s %9s %10s %9s %10s %10s %11s %11s\n",
		"Slot", "Calls", "Total ms", "Avg cyc", "Avg us", "Min cyc", "Max cyc", meta.Col0, meta.Col1)
	pmuOn := blk.PmuPresent != 0 && blk.ActivePmuMode != kprofPmuDisabled
	for _, sl := range active {
		callsF := float64(sl.Calls)
		avgCyc := float64(sl.TotalCyc) / callsF
		avgUs := avgCyc / tscPerUs
		totalMS := float64(sl.TotalCyc) / (tscPerUs * 1000.0)
		row := kprofSlotJSON{
			Slot:     sl.Index,
			Name:     sl.Name,
			Calls:    sl.Calls,
			TotalCyc: sl.TotalCyc,
			TotalMS:  totalMS,
			AvgCyc:   avgCyc,
			AvgUs:    avgUs,
			MinCyc:   sl.MinCyc,
			MaxCyc:   sl.MaxCyc,
			Pmc0Sum:  sl.Pmc0Sum,
			Pmc1Sum:  sl.Pmc1Sum,
		}
		c0, c1 := "-", "-"
		if pmuOn {
			row.Pmc0PerOp = float64(sl.Pmc0Sum) / callsF
			row.Pmc1PerOp = float64(sl.Pmc1Sum) / callsF
			if meta.Col0IsIPC && sl.TotalCyc > 0 {
				row.IPC = float64(sl.Pmc0Sum) / float64(sl.TotalCyc)
				c0 = xsp("%.3f", row.IPC)
			} else {
				c0 = xsp("%.2f", row.Pmc0PerOp)
			}
			c1 = xsp("%.2f", row.Pmc1PerOp)
		}
		rows = append(rows, row)
		xfp(&b, "%-22s %10d %9.3f %10.1f %9.3f %10d %10d %11s %11s\n",
			sl.Name, sl.Calls, totalMS, avgCyc, avgUs, sl.MinCyc, sl.MaxCyc, c0, c1)
	}
	return b.String(), rows
}

func formatKBenchSingle(tag string, samples int, pmuMode, pmuPresent, cpuKhz uint32, items []KBenchItemAgg) string {
	meta := pmuMeta(pmuMode)
	pmuOn := pmuPresent != 0 && pmuMode != kprofPmuDisabled
	var b xsb
	xfp(&b, "kbench single (tag=%s, samples=%d, pmu=%d [%s, present=%d], cpu=%.3f MHz):\n",
		tag, samples, pmuMode, meta.Name, pmuPresent, float64(cpuKhz)/1000.0)
	xfp(&b, "%-15s %-26s %7s %11s %8s %9s %9s %11s %11s\n",
		"Cat", "Name", "Iters", "Med cyc/op", "MAD", "us/op", "MB/s", meta.Col0, meta.Col1)
	for _, it := range items {
		if it.Status != "ok" {
			xfp(&b, "%-15s %-26s %7d %11s %8s %9s %9s %11s %11s\n",
				it.Category, it.Name, it.Iters, xsp("[%s]", it.Status), "-", "-", "-", "-", "-")
			continue
		}
		mbStr := "-"
		if it.MedMBps > 0 {
			mbStr = xsp("%.1f", it.MedMBps)
		}
		c0, c1 := "-", "-"
		if pmuOn {
			if meta.Col0IsIPC {
				c0 = xsp("%.3f", it.MedIPC)
			} else {
				c0 = xsp("%.2f", it.MedPmc0PerOp)
			}
			c1 = xsp("%.2f", it.MedPmc1PerOp)
		}
		xfp(&b, "%-15s %-26s %7d %11.1f %8.1f %9.3f %9s %11s %11s\n",
			it.Category, it.Name, it.Iters, it.MedCycPerOp, it.MADCycPerOp, it.MedUsPerOp, mbStr, c0, c1)
	}
	return b.String()
}

func formatKBenchAB(r *KBenchABReceipt) string {
	meta := pmuMeta(r.PmuMode)
	var b xsb
	xfp(&b, "kbench A/B (base=%s head=%s, samples=%d, pmu=%d [%s]):\n",
		r.BaseTag, r.HeadTag, r.Samples, r.PmuMode, meta.Name)
	xfp(&b, "%-16s %5s %12s %12s %10s %10s %8s\n",
		"Category", "Items", "Base cyc", "Head cyc", "Delta bps", "Noise bps", "Pts")
	for i, c := range r.Categories {
		var pts int64
		if i < len(r.Bank.CategoryPts) {
			pts = r.Bank.CategoryPts[i]
		}
		xfp(&b, "%-16s %5d %12d %12d %+10d %10d %+8d\n",
			c.Category, c.Items, c.BaseCyc, c.HeadCyc, c.DeltaBps, c.NoiseBps, pts)
	}
	xfp(&b, "kept_bytes: base=%d head=%d (%+d B)\n", r.BaseKeptBytes, r.HeadKeptBytes, r.HeadKeptBytes-r.BaseKeptBytes)
	xfp(&b, "bank: %s\n", r.Bank.Line())
	if r.ReceiptPath != "" {
		xfp(&b, "receipt saved: %s\n", r.ReceiptPath)
	}
	return b.String()
}

// ---- command registrations ----

func init() {
	regS("kprof", "read/control OXOS Ring-0 kernel profiler (ordinal 453)", "xbx --ticket N kprof [--reset] [--enable -1|0|1] [--pmu -1|0..3|255]", `
Reads and controls the dev-only OXOS Ring-0 kernel profiler block (XK_KPROF_BLOCK via g_kprof_ptr).
Example: xbx --ticket 9 kprof --enable 1 --pmu 0 --reset
Exit codes: 0 ok; 1 failed; 2 refused; 3 console down.`, func(fs xfs) xrun {
		reset := fs.Bool("reset", false, "bump ResetSeq to zero all profiler slots")
		enable := fs.Int("enable", -1, "set profiler enabled (-1 unchanged, 0 off, 1 on)")
		pmu := fs.Int("pmu", -1, "set P6 PMU preset (-1 unchanged, 0..3, 255 RDTSC-only)")
		return func(c *Ctx, pos xss) int {
			switch {
			case len(pos) > 0:
				return c.use("kprof takes flags only (see: xbx kprof --help)")
			case *enable < -1 || *enable > 1:
				return c.use("--enable must be -1, 0, or 1")
			case *pmu != -1 && !validPmuMode(*pmu):
				return c.use("--pmu must be -1, 0..3, or 255")
			}
			return c.withSession(func(s *Session) int {
				sym := tableLookup(mustS(s.Symbols()))
				addr := mustS(s.readKProfPtr(sym))
				blk := mustS(s.readKProfBlock(addr))

				var pokes xpw
				wantResetSeq := blk.ResetSeq
				if *pmu >= 0 {
					pokes = append(pokes, PokeReq{Addr: addr + kprofOffPmuMode, Data: appendU32(nil, uint32(*pmu))})
				}
				if *reset {
					wantResetSeq = blk.ResetSeq + 1
					pokes = append(pokes, PokeReq{Addr: addr + kprofOffResetSeq, Data: appendU32(nil, wantResetSeq)})
				}
				if *enable >= 0 {
					pokes = append(pokes, PokeReq{Addr: addr + kprofOffEnabled, Data: appendU32(nil, uint32(*enable))})
				}
				if len(pokes) > 0 {
					sts := mustS(s.X.Poke(pokes, s.Soon()))
					for i, st := range sts {
						if st != 0 {
							mustSOK(xef("kprof control poke #%d refused: %s", i, pokeStatusText(st)))
						}
					}
					willBeEnabled := (*enable == 1) || (*enable == -1 && blk.Enabled != 0)
					if *reset && willBeEnabled {
						for end := xnow().Add(kprofResetWait); xnow().Before(end); xslp(kprofPollGap) {
							if cur, err := s.readKProfBlock(addr); err == nil {
								blk = cur
								if blk.AppliedResetSeq == wantResetSeq {
									break
								}
							}
						}
					} else {
						blk = mustS(s.readKProfBlock(addr))
					}
				}

				tscPerUs := float64(s.Hello.TscUS)
				if tscPerUs <= 0 {
					tscPerUs = float64(kbenchDefaultCPUKhz) / 1000.0
				}
				txt, slots := formatKProf(s.Hello.Tag, addr, blk, tscPerUs)
				c.Detail = xsp("en=%d pmu=%d active=%d", blk.Enabled, blk.ActivePmuMode, len(slots))
				return c.ok(M{
					"build_tag":         s.Hello.Tag,
					"kprof_addr":        addr,
					"enabled":           blk.Enabled != 0,
					"pmu_mode":          blk.PmuMode,
					"active_pmu_mode":   blk.ActivePmuMode,
					"pmu_mode_name":     pmuMeta(blk.ActivePmuMode).Name,
					"pmu_present":       blk.PmuPresent != 0,
					"reset_seq":         blk.ResetSeq,
					"applied_reset_seq": blk.AppliedResetSeq,
					"bench_report_addr": blk.BenchReportAddr,
					"tsc_per_us":        tscPerUs,
					"slots":             slots,
				}, txt)
			})
		}
	})

	regS("kbench", "run OXOS in-kernel microbenchmark suite (ordinal 454)", "xbx --ticket N kbench [--cats all|a,b] [--samples 3] [--pmu 0] [--scene b30_warthog] [--gameplay-frames 90] [--base A.xbe --head B.xbe [--base-kept-bytes N --head-kept-bytes N] [--base-sha S --head-sha S] [--save-receipt]]", `
Runs the dev-only OXOS in-kernel microbenchmark suite (XkKBenchRun via g_kbench_*) plus real Halo CE game_load profiling; with --base/--head runs ABBA A/B judged via ratchet.JudgeKernelBank.
Example: xbx --ticket 9 kbench --cats all --samples 3 --pmu 0 --json
Exit codes: 0 passed; 1 failed or kernel/bank FAIL; 2 refused; 3 console down.`, func(fs xfs) xrun {
		catsFlag := fs.String("cats", "all", "categories: all or comma list of bulk_mem,alloc_mm,sched_sync,storage_fs_cci,hw_loader,game_load")
		samples := fs.Int("samples", 3, "passes per build (ABBA interleaved in A/B mode)")
		pmu := fs.Int("pmu", 0, "P6 PMU preset (0..3, 255 RDTSC-only)")
		sceneFlag := fs.String("scene", kbenchDefaultScene, "saved Halo CE scene for game_load category")
		gameplayFrames := fs.Int("gameplay-frames", int(kbenchDefaultGameplayFrames), "live gameplay Presents to profile after level load")
		baseXBE := fs.String("base", "", "base .xbe (A) for ABBA comparison")
		headXBE := fs.String("head", "", "head .xbe (B) for ABBA comparison")
		baseKept := fs.Int64("base-kept-bytes", 0, "base release kernel kept bytes")
		headKept := fs.Int64("head-kept-bytes", 0, "head release kernel kept bytes")
		baseSHA := fs.String("base-sha", "", "base commit SHA for AB receipt")
		headSHA := fs.String("head-sha", "", "head commit SHA for AB receipt")
		saveReceipt := fs.Bool("save-receipt", false, "save kernel_ab_<sha>.json into h7 receipts dir")
		return func(c *Ctx, pos xss) int {
			switch {
			case len(pos) > 0:
				return c.use("kbench takes flags only (see: xbx kbench --help)")
			case *samples < 1:
				return c.use("--samples must be >= 1")
			case !validPmuMode(*pmu):
				return c.use("--pmu must be 0..3 or 255")
			case *gameplayFrames < 0:
				return c.use("--gameplay-frames must be >= 0")
			case (*baseXBE == "") != (*headXBE == ""):
				return c.use("give both --base and --head for A/B mode, or neither")
			case *baseKept < 0 || *headKept < 0:
				return c.use("--base-kept-bytes and --head-kept-bytes must be >= 0")
			}
			catMask, err := parseKBenchCats(*catsFlag)
			if err != nil {
				return c.use(err.Error())
			}
			if catMask&kbenchCatGameLoadMask != 0 {
				rows := must(loadScenes())
				if _, _, code, msg := resolveScene(rows, *sceneFlag, "", ""); code != "" {
					return c.Refuse(code, msg)
				}
			}
			ab := *baseXBE != ""
			if *saveReceipt && !ab {
				return c.use("--save-receipt requires A/B mode (--base and --head)")
			}
			if *saveReceipt && catMask != kbenchCatAllMask {
				return c.use("--save-receipt requires --cats all (all 6 canonical categories)")
			}
			*headSHA = benchSHA(*headSHA)
			if ab && *baseSHA == "" {
				*baseSHA = kbenchGitBaseSHA()
			}
			if *saveReceipt && *headSHA == "" {
				return c.use("--save-receipt requires a head_sha (give --head-sha)")
			}

			rems := [2]string{devRoot + "/xbx/kbench_base.xbe", devRoot + "/xbx/kbench_head.xbe"}
			srcs := [2]string{*baseXBE, *headXBE}
			var putFiles []PutFile
			var ftags [2]string
			for i, src := range srcs {
				if !ab {
					break
				}
				ftag := xbeTag(src)
				if ftag == "" {
					return c.Refuse("bad-file", src+": want a .xbe file")
				}
				if has, known := buildHasLink(ftag); !has {
					return c.Refuse("no-link", noLinkMsg(ftag, known))
				}
				ftags[i] = ftag
				fl, ferr := localFiles(src, rems[i], false)
				if ferr != nil {
					return c.RefuseErr("bad-file", ferr)
				}
				putFiles = append(putFiles, fl...)
			}

			return c.withSession(func(s *Session) int {
				if !ab {
					reps := make([]*KBenchReport, 0, *samples)
					for range *samples {
						reps = append(reps, mustS(s.runKBenchFullPass(catMask, uint32(*pmu), *sceneFlag, uint32(*gameplayFrames))))
					}
					items := aggregateKBenchSamples(reps)
					last := reps[len(reps)-1]
					txt := formatKBenchSingle(s.Hello.Tag, *samples, last.PmuMode, last.PmuPresent, last.CpuKhz, items)
					c.Detail = xsp("single items=%d samples=%d", len(items), *samples)
					out := M{
						"ok":          true,
						"mode":        "single",
						"build_tag":   s.Hello.Tag,
						"samples":     *samples,
						"cat_mask":    catMask,
						"pmu_mode":    last.PmuMode,
						"pmu_present": last.PmuPresent != 0,
						"cpu_khz":     last.CpuKhz,
						"items":       items,
					}
					if catMask&kbenchCatGameLoadMask != 0 {
						out["scene"] = *sceneFlag
						out["gameplay_frames"] = uint32(*gameplayFrames)
					}
					if *headSHA != "" {
						out["head_sha"] = *headSHA
					}
					return c.okE(out, txt)
				}

				// ABBA mode: upload both images, interleave A, B, B, A ... passes.
				if _, _, rc := c.putWithRoom(s, putFiles, true); rc != ExitOK {
					return rc
				}
				for i, f := range srcs {
					keepDeploySyms(xpdir(f), ftags[i])
				}

				var reps [2][]*KBenchReport
				var tags [2]string
				kernelMask := catMask & kbenchKernelCatMask
				for i := range *samples {
					for j := range rems {
						k := j ^ (i & 1)
						r := mustS(s.Relaunch(rems[k], "", 0, 0))
						if ftags[k] != "" && r.Hello.Tag != "" {
							keepDeploySyms("", ftags[k], r.Hello.Tag)
						}
						tags[k] = r.Hello.Tag
						mustSOK(s.waitKBenchQuiet(r.Hello.Boot))
						if catMask&kbenchCatGameLoadMask != 0 {
							mustSOK(s.waitMenuUp())
						}
						if kernelMask != 0 {
							for range kbenchWarmupPasses {
								_ = mustS(s.runKBenchPass(kernelMask, uint32(*pmu)))
							}
						}
						reps[k] = append(reps[k], mustS(s.runKBenchFullPass(catMask, uint32(*pmu), *sceneFlag, uint32(*gameplayFrames))))
					}
				}

				cats, baseItems, headItems := compareKBenchAB(reps[0], reps[1])
				bankPts := readH7BankPts(ratchet.KernelBankKey)
				bug := xenv("H7_BUG") == "1"
				bankRes := ratchet.JudgeKernelBank(ratchet.KernelBankInput{
					Categories:    kernelBankSamples(cats),
					BaseKeptBytes: *baseKept,
					HeadKeptBytes: *headKept,
					BankPts:       bankPts,
					BugIssue:      bug,
				})

				allItemsOK := len(baseItems) > 0 && len(headItems) > 0
				for _, it := range baseItems {
					if it.Status != "ok" {
						allItemsOK = false
						break
					}
				}
				for _, it := range headItems {
					if it.Status != "ok" {
						allItemsOK = false
						break
					}
				}

				rec := KBenchABReceipt{
					OK:             bankRes.Verdict == "PASS" && allItemsOK,
					Mode:           "ab",
					BaseTag:        tags[0],
					HeadTag:        tags[1],
					BaseSHA:        *baseSHA,
					HeadSHA:        *headSHA,
					Samples:        *samples,
					PmuMode:        uint32(*pmu),
					BaseKeptBytes:  *baseKept,
					HeadKeptBytes:  *headKept,
					Categories:     cats,
					Bank:           bankRes,
					BaseItems:      baseItems,
					HeadItems:      headItems,
				}
				if catMask&kbenchCatGameLoadMask != 0 {
					rec.Scene = *sceneFlag
					rec.GameplayFrames = uint32(*gameplayFrames)
				}
				if *saveReceipt {
					if !allItemsOK {
						rec.OK = false
						c.Errorf("receipt: refusing to save receipt with failed/skipped benchmark items\n")
					} else if verr := ratchet.ValidateKernelCategories(kernelBankSamples(cats)); verr != nil {
						rec.OK = false
						c.Errorf("receipt: %v\n", verr)
					} else if p, serr := saveKernelReceipt(*headSHA, rec); serr == nil {
						rec.ReceiptPath = p
					} else {
						rec.OK = false
						c.Errorf("receipt: %v\n", serr)
					}
				}
				c.Detail = xsp("ab %s net=%+dpts cats=%d", bankRes.Verdict, bankRes.NetPts, len(cats))
				c.Emit(rec, formatKBenchAB(&rec))
				if !rec.OK {
					return ExitFailed
				}
				return ExitOK
			})
		}
	})
}
