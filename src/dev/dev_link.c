/* SPDX-License-Identifier: MIT
 * dev_link.c - HaloCeHD-v2 Stage 0 dev module (xl UDP 7721 link, dv_mem, fsx, rl/watchdog).
 * Pure C, self-contained in src/dev/ (0 B in release and playtest). */
#include "core/core.h"
#include "core/kio.h"

#define WS_STDCALL __attribute__((stdcall))
#define KS         __attribute__((stdcall))
#define GC_STD     __attribute__((stdcall))
#define GC_DEV     (*(u32 *)0x192390u)
#define GC_D(o)    (*(volatile u32 *)(GC_DEV + (o)))
#define GC_RELEASE(p) (((u32 (GC_STD *)(u32))0x1849D0u)(p))
#define EXALLOC    dv_pool_alloc
#define HALO_NET_UP     (*(volatile u8 *)0x2F93C4u)
#define HALO_XNADDR_INA (*(volatile u32 *)0x2FA310u)

#define RL_RBMAGIC        0x42523748u
#define RL_L5_MAX_FAILS   3u
#define RL_HEALTHY_FRAMES 180u
#define RL_L5_NORMAL      0u
#define RL_L5_SHELL       1u
#define RL_L5_COLD_RST    2u
#define H7_FLIGHT_CAT_FRAME 0u
#define H7_FLIGHT_LOG(cat, ev, a0, a1, tsc) ((void)0)

typedef s32 (KS *k_close_t)(void *);
static u32 prof_installed;
static u32 dk_mode;
static u32 __attribute__((unused)) ui_ini_cap(const u8 *k, u32 n) { (void)k; (void)n; return 0u; }

/* Minimal dev-scope no-ops in Stage 0 (profiler module lands in Stage 2). */
#define DEV_SCOPE()        do {} while (0)
#define DEV_SCOPE_IF(c)    do { (void)(c); } while (0)
#define DEV_WORK(x)        do { x; } while (0)

static inline u32 dev_lock(void) { u32 f; __asm__ volatile("pushfl; popl %0; cli" : "=r"(f) :: "memory"); return f; }
static inline void dev_unlock(u32 f) { __asm__ volatile("pushl %0; popfl" :: "r"(f) : "memory", "cc"); }

/* Dev memory pool (10 MB dev-region cap). */
#include "dv_mem.c"

/* Minimal FATX file helpers (for kread, scene copy, crash flush). */
static u32 str_cat(char *d, u32 k, const char *s) { while (*s) d[k++] = *s++; d[k] = 0; return k; }
#include "fsx.c"

/* Minimal telemetry/xl shared structs & state. */
struct tl_src {
    const char *tag;
};
struct tl_src tl_src = { BUILD_TAG };

struct tl_vp_inj { u16 n; u8 pad[18]; };
struct tl_vp { u8 mask, excl, want, rsv; struct tl_vp_inj inj[4]; };
struct tl_vp telem_vp;
u8  telem_norumble = 1u;
u32 telem_presents;
u32 telem_my_ip;
u8  telem_reboot_req;
u8  telem_map_go;
char telem_map_req[64];
u32 telem_where, telem_where_p;
static u32 tl_vp_age;

#define TL_VP_WD_US 120000000u
#define TL_CODE_LO  0x00011000u
#define TL_CODE_HI  0x00400000u
#define TL_TEXT_LO  0x00011000u
#define TL_TEXT_HI  0x001D2000u
#define TL_LIB_LO   0x001D2000u
#define TL_LIB_HI   0x001E5000u
#define TL_RDATA_LO 0x001E5000u
#define TL_RDATA_HI 0x001F8000u
#define TL_DOLBY_LO 0x00370000u
#define TL_DOLBY_HI 0x003B5000u

static void tl_copy(void *d_, const void *s_, u32 n)
{
    u8 *d = (u8 *)d_;
    const u8 *s = (const u8 *)s_;
    while (n--) *d++ = *s++;
}
static u32 tl_overlaps(u32 a, u32 l, u32 lo, u32 hi) { return l && a < hi && (a >= lo || l > lo - a); }
static u32 tl_ro(u32 a, u32 l)
{
    return tl_overlaps(a, l, TL_TEXT_LO, TL_TEXT_HI) ||
           tl_overlaps(a, l, TL_LIB_LO, TL_LIB_HI) ||
           tl_overlaps(a, l, TL_RDATA_LO, TL_RDATA_HI) ||
           tl_overlaps(a, l, TL_DOLBY_LO, TL_DOLBY_HI);
}
static u32 tl_ticks(void)
{
    u8 *g = *(u8 **)0x2F8CA0u;
    return g ? *(u32 *)(g + 0xCu) : 0u;
}

