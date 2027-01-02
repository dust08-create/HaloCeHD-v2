package main

import (
	"bytes"
	"cmp"
	"encoding/binary"
	"slices"
)

const xbeSecSize = 0x38

var xbeHdrPtrs = [...]int{0x14C, 0x150, 0x154, 0x164, 0x168, 0x16C, 0x170}

type xbeSection struct {
	words   [5]uint32 // flags, va, vs, raw, raw size
	namePtr uint32
	name    []byte
	refcnt  uint32
	digest  [20]byte
}

type secInfo struct{ va, vs, raw, rs int64 }

func u32At(d []byte, o int64) (uint32, error) {
	if o < 0 || o+4 > int64(len(d)) {
		return 0, ef("xbe: read at 0x%x outside image (0x%x bytes)", o, len(d))
	}
	return binary.LittleEndian.Uint32(d[o:]), nil
}

func u32Pair(d []byte, a, b int64) (uint32, uint32, error) {
	x, e1 := u32At(d, a)
	y, e2 := u32At(d, b)
	return x, y, cmp.Or(e1, e2)
}

func put32(d []byte, o int, v int64) { binary.LittleEndian.PutUint32(d[o:], uint32(v&0xFFFFFFFF)) }

func xbeSections(d []byte) (base, sh int64, secs []xbeSection, err error) {
	b, s, err := u32Pair(d, 0x104, 0x120)
	n, err2 := u32At(d, 0x11C)
	if err = cmp.Or(err, err2); err != nil {
		return
	}
	base, sh = int64(b), int64(s)-int64(b)
	for i := int64(0); i < int64(n); i++ {
		o := sh + i*xbeSecSize
		var w [7]uint32
		for k := range w {
			if w[k], err = u32At(d, o+4*int64(k)); err != nil {
				return
			}
		}
		no := int64(w[5]) - base
		if no < 0 || no >= int64(len(d)) {
			return 0, 0, nil, ef("xbe: section %d name outside image", i)
		}
		end := bytes.IndexByte(d[no:], 0)
		if end < 0 || o+0x38 > int64(len(d)) {
			return 0, 0, nil, ef("xbe: section %d malformed", i)
		}
		sec := xbeSection{words: [5]uint32{w[0], w[1], w[2], w[3], w[4]}, namePtr: w[5], name: d[no : no+int64(end)], refcnt: w[6]}
		copy(sec.digest[:], d[o+0x24:o+0x38])
		secs = append(secs, sec)
	}
	return
}

func addSection(d []byte, name string, size int64, flags uint32) ([]byte, secInfo, error) {
	return addSectionRS(d, name, size, size, flags)
}

