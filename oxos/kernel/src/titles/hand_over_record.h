// The hand-over record's version 3 (spec/oxos_internal/54 §4; H720 probe 2, D-arch-272; #780 level 2, D-arch-277): the version 1 record, the path of the game the
// disk kernel starts by itself as its first title, and the partitions as the host kernel reported them before the jump. Pure checks on plain integers, so the
// kernel (titles/kernel_from_disk.cpp, hardware/ide/host_proof.cpp) and its host test (tests/unit/hand_over_record_sim.cpp) compile the same code, and the
// loader's own code (loader/probe1/stage.c, parts.c) follows the same table. Version 2 (no table) is not understood: a kernel and a loader that do not match
// refuse cleanly, as a record of an unknown version always was.
//
//   0x00-0x3B  the version 1 fields (Magic 'OXKF', Self, Version = 3, Flags, BootFlags, FlashedVersion, ScreenPhysical, ScreenBytes, DisplayMode, DisplayCr25)
//   0x3C       Length: the record's size in bytes, 0x294
//   0x40       PathLength: the game's path in characters, 1 to 255, not counting the NUL
//   0x44       Path: 256 bytes, NUL-terminated, printable ASCII, "\Device\...\default.xbe" (the image; its folder, up to the last backslash, becomes D:)
//   0x144      Terminator of the game part: 'OXKT' (0x544B584F)
//   0x148      Table magic 'OXKP' (0x504B584F)
//   0x14C      Count: 8 (entries for partition numbers 0 to 7; entry 0 is unused and all zero)
//   0x150      8 entries of 40 bytes: Status, Flags, StartLow, StartHigh, LengthLow, LengthHigh, Sum, Reserved (zero), Number, Reserved (zero)
//   0x290      End 'OXKE' (0x454B584F)
// An entry says what the host kernel answered for \Device\Harddisk0\PartitionN opened read only: Status the NTSTATUS of the first call that failed (0: none),
// Flags HOST_PART_*, Start and Length in sectors as the host reported them, Sum the checksum of the partition's first sector (HostSectorSum) when the loader
// read it, Number the partition number the host's answer carried (0: none).
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

typedef struct _KERNEL_ID {
    unsigned long Magic;    // KERNEL_ID_MAGIC
    unsigned long Size;     // sizeof(KERNEL_ID): 48
    unsigned long Version;  // KERNEL_ID_VERSION
    unsigned long Flags;    // KERNEL_ID_HAS_SHA
    unsigned char Sha[32];  // the SHA-256 of the kernel image the loader copied; zero when Flags is 0
} KERNEL_ID;

typedef struct _HOST_ENTRY {
    unsigned long long Start, Length; // sectors
    unsigned long Sum;                // the checksum
    unsigned char Flags;              // HOST_KEPT_*
    unsigned long Status;             // the loader's status word for this partition, as sent
    unsigned char RawFlags;           // the loader's flags word, as sent (HOST_PART_*)
} HOST_ENTRY;

typedef struct _HOST_OURS {
    bool Layout;                      // the layout is the FATX one the write guard knows
    unsigned long long Start, Length; // sectors; Length 0 = no such partition
} HOST_OURS;

#define XK_HO_MAGIC 0x464B584FUL
#define XK_HO_V1_BYTES 0x3CUL
#define XK_HO_VERSION 3UL
#define XK_HO_V3_BYTES 0x294UL
#define XK_HO_VERSION_4 4UL
#define XK_HO_V4_BYTES 0x2A0UL
#define XK_HO_TIME_AT 0x294UL
#define XK_HO_TIME_END_AT 0x29CUL
#define XK_HO_TIME_END_MAGIC 0x444B584FUL
#define XK_HO_VERSION_5 5UL
#define XK_HO_V5_BYTES 0x2C4UL
#define XK_HO_SHA_AT 0x2A0UL
#define XK_HO_SHA_BYTES 32UL
#define XK_HO_SHA_END_AT 0x2C0UL
#define XK_HO_SHA_END_MAGIC 0x494B584FUL
#define XK_HO_TERMINATOR 0x544B584FUL
#define XK_HO_PATH_BYTES 256UL
#define XK_HO_TERMINATOR_AT 0x144UL
#define XK_HO_PARTS_MAGIC 0x504B584FUL
#define XK_HO_END_MAGIC 0x454B584FUL
#define XK_HO_PARTS_AT 0x148UL
#define XK_HO_PART_TABLE 0x150UL
#define XK_HO_END_AT 0x290UL
#define XK_HO_PART_COUNT 8UL
#define XK_HO_PART_WORDS 10UL
#define XK_HO_ADDRESS_MIN 0x00100000UL
#define XK_HO_ADDRESS_END 0x04000000UL

