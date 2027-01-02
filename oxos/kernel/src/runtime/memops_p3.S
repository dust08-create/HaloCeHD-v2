// SPDX-License-Identifier: GPL-2.0-only
// Pentium III (i686 + guarded Ring-0 SSE1 ONLY) bulk memory primitives.
// Strictly NO SSE2+ instructions, NO MMX, NO cli loops.
// Exported C wrappers in memory.c and runtime.c handle KPROF instrumentation (0 bytes when H720_KPROF == 0).

    .text

// ---------------------------------------------------------------------------
// void *XkMemcpyFast(void *dst, const void *src, size_t n) -- cdecl
//   < 16 B:       strictly-forward bit-test copy (safe for memmove dst < src)
//   16 B .. 32KB: 8-byte dst alignment + rep movsl + 0..3 tail
//   >= 32 KB:     guarded Ring-0 SSE1 streaming (16 KB chunks, IRQL=DISPATCH_LEVEL,
//                 IF=1, CR0.TS + xmm0..xmm3 saved/restored, movntps + sfence)
//                 falling back to aligned rep movsl if IRQL > DISPATCH_LEVEL or pre-PCR.
// ---------------------------------------------------------------------------
    .p2align 4
    .globl _XkMemcpyFast
_XkMemcpyFast:
    pushl %esi
    pushl %edi
    movl 12(%esp), %edi             // dst
    movl 16(%esp), %esi             // src
    movl 20(%esp), %ecx             // n
    movl %edi, %eax                 // return dst
    cmpl $16, %ecx
    jb .Lmc_small
    cmpl $32768, %ecx
    jae .Lmc_large_check

.Lmc_medium:
    // Align dst to 8 bytes (0..7 bytes; n >= 16 guaranteed).
    // Eliminates the 8x PIII unaligned-store cliff and engages Fast Strings when (dst & 7) == (src & 7).
    movl %edi, %edx
    negl %edx
    andl $7, %edx
    jz .Lmc_med_aligned
    subl %edx, %ecx
    pushl %ecx
    movl %edx, %ecx
    rep movsb
    popl %ecx
.Lmc_med_aligned:
    movl %ecx, %edx
    shrl $2, %ecx
    rep movsl
    movl %edx, %ecx
    andl $3, %ecx
    rep movsb
    popl %edi
    popl %esi
    ret

.Lmc_small:
    testl $8, %ecx
    jz .Lmc_s4
    movl 0(%esi), %edx
    movl %edx, 0(%edi)
    movl 4(%esi), %edx
    movl %edx, 4(%edi)
    addl $8, %esi
    addl $8, %edi
.Lmc_s4:
    testl $4, %ecx
    jz .Lmc_s2
    movl 0(%esi), %edx
    movl %edx, 0(%edi)
    addl $4, %esi
    addl $4, %edi
.Lmc_s2:
    testl $2, %ecx
    jz .Lmc_s1
    movzwl 0(%esi), %edx
    movw %dx, 0(%edi)
    addl $2, %esi
    addl $2, %edi
.Lmc_s1:
    testl $1, %ecx
    jz .Lmc_sdone
    movzbl 0(%esi), %edx
    movb %dl, 0(%edi)
.Lmc_sdone:
    popl %edi
    popl %esi
    ret

.Lmc_large_check:
#ifndef XK_HOST_TEST
    cmpl $0, _KiPcr + 0x1C          // KiPcr.SelfPcr != NULL (processor initialized)
    je .Lmc_medium
    cmpb $2, _KiPcr + 0x24          // KiPcr.Irql <= DISPATCH_LEVEL (2)
    ja .Lmc_medium
#endif
    pushl %ebp
    movl %esp, %ebp                 // 0(%ebp)=old_ebp, 4(%ebp)=edi, 8(%ebp)=esi, 12(%ebp)=ret
    pushl %ebx                      // -4(%ebp)=old_ebx
    pushl %eax                      // -8(%ebp)=orig_dst

    // Align dst to 16 bytes for movntps (0..15 head bytes).
    movl %edi, %edx
    negl %edx
    andl $15, %edx
    jz .Lmc_sse_dst16
    subl %edx, %ecx
    movl %ecx, %ebx
    movl %edx, %ecx
    rep movsb
    jmp .Lmc_sse_setup
.Lmc_sse_dst16:
    movl %ecx, %ebx
