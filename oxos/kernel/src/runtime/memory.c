// SPDX-License-Identifier: GPL-2.0-only
// The C library's memory functions (c_library.h; the compiler also calls memset and memcpy itself), and the Xbox kernel's Rtl* memory exports for titles.
#include <runtime/runtime.h>
#include <diagnostics/kprof.h>

// --- Fills and copies: by dwords, then the last 0-3 bytes. The processor's fast string mode, up to ten times as fast, needs addresses that are multiples of 8,
// so a long fill or copy first goes byte by byte to one.

#define FAST_ALIGNMENT 8UL
#define ALIGN_FILL_FROM ((size_t)256)
#define ALIGN_COPY_FROM ((size_t)64) // bytes: a shorter one loses more on the extra step than it gains

// Each moves its pointers past what it wrote.
static inline void FillBytes(PUCHAR *To, ULONG Pattern, size_t Count) {
    PUCHAR p = *To;
    __asm__ volatile("rep stosb" : "+D"(p), "+c"(Count) : "a"(Pattern) : "memory");
    *To = p;
}

static inline void FillDwords(PUCHAR *To, ULONG Pattern, size_t Count) {
    PUCHAR p = *To;
    __asm__ volatile("rep stosl" : "+D"(p), "+c"(Count) : "a"(Pattern) : "memory");
    *To = p;
}

static inline void CopyBytes(PUCHAR *To, const UCHAR **From, size_t Count) {
    PUCHAR dst = *To;
    const UCHAR *src = *From;
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(Count) : : "memory");
    *To = dst;
    *From = src;
}

static inline void CopyDwords(PUCHAR *To, const UCHAR **From, size_t Count) {
    PUCHAR dst = *To;
    const UCHAR *src = *From;
    __asm__ volatile("rep movsl" : "+D"(dst), "+S"(src), "+c"(Count) : : "memory");
    *To = dst;
    *From = src;
}

void *XK_C(memset)(void *dst, int c, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMSET);
    PUCHAR to = (PUCHAR)dst;
    ULONG pattern = (UCHAR)c * 0x01010101u;
    if (n >= ALIGN_FILL_FROM && (ULONG)to % FAST_ALIGNMENT) {
        size_t head = (size_t)((0u - (ULONG)to) % FAST_ALIGNMENT);
        FillBytes(&to, pattern, head);
        n -= head;
    }
    FillDwords(&to, pattern, n / 4);
    if (n % 4)
        FillBytes(&to, pattern, n % 4);
    KPROF_EXIT(KPROF_SLOT_MEMSET);
    return dst;
}

__attribute__((noinline)) void *XK_C(memcpy)(void *dst, const void *src, size_t n) { // not a second time inside memmove
    KPROF_ENTER(KPROF_SLOT_MEMCPY);
    PUCHAR to = (PUCHAR)dst;
    const UCHAR *from = (const UCHAR *)src;
    if (n >= ALIGN_COPY_FROM && ((ULONG)to - (ULONG)from) % FAST_ALIGNMENT == 0 && (ULONG)to % FAST_ALIGNMENT) { // one step aligns both
        size_t head = (size_t)((0u - (ULONG)to) % FAST_ALIGNMENT);
        CopyBytes(&to, &from, head);
        n -= head;
    }
    CopyDwords(&to, &from, n / 4);
    if (n % 4)
        CopyBytes(&to, &from, n % 4);
    KPROF_EXIT(KPROF_SLOT_MEMCPY);
    return dst;
}

void *XK_C(memmove)(void *dst, const void *src, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMMOVE);
    if (dst <= src || (const UCHAR *)dst >= (const UCHAR *)src + n)
        KPROF_RETURN(KPROF_SLOT_MEMMOVE, XK_C(memcpy)(dst, src, n));
    // Overlapping with dst above src: backwards, the last dword first. Each dword is read before it is written and those still to come lie below it, so any
    // distance will do.
    PUCHAR to = (PUCHAR)dst + n - 4;
    const UCHAR *from = (const UCHAR *)src + n - 4;
    size_t count = n / 4;
    __asm__ volatile("std\n\trep movsl\n\tcld" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    count = n % 4;
    if (count) {
        to += 3;
        from += 3;
        __asm__ volatile("std\n\trep movsb\n\tcld" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
    }
    KPROF_EXIT(KPROF_SLOT_MEMMOVE);
    return dst;
}

// --- Compares and searches

int XK_C(memcmp)(const void *a, const void *b, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMCMP);
    const UCHAR *x = (const UCHAR *)a;
    const UCHAR *y = (const UCHAR *)b;
    if ((((size_t)x | (size_t)y) & 3) == 0) {
        while (n >= 4 && *(const ULONG *)x == *(const ULONG *)y) {
            x += 4;
            y += 4;
            n -= 4;
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            KPROF_EXIT(KPROF_SLOT_MEMCMP);
            return x[i] < y[i] ? -1 : 1;
        }
    }
    KPROF_EXIT(KPROF_SLOT_MEMCMP);
    return 0;
}

void *XK_C(memchr)(const void *Memory, int Value, size_t Count) {
    const UCHAR *p = (const UCHAR *)Memory;
    UCHAR c = (UCHAR)Value;
    ULONG mask = (ULONG)c * 0x01010101u;
    if (Count >= 4) {
        while (Count && ((size_t)p & 3)) {
            if (*p == c)
                return (void *)p;
            p++;
            Count--;
        }
        while (Count >= 4) {
            ULONG v = *(const ULONG *)p ^ mask;
            if ((v - 0x01010101u) & ~v & 0x80808080u)
                break;
            p += 4;
            Count -= 4;
        }
    }
    for (size_t i = 0; i < Count; i++) {
        if (p[i] == c)
            return (void *)(p + i);
    }
    return NULL;
}

// --- The Xbox kernel's, for titles

XBAPI void NTAPI RtlZeroMemory(PVOID Destination, SIZE_T Length) {
    XK_C(memset)(Destination, 0, Length);
}

XBAPI void NTAPI RtlFillMemory(PVOID Destination, ULONG Length, UCHAR Fill) {
    XK_C(memset)(Destination, Fill, Length);
}

XBAPI void NTAPI RtlMoveMemory(PVOID Destination, const VOID *Source, SIZE_T Length) {
    XK_C(memmove)(Destination, Source, Length);
}