#define XK_HO_KID_MAGIC 0x494B584FUL
#define XK_HO_KID_VERSION 1UL
#define XK_HO_KID_HAS_SHA 1UL

#define XK_HP_LENGTH 1UL
#define XK_HP_START 2UL
#define XK_HP_SUM 4UL
#define XK_HP_OPENED 8UL
#define XK_HP_KNOWN 0xFUL

#define XK_HO_LBA48_LIMIT (1ULL << 48)
#define XK_HK_OK ((unsigned char)1)
#define XK_HK_LENGTH ((unsigned char)2)
#define XK_HK_START ((unsigned char)4)
#define XK_HK_SUM ((unsigned char)8)
#define XK_HK_BIG ((unsigned char)16)
#define XK_HK_NUMBER ((unsigned char)32)

#define XK_HPR_NOT_RUN ((unsigned char)0)
#define XK_HPR_PLACE ((unsigned char)1)
#define XK_HPR_SUM ((unsigned char)2)
#define XK_HPR_NO_TABLE ((unsigned char)3)
#define XK_HPR_MISSING ((unsigned char)4)
#define XK_HPR_NO_LENGTH ((unsigned char)5)
#define XK_HPR_LENGTH ((unsigned char)6)
#define XK_HPR_START ((unsigned char)7)
#define XK_HPR_NOT_OURS ((unsigned char)8)
#define XK_HPR_NO_SUM ((unsigned char)9)
#define XK_HPR_BIG ((unsigned char)10)
#define XK_HPR_NUMBER ((unsigned char)11)
#define XK_HPR_BAD_TABLE ((unsigned char)12)
#define XK_HPR_UNREAD ((unsigned char)13)
#define XK_HPR_SUM_DIFFERS ((unsigned char)14)
#define XK_HPR_SKIPPED ((unsigned char)15)