.Lmc_sse_setup:
    subl $80, %esp
    andl $-16, %esp                 // 0..63(%esp)=xmm0..3, 64(%esp)=oldCr0, 68(%esp)=oldIrql, 72(%esp)=chunk

.Lmc_sse_chunk:
    movl %ebx, %edx
    cmpl $16384, %edx
    jbe .Lmc_sse_fit
    movl $16384, %edx
.Lmc_sse_fit:
    andl $-64, %edx                 // chunk = min(rem, 16384) & ~63 (>= 64)
    movl %edx, 72(%esp)
    subl %edx, %ebx

#ifndef XK_HOST_TEST
    movb $2, %cl                    // DISPATCH_LEVEL: blocks preemption, keeps IF=1 IRQs enabled
    call @KfRaiseIrql@4
    movzbl %al, %eax
    movl %eax, 68(%esp)
    movl %cr0, %eax
    movl %eax, 64(%esp)
    clts
#endif
    movups %xmm0, 0(%esp)
    movups %xmm1, 16(%esp)
    movups %xmm2, 32(%esp)
    movups %xmm3, 48(%esp)

    movl 72(%esp), %ecx
    shrl $6, %ecx
    testl $15, %esi
    jnz .Lmc_sse_unaligned

    .p2align 4
.Lmc_sse_aligned:
    prefetchnta 256(%esi)
    prefetchnta 288(%esi)           // PIII 32 B cache lines: prefetch both halves of 64 B block
    movaps 0(%esi), %xmm0
    movaps 16(%esi), %xmm1
    movaps 32(%esi), %xmm2
    movaps 48(%esi), %xmm3
    movntps %xmm0, 0(%edi)
    movntps %xmm1, 16(%edi)
    movntps %xmm2, 32(%edi)
    movntps %xmm3, 48(%edi)
    addl $64, %esi
    addl $64, %edi
    decl %ecx
    jnz .Lmc_sse_aligned
    jmp .Lmc_sse_chunk_end

    .p2align 4
.Lmc_sse_unaligned:
    prefetchnta 256(%esi)
    prefetchnta 288(%esi)
    movups 0(%esi), %xmm0
    movups 16(%esi), %xmm1
    movups 32(%esi), %xmm2
    movups 48(%esi), %xmm3
    movntps %xmm0, 0(%edi)
    movntps %xmm1, 16(%edi)
    movntps %xmm2, 32(%edi)
    movntps %xmm3, 48(%edi)
    addl $64, %esi
    addl $64, %edi
    decl %ecx
    jnz .Lmc_sse_unaligned

.Lmc_sse_chunk_end:
    sfence
    movups 0(%esp), %xmm0
    movups 16(%esp), %xmm1
    movups 32(%esp), %xmm2
    movups 48(%esp), %xmm3
#ifndef XK_HOST_TEST
    movl 64(%esp), %eax
    testl $8, %eax                  // restore CR0 only if CR0.TS was set
    jz .Lmc_sse_cr0_ok
    movl %eax, %cr0
.Lmc_sse_cr0_ok:
    movb 68(%esp), %cl
    call @KfLowerIrql@4
#endif
    cmpl $64, %ebx
    jae .Lmc_sse_chunk

    // Remaining 0..63 tail bytes (dst is 16-byte aligned).
    movl %ebx, %ecx
    shrl $2, %ecx
    rep movsl
    movl %ebx, %ecx
    andl $3, %ecx
    rep movsb

    movl -8(%ebp), %eax             // return original dst
    leal -4(%ebp), %esp
    popl %ebx
    popl %ebp
    popl %edi
    popl %esi
    ret

// ---------------------------------------------------------------------------
// void *XkMemmoveFast(void *dst, const void *src, size_t n) -- cdecl
//   Non-overlapping or dst < src: tail-jumps straight into _XkMemcpyFast.
//   Backward overlap (dst > src && dst < src + n): aligns (dst + n) to 8 B,
//   then backward rep movsl + 0..3 head bytes.
// ---------------------------------------------------------------------------
    .p2align 4
    .globl _XkMemmoveFast
