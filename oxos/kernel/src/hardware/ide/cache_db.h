// The title cache database on a FATX disk under the probe kernel (H720 #691, #772). Pure checks on plain integers, so the disk driver (hard_disk.c) and its
// host test (tests/unit/cache_db_sim.cpp) compile the same code.
//
// XAPI keeps the table of which title owns which cache partition (X:, Y:, Z:) in disk sector 4 (Partition0 bytes 0x800-0x9FF; XapiSelectCachePartition reads
// it, puts the title first, writes it back and ignores the result). The probe kernel never writes below sector 0x400 (disk_write_guard.h), so under it the
// table never changes: a title it does not list (Halo CE HD, 0x48373230) is given the same partition, formatted, at every start, and its cache is rebuilt
// from nothing every time. So on a FATX disk the kernel keeps the table itself, as it keeps the reserved area of an exFAT disk (spec/oxos_internal/05 §4):
//   - a read of exactly that sector gets the newest valid copy made from the disk's sector 4 as it is now, else the sector itself;
//   - a write of exactly that sector is kept as a new copy in each of X:, Y: and Z:, at bytes 0x800-0xBFF of the partition: inside the 4 KB FATX header,
//     which FATX leaves unused (a format fills it with 0xFF; no kernel and no title reads past its first 20 bytes). The writes go through the partition
//     devices, so they meet exactly the guard a title's own cache write meets. Sector 4 itself is never written;
//   - a format of a partition wipes the copy in it. The table is written before the format, so the two other partitions keep the copy;
//   - a copy remembers the checksum of the real sector 4 it was made from. When the real sector changes (a kernel that writes the disk, such as the stock
//     one, ran a title or a dashboard in between and may have formatted a partition a copy gives to a title), every copy is stale and the real sector is
//     the table again, until the next write.
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

#define XK_CDB_AT 0x800U
#define XK_CDB_BYTES 0x200U
#define XK_CDB_COPY_AT 0x800U
#define XK_CDB_MAGIC 0x44433748U
#define XK_CDB_VERSION 1U

typedef struct _CACHE_DB_COPY {                // two sectors
    unsigned char Table[XK_CDB_BYTES];         // the table as the title wrote it
    unsigned int Magic, Version, Generation;   // Generation: one above the copy it replaced
    unsigned int RealSum;                      // CacheDbSum of the disk's own sector 4 when this copy was made
    unsigned int TableSum;                     // CacheDbSum of Table
    unsigned char Pad[XK_CDB_BYTES - 20];
} CACHE_DB_COPY;
#ifdef __cplusplus
static_assert(sizeof(CACHE_DB_COPY) == 2 * XK_CDB_BYTES, "a copy is two sectors");
#else
_Static_assert(sizeof(CACHE_DB_COPY) == 2 * XK_CDB_BYTES, "a copy is two sectors");
#endif

// FNV-1a over Length bytes.
static inline unsigned int CacheDbSum(const unsigned char *Data, unsigned int Length) {
    unsigned int h = 2166136261u;
    for (unsigned int i = 0; i < Length; i++)
        h = (h ^ Data[i]) * 16777619u;
    return h;
}

// A Partition0 transfer is the cache database sector, whole: the only access served from the copies. Any other transfer (one that also covers other sectors)
// goes to the disk as before (a write there stays refused).
static inline bool CacheDbIsAccess(long long Offset, unsigned long Length) {
    return Offset == XK_CDB_AT && Length == XK_CDB_BYTES;
}

static inline bool CacheDbCopyValidPtr(const CACHE_DB_COPY *Copy) {
    return Copy->Magic == XK_CDB_MAGIC && Copy->Version == XK_CDB_VERSION && Copy->TableSum == CacheDbSum(Copy->Table, XK_CDB_BYTES);
}

// Copy, just read from a partition, replaces the best one so far (Have, BestGeneration): valid, made from the real sector as it is now, and newer.
static inline bool CacheDbNewerPtr(const CACHE_DB_COPY *Copy, unsigned int RealSum, bool Have, unsigned int BestGeneration) {
    return CacheDbCopyValidPtr(Copy) && Copy->RealSum == RealSum && (!Have || (int)(Copy->Generation - BestGeneration) > 0);
}

// The copy a write of Table keeps.
static inline void CacheDbMakePtr(CACHE_DB_COPY *Copy, const unsigned char *Table, unsigned int Generation, unsigned int RealSum) {
    for (unsigned int i = 0; i < XK_CDB_BYTES; i++)
        Copy->Table[i] = Table[i];
    for (unsigned int i = 0; i < sizeof(Copy->Pad); i++)
        Copy->Pad[i] = 0xFF; // as a format leaves the header
    Copy->Magic = XK_CDB_MAGIC;
    Copy->Version = XK_CDB_VERSION;
    Copy->Generation = Generation;
    Copy->RealSum = RealSum;
    Copy->TableSum = CacheDbSum(Copy->Table, XK_CDB_BYTES);
}

#ifdef __cplusplus
namespace xk::hardware::ide {
constexpr unsigned int CACHE_DB_AT = XK_CDB_AT, CACHE_DB_BYTES = XK_CDB_BYTES;
constexpr unsigned int CACHE_DB_COPY_AT = XK_CDB_COPY_AT;
constexpr unsigned int CACHE_DB_MAGIC = XK_CDB_MAGIC, CACHE_DB_VERSION = XK_CDB_VERSION;
using ::CACHE_DB_COPY;
using ::CacheDbSum;
using ::CacheDbIsAccess;
static inline bool CacheDbCopyValid(const CACHE_DB_COPY &Copy) {
    return CacheDbCopyValidPtr(&Copy);
}
static inline bool CacheDbNewer(const CACHE_DB_COPY &Copy, unsigned int RealSum, bool Have, unsigned int BestGeneration) {
    return CacheDbNewerPtr(&Copy, RealSum, Have, BestGeneration);
}
static inline void CacheDbMake(CACHE_DB_COPY &Copy, const unsigned char *Table, unsigned int Generation, unsigned int RealSum) {
    CacheDbMakePtr(&Copy, Table, Generation, RealSum);
}
} // namespace xk::hardware::ide
#else
#define CACHE_DB_AT XK_CDB_AT
#define CACHE_DB_BYTES XK_CDB_BYTES
#define CACHE_DB_COPY_AT XK_CDB_COPY_AT
#define CACHE_DB_MAGIC XK_CDB_MAGIC
#define CACHE_DB_VERSION XK_CDB_VERSION
static inline bool CacheDbCopyValid(const CACHE_DB_COPY *Copy) {
    return CacheDbCopyValidPtr(Copy);
}
static inline bool CacheDbNewer(const CACHE_DB_COPY *Copy, unsigned int RealSum, bool Have, unsigned int BestGeneration) {
    return CacheDbNewerPtr(Copy, RealSum, Have, BestGeneration);
}
static inline void CacheDbMake(CACHE_DB_COPY *Copy, const unsigned char *Table, unsigned int Generation, unsigned int RealSum) {
    CacheDbMakePtr(Copy, Table, Generation, RealSum);
}
#endif