#ifndef __cplusplus
#define HAND_OVER_MAGIC XK_HO_MAGIC
#define HAND_OVER_V1_BYTES XK_HO_V1_BYTES
#define HAND_OVER_VERSION XK_HO_VERSION
#define HAND_OVER_V3_BYTES XK_HO_V3_BYTES
#define HAND_OVER_VERSION_4 XK_HO_VERSION_4
#define HAND_OVER_V4_BYTES XK_HO_V4_BYTES
#define HAND_OVER_TIME_AT XK_HO_TIME_AT
#define HAND_OVER_TIME_END_AT XK_HO_TIME_END_AT
#define HAND_OVER_TIME_END_MAGIC XK_HO_TIME_END_MAGIC
#define HAND_OVER_VERSION_5 XK_HO_VERSION_5
#define HAND_OVER_V5_BYTES XK_HO_V5_BYTES
#define HAND_OVER_SHA_AT XK_HO_SHA_AT
#define HAND_OVER_SHA_BYTES XK_HO_SHA_BYTES
#define HAND_OVER_SHA_END_AT XK_HO_SHA_END_AT
#define HAND_OVER_SHA_END_MAGIC XK_HO_SHA_END_MAGIC
#define HAND_OVER_TERMINATOR XK_HO_TERMINATOR
#define HAND_OVER_PATH_BYTES XK_HO_PATH_BYTES
#define HAND_OVER_TERMINATOR_AT XK_HO_TERMINATOR_AT
#define HAND_OVER_PARTS_MAGIC XK_HO_PARTS_MAGIC
#define HAND_OVER_END_MAGIC XK_HO_END_MAGIC
#define HAND_OVER_PARTS_AT XK_HO_PARTS_AT
#define HAND_OVER_PART_TABLE XK_HO_PART_TABLE
#define HAND_OVER_END_AT XK_HO_END_AT
#define HAND_OVER_PART_COUNT XK_HO_PART_COUNT
#define HAND_OVER_PART_WORDS XK_HO_PART_WORDS
#define HAND_OVER_ADDRESS_MIN XK_HO_ADDRESS_MIN
#define HAND_OVER_ADDRESS_END XK_HO_ADDRESS_END
#define KERNEL_ID_MAGIC XK_HO_KID_MAGIC
#define KERNEL_ID_VERSION XK_HO_KID_VERSION
#define KERNEL_ID_HAS_SHA XK_HO_KID_HAS_SHA
#define HOST_PART_LENGTH XK_HP_LENGTH
#define HOST_PART_START XK_HP_START
#define HOST_PART_SUM XK_HP_SUM
#define HOST_PART_OPENED XK_HP_OPENED
#define HOST_PART_KNOWN XK_HP_KNOWN
#define HOST_LBA48_LIMIT XK_HO_LBA48_LIMIT
#define HOST_KEPT_OK XK_HK_OK
#define HOST_KEPT_LENGTH XK_HK_LENGTH
#define HOST_KEPT_START XK_HK_START
#define HOST_KEPT_SUM XK_HK_SUM
#define HOST_KEPT_BIG XK_HK_BIG
#define HOST_KEPT_NUMBER XK_HK_NUMBER
#define HOST_PROOF_NOT_RUN XK_HPR_NOT_RUN
#define HOST_PROOF_PLACE XK_HPR_PLACE
#define HOST_PROOF_SUM XK_HPR_SUM
#define HOST_PROOF_NO_TABLE XK_HPR_NO_TABLE
#define HOST_PROOF_MISSING XK_HPR_MISSING
#define HOST_PROOF_NO_LENGTH XK_HPR_NO_LENGTH
#define HOST_PROOF_LENGTH XK_HPR_LENGTH
#define HOST_PROOF_START XK_HPR_START
#define HOST_PROOF_NOT_OURS XK_HPR_NOT_OURS
#define HOST_PROOF_NO_SUM XK_HPR_NO_SUM
#define HOST_PROOF_BIG XK_HPR_BIG
#define HOST_PROOF_NUMBER XK_HPR_NUMBER
#define HOST_PROOF_BAD_TABLE XK_HPR_BAD_TABLE
#define HOST_PROOF_UNREAD XK_HPR_UNREAD
#define HOST_PROOF_SUM_DIFFERS XK_HPR_SUM_DIFFERS
#define HOST_PROOF_SKIPPED XK_HPR_SKIPPED
#endif

static inline bool HandOverAddressOk(unsigned long Address, unsigned long Bytes) {
    return Address >= XK_HO_ADDRESS_MIN && Address <= XK_HO_ADDRESS_END - Bytes && !(Address & 3);
}

static inline bool HandOverVersionKnown(unsigned long Version) {
    return Version == 1 || Version == XK_HO_VERSION || Version == XK_HO_VERSION_4 || Version == XK_HO_VERSION_5;
}

static inline unsigned long HandOverRecordBytes(unsigned long Version) {
    return Version == XK_HO_VERSION ? XK_HO_V3_BYTES : Version == XK_HO_VERSION_4 ? XK_HO_V4_BYTES : Version == XK_HO_VERSION_5 ? XK_HO_V5_BYTES : 0;
}

static inline bool HandOverSystemTime(const volatile unsigned long *Words, unsigned long long *Time) {
    *Time = 0;
    if ((Words[2] != XK_HO_VERSION_4 && Words[2] != XK_HO_VERSION_5) || Words[0x3C / 4] != HandOverRecordBytes(Words[2]) ||
        Words[XK_HO_TIME_END_AT / 4] != XK_HO_TIME_END_MAGIC)
        return false;
    *Time = (unsigned long long)Words[XK_HO_TIME_AT / 4 + 1] << 32 | Words[XK_HO_TIME_AT / 4];
    return true;
}

static inline bool HandOverKernelSha(const volatile unsigned long *Words, unsigned char *Out) {
    for (unsigned long i = 0; i < XK_HO_SHA_BYTES; i++)
        Out[i] = 0;
    if (Words[2] != XK_HO_VERSION_5 || Words[0x3C / 4] != XK_HO_V5_BYTES || Words[XK_HO_TIME_END_AT / 4] != XK_HO_TIME_END_MAGIC ||
        Words[XK_HO_SHA_END_AT / 4] != XK_HO_SHA_END_MAGIC)
        return false;
    unsigned long any = 0;
    const volatile unsigned char *sha = (const volatile unsigned char *)Words + XK_HO_SHA_AT;
    for (unsigned long i = 0; i < XK_HO_SHA_BYTES; i++) {
        Out[i] = sha[i];
        any |= sha[i];
    }
    if (!any)
        return false;
    return true;
}

