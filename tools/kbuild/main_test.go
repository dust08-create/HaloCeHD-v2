package main

import (
	"encoding/binary"
	"testing"
)

func TestFlattenPE(t *testing.T) {
	// Synthesize a minimal PE32 at 0x84000000 with FileAlignment=0x200 and one .text + one .bss section.
	raw := make([]byte, 0x600)
	raw[0], raw[1] = 'M', 'Z'
	peOff := uint32(0x40)
	binary.LittleEndian.PutUint32(raw[0x3C:], peOff)
	binary.LittleEndian.PutUint32(raw[peOff:], 0x00004550)   // PE\0\0
	binary.LittleEndian.PutUint16(raw[peOff+6:], 2)         // 2 sections
	binary.LittleEndian.PutUint16(raw[peOff+20:], 0xE0)     // SizeOfOptionalHeader
	oh := peOff + 24
	binary.LittleEndian.PutUint16(raw[oh:], 0x010B)         // PE32
	binary.LittleEndian.PutUint32(raw[oh+0x10:], 0x1004)    // EntryRVA
	binary.LittleEndian.PutUint32(raw[oh+0x1C:], 0x84000000)
	binary.LittleEndian.PutUint32(raw[oh+0x24:], 0x200)     // FileAlignment
	binary.LittleEndian.PutUint32(raw[oh+0x38:], 0x3000)    // SizeOfImage
	binary.LittleEndian.PutUint32(raw[oh+0x3C:], 0x200)     // SizeOfHeaders

	sh := oh + 0xE0
	// Section 0: .text at VA 0x1000, raw 0x200, len 0x200
	binary.LittleEndian.PutUint32(raw[sh+8:], 0x100)
	binary.LittleEndian.PutUint32(raw[sh+12:], 0x1000)
	binary.LittleEndian.PutUint32(raw[sh+16:], 0x200)
	binary.LittleEndian.PutUint32(raw[sh+20:], 0x200)
	// Section 1: .bss at VA 0x2000, raw 0, vsize 0x800
	binary.LittleEndian.PutUint32(raw[sh+40+8:], 0x800)
	binary.LittleEndian.PutUint32(raw[sh+40+12:], 0x2000)

	raw[0x204] = 0xC3 // RET at EntryRVA 0x1004

	flat, base, ep, err := flattenPE(raw)
	if err != nil {
		t.Fatalf("flattenPE failed: %v", err)
	}
	if base != 0x84000000 || ep != 0x1004 || len(flat) != 0x3000 {
		t.Fatalf("unexpected metadata: base=0x%x ep=0x%x len=0x%x", base, ep, len(flat))
	}
	if flat[0x1004] != 0xC3 {
		t.Fatalf("expected 0xC3 at 0x1004, got 0x%02x", flat[0x1004])
	}
	if binary.LittleEndian.Uint32(flat[oh+0x38:]) != 0x3000 {
		t.Fatalf("SizeOfImage mismatch in flat header")
	}
}
