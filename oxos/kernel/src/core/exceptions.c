// SPDX-License-Identifier: GPL-2.0-only
// Structured exception handling: trap translation, handler dispatch, raise, unwind, stack walks (spec/stock/14).
#include <core/core.h>
#include <diagnostics/diagnostics.h>
#include <memory/memory.h>
#include <hardware/chipset/chipset.h>
#include <arch/arch.h>
#include <runtime/runtime.h>

#define EXCEPTION_NONCONTINUABLE ((ULONG)1)
#define EXCEPTION_UNWINDING ((ULONG)2)
#define EXCEPTION_EXIT_UNWIND ((ULONG)4)
#define EXCEPTION_NESTED_CALL ((ULONG)0x10)

#define STATUS_BREAKPOINT_ ((ULONG)0x80000003)
#define STATUS_SINGLE_STEP_ ((ULONG)0x80000004)
#define STATUS_DATATYPE_MISALIGNMENT_ ((ULONG)0x80000002)
#define STATUS_ACCESS_VIOLATION_ ((ULONG)0xC0000005)
#define STATUS_ILLEGAL_INSTRUCTION_ ((ULONG)0xC000001D)
#define STATUS_NONCONTINUABLE_EXCEPTION_ ((ULONG)0xC0000025)
#define STATUS_INVALID_DISPOSITION_ ((ULONG)0xC0000026)
#define STATUS_UNWIND_ ((ULONG)0xC0000027)
#define STATUS_ARRAY_BOUNDS_EXCEEDED_ ((ULONG)0xC000008C)
#define STATUS_FLOAT_DENORMAL_OPERAND_ ((ULONG)0xC000008D)
#define STATUS_FLOAT_DIVIDE_BY_ZERO_ ((ULONG)0xC000008E)
#define STATUS_FLOAT_INEXACT_RESULT_ ((ULONG)0xC000008F)
#define STATUS_FLOAT_INVALID_OPERATION_ ((ULONG)0xC0000090)
#define STATUS_FLOAT_OVERFLOW_ ((ULONG)0xC0000091)
#define STATUS_FLOAT_STACK_CHECK_ ((ULONG)0xC0000092)
#define STATUS_FLOAT_UNDERFLOW_ ((ULONG)0xC0000093)
#define STATUS_INTEGER_DIVIDE_BY_ZERO_ ((ULONG)0xC0000094)
#define STATUS_INTEGER_OVERFLOW_ ((ULONG)0xC0000095)
#define STATUS_FLOAT_MULTIPLE_TRAPS_ ((ULONG)0xC00002B5)
#define KMODE_EXCEPTION_NOT_HANDLED ((ULONG)0x1E)

typedef struct _EXCEPTION_RECORD {
    ULONG ExceptionCode;
    ULONG ExceptionFlags;
    struct _EXCEPTION_RECORD *ExceptionRecord;
    PVOID ExceptionAddress;
    ULONG NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD, *PEXCEPTION_RECORD;
XK_SIZE(EXCEPTION_RECORD, 0x50);

typedef struct _EXCEPTION_REGISTRATION {
    struct _EXCEPTION_REGISTRATION *Next;
    ULONG(__cdecl *Handler)(PEXCEPTION_RECORD, PVOID, PCONTEXT, PVOID);
} EXCEPTION_REGISTRATION;

#define EXCEPTION_CHAIN_END ((EXCEPTION_REGISTRATION *)0xFFFFFFFF)
enum { ExceptionContinueExecution, ExceptionContinueSearch, ExceptionNestedException, ExceptionCollidedUnwind };

static volatile ULONG DispatchDepth; // traps being dispatched, nested (a cascade bug-checks past 8)
volatile ULONG ExceptionsDispatched; // diagnostics

// The head of the current thread's handler chain (FS:0).
static inline EXCEPTION_REGISTRATION *GetExceptionListHead(void) {
    return (EXCEPTION_REGISTRATION *)KiPcr.NtTib.ExceptionList;
}

static inline void SetExceptionListHead(EXCEPTION_REGISTRATION *head) {
    KiPcr.NtTib.ExceptionList = (PVOID)head;
}

// A handler runs with a guard frame of the dispatcher on top of the chain (spec/stock/14, "Dispatch"): {Next, guard handler, the frame whose handler runs}. An
// exception raised inside the handler meets the guard, which answers NestedException (an unwind meeting it during dispatch passes on); an unwind started inside
// an unwind handler meets the unwind guard, which answers CollidedUnwind. Both hand back the guarded frame. The guard is also the frame a title's C++ runtime
// saves before it calls RtlUnwind from a handler and links back on top afterwards (with Next = the unwind's target): without it, that runtime links the target
// frame to itself.
typedef struct _EXCEPTION_GUARD {
    EXCEPTION_REGISTRATION Registration;
    EXCEPTION_REGISTRATION *Establisher;
} EXCEPTION_GUARD;

static ULONG __cdecl ExceptionGuard(PEXCEPTION_RECORD Record, PVOID Frame, PCONTEXT Context, PVOID DispatcherContext) {
    if (Record->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND))
        return ExceptionContinueSearch;
    *(EXCEPTION_REGISTRATION **)DispatcherContext = ((EXCEPTION_GUARD *)Frame)->Establisher;
    return ExceptionNestedException;
}