func addSectionRS(d []byte, name string, vs, rs int64, flags uint32) (out []byte, info secInfo, err error) {
	base, sh, secs, err := xbeSections(d)
	if err != nil {
		return
	}
	if len(secs) == 0 {
		return nil, info, ef("xbe: no sections")
	}
	hdrSize64, err := u32At(d, 0x108)
	if err != nil {
		return
	}
	hdrSize := int64(hdrSize64)
	firstRaw := int64(secs[0].words[3])
	n := int64(len(secs))
	tblEnd := sh + n*xbeSecSize
	var namesEnd, maxVA, maxRaw int64
	for _, s := range secs {
		firstRaw = min(firstRaw, int64(s.words[3]))
		namesEnd = max(namesEnd, int64(s.namePtr)-base+int64(len(s.name))+1)
		maxVA = max(maxVA, int64(s.words[1])+int64(s.words[2]))
		maxRaw = max(maxRaw, int64(s.words[3])+int64(s.words[4]))
	}
	blobStart := alignUp(namesEnd, 4)
	refsStart := tblEnd + xbeSecSize
	head, skip := make([]int64, n+1), int64(0)
	for i := range head {
		if i < len(secs) && secs[i].words[0]&6 == 4 || i == len(secs) && flags&6 == 4 {
			skip++
		}
		head[i] = int64(i) + skip
	}
	refsEnd := refsStart + (head[n]+2)*2
	nameB := append([]byte(name), 0)
	var namesBlob []byte
	for _, s := range secs {
		namesBlob = append(append(namesBlob, s.name...), 0)
	}
	newBlobStart := alignUp(refsEnd+int64(len(namesBlob))+int64(len(nameB)), 4)
	shift := newBlobStart - blobStart
	dl := int64(len(d))
	slice := func(a, b int64) []byte {
		a = min(max(a, 0), dl)
		return d[a:min(max(b, a), dl)]
	}
	blob := slice(blobStart, hdrSize)
	newHdrEnd := newBlobStart + int64(len(blob))
	if over := newHdrEnd - firstRaw; over > 0 && over <= int64(len(blob)) && !slices.ContainsFunc(blob[int64(len(blob))-over:], func(b byte) bool { return b != 0 }) {
		blob = blob[:int64(len(blob))-over]
		newHdrEnd = newBlobStart + int64(len(blob))
	}
	if newHdrEnd > firstRaw {
		return nil, info, ef("header would overrun first section raw data (0x%x > 0x%x)", newHdrEnd, firstRaw)
	}
	va := alignUp(maxVA, 0x1000)
	raw := alignUp(maxRaw, 0x1000)
	vs = alignUp(vs, 0x1000)
	rs = min(vs, max(0x1000, alignUp(rs, 0x1000)))
	out = append([]byte(nil), slice(0, sh)...)
	pack := func(vals ...int64) error {
		for _, v := range vals {
			if v < 0 || v > 0xFFFFFFFF {
				return ef("xbe: value %d overflows 32 bits", v)
			}
			out = binary.LittleEndian.AppendUint32(out, uint32(v))
		}
		return nil
	}
	cur := base + refsEnd
	for i, s := range secs {
		for _, v := range s.words {
			out = binary.LittleEndian.AppendUint32(out, v)
		}
		if err = pack(cur, int64(s.refcnt), base+refsStart+2*head[i], base+refsStart+2*(head[i]+1)); err != nil {
			return
		}
		out = append(out, s.digest[:]...)
		cur += int64(len(s.name)) + 1
	}
	if err = pack(int64(flags), va, vs, raw, rs, cur, 0, base+refsStart+2*head[n], base+refsStart+2*(head[n]+1)); err != nil {
		return
	}
	zeros := func(k int64) { out = append(out, make([]byte, max(k, 0))...) }
	zeros(20 + refsEnd - refsStart)
	out = append(out, append(namesBlob, nameB...)...)
	zeros(newBlobStart - int64(len(out)))
	out = append(out, blob...)
	zeros(firstRaw - int64(len(out)))
	put32(out, 0x11C, n+1)
	put32(out, 0x108, min(alignUp(newHdrEnd, 0x1000), firstRaw))
	for _, off := range xbeHdrPtrs {
		var v uint32
		if v, err = u32At(out, int64(off)); err != nil {
			return
		}
		if v != 0 && base+blobStart <= int64(v) && int64(v) < base+hdrSize {
			put32(out, off, int64(v)+shift)
		}
	}
	old, err := u32At(d, 0x10C)
	if err != nil {
		return
	}
	put32(out, 0x10C, max(int64(old), va+vs-base))
	body := slice(firstRaw, int64(len(d)))
	rel := min(max(raw-firstRaw, 0), int64(len(body)))
	out = append(out, body[:rel]...)
	zeros(rs)
	out = append(out, body[rel:]...)
	return out, secInfo{va: va, vs: vs, raw: raw, rs: rs}, nil
}

const (
	xbeEntryKey     uint32 = 0xA8FC57AB
	xbeThunkKey     uint32 = 0x5B6D40B6
	xbeOrigEntryVA  uint32 = 0x00015CC9
	xbeOrigThunkVA  uint32 = 0x001D6620
	xbeOrigThunkCnt        = 134
)