static inline unsigned long HandOverGamePath(const volatile unsigned long *Words, char *Out) {
    Out[0] = 0;
    if (!HandOverRecordBytes(Words[2]) || Words[0x3C / 4] != HandOverRecordBytes(Words[2]) || Words[XK_HO_TERMINATOR_AT / 4] != XK_HO_TERMINATOR)
        return 0;
    unsigned long length = Words[0x40 / 4];
    if (length < 1 || length >= XK_HO_PATH_BYTES)
        return 0;
    const volatile unsigned char *path = (const volatile unsigned char *)Words + 0x44;
    for (unsigned long i = 0; i < XK_HO_PATH_BYTES; i++) {
        unsigned char c = path[i];
        if (i == length) {
            if (c != 0) {
                Out[0] = 0;
                return 0;
            }
            break;
        }
        if (c < 0x20 || c > 0x7E) {
            Out[0] = 0;
            return 0;
        }
        Out[i] = (char)c;
    }
    Out[length] = 0;
    static const char device[] = "\\Device\\";
    for (unsigned long i = 0; i < sizeof(device) - 1; i++) {
        if (i >= length || Out[i] != device[i]) {
            Out[0] = 0;
            return 0;
        }
    }
    unsigned long slash = 0, semi = 0, semis = 0;
    for (unsigned long i = 0; i < length; i++) {
        if (Out[i] == '\\')
            slash = i;
        if (Out[i] == ';') {
            semi = i;
            semis++;
        }
    }
    if (semis) {
        if (semis > 1 || semi <= sizeof(device) - 1 || Out[semi - 1] == '\\' || semi + 1 >= length || Out[semi + 1] == '\\' || Out[length - 1] == '\\') {
            Out[0] = 0;
            return 0;
        }
        return length;
    }
    if (slash + 1 >= length) {
        Out[0] = 0;
        return 0;
    }
    return length;
}

static inline unsigned long HandOverGameFolder(char *Path) {
    unsigned long folder = 0;
    for (unsigned long i = 0; Path[i]; i++) {
        if (Path[i] == ';') {
            Path[i] = '\\';
            return i;
        }
        if (Path[i] == '\\')
            folder = i;
    }
    return folder;
}

static inline bool HandOverParts(const volatile unsigned long *Words, HOST_ENTRY *Out) {
    HOST_ENTRY zero = {0, 0, 0, 0, 0, 0};
    for (unsigned long i = 0; i < XK_HO_PART_COUNT; i++)
        Out[i] = zero;
    if (!HandOverRecordBytes(Words[2]) || Words[0x3C / 4] != HandOverRecordBytes(Words[2]) || Words[XK_HO_PARTS_AT / 4] != XK_HO_PARTS_MAGIC ||
        Words[XK_HO_PARTS_AT / 4 + 1] != XK_HO_PART_COUNT || Words[XK_HO_END_AT / 4] != XK_HO_END_MAGIC)
        return false;
    HOST_ENTRY e[XK_HO_PART_COUNT];
    for (unsigned long n = 0; n < XK_HO_PART_COUNT; n++) {
        const volatile unsigned long *w = Words + XK_HO_PART_TABLE / 4 + n * XK_HO_PART_WORDS;
        unsigned long status = w[0], flags = w[1], startLow = w[2], startHigh = w[3], lengthLow = w[4], lengthHigh = w[5], sum = w[6], number = w[8];
        if ((flags & ~XK_HP_KNOWN) || w[7] || w[9] || number > 0xFF)
            return false;
        if (!n) {
            if (status || flags || startLow || startHigh || lengthLow || lengthHigh || sum || number)
                return false;
            continue;
        }
        e[n] = zero;
        unsigned char kept = 0;
        if ((flags & XK_HP_OPENED) && !status)
            kept |= XK_HK_OK;
        if (number && number != n)
            kept |= XK_HK_NUMBER;
        unsigned long long start = (unsigned long long)startHigh << 32 | startLow, length = (unsigned long long)lengthHigh << 32 | lengthLow;
        if ((flags & XK_HP_LENGTH) && length) {
            kept |= XK_HK_LENGTH;
            e[n].Length = length;
        }
        if (flags & XK_HP_START) {
            kept |= XK_HK_START;
            e[n].Start = start;
        }
        if (((flags & XK_HP_LENGTH) && length >= XK_HO_LBA48_LIMIT) || ((flags & XK_HP_START) && start >= XK_HO_LBA48_LIMIT) ||
            ((flags & XK_HP_LENGTH) && (flags & XK_HP_START) && length && length > XK_HO_LBA48_LIMIT - start))
            kept |= XK_HK_BIG;
        if (flags & XK_HP_SUM) {
            kept |= XK_HK_SUM;
            e[n].Sum = sum;
        }
        e[n].Flags = kept;
        e[n].Status = status;
        e[n].RawFlags = (unsigned char)flags;
    }
    e[0] = zero;
    for (unsigned long i = 0; i < XK_HO_PART_COUNT; i++)
        Out[i] = e[i];
    return true;
}