static ULONG __cdecl UnwindGuard(PEXCEPTION_RECORD Record, PVOID Frame, PCONTEXT Context, PVOID DispatcherContext) {
    if (!(Record->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)))
        return ExceptionContinueSearch;
    *(EXCEPTION_REGISTRATION **)DispatcherContext = ((EXCEPTION_GUARD *)Frame)->Establisher;
    return ExceptionCollidedUnwind;
}

// Call Frame's handler under a guard frame; the guard is unlinked again from the top of the chain afterwards.
static __attribute__((noinline)) ULONG KiExecuteHandler(PEXCEPTION_RECORD Record, EXCEPTION_REGISTRATION *Frame, PCONTEXT Context, PVOID DispatcherContext,
                                                        ULONG(__cdecl *Guard)(PEXCEPTION_RECORD, PVOID, PCONTEXT, PVOID)) {
    volatile EXCEPTION_GUARD guard;
    guard.Registration.Next = GetExceptionListHead();
    guard.Registration.Handler = Guard;
    guard.Establisher = Frame;
    SetExceptionListHead((EXCEPTION_REGISTRATION *)&guard.Registration);
    ULONG disposition = Frame->Handler(Record, Frame, Context, DispatcherContext);
    SetExceptionListHead(GetExceptionListHead()->Next);
    return disposition;
}

// Walk the registration chain; TRUE when a handler asked to continue execution.
static BOOLEAN DispatchException(PEXCEPTION_RECORD Record, PCONTEXT Context) {
    ExceptionsDispatched = ExceptionsDispatched + 1;
    EXCEPTION_REGISTRATION *nested = NULL; // the highest frame whose handler was running when this one was raised
#if H720_WATCHDOG
    EXCEPTION_REGISTRATION *prev = NULL;
    ULONG steps = 0;
#endif
    for (EXCEPTION_REGISTRATION *r = GetExceptionListHead(); r && r != EXCEPTION_CHAIN_END; r = r->Next) {
#if H720_WATCHDOG
        if (++steps > 32 || r == prev || ((ULONG)r & 3) || (ULONG)r < 0x10000)
            break; // corrupt, cyclic, or runaway SEH chain (#1476)
#ifndef XK_HOST_TEST
        if (!MmIsAddressValid(r) || !MmIsAddressValid((UCHAR *)r + sizeof(EXCEPTION_REGISTRATION) - 1) ||
            (ULONG)r->Handler < 0x10000u || !MmIsAddressValid((PVOID)r->Handler))
            break;
#endif
        prev = r;
#else
        if (((ULONG)r & 3) || (ULONG)r < 0x10000)
            break; // corrupt chain
#endif
        EXCEPTION_REGISTRATION *dispatcherContext = NULL;
        ULONG disposition = KiExecuteHandler(Record, r, Context, &dispatcherContext, ExceptionGuard);
        if (r == nested) { // past the frames of the handler this exception was raised in
            Record->ExceptionFlags &= ~EXCEPTION_NESTED_CALL;
            nested = NULL;
        }
        if (disposition == ExceptionContinueExecution) {
            if (Record->ExceptionFlags & EXCEPTION_NONCONTINUABLE) {
                EXCEPTION_RECORD nestedRecord = {STATUS_NONCONTINUABLE_EXCEPTION_, EXCEPTION_NONCONTINUABLE, Record, Record->ExceptionAddress, 0, {0}};
                KeBugCheckEx(KMODE_EXCEPTION_NOT_HANDLED, nestedRecord.ExceptionCode, (ULONG)nestedRecord.ExceptionAddress, Record->ExceptionCode, 0);
            }
            return TRUE;
        }
        if (disposition == ExceptionNestedException) {
            Record->ExceptionFlags |= EXCEPTION_NESTED_CALL;
            if (dispatcherContext > nested)
                nested = dispatcherContext;
            continue;
        }
        if (disposition != ExceptionContinueSearch) {
            KeBugCheckEx(KMODE_EXCEPTION_NOT_HANDLED, STATUS_INVALID_DISPOSITION_, (ULONG)r->Handler, disposition, Record->ExceptionCode);
        }
    }
    return FALSE;
}