var extraKernelOrdinals = [...]uint32{
	45,  // HalReadSMBusValue
	154, // KeSystemTime
	174, // MmIsAddressValid
	177, // MmMapIoSpace
	183, // MmUnmapIoSpace
	324, // XboxKrnlVersion
	326, // XeImageFileName
}

func extendKernelThunks(x []byte, cave secInfo, syms map[string]int64) error {
	entryVA, ok := syms["h7_xbe_entry"]
	if !ok {
		return ef("xbe: h7_xbe_entry symbol missing")
	}
	kthunkVA, ok := syms["h7_kthunk"]
	if !ok {
		return ef("xbe: h7_kthunk symbol missing")
	}
	ep, kt, err := u32Pair(x, 0x128, 0x158)
	if err != nil {
		return err
	}
	if ep^xbeEntryKey != xbeOrigEntryVA {
		return ef("xbe: unexpected EntryPoint 0x%08x (want 0x%08x)", ep^xbeEntryKey, xbeOrigEntryVA)
	}
	if kt^xbeThunkKey != xbeOrigThunkVA {
		return ef("xbe: unexpected KernelImageThunkAddress 0x%08x (want 0x%08x)", kt^xbeThunkKey, xbeOrigThunkVA)
	}
	_, _, secs, err := xbeSections(x)
	if err != nil {
		return err
	}
	origRaw, tv := int64(-1), int64(xbeOrigThunkVA)
	for _, s := range secs {
		if va, vs, raw := int64(s.words[1]), int64(s.words[2]), int64(s.words[3]); tv >= va && tv < va+vs {
			origRaw = raw + (tv - va)
			break
		}
	}
	if origRaw < 0 {
		return ef("xbe: stock KernelImageThunkAddress 0x%08x not in any section", xbeOrigThunkVA)
	}
	var origOrds []uint32
	for len(origOrds) <= 512 {
		v, err := u32At(x, origRaw+int64(len(origOrds))*4)
		if err != nil {
			return err
		}
		if v == 0 {
			break
		}
		origOrds = append(origOrds, v)
	}
	if len(origOrds) != xbeOrigThunkCnt {
		return ef("xbe: stock kernel thunk table has %d entries (want %d)", len(origOrds), xbeOrigThunkCnt)
	}
	total := len(origOrds) + len(extraKernelOrdinals) + 1
	kthunkOff, need := cave.raw+(kthunkVA-cave.va), int64(total*4)
	if kthunkVA < cave.va || kthunkVA+need > cave.va+cave.rs || kthunkOff < 0 || kthunkOff+need > int64(len(x)) {
		return ef("xbe: h7_kthunk (0x%x, %d dwords) outside .cave", kthunkVA, total)
	}
	if entryVA < cave.va || entryVA >= cave.va+cave.rs {
		return ef("xbe: h7_xbe_entry (0x%x) outside .cave", entryVA)
	}
	for _, ord := range extraKernelOrdinals {
		origOrds = append(origOrds, 0x80000000|ord)
	}
	for i, v := range append(origOrds, 0) {
		put32(x, int(kthunkOff)+i*4, int64(v))
	}
	put32(x, 0x158, int64(uint32(kthunkVA)^xbeThunkKey))
	put32(x, 0x128, int64(uint32(entryVA)^xbeEntryKey))
	return nil
}

func patchCertTitle(x []byte) error {
	base, certVA, err := u32Pair(x, 0x104, 0x118)
	if err != nil {
		return err
	}
	cert := int64(certVA) - int64(base)
	if cert < 0 || cert+0x1D0 > int64(len(x)) {
		return ef("xbe: certificate 0x%x outside image", cert)
	}
	p := x[cert+0x08 : cert+0x5C]
	clear(p)
	binary.LittleEndian.PutUint32(p, 0x48373230)
	copy(p[4:], "H\x00a\x00l\x00o\x00 \x00C\x00E\x00 \x00H\x00D")
	return nil
}