_XkMemmoveFast:
    movl 4(%esp), %eax              // dst (return value)
    movl 12(%esp), %ecx             // n
    movl %eax, %edx
    subl 8(%esp), %edx              // edx = (uint32_t)(dst - src)
    jz .Lmm_ret                     // dst == src
    cmpl %ecx, %edx
    jae _XkMemcpyFast               // non-overlapping or forward-safe (dst < src)

    // Backward overlap: 0 < (dst - src) < n (n >= 2).
    pushl %esi
    pushl %edi
    movl 12(%esp), %edi             // dst
    movl 16(%esp), %esi             // src
    movl 20(%esp), %ecx             // n
    addl %ecx, %edi                 // end_dst
    addl %ecx, %esi                 // end_src
    cmpl $16, %ecx
    jb .Lmm_back_bytes
    movl %edi, %edx
    andl $7, %edx                   // 0..7 tail bytes to align end_dst down to 8 B (also 4 B)
    decl %edi
    decl %esi
    std
    testl %edx, %edx
    jz .Lmm_back_dwords
    subl %edx, %ecx
    pushl %ecx
    movl %edx, %ecx
    rep movsb
    popl %ecx
.Lmm_back_dwords:
    subl $3, %edi                   // aligned_end_dst - 4 (4-byte aligned!)
    subl $3, %esi
    movl %ecx, %edx
    shrl $2, %ecx
    rep movsl
    andl $3, %edx
    jz .Lmm_back_done
    addl $3, %edi
    addl $3, %esi
    movl %edx, %ecx
    rep movsb
.Lmm_back_done:
    cld
    popl %edi
    popl %esi
.Lmm_ret:
    ret

.Lmm_back_bytes:
    decl %edi
    decl %esi
    std
    rep movsb
    cld
    popl %edi
    popl %esi
    ret

// ---------------------------------------------------------------------------
// void *XkMemsetFast(void *dst, int c, size_t n) -- cdecl
//   < 16 B:        bit-test stores
//   16 B .. 128KB: 8-byte alignment + rep stosl + 0..3 tail
//   >= 128 KB:     guarded Ring-0 SSE1 movntps streaming (16 KB chunks) to avoid L2 RFO
// ---------------------------------------------------------------------------
    .p2align 4
    .globl _XkMemsetFast
_XkMemsetFast:
    pushl %edi
    movl 8(%esp), %edi              // dst
    movzbl 12(%esp), %eax           // c
    movl 16(%esp), %ecx             // n
    imull $0x01010101, %eax, %eax   // broadcast byte pattern across 4 bytes
    cmpl $16, %ecx
    jb .Lms_small
    cmpl $131072, %ecx
    jae .Lms_large_check

.Lms_medium:
    movl %edi, %edx
    negl %edx
    andl $7, %edx
    jz .Lms_med_aligned
    subl %edx, %ecx
    pushl %ecx
    movl %edx, %ecx
    rep stosb
    popl %ecx
.Lms_med_aligned:
    movl %ecx, %edx
    shrl $2, %ecx
    rep stosl
    movl %edx, %ecx
    andl $3, %ecx
    rep stosb
    movl 8(%esp), %eax              // return orig dst
    popl %edi
    ret

.Lms_small:
    testl $8, %ecx
    jz .Lms_s4
    movl %eax, 0(%edi)
    movl %eax, 4(%edi)
    addl $8, %edi
.Lms_s4:
    testl $4, %ecx
    jz .Lms_s2
    movl %eax, 0(%edi)
    addl $4, %edi
.Lms_s2:
    testl $2, %ecx
    jz .Lms_s1
    movw %ax, 0(%edi)
    addl $2, %edi
.Lms_s1:
    testl $1, %ecx
    jz .Lms_sdone
    movb %al, 0(%edi)
.Lms_sdone:
    movl 8(%esp), %eax              // return orig dst
    popl %edi
    ret

.Lms_large_check:
#ifndef XK_HOST_TEST
    cmpl $0, _KiPcr + 0x1C
    je .Lms_medium
    cmpb $2, _KiPcr + 0x24
    ja .Lms_medium
#endif
    pushl %ebp
    movl %esp, %ebp                 // 0(%ebp)=old_ebp, 4(%ebp)=old_edi, 8(%ebp)=ret, 12(%ebp)=orig_dst
    pushl %ebx                      // -4(%ebp)=old_ebx
    pushl %esi                      // -8(%ebp)=old_esi (holds 32-bit pattern across IRQL calls)
    movl %eax, %esi                 // %esi = 32-bit broadcast pattern (callee-saved!)

    // Align dst to 16 bytes.
    movl %edi, %edx
    negl %edx
    andl $15, %edx
    jz .Lms_sse_dst16
    subl %edx, %ecx
    movl %ecx, %ebx
    movl %edx, %ecx
    rep stosb
    jmp .Lms_sse_setup