static XK_NORETURN void KiUnhandled(PEXCEPTION_RECORD Record, ULONG vector, ULONG errorCode) {
    LastExceptionVector = vector;
    LastExceptionCode = errorCode;
    LastExceptionEip = (ULONG)Record->ExceptionAddress;
    KeBugCheckEx(KMODE_EXCEPTION_NOT_HANDLED, Record->ExceptionCode, (ULONG)Record->ExceptionAddress, Record->ExceptionInformation[0],
                 Record->ExceptionInformation[1]);
}

static ULONG FloatStatusCode(UCHAR vector) {
    if (vector == 19)
        return STATUS_FLOAT_MULTIPLE_TRAPS_;
    USHORT sw = 0;
    __asm__ volatile("fnstsw %0" : "=m"(sw));
    __asm__ volatile("fnclex");
    if (sw & 0x40)
        return STATUS_FLOAT_STACK_CHECK_;
    if (sw & 1)
        return STATUS_FLOAT_INVALID_OPERATION_;
    if (sw & 4)
        return STATUS_FLOAT_DIVIDE_BY_ZERO_;
    if (sw & 2)
        return STATUS_FLOAT_DENORMAL_OPERAND_;
    if (sw & 8)
        return STATUS_FLOAT_OVERFLOW_;
    if (sw & 0x10)
        return STATUS_FLOAT_UNDERFLOW_;
    return STATUS_FLOAT_INEXACT_RESULT_;
}

// The extension trap handler and its context (SetTrapHandler), or null.
static BOOLEAN (*volatile TrapHandler)(OXOS_TRAP_FRAME *Frame, void *Context);
static void *TrapContext;

NTSTATUS SetTrapHandler(BOOLEAN (*Handler)(OXOS_TRAP_FRAME *Frame, void *Context), void *Context) {
    if (Handler && TrapHandler)
        return (NTSTATUS)0x80000011; // STATUS_DEVICE_BUSY: another extension has it
    TrapContext = Context;
    TrapHandler = Handler;
    return STATUS_SUCCESS;
}

void ForgetTrapHandler(void) {
    TrapHandler = NULL;
}

