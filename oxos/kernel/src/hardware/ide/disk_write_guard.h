// Which disk sectors a write may reach (H720 #780, D-arch-277). Pure checks on plain integers, so the disk driver (hard_disk.c) and its host test
// (tests/unit/disk_write_sim.cpp) compile the same code. Everything not allowed here keeps the write-protected answer.
//
//   level 0  no write
//   level 1  the three cache partitions X:, Y:, Z: (partitions 3, 4, 5: the fixed retail places, sectors 0x400 to 0x400 + 3 * 0x177000)
//   level 2  also the one partition of the XBE path the kernel really started (GamePart: set by the kernel at each title launch, never 0 or 2), if its place was
//            proven (the host kernel reported the same start and length). C: (partition 2) and its place are never written, proven or not (D-arch-285)
// Sectors below 0x400 (the config area, the boot sectors), the whole-disk device and the partition tables are never allowed.
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif
#include "../../titles/hand_over_record.h"

#define XK_WG_CACHE_FIRST 0x400ULL
#define XK_WG_CACHE_SECTORS 0x177000ULL
#define XK_WG_CACHE_END (XK_WG_CACHE_FIRST + 3ULL * XK_WG_CACHE_SECTORS)
#define XK_WG_LEVEL_OFF 0UL
#define XK_WG_LEVEL_CACHE 1UL
#define XK_WG_LEVEL_PROVEN 2UL
#define XK_WG_PARTITIONS 8UL
#define XK_WG_C_FIRST 0x465400ULL
#define XK_WG_C_SECTORS 0xFA000ULL

#define XK_WG_LEVEL2_UNDECIDED ((unsigned char)0)
#define XK_WG_LEVEL2_STARTED ((unsigned char)1)
#define XK_WG_LEVEL2_NOT_ASKED ((unsigned char)2)
#define XK_WG_LEVEL2_NO_PROOF ((unsigned char)3)
#define XK_WG_LEVEL2_NOTHING ((unsigned char)4)

#define XK_WG_HOST_ADOPT_NONE ((unsigned char)0)
#define XK_WG_HOST_ADOPT_PROVEN ((unsigned char)1)
#define XK_WG_HOST_ADOPT_READONLY_C ((unsigned char)2)
#define XK_WG_HOST_ADOPT_BAD_RANGE ((unsigned char)3)
#define XK_WG_HOST_ADOPT_TOUCHES_C ((unsigned char)4)
#define XK_WG_HOST_ADOPT_OVERLAP ((unsigned char)5)
#define XK_WG_HOST_ADOPT_BAD_FATX ((unsigned char)6)
#define XK_WG_HOST_ADOPT_BAD_NUMBER ((unsigned char)7)

typedef struct _WRITE_PROVEN {
    unsigned long long Start, Length; // sectors; Length 0 = not proven
} WRITE_PROVEN;

typedef struct _HOST_PART_IN {
    unsigned long long Start, Length;
    unsigned long Status;
    unsigned char RawFlags;
    unsigned char KeptFlags; // HOST_KEPT_*
} HOST_PART_IN;

typedef struct _HOST_PART_OUT {
    unsigned long long Start, Length; // Length 0 = partition does not exist under OXOS
    bool Proven;                      // true iff ProveWritePartition may prove this partition
    unsigned char Reason;             // HOST_ADOPT_*
} HOST_PART_OUT;

// [lba, lba + count) lies completely in [start, start + length): no overflow for any 64-bit input.
static inline bool WriteRangeInside(unsigned long long lba, unsigned long long count, unsigned long long start, unsigned long long length) {
    return count && lba >= start && lba - start < length && count <= length - (lba - start);
}

// Partition Number is the fixed place of X:, Y: or Z: (start and length in sectors).
static inline bool WriteIsCachePartition(unsigned long number, unsigned long long start, unsigned long long length) {
    return number >= 3 && number <= 5 && start == XK_WG_CACHE_FIRST + (number - 3) * XK_WG_CACHE_SECTORS && length == XK_WG_CACHE_SECTORS;
}

// C: (partition 2) lies at its fixed retail place; no write may touch it, whatever a table or a proof says.
static inline bool WriteTouchesC(unsigned long long start, unsigned long long length) {
    if (!length || start >= XK_WG_C_FIRST + XK_WG_C_SECTORS)
        return false;
    return start >= XK_WG_C_FIRST || length > XK_WG_C_FIRST - start;
}

