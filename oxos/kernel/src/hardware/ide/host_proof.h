// H720 #780, level 2 of D-arch-277, updated by #922 (D-arch-337): this kernel adopts the partitions the host kernel (whatever it was: Cerbios, the retail
// kernel, OXOS) reported before the jump instead of consulting DetectDiskLayout guesses. The loader asks the host for the partitions (loader/probe1/parts.c)
// and puts the answers in the version 3+ hand-over record (titles/hand_over_record.h). The kernel keeps them at its cold start (HostProofTake), validates and
// adopts them (HostAdoptLayout, from storage::DetectDiskLayout), and proves valid non-C: FATX partitions for level-2 writes (ProveWritePartition). Nothing
// writes before that adoption is over (HostProofDone). Only the probe kernel (H720_PROBE1) has any of this; the other builds compile it to nothing.
#pragma once
#include <arch/arch.h>
#include <runtime/runtime.h>

// The write level a cold start begins at: 1 (the cache partitions) unless the build says 2 (also the partitions the host's table proves). Default off.
#ifndef H720_START_LEVEL2
#define H720_START_LEVEL2 0
#endif

typedef struct _H720_HOST_PROOF {
    ULONG Magic;         // 0x00 "H7HP" once written
    UCHAR RecordVersion; // 0x04 the hand-over record's version taken at this cold start (0: none)
    UCHAR Table;         // 0x05 0 the record held no table, 1 table taken, 2 table malformed
    UCHAR Run;           // 0x06 0 adoption not run yet, 1 run, 2 not run: the boot-only code was gone when the layout was read
    UCHAR Level2;        // 0x07 why this cold start is at level 2 or stays at level 1: LEVEL2_* (disk_write_guard.h); 0 not decided
    UCHAR Reason[8];     // 0x08 per partition number: HOST_ADOPT_* (disk_write_guard.h) or HOST_PROOF_* before adoption (hand_over_record.h)
    UCHAR Flags[8];      // 0x10 per partition number: HOST_KEPT_*
    ULONGLONG Start[8];  // 0x18 the host's start, sectors
    ULONGLONG Length[8]; // 0x58 the host's length, sectors
    ULONG Sum[8];        // 0x98 the checksum of the partition's first sector the loader sent
    ULONG Status[8];     // 0xB8 per partition number: the NTSTATUS the loader kept (open or information request; 0 = none failed) (#908)
    UCHAR RawFlags[8];   // 0xD8 per partition number: the loader's own flags word (HOST_PART_*: 1 length, 2 start, 4 sum, 8 opened and answered)
    UCHAR Ran;           // 0xE0 1 when the record's table shows the loader's query ran (any status or flag set), 0 when every entry is empty
    UCHAR Pad2[7];
} H720_HOST_PROOF;
XK_SIZE(H720_HOST_PROOF, 0xE8);

#if !H720_PROBE1
static inline void HostProofClear(void) {}
static inline void HostProofTake(const volatile ULONG *Record) { (void)Record; }
#endif

#ifdef __cplusplus
namespace xk::hardware::ide {
using ::H720_HOST_PROOF;
#if !H720_PROBE1
using ::HostProofClear;
using ::HostProofTake;
#endif
extern "C" {
#endif

#if H720_PROBE1
extern H720_HOST_PROOF H720HostProof;
void HostProofClear(void);
void HostProofTake(const volatile ULONG *Record);
bool HostProofHasTable(void);
void HostAdoptLayout(ULONGLONG DiskSectors, bool (*CheckFatx)(ULONGLONG, ULONGLONG, void *), void *Ctx);
void HostProofAfterLayout(void);
#endif

#ifdef __cplusplus
} // extern "C"
} // namespace xk::hardware::ide
#endif