/* Raw Ethernet frame TX into XNet TX queue (shared with xl.c). */
struct tl_pkt { u8 *ip; u16 len, flags; void *next; void *done; };
typedef void (__attribute__((thiscall)) *xn_txq_t)(void *inst, struct tl_pkt *, u32 nexthop);
typedef u8 (__attribute__((fastcall)) *k_raise_t)(u8);
typedef void (__attribute__((fastcall)) *k_lower_t)(u8);
#define XN_INST (*(u8 **)0x262A78u)
#define XN_TXQ  ((xn_txq_t)0x1B3FE9u)
#define K_RAISE (*(k_raise_t *)0x1D66B8u)
#define K_LOWER (*(k_lower_t *)0x1D66B4u)
static void WS_STDCALL tl_tx_done(struct tl_pkt *p) { ((u8 *)p)[-4] = 0u; }

/* Virtual pad overlay callback (called from dev_hooks.c: tl_xin). */
void telem_input(u8 *st, u32 port)
{
    struct tl_vp_inj *j;
    if (port >= 4u) return;
    j = &telem_vp.inj[port];
    if (j->n) {
        tl_copy(st + 4u, j->pad, 18u);
        if (j->n != 0xFFFFu) j->n--;
    }
}

/* Minimal scene save/load core.bin helper for xq.c and NT kernel typedefs for xw.c. */
struct tl_iosb { s32 status; u32 info; };
struct tl_astr { u16 len, max; char *buf; };
struct tl_oattr { void *root; struct tl_astr *name; u32 attr; };
typedef s32 (WS_STDCALL *k_create_t)(void **, u32, struct tl_oattr *, struct tl_iosb *, void *, u32, u32, u32, u32);
typedef s32 (WS_STDCALL *k_read_t)(void *, void *, void *, void *, struct tl_iosb *, void *, u32, void *);
typedef s32 (WS_STDCALL *k_write_t)(void *, void *, void *, void *, struct tl_iosb *, void *, u32, void *);
typedef s32 (WS_STDCALL *k_flush_t)(void *, struct tl_iosb *);
typedef s32 (WS_STDCALL *k_qinfo_t)(void *, struct tl_iosb *, void *, u32, u32);
typedef s32 (WS_STDCALL *k_qdir_t)(void *, void *, void *, void *, struct tl_iosb *, void *, u32, u32, void *, u32);
typedef s32 (WS_STDCALL *k_setinfo_t)(void *, struct tl_iosb *, void *, u32, u32);
static void tl_unlink(void *h)
{
    struct tl_iosb io;
    u32 del = 1u;
    ((k_setinfo_t)kx_export(226u))(h, &io, &del, 1u, 13u);
}
static u32 tl_len(const char *s) { const char *e = s; while (*e) e++; return (u32)(e - s); }
static u32 tl_scene_copy(const char *src, const char *tmp, const char *dst, u32 mkdir, u32 *val, u32 *via)
{
    void *hs = 0, *hd = 0;
    u8 *buf;
    s32 st;
    u32 tot = 0u, n;
    (void)mkdir; (void)via;
    buf = (u8 *)dv_pool_alloc(65536u);
    if (!buf) return 0x61u;
    st = fx_open(src, tl_len(src), &hs, 0x80100000u, 1u, 0x20u, 0u);
    if (st < 0 || !hs) { dv_pool_free(buf, 65536u); return 0x64u; }
    st = fx_open(tmp, tl_len(tmp), &hd, 0x40100000u, 5u, 0x20u, 0x80u);
    if (st < 0 || !hd) { fx_close(hs); dv_pool_free(buf, 65536u); return 0x64u; }
    for (;;) {
        n = 0u;
        st = fx_io(hs, 0u, buf, 65536u, &n);
        if (st < 0 || !n) break;
        if (fx_io(hd, 1u, buf, n, &n) < 0) { tl_unlink(hd); fx_close(hd); fx_close(hs); dv_pool_free(buf, 65536u); return 0x64u; }
        tot += n;
    }
    fx_close(hs);
    fx_rename(hd, dst, tl_len(dst), 1u);
    fx_close(hd);
    dv_pool_free(buf, 65536u);
    if (val) *val = tot;
    return 0u;
}
static u32 tl_scene_do(u32 mode, const char *nm, u32 *valp, u32 *viap, u32 st)
{
    char p_sc[96], p_tmp[96];
    u32 k = 0u;
    (void)st;
    k = str_cat(p_sc, 0u, "\\??\\D:\\h720dev\\scenes\\");
    k = str_cat(p_sc, k, nm);
    str_cat(p_sc, k, ".bin");
    k = str_cat(p_tmp, 0u, "\\??\\D:\\h720dev\\scenes\\");
    k = str_cat(p_tmp, k, nm);
    str_cat(p_tmp, k, ".tmp");
    if (mode == 'S') return tl_scene_copy("\\??\\Z:\\core.bin", p_tmp, p_sc, 1u, valp, viap);
    return tl_scene_copy(p_sc, "\\??\\Z:\\core.tmp", "\\??\\Z:\\core.bin", 0u, valp, viap);
}