.Lms_sse_dst16:
    movl %ecx, %ebx
.Lms_sse_setup:
    subl $48, %esp
    andl $-16, %esp                 // 0..15(%esp)=saved xmm0, 16..31(%esp)=pattern, 32(%esp)=oldCr0, 36(%esp)=oldIrql, 40(%esp)=chunk
    movl %esi, 16(%esp)
    movl %esi, 20(%esp)
    movl %esi, 24(%esp)
    movl %esi, 28(%esp)

.Lms_sse_chunk:
    movl %ebx, %edx
    cmpl $16384, %edx
    jbe .Lms_sse_fit
    movl $16384, %edx
.Lms_sse_fit:
    andl $-64, %edx
    movl %edx, 40(%esp)
    subl %edx, %ebx

#ifndef XK_HOST_TEST
    movb $2, %cl
    call @KfRaiseIrql@4
    movzbl %al, %eax
    movl %eax, 36(%esp)
    movl %cr0, %eax
    movl %eax, 32(%esp)
    clts
#endif
    movups %xmm0, 0(%esp)
    movaps 16(%esp), %xmm0

    movl 40(%esp), %ecx
    shrl $6, %ecx
    .p2align 4
.Lms_sse_loop:
    movntps %xmm0, 0(%edi)
    movntps %xmm0, 16(%edi)
    movntps %xmm0, 32(%edi)
    movntps %xmm0, 48(%edi)
    addl $64, %edi
    decl %ecx
    jnz .Lms_sse_loop

    sfence
    movups 0(%esp), %xmm0
#ifndef XK_HOST_TEST
    movl 32(%esp), %eax
    testl $8, %eax
    jz .Lms_sse_cr0_ok
    movl %eax, %cr0
.Lms_sse_cr0_ok:
    movb 36(%esp), %cl
    call @KfLowerIrql@4
#endif
    cmpl $64, %ebx
    jae .Lms_sse_chunk

    // Tail 0..63 bytes.
    movl %esi, %eax
    movl %ebx, %ecx
    shrl $2, %ecx
    rep stosl
    movl %ebx, %ecx
    andl $3, %ecx
    rep stosb

    movl 12(%ebp), %eax             // return original dst
    leal -8(%ebp), %esp
    popl %esi
    popl %ebx
    popl %ebp
    popl %edi
    ret

// ---------------------------------------------------------------------------
// int XkMemcmpFast(const void *a, const void *b, size_t n) -- cdecl
//   16-byte unrolled 4-byte dword compare (saturates PIII's single load port at 2 cyc/dword)
//   + exact unsigned-byte lexical ordering via bswap on mismatch.
// ---------------------------------------------------------------------------
    .p2align 4
    .globl _XkMemcmpFast
_XkMemcmpFast:
    pushl %esi
    pushl %edi
    movl 12(%esp), %esi             // a
    movl 16(%esp), %edi             // b
    movl 20(%esp), %ecx             // n
    cmpl $16, %ecx
    jb .Lcm_tail16
    movl %ecx, %edx
    shrl $4, %ecx
    .p2align 4
.Lcm_loop16:
    movl 0(%esi), %eax
    cmpl 0(%edi), %eax
    jne .Lcm_diff0
    movl 4(%esi), %eax
    cmpl 4(%edi), %eax
    jne .Lcm_diff4
    movl 8(%esi), %eax
    cmpl 8(%edi), %eax
    jne .Lcm_diff8
    movl 12(%esi), %eax
    cmpl 12(%edi), %eax
    jne .Lcm_diff12
    addl $16, %esi
    addl $16, %edi
    decl %ecx
    jnz .Lcm_loop16
    movl %edx, %ecx
    andl $15, %ecx
.Lcm_tail16:
    cmpl $4, %ecx
    jb .Lcm_tail4
.Lcm_loop4:
    movl 0(%esi), %eax
    cmpl 0(%edi), %eax
    jne .Lcm_diff0
    addl $4, %esi
    addl $4, %edi
    subl $4, %ecx
    cmpl $4, %ecx
    jae .Lcm_loop4
