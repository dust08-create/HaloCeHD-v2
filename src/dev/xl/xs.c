/* SPDX-License-Identifier: MIT
 * xs.c - Stage 0 xl stream registry (ops 19 sinfo / 20 spull: ctr stream). */
#define XS_E_NOSTREAM 0x60u
#define XS_E_BAD      0x61u
#define XS_E_BIG      0x62u
enum { XK_RING = 1, XK_CTR, XK_SNAP };
enum { XT_U8 = 1, XT_U16, XT_U32, XT_U64, XT_F32, XT_STR };

struct xs_f { const char *n; u16 off; u8 ty, sz; };
struct xs_c { const char *n; const void *p; u8 ty; };
struct xs_s { const char *n; u16 recsz; u8 kind, rtype; const void *src; const struct xs_f *f; u16 nf; };

XLD static u32 xs_pulls, xs_pcyc, xs_pmax;

#define XC(nm, sym)   { nm, (const void *)&(sym), XT_U32 },
#define XC64(nm, sym) { nm, (const void *)&(sym), XT_U64 },
static const struct xs_c xs_ct[] = {
    XC("xl.rx", xl_cnt[0]) XC("xl.tx", xl_cnt[1]) XC("xl.replays", xl_cnt[2]) XC("xl.badsum", xl_cnt[3])
    XC("xl.badreq", xl_cnt[4]) XC("xl.txdrop", xl_cnt[5]) XC("xl.arps", xl_cnt[6]) XC("xl.hellos", xl_cnt[7])
    XC("xl.bcast", xl_cnt[8]) XC("xl.nosess", xl_cnt[9])
    XC("xw.open_us", xw_tm[0]) XC("xw.write_us", xw_tm[1]) XC("xw.hash_us", xw_tm[2])
    XC("xw.rename_us", xw_tm[3]) XC("xw.read_us", xw_tm[4])
    XC("xq.in", xq_in) XC("xq.out", xq_out) XC("xq.idle_n", xq_cntidle) XC("xq.busy_n", xq_cntbusy)
    XC("xq.busy_max", xq_busymax) XC64("xq.idle_cyc", xq_cycidle) XC64("xq.busy_cyc", xq_cycbusy)
    XC("xs.pulls", xs_pulls) XC("xs.pull_cyc", xs_pcyc) XC("xs.pull_max", xs_pmax)
    XC("tsc_per_us", pf_tsc_us) XC("tsc_cal_ok", pf_cal_ok) XC("tsc_cal_tsc", pf_cal_tsc) XC("tsc_cal_pm", pf_cal_pm)
};
#define XS_NCT ((u32)(sizeof xs_ct / sizeof xs_ct[0]))

static const struct xs_s xs_tab[] = {
    { "ctr", 0, XK_CTR, 0, 0, 0, 0 },
};
#define XS_N ((u32)(sizeof xs_tab / sizeof xs_tab[0]))

XLF static u32 xs_len(const char *s) { const char *e = s; while (*e) e++; return (u32)(e - s); }
XLF static u32 xs_recsz(const struct xs_s *s) { return s->kind == XK_CTR ? XS_NCT * 4u : s->recsz; }
XLF static u32 xs_nf(const struct xs_s *s) { return s->kind == XK_CTR ? XS_NCT : s->nf; }

XLF static u32 xl_op_sinfo(const u8 *p, u32 n, u8 *r)
{
    u32 idx, first, k, pos = 4u, written = 0u, nf;
    const struct xs_s *s;
    if (n < 4u) { *(u32 *)r = XS_E_BAD; return 4u; }
    idx = p[0]; first = *(const u16 *)(p + 2);
    if (idx == 0xFFu) {
        *(u32 *)r = 0u; r[4] = (u8)XS_N; r[5] = r[6] = r[7] = 0u; pos = 8u;
        for (k = 0u; k < XS_N; k++) {
            u32 nl = xs_len(xs_tab[k].n);
            r[pos++] = (u8)k; r[pos++] = xs_tab[k].kind;
            *(u16 *)(r + pos) = (u16)xs_recsz(&xs_tab[k]); pos += 2u;
            *(u16 *)(r + pos) = (u16)xs_nf(&xs_tab[k]); pos += 2u;
            r[pos++] = (u8)nl; xl_cpy(r + pos, xs_tab[k].n, nl); pos += nl;
        }
        return pos;
    }
    if (idx >= XS_N) { *(u32 *)r = XS_E_NOSTREAM; return 4u; }
    s = &xs_tab[idx]; nf = xs_nf(s);
    *(u32 *)r = 0u; r[4] = (u8)idx; r[5] = s->kind;
    *(u16 *)(r + 6) = (u16)xs_recsz(s);
    *(u16 *)(r + 8) = (u16)nf;
    *(u16 *)(r + 10) = (u16)first;
    pos = 14u;
    for (k = first; k < nf; k++) {
        const char *nm = xs_ct[k].n;
        u32 nl = xs_len(nm);
        if (pos + 6u + nl > XL_MAXP) break;
        *(u16 *)(r + pos) = (u16)(k * 4u); pos += 2u;
        r[pos++] = xs_ct[k].ty;
        r[pos++] = (u8)(xs_ct[k].ty == XT_U64 ? 8u : 4u);
        r[pos++] = (u8)nl; xl_cpy(r + pos, nm, nl); pos += nl;
        written++;
    }
    *(u16 *)(r + 12) = (u16)written;
    return pos;
}

XLF static u32 xl_op_spull(const u8 *p, u32 n, u8 *r)
{
    u32 t0 = rdtsc32(), idx, k, rs, dt;
    if (n < 8u) { *(u32 *)r = XS_E_BAD; return 4u; }
    idx = p[0];
    if (idx >= XS_N) { *(u32 *)r = XS_E_NOSTREAM; return 4u; }
    rs = XS_NCT * 4u;
    if (32u + rs > XL_MAXP) { *(u32 *)r = XS_E_BIG; return 4u; }
    *(u32 *)r = 0u;
    *(u32 *)(r + 4) = telem_presents;
    *(u32 *)(r + 8) = telem_presents + 1u;
    *(u32 *)(r + 12) = telem_presents;
    *(u32 *)(r + 16) = 0u;
    *(u32 *)(r + 20) = 1u;
    *(u16 *)(r + 24) = (u16)rs; r[26] = XK_CTR; r[27] = 0u;
    *(u32 *)(r + 28) = telem_presents;
    for (k = 0u; k < XS_NCT; k++) {
        u32 v = (xs_ct[k].ty == XT_U64) ? (u32)(*(const xl_u64 *)xs_ct[k].p) : *(const u32 *)xs_ct[k].p;
        *(u32 *)(r + 32u + k * 4u) = v;
    }
    dt = rdtsc32() - t0;
    xs_pulls++; xs_pcyc += dt; if (dt > xs_pmax) xs_pmax = dt;
    return 32u + rs;
}