XBAPI void KiDispatchTrap(KTRAP_FRAME_XK *Frame) {
    // #1489: Capture %cr2 immediately on #PF entry (IF=0) before hooks, the interrupt re-enable, or nested faults can clobber it.
    ULONG faultCr2 = 0;
    if (Frame->Vector == 14)
        __asm__ volatile("mov %%cr2, %0" : "=r"(faultCr2));
    BOOLEAN (*handler)(OXOS_TRAP_FRAME *, void *) = TrapHandler;
    if ((Frame->Vector == 14 || Frame->Vector == 1) && handler && handler((OXOS_TRAP_FRAME *)Frame, TrapContext))
        return; // trap handler took it
    // A page fault in the S-list pop's read of an entry another thread popped and freed meanwhile: the pop starts over (spec/stock/14, "Page faults").
    if (Frame->Vector == 14 && KiRestartSListPop(&Frame->Eip, (Frame->EFlags & 0x200) != 0))
        return;
    // A page fault with interrupts off or at DISPATCH_LEVEL and above is no exception a handler may catch: bug check 0x0A (IRQL_NOT_LESS_OR_EQUAL) with the
    // address, 0xFF or the IRQL, the write bit and the instruction, as on the stock kernel (spec/stock/14, "Page faults"). Not during a bug check.
    if (Frame->Vector == 14 && !BugCheckInProgress) {
        KIRQL irql = KeGetCurrentIrql();
        if (!(Frame->EFlags & 0x200) || irql >= DISPATCH_LEVEL) {
            KeBugCheckEx(0x0A, faultCr2, Frame->EFlags & 0x200 ? irql : 0xFF, (Frame->ErrorCode >> 1) & 1, Frame->Eip);
        }
    }
    EXCEPTION_RECORD record = {0};
    record.ExceptionAddress = (PVOID)Frame->Eip;
    ULONG vector = Frame->Vector;
    if (vector == 0x2D) {
        // Debug service (spec/stock/14): "mov eax, service; int 2Dh; int 3". Eip is at the int3. With no kernel debugger the reference takes services 1, 3, 4,
        // 7, 8 and 0xB itself: a print (1, 0xB) writes the counted string at ECX and returns 0 in EAX, and every one resumes after the int3. Others are
        // STATUS_BREAKPOINT at the int3, parameters {service, ECX, EDX}.
        ULONG service = Frame->Eax;
        if (service == 1 || service == 3 || service == 4 || service == 7 || service == 8 || service == 0xB) {
            if (service == 1 || service == 0xB) {
                const USHORT *text = (const USHORT *)Frame->Ecx; // STRING: Length, MaximumLength, Buffer
                if (text && text[0])
                    PrintDebugString(*(const char *const *)(text + 2), text[0]);
                Frame->Eax = 0;
            }
            Frame->Eip++;
            return;
        }
        record.ExceptionCode = STATUS_BREAKPOINT_;
        record.NumberParameters = 3;
        record.ExceptionInformation[0] = service;
        record.ExceptionInformation[1] = Frame->Ecx;
        record.ExceptionInformation[2] = Frame->Edx;
        vector = 3;
    } else switch (vector) {
    case 0: record.ExceptionCode = STATUS_INTEGER_DIVIDE_BY_ZERO_; break;
    case 1: record.ExceptionCode = STATUS_SINGLE_STEP_; break;
    case 3: // int3: report the breakpoint instruction itself
        record.ExceptionCode = STATUS_BREAKPOINT_;
        Frame->Eip--;
        record.ExceptionAddress = (PVOID)Frame->Eip;
        record.NumberParameters = 1;
        break;
    case 4: record.ExceptionCode = STATUS_INTEGER_OVERFLOW_; break;
    case 5: record.ExceptionCode = STATUS_ARRAY_BOUNDS_EXCEEDED_; break;
    case 6: record.ExceptionCode = STATUS_ILLEGAL_INSTRUCTION_; break;
    case 13: // general protection: privileged instruction or a bad access
        record.ExceptionCode = STATUS_ACCESS_VIOLATION_;
        record.NumberParameters = 2;
        record.ExceptionInformation[1] = 0xFFFFFFFF;
        break;
    case 14:
        record.ExceptionCode = STATUS_ACCESS_VIOLATION_;
        record.NumberParameters = 2;
        record.ExceptionInformation[0] = (Frame->ErrorCode >> 1) & 1; // 1 = write
        record.ExceptionInformation[1] = faultCr2;
        break;
    case 16:
    case 19: record.ExceptionCode = FloatStatusCode((UCHAR)vector); break;
    case 17: record.ExceptionCode = STATUS_DATATYPE_MISALIGNMENT_; break;
    default:
        UnexpectedException(vector, Frame->ErrorCode, Frame->Eip); // machine check, reserved vectors
    }
    DispatchDepth = DispatchDepth + 1;
    if (DispatchDepth > 8) {
        WD_SAVE_TRAP_FRAME(Frame);
        LastExceptionEsp = (ULONG)(&Frame->EFlags + 1);
        KiUnhandled(&record, vector, Frame->ErrorCode);
    }
    if (Frame->EFlags & 0x200)
        sti(); // handlers run with interrupts as the faulting code had them

    CONTEXT context;
    context.ContextFlags = 0x10007;
    context.Edi = Frame->Edi;
    context.Esi = Frame->Esi;
    context.Ebx = Frame->Ebx;
    context.Edx = Frame->Edx;
    context.Ecx = Frame->Ecx;
    context.Eax = Frame->Eax;
    context.Ebp = Frame->Ebp;
    context.Eip = Frame->Eip;
    context.SegCs = Frame->SegCs;
    context.EFlags = Frame->EFlags;
    context.Esp = (ULONG)(&Frame->EFlags + 1);
    context.SegSs = 0x10;
    BOOLEAN handled = FALSE;
#if H720_WATCHDOG
    // #1476 Hole C: a fault inside an IF=0 (cli) window must never invoke title SEH with interrupts disabled.
    if (Frame->EFlags & 0x200)
        handled = DispatchException(&record, &context);
    if (handled && context.Eip == Frame->Eip) {
        static ULONG LastContVec, LastContEip, LastContCount;
        if (vector == LastContVec && Frame->Eip == LastContEip) {
            if (++LastContCount > 4u)
                handled = FALSE; // #1476 Hole C: break infinite SEH ExceptionContinueExecution re-fault loop
        } else {
            LastContVec = vector;
            LastContEip = Frame->Eip;
            LastContCount = 1u;
        }
    }
#else
    handled = DispatchException(&record, &context);
#endif
    DispatchDepth = DispatchDepth - 1;
    if (!handled) {
        XK_SERIAL("*** unhandled exception %#lx at %#lx (vector %lu, error %#lx, address %#lx)\n", record.ExceptionCode, Frame->Eip, vector, Frame->ErrorCode,
                  record.ExceptionInformation[1]);
        XK_SERIAL("    eax %08lx ebx %08lx ecx %08lx edx %08lx esi %08lx edi %08lx ebp %08lx esp %08lx efl %08lx\n", Frame->Eax, Frame->Ebx, Frame->Ecx,
                  Frame->Edx, Frame->Esi, Frame->Edi, Frame->Ebp, context.Esp, Frame->EFlags);
#if XK_DEBUG_SERIAL
        UCHAR code[12] = {0};
#ifndef XK_HOST_TEST
        for (ULONG i = 0; i < 12u; i++) {
            ULONG va = Frame->Eip + i;
            if (va < 0x10000u || va < Frame->Eip || !MmIsAddressValid((PVOID)va))
                break;
            code[i] = *(const volatile UCHAR *)va;
        }
#endif
#endif
        ULONG cr0, cr4;
        __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
        __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
        XK_SERIAL("    code %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x; cr0 %08lx cr4 %08lx\n", code[0], code[1], code[2], code[3], code[4],
                  code[5], code[6], code[7], code[8], code[9], code[10], code[11], cr0, cr4);
        __attribute__((unused)) const ULONG *stack = (const ULONG *)context.Esp;
        XK_SERIAL("    stack %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", stack[0], stack[1], stack[2], stack[3], stack[4], stack[5], stack[6],
                  stack[7]);
        WD_SAVE_TRAP_FRAME(Frame);
        LastExceptionEsp = context.Esp;
        KiUnhandled(&record, vector, Frame->ErrorCode);
    }
    cli(); /* cli-bounded: returns to exceptions.S trap epilogue iretd */
    if (context.Esp != (ULONG)(&Frame->EFlags + 1))
        KiContinueContext(&context); /* cli-bounded: O(1) asm context restore + iretl */
    Frame->Edi = context.Edi;
    Frame->Esi = context.Esi;
    Frame->Ebx = context.Ebx;
    Frame->Edx = context.Edx;
    Frame->Ecx = context.Ecx;
    Frame->Eax = context.Eax;
    Frame->Ebp = context.Ebp;
    Frame->Eip = context.Eip;
    Frame->EFlags = context.EFlags;
}

