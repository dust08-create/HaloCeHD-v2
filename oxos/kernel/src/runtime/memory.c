// SPDX-License-Identifier: GPL-2.0-only
// The C library's memory functions (c_library.h; the compiler also calls memset and memcpy itself), and the Xbox kernel's Rtl* memory exports for titles.
// Hot loops live in runtime/memops_p3.S (Pentium III i686 + guarded Ring-0 SSE1 streaming); these thin wrappers preserve KPROF instrumentation under
// H720_KPROF and compile to direct tail-calls (0 kprof bytes) when H720_KPROF == 0.
#include <runtime/runtime.h>
#include <diagnostics/kprof.h>

extern void *XkMemcpyFast(void *dst, const void *src, size_t n);
extern void *XkMemmoveFast(void *dst, const void *src, size_t n);
extern void *XkMemsetFast(void *dst, int c, size_t n);
extern int XkMemcmpFast(const void *a, const void *b, size_t n);

void *XK_C(memset)(void *dst, int c, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMSET);
    KPROF_RETURN(KPROF_SLOT_MEMSET, XkMemsetFast(dst, c, n));
}

__attribute__((noinline)) void *XK_C(memcpy)(void *dst, const void *src, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMCPY);
    KPROF_RETURN(KPROF_SLOT_MEMCPY, XkMemcpyFast(dst, src, n));
}

void *XK_C(memmove)(void *dst, const void *src, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMMOVE);
    KPROF_RETURN(KPROF_SLOT_MEMMOVE, XkMemmoveFast(dst, src, n));
}

// --- Compares and searches

int XK_C(memcmp)(const void *a, const void *b, size_t n) {
    KPROF_ENTER(KPROF_SLOT_MEMCMP);
    KPROF_RETURN(KPROF_SLOT_MEMCMP, XkMemcmpFast(a, b, n));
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