// The level a cold start begins at, from the proof's outcome: run 1 = the comparison ran; provenMask bit n = partition n proven. Partition 2 (C:) never counts.
// Level 2 only ever adds the one proven game partition (WriteSectorsAllowed), so this changes nothing a failed proof could not already refuse.
static inline unsigned long WriteStartLevel(bool buildAsks, unsigned run, unsigned long provenMask, unsigned char *why) {
    if (!buildAsks) {
        *why = XK_WG_LEVEL2_NOT_ASKED;
        return XK_WG_LEVEL_CACHE;
    }
    if (run != 1) {
        *why = XK_WG_LEVEL2_NO_PROOF;
        return XK_WG_LEVEL_CACHE;
    }
    if (!(provenMask & 0xC2)) { // partitions 1, 6, 7: the places a game folder can be (3 to 5 are the cache partitions, already level 1; 2 is C:)
        *why = XK_WG_LEVEL2_NOTHING;
        return XK_WG_LEVEL_CACHE;
    }
    *why = XK_WG_LEVEL2_STARTED;
    return XK_WG_LEVEL_PROVEN;
}

// A number the game's own partition may be: 1 and 3 up to 7 (never 0, the whole disk, nor 2, C:).
static inline bool WriteGamePartitionValid(unsigned long number) {
    return number >= 1 && number < XK_WG_PARTITIONS && number != 2;
}

// The partition of an XBE path "\Device\Harddisk0\PartitionN\...": N (1 to 7), or 0 for any other path (a disc, the network, a symbolic name, N = 0 or 2 or 8 and
// up, a name that is only a prefix of that one). Decided here, in the kernel, from the path the loader really opened; the PC cannot name one.
// The spelling is exact (the loaders and dashboards write it this way): any other spelling of the same place names no game partition, which fails closed.
static inline unsigned long WriteGamePartitionOfPath(const char *path) {
    static const char prefix[] = "\\Device\\Harddisk0\\Partition";
    unsigned long i = 0;
    for (; prefix[i]; i++) {
        if (path[i] != prefix[i])
            return 0;
    }
    unsigned long n = (unsigned long)((unsigned char)path[i] - '0');
    if (n > 9 || path[i + 1] != '\\')
        return 0; // one digit, then a backslash: "Partition12\" and "Partition1" alone are no game folder
    return WriteGamePartitionValid(n) ? n : 0;
}

// Partition Number may be written at this level: a cache partition at its fixed place (level 1), or at level 2 the game's own partition (GamePart, kernel-decided)
// at its proven place.
static inline bool WritePartitionAllowed(unsigned long level, unsigned long number, unsigned long long start, unsigned long long length,
                                         const WRITE_PROVEN *proven, unsigned long gamePart) {
    if (level == XK_WG_LEVEL_OFF || number < 1 || number >= XK_WG_PARTITIONS || start < XK_WG_CACHE_FIRST)
        return false;
    if (WriteIsCachePartition(number, start, length))
        return true;
    return level >= XK_WG_LEVEL_PROVEN && WriteGamePartitionValid(gamePart) && number == gamePart && !WriteTouchesC(start, length) && proven[number].Length &&
           proven[number].Start == start && proven[number].Length == length;
}

// The absolute sectors of one disk command lie completely in a place a write may reach at this level.
static inline bool WriteSectorsAllowed(unsigned long level, unsigned long long lba, unsigned long long count, const WRITE_PROVEN *proven, unsigned long gamePart) {
    if (level == XK_WG_LEVEL_OFF || lba < XK_WG_CACHE_FIRST)
        return false;
    if (WriteRangeInside(lba, count, XK_WG_CACHE_FIRST, XK_WG_CACHE_END - XK_WG_CACHE_FIRST))
        return true;
    return level >= XK_WG_LEVEL_PROVEN && WriteGamePartitionValid(gamePart) && proven[gamePart].Length && !WriteTouchesC(proven[gamePart].Start, proven[gamePart].Length) &&
           WriteRangeInside(lba, count, proven[gamePart].Start, proven[gamePart].Length);
}