.Lcm_tail4:
    testl %ecx, %ecx
    jz .Lcm_equal
.Lcm_byte_loop:
    movzbl 0(%esi), %eax
    movzbl 0(%edi), %edx
    subl %edx, %eax
    jnz .Lcm_ret
    incl %esi
    incl %edi
    decl %ecx
    jnz .Lcm_byte_loop
.Lcm_equal:
    xorl %eax, %eax
.Lcm_ret:
    popl %edi
    popl %esi
    ret

.Lcm_diff12:
    movl 12(%edi), %edx
    jmp .Lcm_diff_dword
.Lcm_diff8:
    movl 8(%edi), %edx
    jmp .Lcm_diff_dword
.Lcm_diff4:
    movl 4(%edi), %edx
    jmp .Lcm_diff_dword
.Lcm_diff0:
    movl 0(%edi), %edx
.Lcm_diff_dword:
    bswapl %eax
    bswapl %edx
    cmpl %edx, %eax
    sbbl %eax, %eax
    orl $1, %eax
    popl %edi
    popl %esi
    ret

// ---------------------------------------------------------------------------
// size_t XkRtlCompareMemoryFast(const void *src1, const void *src2, size_t n) -- cdecl
//   16-byte unrolled 4-byte dword compare + exact first-differing-byte count via xor/bsf.
// ---------------------------------------------------------------------------
    .p2align 4
    .globl _XkRtlCompareMemoryFast
_XkRtlCompareMemoryFast:
    pushl %esi
    pushl %edi
    movl 12(%esp), %esi             // src1 (also kept at 12(%esp) as orig_src1)
    movl 16(%esp), %edi             // src2
    movl 20(%esp), %ecx             // n
    cmpl $16, %ecx
    jb .Lrcm_tail16
    movl %ecx, %edx
    shrl $4, %ecx
    .p2align 4
.Lrcm_loop16:
    movl 0(%esi), %eax
    cmpl 0(%edi), %eax
    jne .Lrcm_diff0
    movl 4(%esi), %eax
    cmpl 4(%edi), %eax
    jne .Lrcm_diff4
    movl 8(%esi), %eax
    cmpl 8(%edi), %eax
    jne .Lrcm_diff8
    movl 12(%esi), %eax
    cmpl 12(%edi), %eax
    jne .Lrcm_diff12
    addl $16, %esi
    addl $16, %edi
    decl %ecx
    jnz .Lrcm_loop16
    movl %edx, %ecx
    andl $15, %ecx
.Lrcm_tail16:
    cmpl $4, %ecx
    jb .Lrcm_tail4
.Lrcm_loop4:
    movl 0(%esi), %eax
    cmpl 0(%edi), %eax
    jne .Lrcm_diff0
    addl $4, %esi
    addl $4, %edi
    subl $4, %ecx
    cmpl $4, %ecx
    jae .Lrcm_loop4
.Lrcm_tail4:
    testl %ecx, %ecx
    jz .Lrcm_equal
.Lrcm_byte_loop:
    movb 0(%esi), %al
    cmpb 0(%edi), %al
    jne .Lrcm_diff_byte
    incl %esi
    incl %edi
    decl %ecx
    jnz .Lrcm_byte_loop
.Lrcm_equal:
    movl 20(%esp), %eax             // all n bytes matched
    popl %edi
    popl %esi
    ret

.Lrcm_diff_byte:
    movl %esi, %eax
    subl 12(%esp), %eax
    popl %edi
    popl %esi
    ret

.Lrcm_diff12:
    xorl 12(%edi), %eax
    addl $12, %esi
    jmp .Lrcm_diff_dword
.Lrcm_diff8:
    xorl 8(%edi), %eax
    addl $8, %esi
    jmp .Lrcm_diff_dword
.Lrcm_diff4:
    xorl 4(%edi), %eax
    addl $4, %esi
    jmp .Lrcm_diff_dword
.Lrcm_diff0:
    xorl 0(%edi), %eax
.Lrcm_diff_dword:
    bsfl %eax, %eax                 // lowest differing bit (0..31)
    shrl $3, %eax                   // byte index within dword (0..3)
    addl %esi, %eax
    subl 12(%esp), %eax             // matching byte count
    popl %edi
    popl %esi
    ret
