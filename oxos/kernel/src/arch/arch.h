// x86 primitives: port I/O, MSRs, interrupt flag, POST codes.
#pragma once
#include <runtime/types.h>

static inline void outb(USHORT port, UCHAR v) {
    __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(port));
}

static inline void outw(USHORT port, USHORT v) {
    __asm__ volatile("outw %0, %1" ::"a"(v), "Nd"(port));
}

static inline void outl(USHORT port, ULONG v) {
    __asm__ volatile("outl %0, %1" ::"a"(v), "Nd"(port));
}

static inline UCHAR inb(USHORT port) {
    UCHAR v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline USHORT inw(USHORT port) {
    USHORT v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline ULONG inl(USHORT port) {
    ULONG v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline ULONGLONG rdmsr(ULONG msr) {
    ULONG lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((ULONGLONG)hi << 32) | lo;
}

static inline void wrmsr(ULONG msr, ULONGLONG v) {
    __asm__ volatile("wrmsr" ::"c"(msr), "a"((ULONG)v), "d"((ULONG)(v >> 32)));
}

static inline ULONGLONG rdtsc(void) {
    ULONG lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ULONGLONG)hi << 32) | lo;
}

static inline ULONG read_cr3(void) {
    ULONG v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline ULONG read_cr2(void) {
    ULONG v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

static inline void cli(void) {
    __asm__ volatile("cli" ::: "memory");
}

static inline void sti(void) {
    __asm__ volatile("sti" ::: "memory");
}

static inline void halt(void) {
    __asm__ volatile("hlt" ::: "memory");
}

#ifdef XK_HOST_TEST
// Host unit tests: user mode cannot change the interrupt flag, so the test harness keeps it (tests/unit/host); cli/sti/hlt and the other privileged
// instructions fault and are emulated there.
XBAPI ULONG HostSaveFlagsCli(void);
XBAPI void HostRestoreFlags(ULONG Flags);
static inline ULONG save_flags_cli(void) {
    return HostSaveFlagsCli();
}

static inline void restore_flags(ULONG f) {
    HostRestoreFlags(f);
}
#else
static inline ULONG save_flags_cli(void) {
    ULONG f;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(f)::"memory");
    return f;
}

static inline void restore_flags(ULONG f) {
    __asm__ volatile("pushl %0; popfl" ::"r"(f) : "memory", "cc");
}
#endif

// Progress codes on port 0x80: visible on an LPC POST display on real hardware.
static inline void post(UCHAR code) {
    outb(0x80, code);
}

enum {
    POST_ENTRY = 0x10,
    POST_GDT = 0x11,
    POST_IDT = 0x12,
    POST_PCR = 0x13,
    POST_HAL_PHASE0 = 0x20,
    POST_PIC = 0x21,
    POST_RTC = 0x22,
    POST_PIT = 0x23,
    POST_PCI = 0x24,
    POST_ACPI_PM = 0x25,
    POST_IDLE = 0x30,
    POST_EXCEPTION = 0xE0, // + vector (low bits)
};

#ifdef __cplusplus
namespace post_code {
enum : UCHAR {
    Entry = POST_ENTRY,
    Gdt = POST_GDT,
    Idt = POST_IDT,
    Pcr = POST_PCR,
    HalPhase0 = POST_HAL_PHASE0,
    Pic = POST_PIC,
    Rtc = POST_RTC,
    Pit = POST_PIT,
    Pci = POST_PCI,
    AcpiPm = POST_ACPI_PM,
    Idle = POST_IDLE,
    Exception = POST_EXCEPTION, // + vector (low bits)
};
}
#endif

// Calls Routine, a routine a title may have supplied (a DPC, an interrupt service routine, an APC, a driver's dispatch or completion routine, a shutdown
// notification), with Arguments (each 32 bits), and returns its eax as RESULT. The stack pointer is restored after the call, so a routine built cdecl where
// the kernel expects stdcall (it returns without removing its arguments) leaves the caller's stack intact (spec/oxos_internal/47; context_switch.S).
XBAPI ULONG KiCallTitleRoutine(PVOID Routine, ULONG Count, const ULONG *Arguments);

static inline ULONG xk_call_title_0(PVOID Routine) {
    const ULONG args[1] = {0};
    return KiCallTitleRoutine(Routine, 0, args);
}
static inline ULONG xk_call_title_1(PVOID Routine, ULONG a0) {
    const ULONG args[1] = {a0};
    return KiCallTitleRoutine(Routine, 1, args);
}
static inline ULONG xk_call_title_2(PVOID Routine, ULONG a0, ULONG a1) {
    const ULONG args[2] = {a0, a1};
    return KiCallTitleRoutine(Routine, 2, args);
}
static inline ULONG xk_call_title_3(PVOID Routine, ULONG a0, ULONG a1, ULONG a2) {
    const ULONG args[3] = {a0, a1, a2};
    return KiCallTitleRoutine(Routine, 3, args);
}
static inline ULONG xk_call_title_4(PVOID Routine, ULONG a0, ULONG a1, ULONG a2, ULONG a3) {
    const ULONG args[4] = {a0, a1, a2, a3};
    return KiCallTitleRoutine(Routine, 4, args);
}
#define XK_CALL_TITLE_0(fn) xk_call_title_0((PVOID)(fn))
#define XK_CALL_TITLE_1(fn, a0) xk_call_title_1((PVOID)(fn), (ULONG)(ULONG_PTR)(a0))
#define XK_CALL_TITLE_2(fn, a0, a1) xk_call_title_2((PVOID)(fn), (ULONG)(ULONG_PTR)(a0), (ULONG)(ULONG_PTR)(a1))
#define XK_CALL_TITLE_3(fn, a0, a1, a2) xk_call_title_3((PVOID)(fn), (ULONG)(ULONG_PTR)(a0), (ULONG)(ULONG_PTR)(a1), (ULONG)(ULONG_PTR)(a2))
#define XK_CALL_TITLE_4(fn, a0, a1, a2, a3) xk_call_title_4((PVOID)(fn), (ULONG)(ULONG_PTR)(a0), (ULONG)(ULONG_PTR)(a1), (ULONG)(ULONG_PTR)(a2), (ULONG)(ULONG_PTR)(a3))

#ifdef __cplusplus
template <typename RESULT = ULONG, typename... ARGUMENTS>
inline RESULT CallTitleRoutine(PVOID Routine, ARGUMENTS... Arguments) {
    const ULONG arguments[] = {(ULONG)(ULONG_PTR)Arguments..., 0}; // the 0 keeps the array non-empty
    return (RESULT)KiCallTitleRoutine(Routine, sizeof...(ARGUMENTS), arguments);
}
#endif

// Defined in assembly: the boot thread's stack (entry.S: its size there must match) and the quick reboot's restart (quick_reboot.S, spec/stock/02 §1).
XBAPI_EXTERN UCHAR KiBootStack[];
#define KI_BOOT_STACK_SIZE ((ULONG)0x3000)
XBAPI XK_NORETURN void KiQuickReboot(void);
