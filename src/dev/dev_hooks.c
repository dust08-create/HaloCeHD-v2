/* SPDX-License-Identifier: MIT
 * dev_hooks.c - Pure-C naked XInput virtual-pad trampolines (TELEM / dev only; 0 B release/playtest). */
#include "core/core.h"

#define TL_VPAD_H  0x7AD00001u
#define TL_HANDLES 0x00276A4Cu

struct tl_vp_inj { u16 n; u8 pad[18]; };
struct tl_vp { u8 mask, excl, want, rsv; struct tl_vp_inj inj[4]; };
extern struct tl_vp telem_vp;
extern u8 telem_norumble;
void telem_input(u8 *st, u32 port);

/* Hook CALL XInputGetState (0x1D138D) @0xE3991 (stdcall ret 8, EBP = &handles[port]). */
void __attribute__((naked, used, section(".h7_hooks"))) tl_xin(void)
{
    __asm__ volatile(
        "movl 4(%%esp), %%eax\n\t"
        "subl $0x7AD00001, %%eax\n\t"
        "cmpl $4, %%eax\n\t"
        "jae 1f\n\t"
        "movl 8(%%esp), %%eax\n\t"
        "incl (%%eax)\n\t"
        "pushl %%edi\n\t"
        "leal 4(%%eax), %%edi\n\t"
        "xorl %%eax, %%eax\n\t"
        "cld\n\t"
        "stosl; stosl; stosl; stosl; stosw\n\t"
        "popl %%edi\n\t"
        "xorl %%eax, %%eax\n\t"
        "jmp 2f\n\t"
        "1:\n\t"
        "pushl 8(%%esp)\n\t"
        "pushl 8(%%esp)\n\t"
        "call 0x001D138D\n\t"
        "testl %%eax, %%eax\n\t"
        "jl 3f\n\t"
        "2:\n\t"
        "movl %%ebp, %%edx\n\t"
        "subl $0x00276A4C, %%edx\n\t"
        "cmpl $16, %%edx\n\t"
        "jae 3f\n\t"
        "testl %%edx, %%edx\n\t"
        "jz 4f\n\t"
        "leal (%%edx,%%edx,4), %%ecx\n\t"
        "cmpw $0, telem_vp+4(%%ecx)\n\t"
        "je 3f\n\t"
        "4:\n\t"
        "pushal\n\t"
        "pushfl\n\t"
        "cld\n\t"
        "shrl $2, %%edx\n\t"
        "pushl %%edx\n\t"
        "pushl 48(%%esp)\n\t"
        "call telem_input\n\t"
        "addl $8, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "3:\n\t"
        "ret $8\n\t"
        ::: "memory"
    );
}

/* Hook CALL XGetDeviceChanges (0x1D129F) @0xE376E (stdcall ret 12). */
void __attribute__((naked, used, section(".h7_hooks"))) tl_xgdc(void)
{
    __asm__ volatile(
        "pushl 12(%%esp)\n\t"
        "pushl 12(%%esp)\n\t"
        "pushl 12(%%esp)\n\t"
        "call 0x001D129F\n\t"
        "pushal\n\t"
        "movl 40(%%esp), %%esi\n\t"
        "movl 44(%%esp), %%edi\n\t"
        "movl 36(%%esp), %%eax\n\t"
        "movl (%%eax), %%ebp\n\t"
        "xorl %%ecx, %%ecx\n\t"
        "movl $1, %%ebx\n\t"
        "1:\n\t"
        "movl 0x00276A4C(,%%ecx,4), %%edx\n\t"
        "testb %%bl, telem_vp\n\t"
        "jz 4f\n\t"
        "testb %%bl, telem_vp+1\n\t"
        "jnz 2f\n\t"
        "testl %%ebx, %%ebp\n\t"
        "jnz 4f\n\t"
        "2:\n\t"
        "orb %%bl, telem_vp+2\n\t"
        "movl %%ebx, %%eax\n\t"
        "notl %%eax\n\t"
        "andl %%eax, (%%esi)\n\t"
        "andl %%eax, (%%edi)\n\t"
        "leal 0x7AD00001(%%ecx), %%eax\n\t"
        "cmpl %%eax, %%edx\n\t"
        "je 5f\n\t"
        "testl %%edx, %%edx\n\t"
        "jz 3f\n\t"
        "orl %%ebx, (%%edi)\n\t"
        "3:\n\t"
        "orl %%ebx, (%%esi)\n\t"
        "jmp 5f\n\t"
        "4:\n\t"
        "movl %%ebx, %%eax\n\t"
        "notl %%eax\n\t"
        "andb %%al, telem_vp+2\n\t"
        "leal 0x7AD00001(%%ecx), %%eax\n\t"
        "cmpl %%eax, %%edx\n\t"
        "jne 5f\n\t"
        "orl %%ebx, (%%edi)\n\t"
        "movl %%ebx, %%eax\n\t"
        "notl %%eax\n\t"
        "andl %%eax, (%%esi)\n\t"
        "testl %%ebx, %%ebp\n\t"
        "jz 5f\n\t"
        "orl %%ebx, (%%esi)\n\t"
        "5:\n\t"
        "addl %%ebx, %%ebx\n\t"
        "incl %%ecx\n\t"
        "cmpl $4, %%ecx\n\t"
        "jb 1b\n\t"
        "movl (%%esi), %%eax\n\t"
        "orl (%%edi), %%eax\n\t"
        "movl %%eax, 28(%%esp)\n\t"
        "popal\n\t"
        "ret $12\n\t"
        ::: "memory"
    );
}

void __attribute__((naked, used, section(".h7_hooks"))) tl_xopen(void)
{
    __asm__ volatile(
        "movl 8(%esp), %eax\n\t"
        "cmpl $4, %eax\n\t"
        "jae 1f\n\t"
        "btl %eax, telem_vp+2\n\t"
        "jnc 1f\n\t"
        "addl $0x7AD00001, %eax\n\t"
        "ret $16\n\t"
        "1:\n\t"
        "jmp 0x001D130C\n\t"
    );
}

void __attribute__((naked, used, section(".h7_hooks"))) tl_xclose(void)
{
    __asm__ volatile(
        "movl 4(%esp), %eax\n\t"
        "subl $0x7AD00001, %eax\n\t"
        "cmpl $4, %eax\n\t"
        "jae 1f\n\t"
        "ret $4\n\t"
        "1:\n\t"
        "jmp 0x001D1381\n\t"
    );
}

void __attribute__((naked, used, section(".h7_hooks"))) tl_xset(void)
{
    __asm__ volatile(
        "movl 4(%esp), %eax\n\t"
        "subl $0x7AD00001, %eax\n\t"
        "cmpl $4, %eax\n\t"
        "jae 1f\n\t"
        "xorl %eax, %eax\n\t"
        "ret $8\n\t"
        "1:\n\t"
        "cmpb $0, telem_norumble\n\t"
        "je 2f\n\t"
        "movl 8(%esp), %eax\n\t"
        "movl $0, 0x42(%eax)\n\t"
        "2:\n\t"
        "jmp 0x001D13FE\n\t"
    );
}