// Called by RtlRaiseException with the caller's context.
XBAPI XK_NORETURN void KiRaiseException(PEXCEPTION_RECORD Record, PCONTEXT Context) {
    Record->ExceptionAddress = (PVOID)Context->Eip;
    if (!DispatchException(Record, Context)) {
        LastExceptionEsp = Context->Esp;
        KiUnhandled(Record, 0xFF, 0);
    }
    KiContinueContext(Context);
}

// Called by RtlUnwind: run the handlers between the top of the chain and TargetFrame with EXCEPTION_UNWINDING, unlink them, then resume at TargetIp (or the
// RtlUnwind caller) with Eax = ReturnValue.
XBAPI XK_NORETURN void KiUnwind(EXCEPTION_REGISTRATION *TargetFrame, PVOID TargetIp, PEXCEPTION_RECORD Record, PVOID ReturnValue, PCONTEXT Context) {
    EXCEPTION_RECORD local;
    if (!Record) {
        memset(&local, 0, sizeof(local));
        local.ExceptionCode = STATUS_UNWIND_;
        local.ExceptionAddress = (PVOID)Context->Eip;
        Record = &local;
    }
    Record->ExceptionFlags |= EXCEPTION_UNWINDING | (TargetFrame ? 0 : EXCEPTION_EXIT_UNWIND);
    EXCEPTION_REGISTRATION *r = GetExceptionListHead();
#if H720_WATCHDOG
    EXCEPTION_REGISTRATION *prev = NULL;
    ULONG steps = 0;
#endif
    while (r && r != EXCEPTION_CHAIN_END && r != TargetFrame) { /* cli-bounded: KiUnwind runs outside trap-epilogue cli window */
#if H720_WATCHDOG
        if (++steps > 32 || r == prev || ((ULONG)r & 3) || (ULONG)r < 0x10000)
            break;
#ifndef XK_HOST_TEST
        if (!MmIsAddressValid(r) || !MmIsAddressValid((UCHAR *)r + sizeof(EXCEPTION_REGISTRATION) - 1) ||
            (ULONG)r->Handler < 0x10000u || !MmIsAddressValid((PVOID)r->Handler))
            break;
#endif
        prev = r;
#else
        if (((ULONG)r & 3) || (ULONG)r < 0x10000)
            break;
#endif
        EXCEPTION_REGISTRATION *dispatcherContext = NULL;
        ULONG disposition = KiExecuteHandler(Record, r, Context, &dispatcherContext, UnwindGuard);
        if (disposition == ExceptionCollidedUnwind) {
            r = dispatcherContext; // another unwind already ran the handlers up to there: carry on from its frame
        } else if (disposition != ExceptionContinueSearch) {
            KeBugCheckEx(KMODE_EXCEPTION_NOT_HANDLED, STATUS_INVALID_DISPOSITION_, (ULONG)r->Handler, disposition, Record->ExceptionCode);
        }
        r = r->Next;
        SetExceptionListHead(r);
    }
    if (TargetIp)
        Context->Eip = (ULONG)TargetIp;
    Context->Eax = (ULONG)ReturnValue;
#if H720_WATCHDOG
    DispatchDepth = 0; // #1476 Hole C: unwind exits KiDispatchTrap via KiContinueContext; never leave DispatchDepth stuck elevated
    if (Context->Eip < 0x80000000u)
        Context->EFlags |= 0x200u; // never unwind back into title code with IF=0
#endif
    KiContinueContext(Context);
}