static inline bool WriteRangesOverlap(unsigned long long aStart, unsigned long long aLen, unsigned long long bStart, unsigned long long bLen) {
    if (!aLen || !bLen)
        return false;
    if (aStart < bStart)
        return aLen > bStart - aStart;
    return bLen > aStart - bStart;
}

static inline bool HostAdoptReasonReadable(unsigned char reason) {
    return reason == XK_WG_HOST_ADOPT_PROVEN || reason == XK_WG_HOST_ADOPT_READONLY_C || reason == XK_WG_HOST_ADOPT_BAD_FATX;
}

// Validates and adopts one host-reported partition (number 1..7) against kept-entry flags, hard safety invariants, disk bounds,
// 48-bit LBA bounds, prior adopted entries, and the caller's FATX sanity check result (fatxOk).
static inline HOST_PART_OUT HostAdoptPartitionPtr(unsigned long number, const HOST_PART_IN *in, unsigned long long diskSectors,
                                                  const HOST_PART_OUT *adopted, bool fatxOk) {
    HOST_PART_OUT out = {0, 0, false, XK_WG_HOST_ADOPT_NONE};
    if (number < 1 || number >= XK_WG_PARTITIONS)
        return out;
    bool present = in->Length != 0 || (in->RawFlags & 8u) != 0;
    if (!present || in->Status != 0 || !(in->KeptFlags & XK_HK_OK))
        return out;
    if (in->KeptFlags & XK_HK_NUMBER) {
        out.Reason = XK_WG_HOST_ADOPT_BAD_NUMBER;
        return out;
    }
    if ((in->KeptFlags & XK_HK_BIG) || !in->Length || in->Start < XK_WG_CACHE_FIRST || in->Start >= diskSectors ||
        in->Length > diskSectors - in->Start || in->Start >= XK_HO_LBA48_LIMIT || in->Length >= XK_HO_LBA48_LIMIT ||
        in->Length > XK_HO_LBA48_LIMIT - in->Start) {
        out.Reason = XK_WG_HOST_ADOPT_BAD_RANGE;
        return out;
    }
    if (number != 2 && WriteTouchesC(in->Start, in->Length)) {
        out.Reason = XK_WG_HOST_ADOPT_TOUCHES_C;
        return out;
    }
    if (adopted) {
        for (unsigned long j = 1; j < number; j++) {
            if (WriteRangesOverlap(in->Start, in->Length, adopted[j].Start, adopted[j].Length)) {
                out.Reason = XK_WG_HOST_ADOPT_OVERLAP;
                return out;
            }
        }
    }
    out.Start = in->Start;
    out.Length = in->Length;
    if (number == 2) {
        out.Reason = XK_WG_HOST_ADOPT_READONLY_C;
        return out;
    }
    if (!fatxOk) {
        out.Reason = XK_WG_HOST_ADOPT_BAD_FATX;
        return out;
    }
    out.Proven = true;
    out.Reason = XK_WG_HOST_ADOPT_PROVEN;
    return out;
}

