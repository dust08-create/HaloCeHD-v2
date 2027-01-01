/* SPDX-License-Identifier: MIT
 * dev_hooks.c - Pure-C virtual controller logic + minimal naked XInput ABI thunks (TELEM / dev only). */
#include "core/core.h"

#define TL_VPAD_H  0x7AD00001u
#define TL_HANDLES ((volatile u32 *)0x00276A4Cu)

struct tl_vp_inj { u16 n; u8 pad[18]; };
struct tl_vp { u8 mask, excl, want, rsv; struct tl_vp_inj inj[4]; };
extern struct tl_vp telem_vp;
extern u8 telem_norumble;
void telem_input(u8 *st, u32 port);

/* Pure-C XInputGetState hook logic (called by minimal naked thunk tl_xin). */
s32 __attribute__((used)) tl_xin_c(u32 handle, u8 *state, u32 ebp_val)
{
    s32 res;
    if (handle >= TL_VPAD_H && handle < TL_VPAD_H + 4u) {
        u32 i;
        (*(u32 *)state)++;
        for (i = 0u; i < 18u; i++) state[4u + i] = 0u;
        res = 0;
    } else {
        typedef s32 (__attribute__((stdcall)) *xig_t)(u32, u8 *);
        res = ((xig_t)0x001D138Du)(handle, state);
        if (res < 0) return res;
    }
    if (ebp_val >= 0x00276A4Cu && ebp_val < 0x00276A4Cu + 16u) {
        u32 port = (ebp_val - 0x00276A4Cu) >> 2;
        if (port == 0u || telem_vp.inj[port].n != 0u) {
            telem_input(state, port);
        }
    }
    return res;
}

/* Pure-C XGetDeviceChanges hook logic (called by minimal naked thunk tl_xgdc). */
u32 __attribute__((used)) tl_xgdc_c(u32 *dev_mask_ptr, u32 *ins_ptr, u32 *rem_ptr)
{
    typedef u32 (__attribute__((stdcall)) *xgdc_t)(u32 *, u32 *, u32 *);
    u32 phys_mask, i;
    (void)((xgdc_t)0x001D129Fu)(dev_mask_ptr, ins_ptr, rem_ptr);
    phys_mask = *dev_mask_ptr;
    for (i = 0u; i < 4u; i++) {
        u32 bit = 1u << i;
        u32 cur_h = TL_HANDLES[i];
        u32 vpad_h = TL_VPAD_H + i;
        u32 want_v = (telem_vp.mask & bit) && ((telem_vp.excl & bit) || !(phys_mask & bit));
        if (want_v) {
            telem_vp.want |= (u8)bit;
            *ins_ptr &= ~bit;
            *rem_ptr &= ~bit;
            if (cur_h != vpad_h) {
                if (cur_h != 0u) *rem_ptr |= bit;
                *ins_ptr |= bit;
            }
        } else {
            telem_vp.want &= (u8)~bit;
            if (cur_h == vpad_h) {
                *rem_ptr |= bit;
                *ins_ptr &= ~bit;
                if (phys_mask & bit) *ins_ptr |= bit;
            }
        }
    }
    return (*ins_ptr | *rem_ptr) != 0u ? 1u : 0u;
}

/* Pure-C XInputOpen hook logic: returns synthetic handle when port wants virtual pad, else 0. */
u32 __attribute__((used)) tl_xopen_c(u32 port)
{
    if (port < 4u && (telem_vp.want & (1u << port))) {
        return TL_VPAD_H + port;
    }
    return 0u;
}

/* Pure-C XInputSetState helper: zeroes rumble motors when telem_norumble is active. */
void __attribute__((used)) tl_xset_c(u8 *feedback)
{
    if (telem_norumble && feedback) {
        *(u32 *)(feedback + 0x42u) = 0u;
    }
}

/* Minimal naked stdcall ABI thunks (preserve caller registers around pure-C helpers). */
void __attribute__((naked, used, section(".h7_hooks"))) tl_xin(void)
{
    __asm__ volatile(
        "pushl %ecx\n\t"
        "pushl %edx\n\t"
        "pushl %ebp\n\t"
        "pushl 20(%esp)\n\t"
        "pushl 20(%esp)\n\t"
        "call tl_xin_c\n\t"
        "addl $12, %esp\n\t"
        "popl %edx\n\t"
        "popl %ecx\n\t"
        "ret $8\n\t"
    );
}

void __attribute__((naked, used, section(".h7_hooks"))) tl_xgdc(void)
{
    __asm__ volatile(
        "pushl %ecx\n\t"
        "pushl %edx\n\t"
        "pushl 20(%esp)\n\t"
        "pushl 20(%esp)\n\t"
        "pushl 20(%esp)\n\t"
        "call tl_xgdc_c\n\t"
        "addl $12, %esp\n\t"
        "popl %edx\n\t"
        "popl %ecx\n\t"
        "ret $12\n\t"
    );
}

void __attribute__((naked, used, section(".h7_hooks"))) tl_xopen(void)
{
    __asm__ volatile(
        "pushl %ecx\n\t"
        "pushl %edx\n\t"
        "pushl 16(%esp)\n\t"
        "call tl_xopen_c\n\t"
        "addl $4, %esp\n\t"
        "popl %edx\n\t"
        "popl %ecx\n\t"
        "testl %eax, %eax\n\t"
        "jz 1f\n\t"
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
        "pushal\n\t"
        "pushl 40(%esp)\n\t"
        "call tl_xset_c\n\t"
        "addl $4, %esp\n\t"
        "popal\n\t"
        "jmp 0x001D13FE\n\t"
    );
}
