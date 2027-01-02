// SPDX-License-Identifier: GPL-2.0-only
// Pure-C11 helpers for XBE section bounds validation, H7MAP compacted page
// queries/protection, and in-memory .jmp hotpatch application.
// Shared between oxos/kernel/src/titles/title_loader.c and host unit tests.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XK_H7MAP_XBE_BASE 0x10000u
#define XK_H7MAP_REC_VA   0x00000001u

typedef struct _XK_COMPACT_PATCH_REC {
    uint32_t Offset;
    uint16_t Length;
    uint8_t  Flags;
    uint8_t  Reserved;
    uint32_t DataOffset;
} XK_COMPACT_PATCH_REC;
_Static_assert(sizeof(XK_COMPACT_PATCH_REC) == 12, "XK_COMPACT_PATCH_REC must be 12 bytes");

typedef void (*XK_PATCH_WRITE_FN)(uint32_t dstVa, const uint8_t *src, uint32_t len, void *ctx);
typedef void (*XK_PROTECT_RANGE_FN)(uint32_t startVa, uint32_t size, void *ctx);

static inline bool XkValidateXbeSectionBounds(uint32_t virtualAddress, uint32_t virtualSize, uint32_t sizeOfImage) {
    if (sizeOfImage > 0xFFFFFFFFu - XK_H7MAP_XBE_BASE)
        return false;
    if (!virtualSize)
        return true;
    uint32_t imgEnd = XK_H7MAP_XBE_BASE + sizeOfImage;
    if (virtualAddress < XK_H7MAP_XBE_BASE || virtualAddress > imgEnd)
        return false;
    if (virtualSize > imgEnd - virtualAddress)
        return false;
    if (virtualSize > 0xFFFFF000u - virtualAddress)
        return false;
    return true;
}

static inline uint32_t XkClampSectionRawLen(uint32_t sizeOfRawData, uint32_t virtualSize) {
    return sizeOfRawData < virtualSize ? sizeOfRawData : virtualSize;
}

static inline bool XkH7MapPageDead(const uint8_t *bitmap, uint32_t bitmapPages, uint32_t imagePage) {
    if (!bitmap || imagePage >= bitmapPages)
        return false;
    return (bitmap[imagePage >> 3] & (uint8_t)(1u << (imagePage & 7u))) != 0;
}

static inline bool XkH7MapRangeHasDead(const uint8_t *bitmap, uint32_t bitmapPages, uint32_t startVa, uint32_t size) {
    if (!bitmap || !size || startVa < XK_H7MAP_XBE_BASE || startVa > 0xFFFFFFFFu - size)
        return false;
    uint32_t p0 = (startVa - XK_H7MAP_XBE_BASE) >> 12;
    uint32_t p1 = ((startVa + size - 1u) - XK_H7MAP_XBE_BASE) >> 12;
    for (uint32_t p = p0; p <= p1 && p < bitmapPages; p++) {
        if (XkH7MapPageDead(bitmap, bitmapPages, p))
            return true;
    }
    return false;
}

static inline uint32_t XkApplySectionPatches(
    uint32_t secVirtualAddress,
    uint32_t secVirtualSize,
    uint32_t secPointerToRawData,
    uint32_t secSizeOfRawData,
    const XK_COMPACT_PATCH_REC *recs,
    uint32_t recCount,
    const uint8_t *data,
    uint32_t dataBytes,
    const uint8_t *h7map,
    uint32_t h7mapPages,
    XK_PATCH_WRITE_FN writeFn,
    void *ctx
) {
    if (!secVirtualSize || secVirtualAddress < XK_H7MAP_XBE_BASE || secVirtualSize > 0xFFFFF000u - secVirtualAddress)
        return 0;
    uint32_t applied = 0;
    uint32_t rawClamped = XkClampSectionRawLen(secSizeOfRawData, secVirtualSize);
    for (uint32_t i = 0; i < recCount; i++) {
        const XK_COMPACT_PATCH_REC *r = &recs[i];
        uint32_t len = r->Length;
        if (!len || r->DataOffset > dataBytes || len > dataBytes - r->DataOffset || r->Offset > 0xFFFFFFFFu - len)
            continue;
        uint32_t recStart = r->Offset;
        uint32_t recEnd = recStart + len;
        uint32_t span = (r->Flags & XK_H7MAP_REC_VA) ? secVirtualSize : rawClamped;
        if (!span)
            continue;
        uint32_t secStart = (r->Flags & XK_H7MAP_REC_VA) ? secVirtualAddress : secPointerToRawData;
        if (secStart > 0xFFFFFFFFu - span)
            continue;
        uint32_t secEnd = secStart + span;
        if (recStart < secEnd && recEnd > secStart) {
            uint32_t lo = recStart > secStart ? recStart : secStart;
            uint32_t hi = recEnd < secEnd ? recEnd : secEnd;
            uint32_t dstVa = secVirtualAddress + (lo - secStart);
            uint32_t srcOff = r->DataOffset + (lo - recStart);
            uint32_t rem = hi - lo;
            bool wroteAny = false;
            while (rem) {
                uint32_t pageVa = dstVa & ~0xFFFu;
                uint32_t chunk = 0x1000u - (dstVa & 0xFFFu);
                if (chunk > rem)
                    chunk = rem;
                if (!h7map || !XkH7MapPageDead(h7map, h7mapPages, (pageVa - XK_H7MAP_XBE_BASE) >> 12)) {
                    writeFn(dstVa, data + srcOff, chunk, ctx);
                    wroteAny = true;
                }
                dstVa += chunk;
                srcOff += chunk;
                rem -= chunk;
            }
            if (wroteAny)
                applied++;
        }
    }
    return applied;
}

static inline void XkProtectCompactedRange(
    uint32_t start,
    uint32_t end,
    const uint8_t *h7map,
    uint32_t h7mapPages,
    XK_PROTECT_RANGE_FN protectFn,
    void *ctx
) {
    if (start >= end || start < XK_H7MAP_XBE_BASE)
        return;
    if (!h7map) {
        protectFn(start, end - start, ctx);
        return;
    }
    uint32_t cur = start;
    while (cur < end) {
        uint32_t pageVa = cur & ~0xFFFu;
        uint32_t nextVa = pageVa + 0x1000u;
        if (nextVa > end || nextVa < pageVa)
            nextVa = end;
        if (XkH7MapPageDead(h7map, h7mapPages, (pageVa - XK_H7MAP_XBE_BASE) >> 12)) {
            cur = nextVa;
            continue;
        }
        uint32_t runStart = cur;
        uint32_t runEnd = nextVa;
        while (runEnd < end) {
            uint32_t np = runEnd & ~0xFFFu;
            if (XkH7MapPageDead(h7map, h7mapPages, (np - XK_H7MAP_XBE_BASE) >> 12))
                break;
            uint32_t stepEnd = np + 0x1000u;
            runEnd = (stepEnd < end && stepEnd > np) ? stepEnd : end;
        }
        protectFn(runStart, runEnd - runStart, ctx);
        cur = runEnd;
    }
}