/* H7RB persistent recovery block + L4 hardware quiesce + L5 boot-loop policy (dev-only). */
u32 kern_rb_settled;

static inline u32 rl_l5_decide(u32 magic, u32 fails, u32 is_telem, u32 is_playtest)
{
    if (magic != RL_RBMAGIC || fails < RL_L5_MAX_FAILS) return RL_L5_NORMAL;
    if (is_telem) return RL_L5_SHELL;
    if (is_playtest) return RL_L5_COLD_RST;
    return RL_L5_NORMAL;
}

static u32 kern_rb_addr_check(u32 va, u32 vs, u32 raw, u32 flags)
{
    u32 a, end;
    if (!(flags & 0x80000000u) || !vs || vs > raw) return 0u;
    end = va + raw;
    if (end < va) return 0u;
    if (vs > 0xFFFFFFFFu - va - 3u) return 0u;
    a = (va + vs + 3u) & ~3u;
    if (a > end || end - a < 16u) return 0u;
    return a;
}

static volatile u32 *kern_rb_find(u32 *sec, u32 *st)
{
    const u8 *b = kx_base();
    u32 base_va = (u32)b;
    u32 nt = *(const u32 *)(b + 0x3Cu), ns = *(const u16 *)(b + nt + 6u), oh = *(const u16 *)(b + nt + 0x14u), i, a, va, vs, raw, fl;
    const u8 *s = b + nt + 0x18u + oh;
    typedef u32 (__attribute__((stdcall)) *mm_valid_fn)(const void *);
    mm_valid_fn valid = (mm_valid_fn)kx_export(174u);
    if (st) *st = 1u;
    if (!valid) return 0;
    if (kx_has(450u)) {
        u32 oa = (u32)kx_export(450u);
        if (oa && (valid((const void *)oa) & 0xFFu) && (valid((const void *)(oa + 15u)) & 0xFFu)) {
            if (sec) { sec[0] = oa; sec[1] = 16u; sec[2] = 16u; sec[3] = 0x80000000u; }
            if (st) *st = 4u;
            return (volatile u32 *)oa;
        }
        if (st) *st = 3u;
        return 0;
    }
    if (ns > 32u) return 0;
    for (i = 0; i < ns; i++, s += 40u) {
        if (!(s[0] == 'S' && s[1] == 'T' && s[2] == 'I' && s[3] == 'C' && s[4] == 'K' && s[5] == 'Y' && !s[6])) continue;
        va = base_va + *(const u32 *)(s + 12u); vs = *(const u32 *)(s + 8u); raw = *(const u32 *)(s + 16u); fl = *(const u32 *)(s + 36u);
        if (sec) { sec[0] = va; sec[1] = vs; sec[2] = raw; sec[3] = fl; }
        a = kern_rb_addr_check(va, vs, raw, fl);
        if (!a) { if (st) *st = 2u; return 0; }
        if (!(valid((const void *)a) & 0xFFu) || !(valid((const void *)(a + 15u)) & 0xFFu)) { if (st) *st = 3u; return 0; }
        if (st) *st = 4u;
        return (volatile u32 *)a;
    }
    return 0;
}