#ifdef __cplusplus
namespace xk::hardware::ide {
constexpr unsigned long long WRITE_CACHE_FIRST = XK_WG_CACHE_FIRST, WRITE_CACHE_SECTORS = XK_WG_CACHE_SECTORS, WRITE_CACHE_END = XK_WG_CACHE_END;
constexpr unsigned long WRITE_LEVEL_OFF = XK_WG_LEVEL_OFF, WRITE_LEVEL_CACHE = XK_WG_LEVEL_CACHE, WRITE_LEVEL_PROVEN = XK_WG_LEVEL_PROVEN, WRITE_PARTITIONS = XK_WG_PARTITIONS;
constexpr unsigned long long WRITE_C_FIRST = XK_WG_C_FIRST, WRITE_C_SECTORS = XK_WG_C_SECTORS;
constexpr unsigned char LEVEL2_UNDECIDED = XK_WG_LEVEL2_UNDECIDED;
constexpr unsigned char LEVEL2_STARTED = XK_WG_LEVEL2_STARTED;
constexpr unsigned char LEVEL2_NOT_ASKED = XK_WG_LEVEL2_NOT_ASKED;
constexpr unsigned char LEVEL2_NO_PROOF = XK_WG_LEVEL2_NO_PROOF;
constexpr unsigned char LEVEL2_NOTHING = XK_WG_LEVEL2_NOTHING;
constexpr unsigned char HOST_ADOPT_NONE = XK_WG_HOST_ADOPT_NONE;
constexpr unsigned char HOST_ADOPT_PROVEN = XK_WG_HOST_ADOPT_PROVEN;
constexpr unsigned char HOST_ADOPT_READONLY_C = XK_WG_HOST_ADOPT_READONLY_C;
constexpr unsigned char HOST_ADOPT_BAD_RANGE = XK_WG_HOST_ADOPT_BAD_RANGE;
constexpr unsigned char HOST_ADOPT_TOUCHES_C = XK_WG_HOST_ADOPT_TOUCHES_C;
constexpr unsigned char HOST_ADOPT_OVERLAP = XK_WG_HOST_ADOPT_OVERLAP;
constexpr unsigned char HOST_ADOPT_BAD_FATX = XK_WG_HOST_ADOPT_BAD_FATX;
constexpr unsigned char HOST_ADOPT_BAD_NUMBER = XK_WG_HOST_ADOPT_BAD_NUMBER;
using ::WRITE_PROVEN;
using ::HOST_PART_IN;
using ::HOST_PART_OUT;
using ::WriteRangeInside;
using ::WriteIsCachePartition;
using ::WriteTouchesC;
using ::WriteStartLevel;
using ::WriteGamePartitionValid;
using ::WriteGamePartitionOfPath;
using ::WritePartitionAllowed;
using ::WriteSectorsAllowed;
using ::WriteRangesOverlap;
using ::HostAdoptReasonReadable;
static inline HOST_PART_OUT HostAdoptPartition(unsigned long number, const HOST_PART_IN &in, unsigned long long diskSectors,
                                               const HOST_PART_OUT *adopted, bool fatxOk) {
    return HostAdoptPartitionPtr(number, &in, diskSectors, adopted, fatxOk);
}
} // namespace xk::hardware::ide
#else
#define WRITE_CACHE_FIRST XK_WG_CACHE_FIRST
#define WRITE_CACHE_SECTORS XK_WG_CACHE_SECTORS
#define WRITE_CACHE_END XK_WG_CACHE_END
#define WRITE_LEVEL_OFF XK_WG_LEVEL_OFF
#define WRITE_LEVEL_CACHE XK_WG_LEVEL_CACHE
#define WRITE_LEVEL_PROVEN XK_WG_LEVEL_PROVEN
#define WRITE_PARTITIONS XK_WG_PARTITIONS
#define WRITE_C_FIRST XK_WG_C_FIRST
#define WRITE_C_SECTORS XK_WG_C_SECTORS
#define LEVEL2_UNDECIDED XK_WG_LEVEL2_UNDECIDED
#define LEVEL2_STARTED XK_WG_LEVEL2_STARTED
#define LEVEL2_NOT_ASKED XK_WG_LEVEL2_NOT_ASKED
#define LEVEL2_NO_PROOF XK_WG_LEVEL2_NO_PROOF
#define LEVEL2_NOTHING XK_WG_LEVEL2_NOTHING
#define HOST_ADOPT_NONE XK_WG_HOST_ADOPT_NONE
#define HOST_ADOPT_PROVEN XK_WG_HOST_ADOPT_PROVEN
#define HOST_ADOPT_READONLY_C XK_WG_HOST_ADOPT_READONLY_C
#define HOST_ADOPT_BAD_RANGE XK_WG_HOST_ADOPT_BAD_RANGE
#define HOST_ADOPT_TOUCHES_C XK_WG_HOST_ADOPT_TOUCHES_C
#define HOST_ADOPT_OVERLAP XK_WG_HOST_ADOPT_OVERLAP
#define HOST_ADOPT_BAD_FATX XK_WG_HOST_ADOPT_BAD_FATX
#define HOST_ADOPT_BAD_NUMBER XK_WG_HOST_ADOPT_BAD_NUMBER
static inline HOST_PART_OUT HostAdoptPartition(unsigned long number, const HOST_PART_IN *in, unsigned long long diskSectors,
                                               const HOST_PART_OUT *adopted, bool fatxOk) {
    return HostAdoptPartitionPtr(number, in, diskSectors, adopted, fatxOk);
}
#endif
