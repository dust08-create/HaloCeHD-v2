/* SPDX-License-Identifier: MIT
 * kprof_dev.c - Dev-only bridge for OXOS kernel profiler (ordinal 453 oxos_kprof)
 * and in-kernel microbenchmark suite (ordinal 454 oxos_kbench) (#9 Slice C).
 * Included by dev_link.c (TELEM only; 0 bytes in release and playtest). */
#if defined(TELEM)

#define KPROF_ORD            453u
#define KBENCH_ORD           454u
#define KPROF_MAGIC_VAL      0x50524B37u /* '7KRP' */
#define KPROF_BENCH_ADDR_OFF 0x28u
#define KBENCH_ALL_CATS      0x1Fu
#define KBENCH_NOT_IMPL_RC   ((s32)0xC0000002u) /* STATUS_NOT_IMPLEMENTED */

/* Visible C globals exported in .syms/.nm for xbx kprof and xbx kbench. */
u32 g_kprof_ptr;
u32 g_kbench_ptr;
volatile u32 g_kbench_req;
volatile u32 g_kbench_cat;
volatile u32 g_kbench_pmu;
volatile u32 g_kbench_seq;
volatile s32 g_kbench_rc;

static u32 s_kbench_fn;

typedef s32 (__attribute__((cdecl)) *kbench_run_fn)(u32 cat_mask, u32 pmu_mode, void *out_report);

static void kprof_dev_refresh_ptrs(void)
{
    typedef u32 (__attribute__((stdcall)) *mm_valid_fn)(const void *);
    mm_valid_fn valid = kx_has(174u) ? (mm_valid_fn)kx_export(174u) : 0;
    u32 kp = kx_has(KPROF_ORD) ? (u32)kx_export(KPROF_ORD) : 0u;

    if (kp && (!valid || ((valid((const void *)kp) & 0xFFu) &&
                          (valid((const void *)(kp + KPROF_BENCH_ADDR_OFF + 3u)) & 0xFFu))) &&
        *(const volatile u32 *)kp == KPROF_MAGIC_VAL) {
        g_kprof_ptr = kp;
        g_kbench_ptr = *(const volatile u32 *)(kp + KPROF_BENCH_ADDR_OFF);
    } else {
        g_kprof_ptr = 0u;
        g_kbench_ptr = 0u;
    }
    s_kbench_fn = kx_has(KBENCH_ORD) ? (u32)kx_export(KBENCH_ORD) : 0u;
}

void kprof_dev_boot(void)
{
    g_kbench_req = 0u;
    g_kbench_cat = 0u;
    g_kbench_pmu = 0u;
    g_kbench_seq = 0u;
    g_kbench_rc = 0;
    kprof_dev_refresh_ptrs();
}

/* Called once per Present on the game thread at PASSIVE_LEVEL (never from an ISR). */
void kprof_dev_tick(void)
{
    u32 cat, pmu;
    s32 rc;

    if (!g_kbench_req)
        return;

    if (!s_kbench_fn)
        kprof_dev_refresh_ptrs();

    if (!s_kbench_fn) {
        g_kbench_rc = KBENCH_NOT_IMPL_RC;
        __asm__ volatile("" ::: "memory");
        g_kbench_seq++;
        __asm__ volatile("" ::: "memory");
        g_kbench_req = 0u;
        return;
    }

    cat = g_kbench_cat ? g_kbench_cat : KBENCH_ALL_CATS;
    pmu = g_kbench_pmu;

    /* Give watchdogs a 30s load-stage window across the synchronous benchmark run. */
    rl_wd_hb_kick((u8)WD_HB_STAGE_LOAD);
    ep_wd_pause_load(rl_now_ms());

    rc = ((kbench_run_fn)s_kbench_fn)(cat, pmu, 0);

    rl_wd_hb_kick((u8)WD_HB_STAGE_GAME);
    ep_wd_resume_arm(rl_now_ms());

    kprof_dev_refresh_ptrs();
    g_kbench_rc = rc;
    __asm__ volatile("" ::: "memory");
    g_kbench_seq++;
    __asm__ volatile("" ::: "memory");
    g_kbench_req = 0u;
}

#endif /* TELEM */
