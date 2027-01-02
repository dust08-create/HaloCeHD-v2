// SPDX-License-Identifier: GPL-2.0-only
// What the host kernel reported for the partitions, adopted directly as OXOS's partition table (#922, D-arch-337; replaces
// the old agreement-comparison proof of #780). Probe kernel only.
#include <storage/storage.h>
#include <diagnostics/diagnostics.h>
#include <arch/arch.h>
#include <runtime/runtime.h>
#include <hardware/ide/ide.h>
#include <hardware/ide/host_proof.h>
#include <hardware/ide/disk_write_guard.h>
#include <titles/hand_over_record.h>

#if H720_PROBE1

XK_PERSIST H720_HOST_PROOF H720HostProof; // kept over quick restarts with the proof; a cold start writes it afresh (HostProofClear)

// Cold-boot adoption and hand-over intake: runs once before FreeBootPages(), then reclaimed from .xkb.
#pragma code_seg(".xkb")

bool HostProofHasTable(void) {
    return H720HostProof.Table == 1;
}

// Cold boot: validates each host-reported partition against hard safety guards and CheckFatx, populates DiskPartitions[1..7],
// and proves valid non-C: partitions for level-2 writes. Quick restarts reuse persisted DiskPartitions directly.
void HostAdoptLayout(ULONGLONG DiskSectors, bool (*CheckFatx)(ULONGLONG, ULONGLONG, void *), void *Ctx) {
    H720_HOST_PROOF *p = &H720HostProof;
    if (p->Table != 1)
        return;
    if (!CheckFatx) {
        p->Run = 2;
        for (ULONG n = 1; n < WRITE_PARTITIONS; n++)
            p->Reason[n] = HOST_PROOF_SKIPPED;
        return;
    }
    p->Run = 1;
    HOST_PART_OUT adopted[WRITE_PARTITIONS];
    memset(adopted, 0, sizeof(adopted));
    for (ULONG n = 1; n < WRITE_PARTITIONS; n++) {
        HOST_PART_IN in = {p->Start[n], p->Length[n], p->Status[n], p->RawFlags[n], p->Flags[n]};
        bool fatxOk = false;
        if (n != 2 && (p->Flags[n] & HOST_KEPT_OK) && !(p->Flags[n] & (HOST_KEPT_BIG | HOST_KEPT_NUMBER)) &&
            in.Status == 0 && in.Length && in.Start >= WRITE_CACHE_FIRST && in.Start < DiskSectors &&
            in.Length <= DiskSectors - in.Start && in.Start < HOST_LBA48_LIMIT && in.Length < HOST_LBA48_LIMIT &&
            in.Length <= HOST_LBA48_LIMIT - in.Start && !WriteTouchesC(in.Start, in.Length))
            fatxOk = CheckFatx(in.Start, in.Length, Ctx);
        adopted[n] = HostAdoptPartition(n, &in, DiskSectors, adopted, fatxOk);
        p->Reason[n] = adopted[n].Reason;
        if (adopted[n].Length) {
            DiskPartitions[n].Start = adopted[n].Start;
            DiskPartitions[n].Length = adopted[n].Length;
        }
        if (adopted[n].Proven)
            ProveWritePartition(n, adopted[n].Start, adopted[n].Length);
        XK_SERIAL("host adopt: partition %lu start %llu length %llu: reason %u\n",
                  n, adopted[n].Start, adopted[n].Length, (ULONG)adopted[n].Reason);
    }
}

void HostProofClear(void) {
    memset(&H720HostProof, 0, sizeof(H720HostProof));
    H720HostProof.Magic = 0x50483748u; // "H7HP"
    for (ULONG n = 0; n < WRITE_PARTITIONS; n++)
        H720HostProof.Reason[n] = HOST_PROOF_NO_TABLE;
}

void HostProofTake(const volatile ULONG *Record) {
    HOST_ENTRY e[HAND_OVER_PART_COUNT];
    H720HostProof.RecordVersion = (UCHAR)Record[2];
    if (!HandOverParts(Record, e)) {
        H720HostProof.Table = 2;
        for (ULONG n = 0; n < WRITE_PARTITIONS; n++)
            H720HostProof.Reason[n] = HOST_PROOF_BAD_TABLE;
        return;
    }
    H720HostProof.Table = 1;
    for (ULONG n = 0; n < WRITE_PARTITIONS; n++) {
        H720HostProof.Reason[n] = HOST_PROOF_NOT_RUN;
        H720HostProof.Flags[n] = e[n].Flags;
        H720HostProof.Start[n] = e[n].Start;
        H720HostProof.Length[n] = e[n].Length;
        H720HostProof.Sum[n] = e[n].Sum;
        H720HostProof.Status[n] = e[n].Status;
        H720HostProof.RawFlags[n] = e[n].RawFlags;
        if (n && (e[n].Status || e[n].RawFlags))
            H720HostProof.Ran = 1;
    }
}

#pragma code_seg()

#endif