XBAPI void NTAPI RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord); // arch/exceptions.S

XBAPI void NTAPI RtlRaiseStatus(NTSTATUS Status) {
    EXCEPTION_RECORD r = {(ULONG)Status, EXCEPTION_NONCONTINUABLE, NULL, NULL, 0, {0}};
    RtlRaiseException(&r);
}

XBAPI void NTAPI ExRaiseException(PEXCEPTION_RECORD ExceptionRecord) {
    RtlRaiseException(ExceptionRecord);
}

XBAPI void NTAPI ExRaiseStatus(NTSTATUS Status) {
    RtlRaiseStatus(Status);
}

// --- Stack walks over the EBP chain, bounded by the current thread's stack.

static bool OnStack(ULONG p) {
    PKTHREAD t = KeGetCurrentThread();
    return p >= (ULONG)t->StackLimit && p + 8 <= (ULONG)t->StackBase;
}

XBAPI ULONG NTAPI RtlWalkFrameChain(PVOID *Callers, ULONG Count, ULONG Flags) {
    ULONG ebp = (ULONG)__builtin_frame_address(0), n = 0;
    while (n < Count && OnStack(ebp)) {
        ULONG next = *(PULONG)ebp, ret = *(PULONG)(ebp + 4);
        if (!ret)
            break;
        Callers[n++] = (PVOID)ret;
        if (next <= ebp)
            break;
        ebp = next;
    }
    return n;
}

XBAPI USHORT NTAPI RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture, PVOID *BackTrace, PULONG BackTraceHash) {
    PVOID frames[64];
    ULONG total = RtlWalkFrameChain(frames, 64, 0);
    ULONG first = FramesToSkip + 1; // not this function's caller frame of the walker itself
    ULONG n = 0, hash = 0;
    for (ULONG i = first; i < total && n < FramesToCapture; i++, n++) {
        BackTrace[n] = frames[i];
        hash += (ULONG)frames[i];
    }
    if (BackTraceHash)
        *BackTraceHash = hash;
    return (USHORT)n;
}

XBAPI void NTAPI RtlGetCallersAddress(PVOID *CallersAddress, PVOID *CallersCaller) {
    PVOID frames[3] = {0};
    ULONG n = RtlWalkFrameChain(frames, 3, 0);
    *CallersAddress = n > 1 ? frames[1] : NULL;
    *CallersCaller = n > 2 ? frames[2] : NULL;
}