static inline unsigned char HostProofReasonPtr(const HOST_ENTRY *Host, const HOST_OURS *Ours) {
    if (!(Host->Flags & XK_HK_OK))
        return XK_HPR_MISSING;
    if (Host->Flags & XK_HK_NUMBER)
        return XK_HPR_NUMBER;
    if (!(Host->Flags & XK_HK_LENGTH))
        return XK_HPR_NO_LENGTH;
    if ((Host->Flags & XK_HK_BIG) || Ours->Start >= XK_HO_LBA48_LIMIT || Ours->Length >= XK_HO_LBA48_LIMIT ||
        (Ours->Length && Ours->Length > XK_HO_LBA48_LIMIT - Ours->Start))
        return XK_HPR_BIG;
    if (!Ours->Layout || !Ours->Length)
        return XK_HPR_NOT_OURS;
    if (Host->Length != Ours->Length)
        return XK_HPR_LENGTH;
    if (Host->Flags & XK_HK_START)
        return Host->Start == Ours->Start ? XK_HPR_PLACE : XK_HPR_START;
    return XK_HPR_NO_SUM;
}

#ifdef __cplusplus
namespace xk::titles {
constexpr unsigned long HAND_OVER_MAGIC = XK_HO_MAGIC;
constexpr unsigned long HAND_OVER_V1_BYTES = XK_HO_V1_BYTES;
constexpr unsigned long HAND_OVER_VERSION = XK_HO_VERSION;
constexpr unsigned long HAND_OVER_V3_BYTES = XK_HO_V3_BYTES;
constexpr unsigned long HAND_OVER_VERSION_4 = XK_HO_VERSION_4;
constexpr unsigned long HAND_OVER_V4_BYTES = XK_HO_V4_BYTES;
constexpr unsigned long HAND_OVER_TIME_AT = XK_HO_TIME_AT, HAND_OVER_TIME_END_AT = XK_HO_TIME_END_AT;
constexpr unsigned long HAND_OVER_TIME_END_MAGIC = XK_HO_TIME_END_MAGIC;
constexpr unsigned long HAND_OVER_VERSION_5 = XK_HO_VERSION_5;
constexpr unsigned long HAND_OVER_V5_BYTES = XK_HO_V5_BYTES;
constexpr unsigned long HAND_OVER_SHA_AT = XK_HO_SHA_AT, HAND_OVER_SHA_BYTES = XK_HO_SHA_BYTES, HAND_OVER_SHA_END_AT = XK_HO_SHA_END_AT;
constexpr unsigned long HAND_OVER_SHA_END_MAGIC = XK_HO_SHA_END_MAGIC;
constexpr unsigned long HAND_OVER_TERMINATOR = XK_HO_TERMINATOR;
constexpr unsigned long HAND_OVER_PATH_BYTES = XK_HO_PATH_BYTES;
constexpr unsigned long HAND_OVER_TERMINATOR_AT = XK_HO_TERMINATOR_AT;
constexpr unsigned long HAND_OVER_PARTS_MAGIC = XK_HO_PARTS_MAGIC;
constexpr unsigned long HAND_OVER_END_MAGIC = XK_HO_END_MAGIC;
constexpr unsigned long HAND_OVER_PARTS_AT = XK_HO_PARTS_AT, HAND_OVER_PART_TABLE = XK_HO_PART_TABLE, HAND_OVER_END_AT = XK_HO_END_AT;
constexpr unsigned long HAND_OVER_PART_COUNT = XK_HO_PART_COUNT, HAND_OVER_PART_WORDS = XK_HO_PART_WORDS;
constexpr unsigned long HAND_OVER_ADDRESS_MIN = XK_HO_ADDRESS_MIN, HAND_OVER_ADDRESS_END = XK_HO_ADDRESS_END;
constexpr unsigned long KERNEL_ID_MAGIC = XK_HO_KID_MAGIC;
constexpr unsigned long KERNEL_ID_VERSION = XK_HO_KID_VERSION;
constexpr unsigned long KERNEL_ID_HAS_SHA = XK_HO_KID_HAS_SHA;
constexpr unsigned long HOST_PART_LENGTH = XK_HP_LENGTH;
constexpr unsigned long HOST_PART_START = XK_HP_START;
constexpr unsigned long HOST_PART_SUM = XK_HP_SUM;
constexpr unsigned long HOST_PART_OPENED = XK_HP_OPENED;
constexpr unsigned long HOST_PART_KNOWN = XK_HP_KNOWN;
constexpr unsigned long long HOST_LBA48_LIMIT = XK_HO_LBA48_LIMIT;
constexpr unsigned char HOST_KEPT_OK = XK_HK_OK;
constexpr unsigned char HOST_KEPT_LENGTH = XK_HK_LENGTH;
constexpr unsigned char HOST_KEPT_START = XK_HK_START;
constexpr unsigned char HOST_KEPT_SUM = XK_HK_SUM;
constexpr unsigned char HOST_KEPT_BIG = XK_HK_BIG;
constexpr unsigned char HOST_KEPT_NUMBER = XK_HK_NUMBER;
constexpr unsigned char HOST_PROOF_NOT_RUN = XK_HPR_NOT_RUN;
constexpr unsigned char HOST_PROOF_PLACE = XK_HPR_PLACE;
constexpr unsigned char HOST_PROOF_SUM = XK_HPR_SUM;
constexpr unsigned char HOST_PROOF_NO_TABLE = XK_HPR_NO_TABLE;
constexpr unsigned char HOST_PROOF_MISSING = XK_HPR_MISSING;
constexpr unsigned char HOST_PROOF_NO_LENGTH = XK_HPR_NO_LENGTH;
constexpr unsigned char HOST_PROOF_LENGTH = XK_HPR_LENGTH;
constexpr unsigned char HOST_PROOF_START = XK_HPR_START;
constexpr unsigned char HOST_PROOF_NOT_OURS = XK_HPR_NOT_OURS;
constexpr unsigned char HOST_PROOF_NO_SUM = XK_HPR_NO_SUM;
constexpr unsigned char HOST_PROOF_BIG = XK_HPR_BIG;
constexpr unsigned char HOST_PROOF_NUMBER = XK_HPR_NUMBER;
constexpr unsigned char HOST_PROOF_BAD_TABLE = XK_HPR_BAD_TABLE;
constexpr unsigned char HOST_PROOF_UNREAD = XK_HPR_UNREAD;
constexpr unsigned char HOST_PROOF_SUM_DIFFERS = XK_HPR_SUM_DIFFERS;
constexpr unsigned char HOST_PROOF_SKIPPED = XK_HPR_SKIPPED;
using ::KERNEL_ID;
using ::HOST_ENTRY;
using ::HOST_OURS;
using ::HandOverAddressOk;
using ::HandOverVersionKnown;
using ::HandOverRecordBytes;
using ::HandOverSystemTime;
using ::HandOverKernelSha;
using ::HandOverGamePath;
using ::HandOverGameFolder;
using ::HandOverParts;
static inline unsigned char HostProofReason(const HOST_ENTRY &Host, const HOST_OURS &Ours) {
    return HostProofReasonPtr(&Host, &Ours);
}
} // namespace xk::titles
#else
static inline unsigned char HostProofReason(const HOST_ENTRY *Host, const HOST_OURS *Ours) {
    return HostProofReasonPtr(Host, Ours);
}
#endif
