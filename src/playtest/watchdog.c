/* SPDX-License-Identifier: MIT
 * watchdog.c - OXOS 1 kHz hardware heartbeat watchdog + Present hook (playtest & dev only; 0 B release). */
#include "core/core.h"
#include "../../oxos/kernel/src/diagnostics/wd_rb.h"

static volatile wd_hb_t *wd_blk;
static u32 wd_looked;
wd_hb_t wd_prev;
u32 wd_taken;
u32 pt_frames;

static u32 wd_cur_thread(void)
{
    u32 t;
    __asm__ volatile("movl %%fs:0x28, %0" : "=r"(t));
    return t;
}

static void wd_init_once(void)
{
    if (wd_looked) return;
    wd_looked = 1u;
    if (g_oxos && kx_has(WD_HB_ORDINAL)) {
        volatile wd_hb_t *hb = (volatile wd_hb_t *)kx_export(WD_HB_ORDINAL);
        if (hb && hb->magic == WD_HB_MAGIC && hb->version == WD_HB_VERSION) {
            wd_blk = hb;
        }
    }
}

void wd_beat(u32 stage)
{
    wd_init_once();
    if (!wd_blk) return;
    if (WdHbTakePrevious(wd_blk, &wd_prev)) wd_taken++;
    wd_blk->mode = (wd_u8)(wd_blk->mode | WD_HB_MODE_RECOVER);
    WdHbBeat(wd_blk, wd_cur_thread(), stage);
}

void h7_pt_boot(void)
{
    wd_init_once();
    if (wd_blk) wd_beat(WD_HB_STAGE_LOAD);
}

void __attribute__((used)) h7_present_tick(void)
{
    u32 stage = (*(volatile const u8 *)0x2E3190u && *(volatile const u32 *)0x2E3198u)
        ? WD_HB_STAGE_LOAD : WD_HB_STAGE_GAME;
    pt_frames++;
    wd_beat(stage);
    if (pt_frames == 180u && g_oxos && kx_has(448u)) {
        wd_rb_mark_healthy((wd_rb_t *)kx_export(448u));
    }
    h7_dev_on_present();
}

/* Pure-C naked Present hook (replaces CALL 0x185670 at 0x7EF86 and 0xBC88D).
 * 0x185670 is D3DDevice_Present (stdcall 4 args = ret 16). */
void __attribute__((naked, used, section(".h7_hooks"))) h7_present_hook(void)
{
    __asm__ volatile(
        "pushl 16(%esp)\n\t"
        "pushl 16(%esp)\n\t"
        "pushl 16(%esp)\n\t"
        "pushl 16(%esp)\n\t"
        "call 0x00185670\n\t"
        "pushal\n\t"
        "pushfl\n\t"
        "cld\n\t"
        "call h7_present_tick\n\t"
        "popfl\n\t"
        "popal\n\t"
        "ret $16\n\t"
    );
}