static void kern_rb_write(volatile u32 *r, u32 fails, u32 cause_stage, u32 healthy)
{
    u32 pend;
    if (!r) return;
    pend = (r[0] == RL_RBMAGIC) ? (r[3] & 2u) : 0u;
    r[0] = 0u;
    __asm__ volatile("" ::: "memory");
    r[1] = fails;
    r[2] = cause_stage;
    r[3] = healthy | pend;
    __asm__ volatile("" ::: "memory");
    r[0] = RL_RBMAGIC;
}

static void __attribute__((unused)) rl_quiesce_hw(void)
{
    u32 t0, i;
    if (g_oxos) return;
    __asm__ volatile("cli" ::: "memory"); /* cli-bounded: noreturn handoff into rl_kexec */
    *(volatile u32 *)0xFD000140u = 0u;
    *(volatile u32 *)0xFD002500u = 0u;
    *(volatile u32 *)0xFD003220u = 0u;
    *(volatile u32 *)0xFD003250u = 0u;
    *(volatile u32 *)0xFD400720u = 0u;
    *(volatile u32 *)0xFD008704u = 0x11u;
    *(volatile u32 *)0xFE801004u = 0u;
    *(volatile u32 *)0xFE801100u = 0u;
    *(volatile u32 *)0xFE802000u = 0u;
    *(volatile u8 *)0xFEC0010Bu = 0u;
    *(volatile u8 *)0xFEC0011Bu = 0u;
    *(volatile u8 *)0xFEC0012Bu = 0u;
    *(volatile u8 *)0xFEC0017Bu = 0u;
    *(volatile u32 *)0xFEC0012Cu = 0x2u;
    *(volatile u32 *)0xFED00004u = 0u;
    *(volatile u32 *)0xFED00014u = 0x80000000u;
    *(volatile u32 *)0xFED08004u = 0u;
    *(volatile u32 *)0xFED08014u = 0x80000000u;
    *(volatile u32 *)0xFEF00004u = 0u;
    *(volatile u32 *)0xFEF00084u = 0u;
    *(volatile u32 *)0xFEF00094u = 0u;
    kio_out8(0x3F6u, 0x02u);
    kio_out8(0xFF60u, 0x00u);
    t0 = rdtsc32(); /* cli-bounded: rdtsc leaf */
    for (i = 0; i < 0x20000u; i++) {
        if (!(kio_in8(0x1F7u) & 0x80u)) break;
        if ((u32)(rdtsc32() - t0) >= 36666667u) break; /* cli-bounded: ~50 ms at 733 MHz */
    }
}

/* Kernel/crash breadcrumbs + recovery/relaunch/watchdog (rl.c). */
#include "crumb.c"
#include "crash_fs_fatx.h"
#include "rl.c"

/* xl UDP 7721 link (hello/status/peek/poke/cpoke/reboot/bulk/queue/grab/streams). */
#include "xl/xl.c"

/* Dev-only kernel profiler / microbenchmark bridge (OXOS ordinals 453/454). */
#include "kprof_dev.c"

/* Core lifecycle overrides (replace weak stubs in src/core/entry.c). */
void h7_dev_set_img_bytes(u32 n) { dv_img = n; }

void h7_dev_boot(void)
{
    rl_boot();
    kprof_dev_boot();
}

void h7_dev_on_present(void)
{
    telem_presents++;
    dv_avail_sample();
    xl_tick();
    rl_ep_wd_tick(telem_presents);
    rl_service();
    kprof_dev_tick();
    if (telem_presents == 180u) rl_wd_rb_mark_healthy();
    if (telem_reboot_req) {
        telem_reboot_req = 0u;
        smc_reset_polled();
    }
    if (telem_map_go) {
        telem_map_go = 0u;
        telem_where = 9u;
        telem_where_p = telem_presents;
        __asm__ volatile("pushal; movl %0, %%eax; call 0x000BBDC0; popal" :: "r"(telem_map_req) : "memory", "cc");
        telem_where = 0u;
    }
    if (telem_vp.mask) {
        u32 dt = 16667u;
        tl_vp_age += dt;
        if (tl_vp_age >= TL_VP_WD_US) {
            u32 i;
            telem_vp.mask = 0u; telem_vp.excl = 0u;
            for (i = 0u; i < 4u; i++) telem_vp.inj[i].n = 0u;
            tl_vp_age = 0u;
        }
    }
}
