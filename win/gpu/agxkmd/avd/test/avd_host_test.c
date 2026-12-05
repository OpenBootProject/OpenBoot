// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host test of the avdkmd core safety rules with a fake MMIO (AVD.md T3.3). Build and run: make -C win/avdkmd/test */
#define AVD_HOST 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../core/avd_core.h"
#include "../core/avd_dart.h"
#include "../tool/avd_job.h"
#include "../tool/avd_v9_job.h"
#include "../tool/avd_a1_job.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct fake {
    u32 fab, ps;            /* PMGR words as stored (actual in bits 7:4 follows target unless stuck) */
    int stuck_ps, stuck_fab;
    int powered_hw_unused;
    u32 *avd;               /* B .. B+0x1404000 */
    u32 dkey[0x1000];
    unsigned n_avd_access, n_avd_while_off, n_pmgr_wr, n_other;
    unsigned sram_wr;       /* writes into code SRAM */
    int outbox_full;
    int bad_version, no_boot, no_reply, bad_reply;
    u32 ps_log[16]; unsigned n_ps_wr;
    u32 mcpu_ctl_last;
    u64 delays_us;
    /* A3: fake DMA memory (fake PAs from 0x100000000, 16 KiB aligned) and a fake M3 that walks the DART tables it is given */
    struct { u64 pa; u8 *va; u32 bytes; } mem[256];
    unsigned nmem, live, nalloc, alloc_fail_at;
    u64 next_pa;
    unsigned dsb_n;
    int dec_mode;               /* 0 = decode like a good M3, 1 = no reply, 2 = reply ack 2 (failed), 3 = ack 1 */
    unsigned n_dec, enable_ttbr_ok, enable_early, n_diag;
    int slice_ok, out_written, dart_fault, levels;
    u32 first_mb;
    u32 last_doorbell, last_cmd[24];
    u8 *fp_seen;
    u32 fp_seen_len;
    /* A4a: the fake also tags the current reference store (4 bytes 'R' << 24 | decode number at the luma plane) and reads the tags of the
     * references it is given, so a test can prove frame k sees what frame j < k wrote into that DPB slot */
    int seq_mode;
    u32 n_slot_overrun;
    unsigned fail_dec, fail_mode;  /* decode number (1-based) that behaves like dec_mode = fail_mode */
    u32 ref_seen[64][16], nref_seen[64], slice_byte[64];
    /* B1 (agxkmd node 1): irq_mode 1 = a reply stays invisible until the next wait_irq call, which "raises the interrupt" (returns 1); 2 = the same but
     * the interrupt never arrives (wait_irq returns 0, the reply shows after 3 timeouts: the polling fallback) */
    int irq_mode, held;
    unsigned n_wait, n_wait_rx_off, held_waits;
    unsigned n_flush; /* B1 part 2: DART TLB flush commands */
};

static void fake_decode(struct fake *f, u32 doorbell);
static u32 ld32t(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static void st32t(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static int avd_on(struct fake *f) { return ((f->ps >> 4) & 0xf) == 0xf; }

static u32 f_rd(void *c, u64 pa)
{
    struct fake *f = c;
    if (pa == PMGR_FAB1_SOC) return f->fab;
    if (pa == PMGR_AVD_SYS) return f->ps;
    if (pa >= AVD_B && pa < AVD_B + AVD_SPAN) {
        f->n_avd_access++;
        if (!avd_on(f)) f->n_avd_while_off++;
        if (pa >= AVD_B + 0x1024000 && pa < AVD_B + 0x1030000) f->n_diag++;
        if (pa == R_OUTBOX) return (f->outbox_full && !f->held) ? 1u : (1u << 17);
        return f->avd[(pa - AVD_B) / 4];
    }
    if (pa >= AVD_DKEY && pa < AVD_DKEY + AVD_DKEY_SPAN) {
        f->n_avd_access++;
        if (!avd_on(f)) f->n_avd_while_off++;
        return f->dkey[(pa - AVD_DKEY) / 4];
    }
    f->n_other++;
    return 0;
}

static void f_wr(void *c, u64 pa, u32 v)
{
    struct fake *f = c;
    if (pa == PMGR_FAB1_SOC) {
        f->n_pmgr_wr++;
        f->fab = f->stuck_fab ? f->fab : ((v & ~0xf0u) | ((v & 0xf) << 4));
        return;
    }
    if (pa == PMGR_AVD_SYS) {
        f->n_pmgr_wr++;
        if (f->n_ps_wr < 16) f->ps_log[f->n_ps_wr] = v;
        f->n_ps_wr++;
        if (!f->stuck_ps) f->ps = (v & ~0xf0u) | ((v & 0xf) << 4);
        return;
    }
    if (pa >= AVD_B && pa < AVD_B + AVD_SPAN) {
        u64 off = pa - AVD_B;
        f->n_avd_access++;
        if (!avd_on(f)) f->n_avd_while_off++;
        if (off >= 0x1080000 && off < 0x1080000 + 0x12000) f->sram_wr++;
        if (off == 0 || off == 0x30) v &= 0x7fffffffu;           /* update bit self-clears */
        if (off == 0x10a8008) {
            f->mcpu_ctl_last = v;
            if (v == 1 && !f->no_boot && f->avd[0x1080000 / 4] == 0x10012000u) f->avd[0x10a8090 / 4] = 1;
        }
        if (off == 0x10a804c && (v & 8)) f->outbox_full = 0;
        if (off == 0x10a8054 && f->irq_mode) f->held = 1; /* B1: the reply of this doorbell is only seen after the "interrupt" */
        if (off == 0x1020c00) { /* ENABLE_STREAMS, write-1-to-set */
            unsigned s;
            for (s = 0; s < 3; s++)
                if ((v >> s) & 1u) {
                    if (!(f->avd[(0x1021400 + 4 * s) / 4] & 1u) || f->avd[(0x1021000 + 4 * s) / 4] != 1u) f->enable_early++;
                    else f->enable_ttbr_ok++;
                }
            f->avd[off / 4] |= v;
            return;
        }
        if (off == 0x1020c20) { f->avd[0x1020c00 / 4] &= ~v; return; }
        if (off == 0x1020080) f->n_flush++;
        if (off == 0x10a8054 && v >= 0x1096cf8 && ((v - 0x1096cf8) % 0x60) == 0 && ((f->avd[v / 4] & 0x1f) == 1)) {
            fake_decode(f, v);
            return;
        }
        if (off == 0x10a8054 && !f->no_reply) {                    /* doorbell -> reply record */
            u32 roff = 0x1097400;
            f->outbox_full = 1;                                     /* outbox not empty */
            f->avd[(0x10a8064) / 4] = f->bad_reply ? 0x1000 : roff;
            memset(&f->avd[roff / 4], 0, 20);
            return;
        }
        f->avd[off / 4] = v;
        return;
    }
    if (pa >= AVD_DKEY && pa < AVD_DKEY + AVD_DKEY_SPAN) {
        f->n_avd_access++;
        if (!avd_on(f)) f->n_avd_while_off++;
        f->dkey[(pa - AVD_DKEY) / 4] = v;
        return;
    }
    f->n_other++;
}

static void f_delay(void *c, u32 us) { ((struct fake *)c)->delays_us += us; }

static void *f_dma_alloc(void *c, u32 bytes, u64 *pa)
{
    struct fake *f = c;
    u8 *p;
    f->nalloc++;
    if (f->alloc_fail_at && f->nalloc == f->alloc_fail_at) return NULL;
    if (f->nmem >= 256 || (bytes & 0x3fff)) return NULL;
    p = aligned_alloc(0x4000, bytes);
    memset(p, 0, bytes);
    if (!f->next_pa) f->next_pa = 0x100000000ull;
    f->mem[f->nmem].pa = f->next_pa; f->mem[f->nmem].va = p; f->mem[f->nmem].bytes = bytes; f->nmem++;
    *pa = f->next_pa;
    f->next_pa += bytes + 0x4000;
    f->live++;
    return p;
}

static void f_dma_free(void *c, void *va, u32 bytes)
{
    struct fake *f = c;
    unsigned i;
    for (i = 0; i < f->nmem; i++)
        if (f->mem[i].va == va) {
            CHECK(f->mem[i].bytes == bytes);
            f->mem[i] = f->mem[--f->nmem];
            f->live--;
            free(va);
            return;
        }
    CHECK(!"free of an unknown block");
}

static void f_dsb(void *c) { ((struct fake *)c)->dsb_n++; }

static u8 *host_pa(struct fake *f, u64 pa)
{
    unsigned i;
    for (i = 0; i < f->nmem; i++)
        if (pa >= f->mem[i].pa && pa < f->mem[i].pa + f->mem[i].bytes) return f->mem[i].va + (pa - f->mem[i].pa);
    return NULL;
}

/* walk the table tree the way the DART would, from the TTBR register of sid 0; NULL = translation fault */
static u8 *dart_xlate(struct fake *f, u64 dva)
{
    u32 ttbr = f->avd[(0x1021400) / 4], tcr = f->avd[0x1021000 / 4], l;
    u64 t = ((u64)(ttbr >> 2) & 0xfffffffull) << 14;
    if (!(ttbr & 1) || !(f->avd[0x1020c00 / 4] & 1) || (tcr & ~0x8u) != 1u) return NULL;
    f->levels = (tcr & 0x8u) ? 3 : 2;   /* TCR bit 3 selects the 3-level walk, as on dart-avd0 (A3 001: TCR 1 walked 2 levels) */
    if (dva >> (14 + 11 * f->levels)) return NULL;
    for (l = 0; l < (unsigned)f->levels; l++) {
        u32 sh = 14 + 11 * (f->levels - 1 - l), ix = (u32)((dva >> sh) & 0x7ff);
        u64 *tab = (u64 *)(void *)host_pa(f, t), e;
        if (!tab) return NULL;
        e = tab[ix];
        if (!(e & 1)) return NULL;
        t = ((e & 0x3ffffffc00ull) >> 10) << 14;
        if (l + 1 == (unsigned)f->levels) {
            if (((e >> 40) & 0xfff) != 0xfff) return NULL;
            return host_pa(f, t) ? host_pa(f, t) + (dva & 0x3fff) : NULL;
        }
    }
    return NULL;
}

static int dma_get(struct fake *f, u64 dva, void *dst, u32 n)
{
    u8 *d = dst;
    while (n) {
        u32 chunk = 0x4000 - (u32)(dva & 0x3fff);
        u8 *p = dart_xlate(f, dva);
        if (!p) { f->dart_fault++; return -1; }
        if (chunk > n) chunk = n;
        memcpy(d, p, chunk); d += chunk; dva += chunk; n -= chunk;
    }
    return 0;
}

static int dma_put(struct fake *f, u64 dva, const void *src, u32 n)
{
    const u8 *s = src;
    while (n) {
        u32 chunk = 0x4000 - (u32)(dva & 0x3fff);
        u8 *p = dart_xlate(f, dva);
        if (!p) { f->dart_fault++; return -1; }
        if (chunk > n) chunk = n;
        memcpy(p, s, chunk); s += chunk; dva += chunk; n -= chunk;
    }
    return 0;
}

#define PAT_Y(x, y) ((u8)((x) * 3 + (y) * 7))
#define PAT_C(x, y) ((u8)((x) * 5 + (y) * 11 + 1))
static u8 g_bs_expect;   /* the byte the slice-data DVA must point at */
static u32 g_slice_off;

/* the fake M3 + decoder: read the command from the ring, fetch the fp through the DART, find the output surface from the fp fields, write a pattern */
static void fake_decode_body(struct fake *f, const u32 *cmd);
static void fake_v9(struct fake *f, const u32 *cmd, u64 fp_dva);
static void fake_a1(struct fake *f, const u32 *cmd, u64 fp_dva);
static void fake_decode(struct fake *f, u32 doorbell)
{
    u32 cmd[24];
    memcpy(cmd, &f->avd[doorbell / 4], sizeof(cmd));
    memcpy(f->last_cmd, cmd, sizeof(cmd));
    f->last_doorbell = doorbell;
    f->n_dec++;
    if (((cmd[1] >> 16) & 0x3f) >= 6) { /* M3 SRAM holds 6 frame slots (kext CAvdApComm+0xc60 = 6): a higher slot overlaps other data, hardware answers ack 5 with no output */
        u32 *rec = &f->avd[0x1097400 / 4];
        f->n_slot_overrun++;
        memset(rec, 0, 80);
        rec[0] = 4u | (5u << 5) | ((cmd[0] >> 22) << 22) | (((cmd[0] >> 10) & 0xf) << 10);
        f->outbox_full = 1;
        f->avd[0x10a8064 / 4] = 0x1097400;
        return;
    }
    {
        int mode = (f->fail_dec && f->n_dec == f->fail_dec) ? (int)f->fail_mode : f->dec_mode;
        if (mode == 1) return;
        if (mode != f->dec_mode) { int keep = f->dec_mode; f->dec_mode = mode; fake_decode_body(f, cmd); f->dec_mode = keep; return; }
    }
    fake_decode_body(f, cmd);
}

static u32 fld32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 fpfld(const u8 *fp, u32 lo, u32 hi, u32 sh) { return ((u64)(fld32(fp + hi) & 0x3ff) << 32) | (fld32(fp + lo) & ~((1u << sh) - 1u)); }

static void fake_decode_body(struct fake *f, const u32 *cmd)
{
    u32 w0, ack = 0, roff = 0x1097400;
    u64 fp_dva;
    u32 *rec;
    fp_dva = cmd[2] | ((u64)(((cmd[1] >> 16) >> 6) & 0x3ff) << 32);
    f->fp_seen_len = 0;
    {   /* codec word 2 = VP9: a separate fake decoder (probe without counting a DART fault) */
        u32 codec = 0, nf = f->dart_fault;
        int isv9 = dma_get(f, fp_dva + 4, &codec, 4) == 0 && codec == 2;
        f->dart_fault = nf;
        int isa1 = !isv9 && dma_get(f, fp_dva + 4, &codec, 4) == 0 && codec == 3;
        f->dart_fault = nf;
        if (isv9) { fake_v9(f, cmd, fp_dva); goto reply; }
        if (isa1) { fake_a1(f, cmd, fp_dva); goto reply; }
    }
    if (dma_get(f, fp_dva, f->fp_seen, 0x113148) == 0) {
        const u8 *fp = f->fp_seen;
        u32 lo = fp[0x258] | fp[0x259] << 8 | fp[0x25a] << 16 | (u32)fp[0x25b] << 24, hi = fp[0x3e8] | fp[0x3e9] << 8;
        u32 clo = fp[0x25c] | fp[0x25d] << 8 | fp[0x25e] << 16 | (u32)fp[0x25f] << 24, chi = fp[0x3ec] | fp[0x3ed] << 8;
        u32 sy = (((fp[0x260] | fp[0x261] << 8) >> 6) & 0xfff) << 6, sc = (((fp[0x264] | fp[0x265] << 8) >> 6) & 0x1fff) << 6;
        u32 w = (fp[0x3c] | fp[0x3d] << 8) + 1, h = (fp[0x3e] | fp[0x3f] << 8) + 1, x, y;
        u64 ydva = ((u64)(hi & 0x3ff) << 32) | (lo & 0xffffffc0u), cdva = ((u64)(chi & 0x3ff) << 32) | (clo & 0xffffffc0u);
        u64 sdva = ((u64)(fp[0xcb4] | fp[0xcb5] << 8) & 0x3ff) << 32 | (fp[0xcbc] | fp[0xcbd] << 8 | fp[0xcbe] << 16 | (u32)fp[0xcbf] << 24);
        u8 b = 0, *row = malloc(sy > sc ? sy : sc);
        f->fp_seen_len = 0x113148;
        f->slice_ok = dma_get(f, sdva, &b, 1) == 0 && (f->seq_mode || b == g_bs_expect);
        if (f->seq_mode && f->n_dec <= 64) {
            u32 k = f->n_dec - 1, tag = 0x52000000u | f->n_dec, r, n = fld32(fp + 0x118) ? (fld32(fp + 0x118) >> 28) + 1 : 0;
            f->slice_byte[k] = b;
            f->nref_seen[k] = n;
            for (r = 0; r < n; r++)
                if (dma_get(f, fpfld(fp, 0x198 + 4 * r, 0x328 + 4 * r, 7), &f->ref_seen[k][r], 4)) f->ref_seen[k][r] = 0xdeadu;
            dma_put(f, fpfld(fp, 0x10c, 0x2dc, 7), &tag, 4);
        }
        {   /* avdM3-hibiscus vendor function: start MB = work unit 0 +0x24, split by PicWidthInMbs (fp 0x28); outside the picture = a failed decode */
            const u8 *u = fp + 0xd2a08;
            u32 w28 = fp[0x28] | fp[0x29] << 8 | fp[0x2a] << 16 | (u32)fp[0x2b] << 24, mb = u[0x24] | u[0x25] << 8 | u[0x26] << 16 | (u32)u[0x27] << 24;
            f->first_mb = mb;
            if (mb >= (((w28 >> 1) & 0xfff) + 1) * (((w28 >> 17) & 0xfff) + 1)) f->slice_ok = 0;
        }
        for (y = 0; y < h && w <= sy; y++) {
            memset(row, 0, sy);
            for (x = 0; x < w; x++) row[x] = (u8)(PAT_Y(x, y) + (f->seq_mode ? f->n_dec : 0));
            if (dma_put(f, ydva + (u64)y * sy, row, sy)) break;
        }
        for (y = 0; y < h / 2 && w <= sc; y++) {
            memset(row, 0, sc);
            for (x = 0; x < w; x++) row[x] = PAT_C(x, y);
            if (dma_put(f, cdva + (u64)y * sc, row, sc)) break;
        }
        f->out_written = f->dart_fault == 0;
        free(row);
    }
reply:
    if (f->dart_fault || f->dec_mode == 2 || !f->slice_ok) ack = 2;
    if (f->dec_mode == 3) ack = 1;
    w0 = 4u | (ack << 5) | ((cmd[0] >> 22) << 22) | (((cmd[0] >> 10) & 0xf) << 10);
    rec = &f->avd[roff / 4];
    memset(rec, 0, 80);
    rec[0] = w0; rec[1] = 0; rec[6] = ack == 2 ? 0x1234 : 0;
    f->outbox_full = 1;
    f->avd[0x10a8064 / 4] = roff;
}


/* ---- VP9 fake decoder: reads what the real hardware would (fp, probability buffer, tile windows, reference planes), writes the output surface, a tag into the
 * current reference store and, when the test provides one, a count buffer ---- */
#define V9_TAG(n) (0x56000000u | (n))
static const u8 *g_v9_counts[64];      /* per decode number (1-based): the count buffer the "hardware" writes, or NULL */
static u8 g_v9_probs_seen[64][AVD_V9_CTX];
static u32 g_v9_ref_tag[64][3], g_v9_counts_pre[64], g_v9_cmd_bad, g_v9_wu_bad, g_v9_fp_tail_bad;
static u8 g_v9_fp18[64], g_v9_tile_byte[64][4];
static u32 g_v9_cmd[64][24];

static void fake_v9(struct fake *f, const u32 *cmd, u64 fp_dva)
{
    const u8 *fp = f->fp_seen;
    u32 n = f->n_dec, k = n - 1, j, i, w, h, ls, cs, x, y, nw, ref[3] = {0, 0, 0};
    u32 expect[24];
    u64 a;
    u8 *row, b;
    f->slice_ok = 0;
    f->out_written = 0;
    if (k >= 64 || dma_get(f, fp_dva, f->fp_seen, AVD_V9_FP_SIZE) != 0)
        return;
    memcpy(g_v9_cmd[k], cmd, 96);
    avd_v9_build_cmd(expect, fp, fp_dva, (cmd[1] >> 16) & 0x3f, 0);
    if (memcmp(expect, cmd, 96)) g_v9_cmd_bad++;
    g_v9_fp18[k] = fp[0x18] | fp[0x19] << 1;
    nw = fp[0x1a] | fp[0x1b] << 8;
    for (i = AVD_V9_FP_SIZE - 1; i >= AVD_V9_WU_BASE + nw * AVD_V9_WU_SIZE; i--)
        if (fp[i]) { g_v9_fp_tail_bad++; break; }
    if (cmd[7] != nw || cmd[0] != 0x801u) g_v9_cmd_bad++;
    /* probability buffer */
    a = fpfld(fp, 0x144, 0x218, 8);
    if (dma_get(f, a, g_v9_probs_seen[k], AVD_V9_CTX)) return;
    /* counts: what is in the buffer now (the driver zeroes it per frame), then what the hardware writes */
    a = fpfld(fp, 0x120, 0x1f4, 8);
    if (dma_get(f, a, &g_v9_counts_pre[k], 4)) return;
    if (g_v9_counts[k] && dma_put(f, a, g_v9_counts[k], AVD_V9_COUNTS_BYTES)) return;
    /* every buffer the hardware would touch must be reachable */
    for (i = 0; i < 15; i++) if (dma_get(f, fpfld(fp, 0xa8 + 4 * i, 0x1b8 + 4 * i, 8), &b, 1)) return;
    { static const u16 lo[9] = {0x128, 0x12c, 0x134, 0x138, 0x13c, 0x140, 0x158, 0x148, 0x150}, hi[9] = {0x1fc, 0x200, 0x208, 0x20c, 0x210, 0x214, 0x22c, 0x21c, 0x224};
      for (i = 0; i < 9; i++) if (dma_get(f, fpfld(fp, lo[i], hi[i], 8), &b, 1)) return; }
    for (j = 0; j < nw && j < 4; j++) {
        const u8 *u = fp + AVD_V9_WU_BASE + j * AVD_V9_WU_SIZE;
        u64 t = ((u64)(u[0x12] | u[0x13] << 8) & 0x3ff) << 32 | ld32t(u + 0x14);
        if (dma_get(f, t, &g_v9_tile_byte[k][j], 1)) return;
    }
    /* references: the tag written into the luma plane of the slot each one names */
    for (j = 0; j < 3; j++) {
        a = fpfld(fp, 0x184 + 4 * j, 0x24c + 4 * j, 7);
        if (a && dma_get(f, a, &ref[j], 4)) return;
        g_v9_ref_tag[k][j] = ref[j];
    }
    a = fpfld(fp, 0x160, 0x234, 7);
    { u32 tag = V9_TAG(n); if (dma_put(f, a, &tag, 4)) return; }
    /* output surface */
    w = (ld32t(fp + 0x28) & 0xffff) + 1; h = (ld32t(fp + 0x28) >> 16) + 1;
    ls = ((ld32t(fp + 0x1b0)) >> 6 & 0xfff) << 6; cs = ((ld32t(fp + 0x1b4)) >> 6 & 0x1fff) << 6;
    row = malloc(ls > cs ? ls : cs);
    for (y = 0; y < h; y++) {
        memset(row, 0, ls);
        for (x = 0; x < w; x++) row[x] = (u8)(PAT_Y(x, y) + n);
        if (dma_put(f, fpfld(fp, 0x1a8, 0x270, 6) + (u64)y * ls, row, ls)) break;
    }
    for (y = 0; y < (h + 1) / 2; y++) {
        memset(row, 0, cs);
        for (x = 0; x < w; x++) row[x] = (u8)(PAT_C(x, y) + n);
        if (dma_put(f, fpfld(fp, 0x1ac, 0x274, 6) + (u64)y * cs, row, cs)) break;
    }
    free(row);
    f->out_written = f->dart_fault == 0;
    f->slice_ok = 1;
}

static void fake_init(struct fake *f, u32 fab, u32 ps)
{
    memset(f, 0, sizeof(*f));
    f->avd = calloc(AVD_SPAN / 4, 4);
    f->fab = fab;
    f->ps = ps;
    f->avd[0x1100000 / 4] = 0x00040020;
    f->avd[0x1002014 / 4] = 0x3807f0 | 0x780000;
    f->avd[0x1002044 / 4] = 1;
    f->avd[0x10a805c / 4] = 1u << 17; /* outbox empty */
    { unsigned k; for (k = 0; k < 3; k++) { f->avd[(0x1021000 + 4 * k) / 4] = 1; f->avd[(0x1021400 + 4 * k) / 4] = 0x336f7bf4u; } }
    f->levels = 3;
    f->fp_seen = calloc(1, 0x120000);
}

static void fake_free(struct fake *f) { free(f->avd); free(f->fp_seen); }

static struct avd_dev D;
static struct avd_result R;

static u32 f_wait_irq(void *c, u32 us)
{
    struct fake *f = c;
    f->n_wait++;
    f->delays_us += us;
    if (!(f->avd[0x10a8048 / 4] & 8u)) f->n_wait_rx_off++; /* the RX source must be enabled before every sleep */
    if (!f->held) return 0;
    if (f->irq_mode == 1) { f->held = 0; return 1; }
    if (++f->held_waits >= 3) { f->held = 0; f->held_waits = 0; }
    return 0;
}

static void dev_for(struct fake *f)
{
    struct avd_ops ops = {f, f_rd, f_wr, f_delay, f_dma_alloc, f_dma_free, f_dsb, NULL, NULL, NULL};
    avd_dev_init(&D, &ops);
}

static u8 *make_blob(void)
{
    u8 *b = calloc(1, AVD_FW_SIZE);
    u32 *w = (u32 *)b;
    u32 i;
    for (i = 0; i < AVD_FW_SIZE / 4; i++) w[i] = 0x1000u + i;
    w[0] = 0x10012000u; w[1] = 0x275u;
    return b;
}

#define OFF_PS 0x23u
static const u32 PS_OFF = 0x00000000u, PS_ON = 0x000000ffu;

/* full A2 gate, returns last status */
static u32 run_all(struct fake *f, u8 *blob)
{
    u32 s;
    (void)f;
    if ((s = avd_power_read(&D, &R)) != 0) return s;
    if ((s = avd_power_on(&D, &R)) != 0) return s;
    if ((s = avd_identity(&D, &R)) != 0) return s;
    if ((s = avd_init(&D, &R)) != 0) return s;
    if ((s = avd_fw_load(&D, blob, AVD_FW_SIZE, &R)) != 0) return s;
    if ((s = avd_mcpu_start(&D, &R)) != 0) return s;
    return avd_start_cmd(&D, &R);
}

static void test_power_read_only_pmgr(void)
{
    struct fake f; printf("power_read touches only PMGR while off\n");
    fake_init(&f, 0x00000044, PS_OFF); dev_for(&f);
    CHECK(avd_power_read(&D, &R) == AVD_ST_OK);
    CHECK(f.n_avd_access == 0 && f.n_pmgr_wr == 0 && f.n_other == 0);
    CHECK(D.state == AVD_S_SEEN_OFF && !D.avd_ok);
    fake_free(&f);
}

static void test_no_avd_before_on(void)
{
    struct fake f; printf("no AVD access while AVD_SYS is off; order refusals\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    CHECK(avd_identity(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_init(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_fw_load(&D, NULL, 0, &R) == AVD_ST_ORDER);
    CHECK(avd_mcpu_start(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_start_cmd(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_power_on(&D, &R) == AVD_ST_ORDER); /* before POWER_READ */
    avd_power_read(&D, &R);
    CHECK(avd_identity(&D, &R) == AVD_ST_ORDER); /* seen off, not powered */
    CHECK(f.n_avd_access == 0 && f.n_pmgr_wr == 0);
    CHECK(D.violations == 0);
    /* guard itself */
    D.avd_ok = 0;
    CHECK(avd_rd(&D, R_VERSION) == 0 && f.n_avd_access == 0 && D.violations == 1);
    avd_wr(&D, M3_CODE, 5);
    CHECK(f.n_avd_access == 0 && D.violations == 2);
    avd_rd(&D, 0x2380600000ull); avd_wr(&D, 0x2380600200ull, 1); avd_rd(&D, AVD_B + 2);
    CHECK(f.n_other == 0 && D.violations == 5);
    fake_free(&f);
}

static void test_order_after_power(void)
{
    struct fake f; printf("out-of-order refusals after power-on, zero hardware access\n");
    u8 *blob = make_blob();
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    avd_power_read(&D, &R); avd_power_on(&D, &R);
    f.n_avd_access = 0; f.n_pmgr_wr = 0;
    CHECK(avd_init(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_fw_load(&D, blob, AVD_FW_SIZE, &R) == AVD_ST_ORDER);
    CHECK(avd_mcpu_start(&D, &R) == AVD_ST_ORDER);
    CHECK(avd_start_cmd(&D, &R) == AVD_ST_ORDER);
    CHECK(f.n_avd_access == 0 && f.n_pmgr_wr == 0 && D.state == AVD_S_POWERED);
    avd_identity(&D, &R);
    CHECK(avd_fw_load(&D, blob, AVD_FW_SIZE, &R) == AVD_ST_ORDER);
    CHECK(avd_mcpu_start(&D, &R) == AVD_ST_ORDER);
    CHECK(f.sram_wr == 0);
    free(blob); fake_free(&f);
}

static void test_happy_and_restore(void)
{
    struct fake f; u8 *blob = make_blob(); u32 s; printf("full A2 gate, then restore\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    s = run_all(&f, blob);
    CHECK(s == AVD_ST_OK);
    CHECK(D.state == AVD_S_STARTED);
    CHECK(f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    CHECK(f.mcpu_ctl_last == 1);
    CHECK(f.sram_wr == M3_SRAM_WORDS);
    CHECK(f.avd[0x1070024 / 4] == 0x30907000u && f.avd[0x10700f0 / 4] == 2);
    CHECK(f.avd[0x1100008 / 4] & 0x80000000u); /* a tunable landed */
    CHECK(avd_start_cmd(&D, &R) == AVD_ST_ORDER); /* second start refused */
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK);
    CHECK((R.flags & AVD_FL_RESTORED) != 0);
    CHECK(f.mcpu_ctl_last == 0xe);               /* M3 halted before power-off */
    CHECK(f.ps == 0x00000000u && f.fab == 0x44); /* originals back */
    CHECK(D.state == AVD_S_NEW && f.n_avd_while_off == 0);
    free(blob); fake_free(&f);
}

static void test_already_on_no_writes(void)
{
    struct fake f; u8 *blob = make_blob(); printf("already on: no PMGR writes, restore has nothing to do\n");
    fake_init(&f, 0xff, PS_ON); dev_for(&f);
    CHECK(run_all(&f, blob) == AVD_ST_OK);
    CHECK(f.n_pmgr_wr == 0);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK);
    CHECK((R.flags & AVD_FL_NO_RESTORE) != 0 && f.n_pmgr_wr == 0 && f.ps == PS_ON);
    CHECK(f.mcpu_ctl_last == 0xe);
    free(blob); fake_free(&f);
}

static void test_power_stuck_restores(void)
{
    struct fake f; printf("AVD_SYS never reaches 0xf: parent restored, nothing touched\n");
    fake_init(&f, 0x44, 0x04); f.stuck_ps = 1; dev_for(&f);
    avd_power_read(&D, &R);
    CHECK(avd_power_on(&D, &R) == AVD_ST_POWER);
    CHECK((R.flags & AVD_FL_RESTORED) != 0);
    CHECK(f.fab == 0x44);                         /* FAB1 put back */
    CHECK(f.n_ps_wr >= 2 && f.ps_log[f.n_ps_wr - 1] == 0x04); /* last PS write is the original word */
    CHECK(f.n_avd_access == 0 && D.state == AVD_S_NEW);
    fake_free(&f);
}

static void test_parent_stuck(void)
{
    struct fake f; printf("FAB1_SOC never reaches 0xf: original written back, AVD_SYS untouched\n");
    fake_init(&f, 0x44, PS_OFF); f.stuck_fab = 1; dev_for(&f);
    avd_power_read(&D, &R);
    CHECK(avd_power_on(&D, &R) == AVD_ST_POWER);
    CHECK(f.n_ps_wr == 0 && f.n_avd_access == 0 && D.state == AVD_S_NEW);
    fake_free(&f);
}

static void test_identity_fail_restores(void)
{
    struct fake f; printf("wrong version: AVD reads stop, power restored\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    f.avd[0x1100000 / 4] = 0x00040018;
    avd_power_read(&D, &R); avd_power_on(&D, &R);
    CHECK(avd_identity(&D, &R) == AVD_ST_IDENT);
    CHECK(R.nlog >= 1 && (R.flags & AVD_FL_RESTORED) != 0);
    CHECK(f.ps == PS_OFF && f.fab == 0x44 && D.state == AVD_S_NEW);
    CHECK(f.n_avd_access == 1 && f.n_avd_while_off == 0); /* only the version read */
    fake_free(&f);
}

static void test_fw_refusals(void)
{
    struct fake f; u8 *blob = make_blob(); u32 before; printf("bad blob: no SRAM write\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    avd_power_read(&D, &R); avd_power_on(&D, &R); avd_identity(&D, &R); avd_init(&D, &R);
    before = f.sram_wr;
    CHECK(avd_fw_load(&D, blob, AVD_FW_SIZE - 4, &R) == AVD_ST_FW);
    blob[4] = 0x77;
    CHECK(avd_fw_load(&D, blob, AVD_FW_SIZE, &R) == AVD_ST_FW);
    blob[4] = 0x75; blob[3] = 0x11;
    CHECK(avd_fw_load(&D, blob, AVD_FW_SIZE, &R) == AVD_ST_FW);
    CHECK(f.sram_wr == before && D.state == AVD_S_INIT);
    free(blob); fake_free(&f);
}

static void test_m3_no_boot(void)
{
    struct fake f; u8 *blob = make_blob(); printf("M3 never ready: halted, power restored\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f); f.no_boot = 1;
    CHECK(run_all(&f, blob) == AVD_ST_TIMEOUT);
    CHECK(R.step == 12 && (R.flags & AVD_FL_RESTORED) != 0);
    CHECK(f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && f.fab == 0x44);
    CHECK(f.n_avd_while_off == 0 && D.state == AVD_S_NEW && f.delays_us <= 3000000ull + 6000000ull + 1000000ull);
    free(blob); fake_free(&f);
}

static void test_no_reply(void)
{
    struct fake f; u8 *blob = make_blob(); printf("no reply to the start command: halted, power restored\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f); f.no_reply = 1;
    { u32 s_ = run_all(&f, blob); if (s_ != AVD_ST_TIMEOUT || R.step != 15) printf("  status %u step %u msg %s\n", s_, R.step, R.msg); CHECK(s_ == AVD_ST_TIMEOUT && R.step == 15); }
    CHECK(f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && D.state == AVD_S_NEW);
    free(blob); fake_free(&f);
    fake_init(&f, 0x44, PS_OFF); dev_for(&f); f.bad_reply = 1; blob = make_blob();
    CHECK(run_all(&f, blob) == AVD_ST_REPLY);
    CHECK(f.mcpu_ctl_last == 0xe && f.ps == PS_OFF);
    free(blob); fake_free(&f);
}

static void test_power_lost_midway(void)
{
    struct fake f; u8 *blob = make_blob(); printf("power lost between steps: refused with no AVD access\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    avd_power_read(&D, &R); avd_power_on(&D, &R); avd_identity(&D, &R);
    f.ps = PS_OFF; /* somebody switched it off */
    f.n_avd_access = 0;
    CHECK(avd_init(&D, &R) == AVD_ST_POWER);
    CHECK(f.n_avd_access == 0 && f.n_avd_while_off == 0);
    free(blob); fake_free(&f);
}

static void test_tunables_generated(void)
{
    printf("tunables table\n");
    CHECK(avd_tunables_count == 406);
    CHECK(avd_tunables[0].off == 0 && avd_tunables[0].verify == 0);
    CHECK(avd_tunables[14].off == 0x1100008 && avd_tunables[14].verify == 1);
    CHECK(avd_tunables[405].off == 0x401c && avd_tunables[405].verify == 0);
}


/* ================= A3 ================= */

static const char *g_data;
static unsigned char *g_fp, *g_bs, *g_expect_fp;
static u32 g_fpn, g_bsn, g_expn;
static struct avd_job_file g_job;

static unsigned char *slurp(const char *name, u32 *n)
{
    char path[512];
    FILE *fh;
    unsigned char *b;
    long len;
    snprintf(path, sizeof(path), "%s/%s", g_data, name);
    fh = fopen(path, "rb");
    if (!fh) { printf("  cannot open %s\n", path); exit(2); }
    fseek(fh, 0, SEEK_END); len = ftell(fh); fseek(fh, 0, SEEK_SET);
    b = calloc(1, (size_t)len + 1);
    if (fread(b, 1, (size_t)len, fh) != (size_t)len) exit(2);
    fclose(fh);
    *n = (u32)len;
    return b;
}

static void load_job(void)
{
    char err[160] = "";
    u32 n;
    unsigned char *tsv = slurp("patches.tsv", &n);
    g_fp = slurp("fp.bin", &g_fpn);
    g_bs = slurp("bitstream.bin", &g_bsn);
    g_expect_fp = slurp("expect_fp.bin", &g_expn);
    if (avd_job_parse((const char *)tsv, &g_job, err, sizeof(err)) != 0) { printf("  job parse: %s\n", err); exit(2); }
    free(tsv);
    g_slice_off = 11; /* a3_prep.py: 4 + header bytes, see dims in patches.tsv */
    g_bs_expect = g_bs[g_slice_off];
}

static u64 ids_dva(u32 id) { return 0x10000100000ull + (u64)id * 0x1000000ull; }

static u64 *dtbl_alloc_n; /* unused */

struct dtest { u64 next_pa; unsigned live, allocs, fail_at; u8 *mem[64]; u64 pa[64]; };
static u64 *dt_alloc(void *c, u64 *pa)
{
    struct dtest *t = c;
    u64 *p;
    t->allocs++;
    if (t->fail_at && t->allocs == t->fail_at) return NULL;
    p = aligned_alloc(0x4000, 0x4000);
    memset(p, 0, 0x4000);
    t->mem[t->live] = (u8 *)p; t->pa[t->live] = t->next_pa; *pa = t->next_pa; t->next_pa += 0x4000; t->live++;
    return p;
}
static void dt_release(void *c, u64 *va)
{
    struct dtest *t = c;
    unsigned i;
    for (i = 0; i < t->live; i++) if (t->mem[i] == (u8 *)va) { t->mem[i] = t->mem[--t->live]; t->pa[i] = t->pa[t->live]; free(va); return; }
    CHECK(!"dart table freed twice or unknown");
}

static void test_dart_tables(void)
{
    struct dtest t = {0x100000000ull, 0, 0, 0, {0}, {0}};
    struct avd_dart_pt pt;
    u64 pa, tw;
    printf("DART page tables: encodings, 3-level walk, refusals, release\n");
    CHECK(avd_dart_pte_leaf(0x10234c000ull) == ((0xfffull << 40) | (0x10234c000ull >> 14 << 10) | 1));
    CHECK(avd_dart_pte_leaf(0x3ffffffc000ull) == ((0xfffull << 40) | (0xfffffffull << 10) | 1));
    CHECK(avd_dart_pte_table(0x100008000ull) == ((0x100008000ull >> 14 << 10) | 1));
    CHECK(avd_dart_ttbr(0x100004000ull) == 0x100005u && avd_dart_ttbr(0x3ffffffc000ull) == 0x3ffffffdu);
    CHECK(avd_dart_iova_limit(3) == 1ull << 47 && avd_dart_iova_limit(2) == 1ull << 36);
    CHECK(avd_dart_init(&pt, 4, dt_alloc, dt_release, &t) == -1 && t.live == 0);
    CHECK(avd_dart_init(&pt, 3, dt_alloc, dt_release, &t) == 0 && pt.ntbl == 1 && avd_dart_root_pa(&pt) == 0x100000000ull);
    /* two buffers in the 1 TiB window, one crossing a 32 MiB L2 boundary */
    CHECK(avd_dart_map(&pt, 0x10000100000ull, 0x200000000ull, 0x8000) == 0);
    CHECK(pt.ntbl == 3); /* root + L1 + L2 */
    CHECK(avd_dart_map(&pt, 0x10001ffc000ull, 0x200100000ull, 0x8000) == 0);
    CHECK(pt.ntbl == 4); /* the second page lands in the next L2 */
    CHECK(avd_dart_translate(&pt, 0x10000100000ull, &tw) == 0 && tw == 0x200000000ull);
    CHECK(avd_dart_translate(&pt, 0x10000103fffull, &tw) == 0 && tw == 0x200003fffull);
    CHECK(avd_dart_translate(&pt, 0x10000104000ull, &tw) == 0 && tw == 0x200004000ull);
    CHECK(avd_dart_translate(&pt, 0x10000108000ull, &tw) != 0);           /* one past the end */
    CHECK(avd_dart_translate(&pt, 0x100000ffffull, &tw) != 0);            /* below */
    CHECK(avd_dart_translate(&pt, 0x10002000000ull, &tw) == 0 && tw == 0x200104000ull);
    CHECK(avd_dart_translate(&pt, 0x1000200c000ull, &tw) != 0);
    CHECK(avd_dart_translate(&pt, 1ull << 47, &tw) != 0);
    CHECK(avd_dart_map(&pt, 0x10000104000ull, 0x300000000ull, 0x4000) == -1);    /* overlap */
    CHECK(avd_dart_map(&pt, 0x10000300000ull, 0x300000000ull, 0x4000) == 0);
    CHECK(avd_dart_map(&pt, 0x10000300001ull, 0x300000000ull, 0x4000) == -1);    /* misaligned dva */
    CHECK(avd_dart_map(&pt, 0x10000304000ull, 0x300000100ull, 0x4000) == -1);    /* misaligned pa */
    CHECK(avd_dart_map(&pt, 0x10000304000ull, 0x300000000ull, 0x100) == -1);     /* size */
    CHECK(avd_dart_map(&pt, 0x10000304000ull, 1ull << 42, 0x4000) == -1);        /* PA >= 2^42 */
    CHECK(avd_dart_map(&pt, (1ull << 47) - 0x4000, 0x300000000ull, 0x8000) == -1); /* beyond the 47-bit space */
    pa = 0; (void)pa;
    avd_dart_release(&pt);
    CHECK(t.live == 0);
    /* 2 levels: root index = bits 35:25 */
    CHECK(avd_dart_init(&pt, 2, dt_alloc, dt_release, &t) == 0);
    CHECK(avd_dart_map(&pt, 0x10000000ull, 0x200000000ull, 0x10000) == 0 && pt.ntbl == 2);
    CHECK(avd_dart_translate(&pt, 0x1000c000ull, &tw) == 0 && tw == 0x20000c000ull);
    CHECK(avd_dart_map(&pt, 1ull << 36, 0x200000000ull, 0x4000) == -1);
    avd_dart_release(&pt);
    CHECK(t.live == 0);
    /* table pool: the allocator fails on the 3rd table */
    t.allocs = 0; t.fail_at = 3;
    CHECK(avd_dart_init(&pt, 3, dt_alloc, dt_release, &t) == 0);
    CHECK(avd_dart_map(&pt, 0x10000100000ull, 0x200000000ull, 0x4000) == -1);
    avd_dart_release(&pt);
    CHECK(t.live == 0);
    /* the pool cap: 16 tables */
    t.fail_at = 0;
    CHECK(avd_dart_init(&pt, 3, dt_alloc, dt_release, &t) == 0);
    { u32 i; int rc = 0;
      for (i = 0; i < 40 && !rc; i++) rc = avd_dart_map(&pt, 0x10000000000ull + ((u64)i << 25), 0x200000000ull + ((u64)i << 14), 0x4000);
      CHECK(rc == -1 && pt.ntbl == AVD_DART_MAX_TABLES); }
    avd_dart_release(&pt);
    CHECK(t.live == 0);
    CHECK(avd_dart_tunables_count == 22 && avd_dart_tunables[0].off == 0x20c && avd_dart_tunables[21].off == 0x83c);
    (void)dtbl_alloc_n;
}

static void test_patch_and_cmd(void)
{
    u8 *fp = malloc(g_fpn);
    u32 i, bad = 0;
    FILE *fh;
    char path[512], line[1024];
    printf("patch application, PIO headers and the M3 command against the Python vectors\n");
    memcpy(fp, g_fp, g_fpn);
    for (i = 0; i < g_job.npatch; i++)
        if (avd_apply_patch(fp, g_fpn, &g_job.patches[i], ids_dva(g_job.patches[i].buf)) != 0) bad++;
    CHECK(bad == 0 && g_job.npatch == 64);
    CHECK(g_fpn == g_expn && memcmp(fp, g_expect_fp, g_fpn) == 0);
    /* the fp from the prep script already holds the slot-0 PIO headers: the C version reproduces them, and fills slot 1 differently */
    memcpy(fp, g_fp, g_fpn);
    avd_fix_pio(fp, 0);
    CHECK(memcmp(fp, g_fp, g_fpn) == 0);
    avd_fix_pio(fp, 1);
    CHECK(memcmp(fp, g_fp, g_fpn) != 0 && fp[0] == (u8)((0x188c + 0x270fc) | 1) && fp[2] == 0x4e);
    /* refusals */
    { struct avd_patch p = g_job.patches[0]; u8 t4[16] = {0};
      p.fp_off = 14; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1);          /* 4-byte field crosses the end */
      p = g_job.patches[0]; p.fp_off = 2; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1); /* misaligned */
      p = g_job.patches[0]; p.size = 3; p.fp_off = 0; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1);
      p = g_job.patches[0]; p.fp_off = 0; p.mask = 0; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1);
      p = g_job.patches[0]; p.fp_off = 0; p.bitfield = 0; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1);
      p = g_job.patches[0]; p.fp_off = 0; p.shift = 64; CHECK(avd_apply_patch(t4, 16, &p, 0x1000) == -1);
      /* a hand-made 42-bit split: lo = dva[31:8], hi = dva[41:32] */
      { struct avd_patch lo = {0, 0, 0, 0xffffffffull, 8, 0xffffff00u, 4, 0}, hi = {4, 0, 0, 0x3ffffffffffull, 32, 0x3ffu, 4, 0};
        u8 w[8]; u32 a, b;
        memset(w, 0xaa, sizeof(w));
        CHECK(avd_apply_patch(w, 8, &lo, 0x3a512345600ull) == 0 && avd_apply_patch(w, 8, &hi, 0x3a512345600ull) == 0);
        memcpy(&a, w, 4); memcpy(&b, w + 4, 4);
        CHECK(a == (0x12345600u | 0xaau) && b == ((0xaaaaaaaau & ~0x3ffu) | 0x3a5u));  /* low byte keeps the 0xaa that lies outside the bit field */
      }
      /* 2-byte field with bitfield 0xffffffff keeps all 16 bits */
      { struct avd_patch p2 = {0, 0, 0x10, 0x3ffffffffffull, 32, 0xffffffffu, 2, 0}; u8 w[4] = {0xff, 0xff, 0, 0};
        CHECK(avd_apply_patch(w, 4, &p2, 0x3a500000000ull) == 0 && w[0] == 0xa5 && w[1] == 0x03 && w[2] == 0); }
    }
    snprintf(path, sizeof(path), "%s/expect_cmd.txt", g_data);
    fh = fopen(path, "r");
    CHECK(fh != NULL);
    if (fh) {
        int n = 0;
        while (fgets(line, sizeof(line), fh)) {
            char *tok[40], *p = line;
            int nt = 0;
            u32 w[24];
            unsigned long long dva, seq;
            while (*p && nt < 40) { while (*p == ' ' || *p == '\n') *p++ = 0; if (!*p) break; tok[nt++] = p; while (*p && *p != ' ' && *p != '\n') p++; }
            CHECK(nt == 27);
            dva = strtoull(tok[1], NULL, 0); seq = strtoull(tok[2], NULL, 0);
            avd_build_decode_cmd(w, g_fp, dva, (u32)seq, 0);
            for (i = 0; i < 24; i++) if (w[i] != (u32)strtoull(tok[3 + i], NULL, 0)) { printf("  case %s word %u: %#x != %s\n", tok[0], i, w[i], tok[3 + i]); bad++; }
            n++;
        }
        fclose(fh);
        CHECK(n == 4 && bad == 0);
    }
    free(fp);
}

static void test_validate_and_job(void)
{
    u32 len = 0, i;
    void *blob;
    struct avd_dec_job job;
    struct avd_job_file j2;
    char err[160];
    printf("input validation and job parsing\n");
    blob = avd_job_blob(&g_job, g_fp, g_fpn, g_bs, g_bsn, 0, 0, 0, &len);
    CHECK(blob && avd_dec_split(blob, len, &job) == 0);
    CHECK(avd_dec_validate(job.in, job.patches, job.fp) == NULL);
    CHECK(avd_dec_split(blob, len - 1, &job) != 0);                           /* truncated */
    CHECK(avd_dec_split(blob, 16, &job) != 0);
    { struct avd_dec_in *in = blob; in->magic ^= 1; CHECK(avd_dec_split(blob, len, &job) != 0); in->magic ^= 1; }
    avd_dec_split(blob, len, &job);
    { struct avd_dec_in in = *job.in; in.flags = 0x10; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.flags = AVD_DEC_F_LEVELS2 | AVD_DEC_F_LEVELS3; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.out_size = in.buf_size[AVD_BUF_OUT] + 1; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.fp_size = AVD_FP_MAX + 4; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.bs_size = 0; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.dva_base = 0x1234; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.buf_size[AVD_BUF_FIFO0] = AVD_BUF_MAX + 1; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL);
      in = *job.in; in.buf_size[AVD_BUF_COLOC] = 0; CHECK(avd_dec_validate(&in, job.patches, job.fp) != NULL); }   /* a patch names an unallocated buffer */
    { u8 *fp = malloc(g_fpn); struct avd_dec_in in = *job.in;
      memcpy(fp, g_fp, g_fpn); fp[4] = 0; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);   /* codec word */
      memcpy(fp, g_fp, g_fpn); fp[0x1c] = 0; fp[0x1d] = 0; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);
      memcpy(fp, g_fp, g_fpn); fp[0x1e] = 1; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);
      memcpy(fp, g_fp, g_fpn); fp[0x20] ^= 8; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);
      memcpy(fp, g_fp, g_fpn); fp[0x1a] = 0xff; fp[0x1b] = 0x03; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);   /* 1023 slices */
      /* A3 001: work unit +0x20/+0x24 held the NAL length (3030 = MB (5, 275) of 11x9) instead of first_mb_in_slice */
      memcpy(fp, g_fp, g_fpn); CHECK(ld32t(fp + 0xd2a08 + 0x24) == 0 && ld32t(fp + 0xd2a08 + 0x20) == 0);
      st32t(fp + 0xd2a08 + 0x20, 3030); st32t(fp + 0xd2a08 + 0x24, 3030); CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);
      memcpy(fp, g_fp, g_fpn); st32t(fp + 0xd2a08 + 0x20, 98); st32t(fp + 0xd2a08 + 0x24, 98); CHECK(avd_dec_validate(&in, job.patches, fp) == NULL);   /* last MB is legal */
      memcpy(fp, g_fp, g_fpn); st32t(fp + 0xd2a08 + 0x24, 5); CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);   /* +0x20 != +0x24 */
      memcpy(fp, g_fp, g_fpn); fp[0xd2a08 + 8] = 1; CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);   /* slice record 1 of 1 */
      memcpy(fp, g_fp, g_fpn); st32t(fp + 0xd2a08 + 0x1c, g_bsn + 1); CHECK(avd_dec_validate(&in, job.patches, fp) != NULL);
      free(fp); }
    { struct avd_patch *ps = malloc(g_job.npatch * sizeof(*ps));
      for (i = 0; i < 6; i++) {
          memcpy(ps, g_job.patches, g_job.npatch * sizeof(*ps));
          switch (i) {
          case 0: ps[3].addend = 1ull << 40; break;
          case 1: ps[3].fp_off = g_fpn; break;
          case 2: ps[3].size = 8; break;
          case 3: ps[3].buf = AVD_BUF_COUNT; break;
          case 4: ps[3].buf = AVD_BUF_FP; break;
          default: ps[3].pad = 1; break;
          }
          CHECK(avd_dec_validate(job.in, ps, job.fp) != NULL);
      }
      free(ps); }
    CHECK(avd_job_parse("#avd-a3-job 1\nfp_off buffer addend mask shift bitfield size\n0x4 work0 out_chroma_off 0xffffffff 8 0xffffff00 4\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("0x4 nosuchbuf 0 0xffffffff 8 0xffffff00 4\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("#avd-a3-job 2\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("#frob 1\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("0x4 work0 0 0xffffffff 8 0xffffff00\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("#buf bitstream 100\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("#buf vp_fifo15 100\n", &j2, err, sizeof(err)) == -1);
    CHECK(avd_job_parse("#buf vp_fifo14 100\n0x4 vp_fifo14 0x10 0xffffffff 8 0xffffff00 4\n", &j2, err, sizeof(err)) == 0 && j2.npatch == 1 && j2.buf_size[AVD_BUF_FIFO0 + 14] == 100 &&
          j2.patches[0].buf == AVD_BUF_FIFO0 + 14 && j2.patches[0].addend == 0x10);
    CHECK(g_job.w == 176 && g_job.h == 144 && g_job.stride_y == 192 && g_job.out_bytes == 41472 && (strlen(g_job.md5) == 32 || strlen(g_job.md5) == 0));
    free(blob);
}

static u32 run_decode(struct fake *f, u32 flags, struct avd_dec_out **outp, u8 **nv)
{
    u32 len = 0, s;
    void *blob = avd_job_blob(&g_job, g_fp, g_fpn, g_bs, g_bsn, flags, 0, 100, &len);
    struct avd_dec_job job;
    struct avd_dec_out *out = malloc(sizeof(*out));
    u8 *nv12 = malloc(g_job.out_bytes);
    (void)f;
    CHECK(blob && avd_dec_split(blob, len, &job) == 0);
    s = avd_decode(&D, &job, out, nv12);
    free(blob);
    *outp = out; *nv = nv12;
    return s;
}

static int nv12_pattern_ok(const u8 *nv)
{
    u32 x, y, bad = 0;
    for (y = 0; y < 144; y++) for (x = 0; x < 176; x++) if (nv[y * 192 + x] != PAT_Y(x, y)) bad++;
    for (y = 0; y < 72; y++) for (x = 0; x < 176; x++) if (nv[192 * 144 + y * 192 + x] != PAT_C(x, y)) bad++;
    return bad == 0;
}

static void a2_gate(struct fake *f)
{
    u8 *blob = make_blob();
    fake_init(f, 0x44, PS_OFF); dev_for(f);
    CHECK(run_all(f, blob) == AVD_ST_OK);
    free(blob);
}

static void test_decode_happy(void)
{
    struct fake f; struct avd_dec_out *out; u8 *nv; u32 s, i;
    printf("decode: A2 gate, then one frame through the DART (2 levels, the default), a second frame, restore\n");
    a2_gate(&f);
    s = run_decode(&f, 0, &out, &nv);
    if (s != AVD_ST_OK) printf("  status %u step %u msg %s\n", s, out->res.step, out->res.msg);
    CHECK(s == AVD_ST_OK && D.state == AVD_S_STARTED);
    CHECK(f.n_dec == 1 && f.dart_fault == 0 && f.slice_ok && f.out_written);
    CHECK(f.enable_early == 0 && f.enable_ttbr_ok == 3);                      /* streams enabled only after TTBR + TCR were written */
    CHECK(nv12_pattern_ok(nv) && out->nv12_bytes == 41472);
    CHECK(out->reply_valid && (out->reply[0] & 0x1f) == 4 && out->dart_levels == 2 && out->tables == 2 && f.levels == 2 && f.first_mb == 0);
    CHECK(f.last_doorbell == 0x1096cf8 + 0x60 && (f.last_cmd[0] & 0x1f) == 1 && ((f.last_cmd[0] >> 10) & 0xf) == 1);
    CHECK(memcmp(out->cmd, f.last_cmd, sizeof(out->cmd)) == 0);
    CHECK(f.live == 0 && f.nmem == 0);                                         /* everything freed */
    CHECK(f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u && f.avd[0x1021404 / 4] == 0x336f7bf4u && f.avd[0x1021008 / 4] == 1u);
    CHECK(f.dsb_n >= 3);
    CHECK(f.n_diag == 0);                                                        /* no read of the optional DART error registers on a clean run */
    for (i = 0; i < AVD_BUF_COUNT; i++) CHECK(out->dva[i] >= 0x10100000ull && out->dva[i] < (1ull << 36) && !(out->dva[i] & 0x3fff));
    CHECK(out->dva[AVD_BUF_FP] < out->dva[AVD_BUF_BITSTREAM]);
    /* guard gap: neighbouring buffers do not touch */
    CHECK(out->dva[AVD_BUF_BITSTREAM] > out->dva[AVD_BUF_FP] + 0x113148);
    CHECK(f.fp_seen[4] == 1 && f.fp_seen[0] == 0xfd && f.fp_seen[1] == 0x70);   /* slot-0 PIO header 0x044f70fd as the M3 saw it */
    free(out); free(nv);
    /* second frame: next ring slot, next M3 slot, PIO headers follow the slot */
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_OK && f.n_dec == 2 && f.last_doorbell == 0x1096cf8 + 0x60 * 2);
    CHECK(((f.last_cmd[1] >> 16) & 0x3f) == 1 && f.last_cmd[7] == 0x188c + 0x1097120);
    CHECK(f.fp_seen[0] == (u8)((0x188c + 0x270fc) | 0x1) && nv12_pattern_ok(nv));
    free(out); free(nv);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK && f.ps == PS_OFF && f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

static int log_has(const struct avd_result *r, u32 id, u32 val)
{
    u32 i;
    for (i = 0; i < r->nlog; i++)
        if (r->log[i].kind == AVD_LK_INFO && (u32)r->log[i].pa == id && r->log[i].val == val) return 1;
    return 0;
}

static void test_decode_levels(void)
{
    struct fake f; struct avd_dec_out *out; u8 *nv; u32 s, i;
    printf("decode: explicit 2 levels (TCR 1), 3 levels (TCR 1 | bit 3, DVAs at 1 TiB)\n");
    a2_gate(&f);
    s = run_decode(&f, AVD_DEC_F_LEVELS2, &out, &nv);
    CHECK(s == AVD_ST_OK && nv12_pattern_ok(nv) && out->dart_levels == 2 && f.levels == 2 && log_has(&out->res, AVD_INFO_DART_TCR, 1));
    CHECK(out->dva[AVD_BUF_FP] < 0x100000000ull && out->dva[AVD_BUF_FP] >= 0x10100000ull);
    free(out); free(nv);
    s = run_decode(&f, AVD_DEC_F_LEVELS3, &out, &nv);
    CHECK(s == AVD_ST_OK && nv12_pattern_ok(nv) && out->dart_levels == 3 && f.levels == 3 && out->tables == 3 && log_has(&out->res, AVD_INFO_DART_TCR, 9));
    for (i = 0; i < AVD_BUF_COUNT; i++) CHECK(out->dva[i] >= 0x10000100000ull && out->dva[i] < 0x10010000000ull);
    CHECK(f.live == 0 && f.avd[0x1021000 / 4] == 1u);   /* TCR put back */
    free(out); free(nv); fake_free(&f);
}

/* the A3 001 class: a DVA field the M3 reads that is not inside any buffer is refused at step 4, before the DART or the M3 is touched */
static void test_decode_fp_dva_check(void)
{
    struct fake f; u32 len = 0, s, before, k;
    void *blob; struct avd_dec_job job; struct avd_dec_out *o = malloc(sizeof(*o));
    printf("decode: post-patch DVA walk refuses wild fp fields (no hardware access)\n");
    a2_gate(&f);
    for (k = 0; k < 4; k++) {
        u8 *fp;
        blob = avd_job_blob(&g_job, g_fp, g_fpn, g_bs, g_bsn, 0, 0, 100, &len);
        avd_dec_split(blob, len, &job);
        fp = (u8 *)(void *)job.fp;
        switch (k) {
        case 0: st32t(fp + 0x2e8, 0x3f9); break;                        /* ref 0 plane 0: high part without a low word */
        case 1: st32t(fp + 0x158, 0xebd45f00u); break;                  /* ref 0 plane 0: low word outside every buffer */
        case 2: st32t(fp + 0x918 + 0x3a8, g_bsn + 0x20000u); st32t(fp + 0xd2a08 + 0x1c, g_bsn + 0x20000u); break; /* slice window past the bitstream */
        default: break;                                                 /* work unit and slice record disagree: the +0x18 patch gets another addend */
        }
        if (k == 3) { u32 i; for (i = 0; i < job.in->npatch; i++) if (job.patches[i].fp_off == 0xd2a20) ((struct avd_patch *)(void *)job.patches)[i].addend += 1; }
        before = f.n_avd_access;
        s = avd_decode(&D, &job, o, NULL);
        if (k == 2) CHECK(s == AVD_ST_INPUT && o->res.step == 1);      /* caught already by the pure input check (+0x1c > bitstream) */
        else CHECK(s == AVD_ST_INPUT && o->res.step == 4 && f.n_dec == 0);
        CHECK(f.n_avd_access == before && f.live == 0 && D.state == AVD_S_STARTED);
        free(blob);
    }
    free(o); fake_free(&f);
}

static void test_decode_failures(void)
{
    struct fake f; struct avd_dec_out *out; u8 *nv; u32 s, before;
    printf("decode failures: order, input, allocation, locked DART, no reply, failed ack\n");
    /* before the A2 gate */
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    avd_power_read(&D, &R); avd_power_on(&D, &R); avd_identity(&D, &R);
    before = f.n_avd_access;
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_ORDER && f.n_avd_access == before && f.nalloc == 0);
    free(out); free(nv); fake_free(&f);
    /* bad input after the gate: no hardware access, no memory kept */
    a2_gate(&f); before = f.n_avd_access;
    { u32 len = 0; void *blob; struct avd_dec_job job; struct avd_dec_out *o = malloc(sizeof(*o));
      blob = avd_job_blob(&g_job, g_fp, g_fpn, g_bs, g_bsn, 0, 0, 100, &len);
      avd_dec_split(blob, len, &job);
      ((struct avd_patch *)(void *)job.patches)[5].addend = 1ull << 33;
      s = avd_decode(&D, &job, o, NULL);
      CHECK(s == AVD_ST_INPUT && f.n_avd_access == before && f.nalloc == 0 && o->res.step == 1);
      free(blob); free(o); }
    /* allocation failure on the 7th block */
    f.alloc_fail_at = 7;
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_ALLOC && f.live == 0 && f.n_avd_access == before && D.state == AVD_S_STARTED);
    free(out); free(nv);
    /* table allocation failure: after the 30 buffers, the root table is block 31 */
    f.nalloc = 0; f.alloc_fail_at = 31;
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_DART && f.live == 0 && f.n_avd_access == before);
    free(out); free(nv); f.alloc_fail_at = 0;
    /* locked DART: nothing written to it */
    f.avd[0x1020200 / 4] = 1;
    { u32 ttbr0 = f.avd[0x1021400 / 4]; s = run_decode(&f, 0, &out, &nv);
      CHECK(s == AVD_ST_DART && out->res.step == 5 && f.live == 0 && f.avd[0x1021400 / 4] == ttbr0 && f.n_dec == 0 && D.state == AVD_S_STARTED); }
    free(out); free(nv);
    f.avd[0x1020200 / 4] = 0;
    /* failed ack: soft failure, state stays STARTED, DART restored, memory freed, output still returned for diagnosis */
    f.dec_mode = 2;
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_REPLY && D.state == AVD_S_STARTED && f.live == 0 && f.avd[0x1020c00 / 4] == 0 && out->reply[6] == 0x1234 && out->nv12_bytes == 41472);
    free(out); free(nv);
    /* ack 1 passes with a warning */
    f.dec_mode = 3;
    s = run_decode(&f, 0, &out, &nv);
    CHECK(s == AVD_ST_OK && (out->res.flags & AVD_FL_WARN) && f.live == 0);
    free(out); free(nv);
    /* no reply: hard failure, M3 halted, power words restored, DART restored, memory freed after that */
    f.dec_mode = 1;
    s = run_decode(&f, AVD_DEC_F_DART_DIAG, &out, &nv);
    CHECK(s == AVD_ST_TIMEOUT && out->res.step == 7 && (out->res.flags & AVD_FL_RESTORED) && D.state == AVD_S_NEW);
    CHECK(f.n_diag > 0);
    CHECK(f.live == 0 && f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u && D.violations == 0);
    free(out); free(nv);
    CHECK(f.delays_us < 20000000ull);
    fake_free(&f);
}

/* ---- A4a: sequence decode ---- */
static const char *g_seqdir;
static struct avd_seq_file g_seq;
static struct avd_seq_frame_data g_sfd[AVD_SEQ_FRAMES_MAX];

static void load_seq(void)
{
    char err[200] = "", p[600];
    u32 n, i;
    unsigned char *t;
    snprintf(p, sizeof(p), "%s/seq.txt", g_seqdir);
    t = avd_job_slurp(p, &n);
    if (!t || avd_seq_parse((const char *)t, &g_seq, err, sizeof(err)) != 0) { printf("  seq parse %s: %s\n", p, err); exit(2); }
    free(t);
    for (i = 0; i < g_seq.nframes; i++)
        if (avd_seq_load_frame(g_seqdir, &g_seq.fr[i], &g_sfd[i], err, sizeof(err)) != 0) { printf("  frame %u: %s\n", i, err); exit(2); }
}

static void *seq_blob(u32 n, u32 flags, u32 *len) { return avd_seq_blob(&g_seq, g_sfd, n, flags, 0, 100, len); }

static u32 run_seq(void *blob, u32 len, struct avd_seq_out **outp, u8 **frames)
{
    struct avd_seq_job job;
    struct avd_seq_out *out = calloc(1, sizeof(*out));
    const struct avd_seq_in *in = blob;
    u8 *fr = calloc(1, (size_t)in->nframes * (in->out_size + in->ref_dump) + 1);
    u32 s;
    CHECK(avd_seq_split(blob, len, &job) == 0);
    s = avd_decode_seq(&D, &job, out, fr);
    *outp = out; *frames = fr;
    return s;
}

/* the tag the fake wrote into slot s last before frame k (decode numbers start at base + 1) */
static u32 expect_tag(u32 k, u32 s, u32 base)
{
    u32 j = k;
    while (j-- > 0)
        if (g_seq.fr[j].cur_slot == s) return 0x52000000u | (base + j + 1);
    return 0;
}

static void test_seq_parse(void)
{
    u32 i, len = 0;
    const struct avd_seq_in *in;
    const struct avd_seq_frame *fr;
    void *blob;
    printf("seq: job parse (5 pictures I P B P B of CABA3_SVA_B), sections, blob layout\n");
    CHECK(g_seq.nframes == 5 && g_seq.nslots == 6 && g_seq.w == 176 && g_seq.h == 144 && g_seq.out_bytes == 41472 && g_seq.ref_dump == 46080);
    CHECK(!strcmp(g_seq.fr[0].types, "I") && !strcmp(g_seq.fr[1].types, "P") && !strcmp(g_seq.fr[2].types, "B"));
    CHECK(g_seq.fr[0].nref == 0 && g_seq.fr[1].nref == 1 && g_seq.fr[2].nref == 2 && g_seq.fr[4].nref == 3 && g_seq.fr[3].cur_slot == 2);
    CHECK(g_seq.buf_size[AVD_SLOT_BUF(5, AVD_SLOT_HDR_CHROMA)] && !g_seq.buf_size[AVD_SLOT_BUF(6, AVD_SLOT_REF)] && g_seq.buf_size[AVD_BUF_REF]);
    CHECK(avd_job_buf_id("ref_pic0") == AVD_BUF_REF && avd_job_buf_id("hdr_chroma1") == 33 && avd_job_buf_id("colocated_mv16") == 91 && avd_job_buf_id("ref_pic17") < 0);
    for (i = 0; i < 5; i++) CHECK(g_sfd[i].head == AVD_DEC_ALIGN8(0x918 + 0x3bc) && g_sfd[i].wu == 0x2c);
    blob = seq_blob(5, 0, &len);
    in = blob;
    fr = (const struct avd_seq_frame *)(const void *)((const u8 *)blob + AVD_DEC_ALIGN8(sizeof(*in)));
    CHECK(in->magic == AVD_SEQ_MAGIC && in->nframes == 5 && in->ref_dump == 0 && in->bs_max == 1744);
    for (i = 0; i < 5; i++) CHECK(!memcmp((const u8 *)blob + fr[i].head_off, g_sfd[i].fp, fr[i].head_size) && fr[i].bs_size == g_sfd[i].bsn && !(fr[i].bs_off & 7));
    { struct avd_seq_job j; CHECK(avd_seq_split(blob, len, &j) == 0 && avd_seq_validate(&j) == 0); CHECK(avd_seq_split(blob, 100, &j) != 0); }
    free(blob);
    /* a non-zero byte outside both sections is refused by the tool */
    { char err[100]; u32 h, w; g_sfd[0].fp[0x5000] = 1; CHECK(avd_seq_sections(g_sfd[0].fp, g_sfd[0].fpn, &h, &w, err, sizeof(err)) != 0); g_sfd[0].fp[0x5000] = 0; }
}

static void test_seq_validate(void)
{
    struct fake f; u32 len = 0, before; u8 *blob; struct avd_seq_job j; struct avd_seq_in *in; struct avd_seq_frame *fr;
    struct avd_seq_out *out; u8 *frames;
    printf("seq: input refusals (header, slots, sections, patches) touch no hardware and keep no memory\n");
#define MUT(stmt, want) do { blob = seq_blob(5, 0, &len); in = (struct avd_seq_in *)(void *)blob; \
        fr = (struct avd_seq_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(*in))); (void)in; (void)fr; stmt; \
        CHECK(avd_seq_split(blob, len, &j) != 0 || avd_seq_validate(&j) != 0); \
        if (want[0] && avd_seq_split(blob, len, &j) == 0 && avd_seq_validate(&j)) { CHECK(strstr(avd_seq_validate(&j), want)); \
            if (!strstr(avd_seq_validate(&j), want)) printf("  got: %s\n", avd_seq_validate(&j)); } \
        free(blob); } while (0)
    MUT(in->magic = 1, "");
    MUT(in->nframes = 65, "");
    MUT(in->nslots = 0, "nslots");
    MUT(in->flags = 0x100, "flag");
    MUT(in->buf_size[AVD_SLOT_BUF(3, AVD_SLOT_COLOC)] = 0, "four buffers");
    MUT(in->buf_size[AVD_SLOT_BUF(7, AVD_SLOT_REF)] = 0x10000, "four buffers");
    MUT(in->ref_dump = 64, "ref_dump");
    MUT((in->flags = AVD_SEQ_F_DUMP_REF, in->ref_dump = 1u << 26), "ref_dump");
    MUT(fr[1].cur_slot = 6, "slot");
    MUT(fr[2].ref_slot[1] = fr[2].cur_slot, "own slot");
    MUT(fr[1].head_off = len, "head");
    MUT(fr[1].wu_size = 0x2b, "work-unit");
    MUT(fr[3].bs_size = in->bs_max + 1, "bitstream");
    MUT(fr[0].reserved[2] = 1, "reserved");
    MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].fp_off = 0x5000, "outside the fp head");
    MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].buf = AVD_SLOT_BUF(9, AVD_SLOT_REF), "not allocated");
#undef MUT
    /* the driver refuses before any hardware access */
    a2_gate(&f); f.seq_mode = 1; before = f.n_avd_access;
    blob = seq_blob(5, 0, &len); ((struct avd_seq_in *)(void *)blob)->nslots = 18;
    CHECK(run_seq(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 1 && f.n_avd_access == before && f.nalloc == 0);
    free(blob); free(out); free(frames);
    /* the pre-pass refuses a frame whose fp reference planes name the wrong slot (assembled + patched in memory, before the DART is touched) */
    blob = seq_blob(5, 0, &len);
    fr = (struct avd_seq_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(struct avd_seq_in)));
    fr[3].ref_slot[0] = 4;  /* the fp of frame 3 points at slot 0 for reference 0 */
    { struct avd_seq_job jj; CHECK(avd_seq_split(blob, len, &jj) == 0 && avd_seq_validate(&jj) == 0); }
    CHECK(run_seq(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 4 && out->failed_frame == 3 && strstr(out->res.msg, "slot"));
    CHECK(f.live == 0 && f.n_dec == 0 && f.avd[0x1020c00 / 4] == 0 && D.state == AVD_S_STARTED);
    free(blob); free(out); free(frames);
    fake_free(&f);
}

static void test_seq_ref_check(void)
{
    u64 dva[AVD_SEQ_BUF_COUNT];
    u8 *fp = calloc(1, AVD_FP_MAX), rs[16] = {0, 1};
    u32 i, id;
    struct avd_patch p;
    const struct avd_patch *pl = g_sfd[4].pj.patches;
    printf("seq: avd_fp_ref_check (current slot buffers, reference planes per slot, counts, list words, co-located store)\n");
    memset(dva, 0, sizeof(dva));
    for (i = 0; i < AVD_SEQ_BUF_COUNT; i++)
        if (g_seq.buf_size[i] || i <= 1) dva[i] = 0x10100000ull + (u64)i * 0x100000ull;
    memcpy(fp, g_sfd[4].fp, g_sfd[4].fpn);
    for (i = 0; i < g_sfd[4].pj.npatch; i++) CHECK(avd_apply_patch(fp, AVD_FP_MAX, &pl[i], dva[pl[i].buf]) == 0);
    rs[0] = g_seq.fr[4].ref_slot[0]; rs[1] = g_seq.fr[4].ref_slot[1]; rs[2] = g_seq.fr[4].ref_slot[2];
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) == 0);
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 2, 6) != 0);           /* count */
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 2, rs, 3, 6) != 0);           /* current slot */
    { u8 sw[16]; memcpy(sw, rs, 16); sw[0] = rs[1]; sw[1] = rs[0]; CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, sw, 3, 6) != 0); }
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 3) != 0);           /* cur_slot >= nslots */
    /* re-point reference 1's chroma plane at slot 5 */
    id = AVD_SLOT_BUF(5, AVD_SLOT_REF);
    for (i = 0; i < g_sfd[4].pj.npatch; i++) if (pl[i].fp_off == 0x218 + 4 || pl[i].fp_off == 0x3a8 + 4) { p = pl[i]; p.buf = id; avd_apply_patch(fp, AVD_FP_MAX, &p, dva[id]); }
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) && strstr(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6), "planes"));
    for (i = 0; i < g_sfd[4].pj.npatch; i++) if (pl[i].fp_off == 0x218 + 4 || pl[i].fp_off == 0x3a8 + 4) avd_apply_patch(fp, AVD_FP_MAX, &pl[i], dva[pl[i].buf]);
    CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) == 0);
    /* an entry beyond the count */
    st32t(fp + 0x158 + 4 * 5, 0x80); CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) != 0); st32t(fp + 0x158 + 4 * 5, 0);
    /* a slice list word naming reference 3 of 3 */
    { u32 w = ld32t(fp + 0x918 + 8); st32t(fp + 0x918 + 8, (w & ~0xfu) | 3); CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) != 0); st32t(fp + 0x918 + 8, w); }
    /* the B slice's co-located MV store (+0x398) must be a reference's: frame 4 loads list-1[0] = slot 2 */
    CHECK(ld32t(fp + 0x918 + 0x398) != 0 && (ld32t(fp + 0x918 + 4) & 0x40000));
    { u32 w = ld32t(fp + 0x918 + 0x398); st32t(fp + 0x918 + 0x398, (u32)(dva[AVD_SLOT_BUF(3, AVD_SLOT_COLOC)] & 0xffffff00u)); CHECK(avd_fp_ref_check(fp, dva, AVD_SEQ_BUF_COUNT, 3, rs, 3, 6) != 0); st32t(fp + 0x918 + 0x398, w); }
    free(fp);
}

static void test_seq_happy(void)
{
    struct fake f; u32 len = 0, s, k, r, x, y, bad = 0, base; u8 *blob, *frames; struct avd_seq_out *out;
    printf("seq: 5 frames I P B P B, DART once, per-slot buffers kept across frames, references read what earlier frames wrote, restore\n");
    a2_gate(&f); f.seq_mode = 1;
    blob = seq_blob(5, AVD_SEQ_F_DUMP_REF, &len);
    s = run_seq(blob, len, &out, &frames);
    if (s != AVD_ST_OK) printf("  status %u step %u frame %u msg %s\n", s, out->res.step, out->failed_frame, out->res.msg);
    CHECK(s == AVD_ST_OK && out->nframes_done == 5 && out->failed_frame == 0xffffffffu && D.state == AVD_S_STARTED);
    CHECK(f.n_dec == 5 && f.dart_fault == 0 && f.enable_ttbr_ok == 3 && f.enable_early == 0);  /* streams enabled once */
    CHECK(out->bytes_per_frame == 41472 + 46080 && out->dart_levels == 2);
    for (k = 0; k < 5; k++) {
        CHECK(out->fr[k].status == AVD_ST_OK && out->fr[k].ack == 0 && out->fr[k].reply_valid && out->fr[k].seq == k && out->fr[k].ring == k + 1);
        CHECK(f.nref_seen[k] == g_seq.fr[k].nref);
        for (r = 0; r < g_seq.fr[k].nref; r++) {
            u32 want = expect_tag(k, g_seq.fr[k].ref_slot[r], 0);
            if (f.ref_seen[k][r] != want) printf("  frame %u ref %u: saw 0x%x want 0x%x\n", k, r, f.ref_seen[k][r], want);
            CHECK(want && f.ref_seen[k][r] == want);
        }
        /* the slice-data DVA points at the first slice-data byte of this frame's bitstream */
        { u32 off = (u32)g_sfd[k].pj.patches[0].addend, i; for (i = 0; i < g_sfd[k].pj.npatch; i++) if (g_sfd[k].pj.patches[i].fp_off == 0x918 + 0x3a4) off = (u32)g_sfd[k].pj.patches[i].addend;
          CHECK(f.slice_byte[k] == g_sfd[k].bs[off]); }
        /* output surface of frame k (pattern + decode number) and its reference-store dump (tag at the luma plane) */
        for (y = 0; y < 144; y++) for (x = 0; x < 176; x++) bad += frames[k * out->bytes_per_frame + y * 192 + x] != (u8)(PAT_Y(x, y) + k + 1);
        CHECK(ld32t(frames + k * out->bytes_per_frame + 41472) == (0x52000000u | (k + 1)));
    }
    CHECK(bad == 0);
    CHECK(out->cmd0[2] == (u32)out->dva[AVD_BUF_FP] && ((out->cmd0[1] >> 16) & 0x3f) == 0 && ((f.last_cmd[1] >> 16) & 0x3f) == 4);
    CHECK(f.live == 0 && f.nmem == 0 && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u);
    for (k = 0; k < AVD_SEQ_BUF_COUNT; k++) CHECK(!out->dva[k] == !(g_seq.buf_size[k] || k <= 1));
    free(blob); free(out); free(frames);
    /* a second sequence in the same boot continues the M3 slot / ring numbering; ZERO_SLOT clears the current slot first (tags still flow) */
    base = f.n_dec;
    blob = seq_blob(3, AVD_SEQ_F_ZERO_SLOT, &len);
    s = run_seq(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && out->nframes_done == 3 && out->fr[0].seq == 5 && out->fr[0].ring == 6 && out->fr[2].ring == 0 && out->bytes_per_frame == 41472);
    for (k = 0; k < 3; k++) for (r = 0; r < g_seq.fr[k].nref; r++) CHECK(f.ref_seen[base + k][r] == expect_tag(k, g_seq.fr[k].ref_slot[r], base));
    free(blob); free(out); free(frames);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK && f.ps == PS_OFF && f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

/* B1: completion by the outbox interrupt (ops.wait_irq), and the polling fallback when the interrupt never comes */
static void test_seq_irq_mode(void)
{
    struct fake f; u32 len = 0, s, k, bad = 0; u8 *blob, *frames; struct avd_seq_out *out;
    printf("seq (B1): 5 frames completed by the outbox interrupt (wait_irq), then 5 by the polling fallback (no interrupt ever)\n");
    a2_gate(&f); f.seq_mode = 1;
    D.ops.wait_irq = f_wait_irq;
    f.irq_mode = 1;
    blob = seq_blob(5, 0, &len);
    s = run_seq(blob, len, &out, &frames);
    for (k = 0; k < out->nframes_done; k++) bad += out->fr[k].ack != 0 || !out->fr[k].reply_valid;
    CHECK(s == AVD_ST_OK && out->nframes_done == 5 && bad == 0);
    CHECK(D.irq_replies == 5 && D.poll_replies == 0 && D.irq_wakes == 5 && f.n_wait_rx_off == 0);
    free(blob); free(out); free(frames);
    f.irq_mode = 2;
    D.irq_replies = D.poll_replies = D.irq_wakes = D.irq_timeouts = 0;
    blob = seq_blob(5, 0, &len);
    s = run_seq(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && out->nframes_done == 5);
    CHECK(D.irq_replies == 0 && D.poll_replies == 5 && D.irq_wakes == 0 && D.irq_timeouts == 15 && f.n_wait_rx_off == 0);
    free(blob); free(out); free(frames);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK && f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

/* A4a ring fix: 40 consecutive M3 commands in one session (hardware failed at the 7th: sequence ran on to slot 6, only 6 exist) */
static void test_seq_40_commands(void)
{
    struct fake f; u32 len = 0, s, i, k, n = 0, bad = 0; u8 *blob, *frames; struct avd_seq_out *out;
    printf("seq: 40 consecutive commands in one session (6 M3 slots, 8-deep ring), every one decodes\n");
    a2_gate(&f); f.seq_mode = 1;
    for (i = 0; i < 8; i++) {
        blob = seq_blob(5, 0, &len);
        s = run_seq(blob, len, &out, &frames);
        if (s != AVD_ST_OK) printf("  round %u: status %u step %u frame %u msg %s\n", i, s, out->res.step, out->failed_frame, out->res.msg);
        for (k = 0; k < out->nframes_done; k++) {
            bad += !(out->fr[k].status == AVD_ST_OK && out->fr[k].ack == 0 && out->fr[k].seq == (n % 6) && out->fr[k].ring == ((n + 1) & 7));
            n++;
        }
        free(blob); free(out); free(frames);
        if (s != AVD_ST_OK) break;
    }
    CHECK(n == 40 && bad == 0 && f.n_slot_overrun == 0 && f.n_dec == 40);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK);
    fake_free(&f);
}

static void test_seq_failures(void)
{
    struct fake f; u32 len = 0, s; u8 *blob, *frames; struct avd_seq_out *out;
    printf("seq failures: failed ack stops (soft), KEEP_GOING, no reply mid-sequence (hard: halt, restore, free), order\n");
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    blob = seq_blob(5, 0, &len);
    CHECK(run_seq(blob, len, &out, &frames) == AVD_ST_ORDER && f.nalloc == 0);
    free(out); free(frames); fake_free(&f);
    a2_gate(&f); f.seq_mode = 1;
    f.fail_dec = 3; f.fail_mode = 2;
    s = run_seq(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 3 && out->failed_frame == 2 && out->fr[2].ack == 2 && out->fr[2].reply[6] == 0x1234 && f.n_dec == 3);
    CHECK(D.state == AVD_S_STARTED && f.live == 0 && f.avd[0x1020c00 / 4] == 0 && !(out->res.flags & AVD_FL_RESTORED));
    free(out); free(frames); free(blob);
    f.n_dec = 0;
    blob = seq_blob(5, AVD_SEQ_F_KEEP_GOING, &len);
    s = run_seq(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 5 && out->failed_frame == 2 && out->fr[3].status == AVD_ST_OK && f.n_dec == 5 && f.live == 0);
    free(out); free(frames); free(blob);
    f.n_dec = 0; f.fail_dec = 2; f.fail_mode = 1;
    blob = seq_blob(5, 0, &len);
    s = run_seq(blob, len, &out, &frames);
    CHECK(s == AVD_ST_TIMEOUT && out->nframes_done == 1 && out->failed_frame == 1 && out->res.step == 7 && (out->res.flags & AVD_FL_RESTORED) && D.state == AVD_S_NEW);
    CHECK(f.live == 0 && f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u && D.violations == 0);
    free(out); free(frames); free(blob);
    fake_free(&f);
}

/* ---- VP9 ---- */
static const char *g_v9base = "obj-v9";
static const char *g_v9names[] = {"fp", "q16", "s66", "intra"};
static struct v9_seq_file g_v9q;
static struct v9_frame_data g_v9fd[AVD_V9_FRAMES_MAX];

static int load_v9(const char *name, u32 *nrun)
{
    char err[200] = "", p[700], jd[400];
    u32 n, i;
    unsigned char *t;
    snprintf(p, sizeof(p), "%s/%s/seq.txt", g_v9base, name);
    t = avd_job_slurp(p, &n);
    if (!t) return -1;
    if (v9_seq_parse((const char *)t, &g_v9q, err, sizeof(err)) != 0) { printf("  v9 seq parse %s: %s\n", p, err); exit(2); }
    free(t);
    for (i = 0; i < AVD_V9_FRAMES_MAX; i++) v9_frame_free(&g_v9fd[i]);
    for (i = 0; i < g_v9q.nframes; i++) {
        snprintf(jd, sizeof(jd), "%s/%s", g_v9base, name);
        if (v9_load_frame(jd, &g_v9q.fr[i], &g_v9fd[i], err, sizeof(err)) != 0) { printf("  v9 frame %u: %s\n", i, err); exit(2); }
    }
    *nrun = g_v9q.nframes;
    return 0;
}

static u8 *v9_file(const char *name, const char *dir, const char *file, u32 *n)
{
    char p[700];
    snprintf(p, sizeof(p), "%s/%s/%s/%s", g_v9base, name, dir, file);
    return avd_job_slurp(p, n);
}

static void *v9_blob_n(u32 n, u32 flags, u32 *len) { return v9_blob(&g_v9q, g_v9fd, n, flags, 0, 100, 0, NULL, len); }

static u32 run_v9(void *blob, u32 len, struct avd_seq_out **outp, u8 **frames)
{
    struct avd_v9_job job;
    struct avd_seq_out *out = calloc(1, sizeof(*out));
    const struct avd_v9_in *in = blob;
    u8 *fr = calloc(1, (size_t)in->nframes * (in->out_size + AVD_V9_COUNTS_BYTES) + 1);
    u32 s;
    CHECK(avd_v9_split(blob, len, &job) == 0);
    s = avd_decode_vp9(&D, &job, out, fr);
    *outp = out; *frames = fr;
    return s;
}

static void test_v9_golden(const char *golden)
{
    FILE *fh = fopen(golden, "r");
    char line[2048];
    u32 nplan = 0, ncmd = 0;
    printf("vp9: buffer plan and M3 command against vp9_fp.py (%s)\n", golden);
    if (!fh) { printf("  cannot open %s\n", golden); g_fail++; return; }
    while (fgets(line, sizeof(line), fh)) {
        char *tok[40];
        int nt = avd_job_tok(line, tok, 40);
        unsigned long long v[40];
        int i;
        for (i = 1; i < nt; i++) v[i] = strtoull(tok[i], NULL, 0);
        if (nt == 24 && !strcmp(tok[0], "plan")) {
            struct avd_v9_plan p;
            nplan++;
            CHECK(avd_v9_plan((u32)v[1], (u32)v[2], (u32)v[3], (u32)v[4], 3, 100000, &p) == 0);
            CHECK(p.raw[AVD_V9_WORK_A] == v[5] && p.raw[AVD_V9_WORK_A + 1] == v[6] && p.raw[AVD_V9_WORK_A + 2] == v[7] && p.raw[AVD_V9_WORK_A + 3] == v[8] &&
                  p.raw[AVD_V9_WORK_A + 4] == v[9] && p.raw[AVD_V9_WORK_A + 5] == v[10] && p.raw[AVD_V9_WORK_LF] == v[11]);
            CHECK(p.raw[AVD_V9_MV0] == v[12] && p.raw[AVD_V9_MV0 + 4] == v[12] && p.raw[AVD_V9_SEGMAP0] == v[13] && p.raw[AVD_V9_SEGMAP0 + 7] == v[13] &&
                  p.raw[AVD_V9_PROBS0] == v[14] && p.raw[AVD_V9_COUNTS] == v[15]);
            CHECK(p.raw[AVD_V9_PIC(2, AVD_V9_PIC_HDR_LUMA)] == v[16] && p.raw[AVD_V9_PIC(2, AVD_V9_PIC_HDR_CHROMA)] == v[17]);
            CHECK(p.ls == v[18] && p.cs == v[18] && p.out_bytes == v[19] && p.out_chroma_off == v[20] && p.ref_stride == v[21] && p.ref_chroma_off == v[22] && p.ref_total == v[23]);
            for (i = 0; i < (int)AVD_SEQ_BUF_COUNT; i++) CHECK(p.size[i] >= p.raw[i] && (p.size[i] == 0) == (i >= (int)AVD_V9_PIC(3, 0) || (i < (int)AVD_V9_PIC0 && p.raw[i] == 0 && i > 2)));
            CHECK(p.size[AVD_V9_OUT] >= p.out_bytes && p.size[AVD_V9_PIC(0, AVD_V9_PIC_REF)] >= p.ref_total && p.size[AVD_V9_FP] == AVD_V9_FP_SIZE);
        } else if (nt == 31 && !strcmp(tok[0], "cmd")) {
            u8 fp[AVD_V9_FP_SIZE];
            u32 w[24];
            ncmd++;
            memset(fp, 0, sizeof(fp));
            st32t(fp + 4, 2); fp[0x18] = (u8)v[3]; fp[0x19] = (u8)v[4]; fp[0x1a] = (u8)v[5]; st32t(fp + 0x20, AVD_V9_WU_BASE); st32t(fp + 0x30c, (u32)v[6]);
            avd_v9_build_cmd(w, fp, v[1], (u32)v[2], 0);
            for (i = 0; i < 24; i++) { if (w[i] != (u32)v[7 + i]) printf("  cmd word %d: %08x want %08x\n", i, w[i], (u32)v[7 + i]); CHECK(w[i] == (u32)v[7 + i]); }
        }
    }
    fclose(fh);
    CHECK(nplan >= 10 && ncmd >= 20);
    { struct avd_v9_plan p;
      CHECK(avd_v9_plan(7, 64, 0, 0, 1, 1000, &p) != 0 && avd_v9_plan(64, 8193, 0, 0, 1, 1000, &p) != 0 && avd_v9_plan(64, 64, 7, 0, 1, 1000, &p) != 0 &&
            avd_v9_plan(64, 64, 0, 3, 1, 1000, &p) != 0 && avd_v9_plan(64, 64, 0, 0, 0, 1000, &p) != 0 && avd_v9_plan(64, 64, 0, 0, 18, 1000, &p) != 0 &&
            avd_v9_plan(64, 64, 0, 0, 1, 0, &p) != 0); }
    CHECK(avd_v9_buf_id("counts") == AVD_V9_COUNTS && avd_v9_buf_id("work_lf") == AVD_V9_WORK_LF && avd_v9_buf_id("probs3") == AVD_V9_PROBS0 + 3 && avd_v9_buf_id("probs4") < 0 &&
          avd_v9_buf_id("segmap7") == AVD_V9_SEGMAP0 + 7 && avd_v9_buf_id("mv4") == AVD_V9_MV0 + 4 && avd_v9_buf_id("mv5") < 0 && avd_v9_buf_id("vp_fifo14") == AVD_V9_FIFO0 + 14 &&
          avd_v9_buf_id("hdr_chroma16") == (int)AVD_V9_PIC(16, 2) && avd_v9_buf_id("ref_pic17") < 0 && avd_v9_buf_id("ref_pic") < 0 && avd_v9_buf_id("bitstream") == AVD_V9_BS &&
          avd_v9_buf_id("out_nv12") == AVD_V9_OUT && avd_v9_buf_id("work_g") < 0);
}

/* the probability state machine alone: ctl + deltas + the golden count buffers in, the golden probability buffers (vp9_fp.py Seq) out */
static void test_v9_probs(const char *name)
{
    static u8 bufs[4][AVD_V9_PROBS_BYTES];
    static struct avd_v9_state st;
    u32 n, k, nad = 0, bad = 0, nd = 0;
    printf("vp9: probability state machine, job %s\n", name);
    if (load_v9(name, &n)) { printf("  missing job %s\n", name); g_fail++; return; }
    memset(bufs, 0, sizeof(bufs));
    avd_v9_state_init(&st);
    for (k = 0; k < n; k++) {
        const struct avd_v9_ctl *c = (const struct avd_v9_ctl *)(const void *)g_v9fd[k].ctl;
        u8 hw[AVD_V9_CTX], *exp, *cnt;
        u32 en = 0, cn = 0;
        CHECK(avd_v9_ctl_check(c, g_v9fd[k].ctln) == NULL);
        avd_v9_frame_probs(&st, c, (const struct avd_v9_delta *)(const void *)(c + 1), bufs[c->probs_idx], hw);
        memcpy(bufs[c->probs_idx], hw, AVD_V9_CTX);
        exp = v9_file(name, g_v9q.fr[k].dir, "probs.exp", &en);
        CHECK(exp && en == AVD_V9_PROBS_BYTES);
        if (exp && memcmp(hw, exp, AVD_V9_CTX)) { u32 i; for (i = 0; i < AVD_V9_CTX; i++) if (hw[i] != exp[i]) { printf("  frame %u: probs differ at 0x%x: %u want %u\n", k, i, hw[i], exp[i]); break; } bad++; }
        free(exp);
        nd += c->ndelta;
        cnt = v9_file(name, g_v9q.fr[k].dir, "counts.bin", &cn);
        if (avd_v9_frame_adapts(c)) { CHECK(cnt && cn == AVD_V9_COUNTS_BYTES); if (cnt) { avd_v9_frame_done(&st, c, cnt); nad++; } }
        else CHECK(!cnt);
        free(cnt);
    }
    CHECK(bad == 0);
    printf("  %u frames, %u deltas, %u adapted\n", n, nd, nad);
}

static u32 v9_expect_tag(u32 k, u32 slot)
{
    u32 j = k;
    while (j-- > 0) if (g_v9q.fr[j].cur_slot == slot) return V9_TAG(j + 1);
    return 0;
}

static void test_v9_driver(const char *name)
{
    struct fake f; u32 len = 0, n, k, r, x, y, bad = 0, pbad = 0, bpf, s; u8 *blob, *frames; struct avd_seq_out *out;
    static u8 *counts[64];
    printf("vp9: job %s through the fake M3: probability buffers, references, tile windows, counts, 6-slot ring, restore\n", name);
    if (load_v9(name, &n)) { printf("  missing job %s\n", name); g_fail++; return; }
    memset(g_v9_counts, 0, sizeof(g_v9_counts));
    memset(g_v9_probs_seen, 0, sizeof(g_v9_probs_seen)); memset(g_v9_ref_tag, 0, sizeof(g_v9_ref_tag)); memset(g_v9_counts_pre, 0, sizeof(g_v9_counts_pre));
    g_v9_cmd_bad = g_v9_wu_bad = g_v9_fp_tail_bad = 0;
    for (k = 0; k < n; k++) { u32 cn = 0; counts[k] = v9_file(name, g_v9q.fr[k].dir, "counts.bin", &cn); g_v9_counts[k] = counts[k]; }
    a2_gate(&f);
    blob = v9_blob_n(n, AVD_V9_F_DUMP_COUNTS, &len);
    s = run_v9(blob, len, &out, &frames);
    if (s != AVD_ST_OK) printf("  status %u step %u frame %u msg %s\n", s, out->res.step, out->failed_frame, out->res.msg);
    CHECK(s == AVD_ST_OK && out->nframes_done == n && out->failed_frame == 0xffffffffu && D.state == AVD_S_STARTED);
    CHECK(f.n_dec == n && f.dart_fault == 0 && f.enable_ttbr_ok == 3 && f.enable_early == 0 && out->dart_levels == 2);
    bpf = g_v9q.out_bytes + AVD_V9_COUNTS_BYTES;
    CHECK(out->bytes_per_frame == bpf && g_v9_cmd_bad == 0 && g_v9_fp_tail_bad == 0);
    for (k = 0; k < n; k++) {
        u32 en = 0; u8 *exp = v9_file(name, g_v9q.fr[k].dir, "probs.exp", &en);
        CHECK(out->fr[k].status == AVD_ST_OK && out->fr[k].ack == 0 && out->fr[k].reply_valid && out->fr[k].seq == k % 6 && out->fr[k].ring == ((k + 1) & 7));
        if (exp && memcmp(g_v9_probs_seen[k], exp, AVD_V9_CTX)) { printf("  frame %u: the probability buffer the M3 read differs\n", k); pbad++; }
        free(exp);
        for (r = 0; r < g_v9q.fr[k].nref; r++) {
            u32 want = v9_expect_tag(k, g_v9q.fr[k].ref_slot[r]);
            if (g_v9_ref_tag[k][r] != want) printf("  frame %u ref %u: saw 0x%x want 0x%x\n", k, r, g_v9_ref_tag[k][r], want);
            CHECK(want && g_v9_ref_tag[k][r] == want);
        }
        for (y = 0; y < g_v9q.h; y++) for (x = 0; x < g_v9q.w; x++) bad += frames[k * bpf + y * g_v9q.stride_y + x] != (u8)(PAT_Y(x, y) + k + 1);
        for (y = 0; y < g_v9q.h / 2; y++) for (x = 0; x < g_v9q.w; x++) bad += frames[k * bpf + g_v9q.stride_y * g_v9q.h + y * g_v9q.stride_c + x] != (u8)(PAT_C(x, y) + k + 1);
        /* the count buffer: zeroed by the driver before the frame, dumped after it */
        CHECK(g_v9_counts_pre[k] == 0);
        if (counts[k]) CHECK(!memcmp(frames + k * bpf + g_v9q.out_bytes, counts[k], AVD_V9_COUNTS_BYTES));
        else { u32 z = 0, i; for (i = 0; i < AVD_V9_COUNTS_BYTES; i++) z |= frames[k * bpf + g_v9q.out_bytes + i]; CHECK(z == 0); }
    }
    CHECK(bad == 0 && pbad == 0);
    CHECK(f.live == 0 && f.nmem == 0 && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u);
    for (k = 0; k < AVD_SEQ_BUF_COUNT; k++) CHECK(!out->dva[k] == !(k < AVD_V9_PIC0 || k < AVD_V9_PIC(g_v9q.nslots, 0)) || (k >= AVD_V9_PIC(g_v9q.nslots, 0) && !out->dva[k]));
    free(blob); free(out); free(frames);
    for (k = 0; k < n; k++) free(counts[k]);
    memset(g_v9_counts, 0, sizeof(g_v9_counts));
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK && f.ps == PS_OFF && f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

static void test_v9_fp_pio(void)
{
    u32 n, k;
    printf("vp9: kernel PIO headers and the fp checks against the job fp (vp9_fp.kernel_pio slot 0)\n");
    if (load_v9("fp", &n)) { g_fail++; return; }
    for (k = 0; k < n; k++) {
        static u8 fp[AVD_V9_FP_SIZE], ref[AVD_V9_FP_SIZE];
        memset(fp, 0, sizeof(fp));
        memcpy(fp, g_v9fd[k].head, g_v9fd[k].headn);
        memcpy(fp + AVD_V9_WU_BASE, g_v9fd[k].wu, g_v9fd[k].wun);
        memcpy(ref, fp, sizeof(fp));
        avd_v9_fix_pio(fp, 0);
        /* slot 0 is what the job carries (head word 0, 0x310, 0x3f4 and the work-unit words); the tile records are new */
        CHECK(!memcmp(fp, ref, AVD_V9_TILEREC) && !memcmp(fp + AVD_V9_WU_BASE, ref + AVD_V9_WU_BASE, g_v9fd[k].wun));
        CHECK(ld32t(fp + 0x40c) == (((0u + 0x2740cu) & 0x3fffcu) | 0x40001u));
        avd_v9_fix_pio(fp, 3);
        CHECK(ld32t(fp) == ((((3u * 0x188cu) + 0x270fcu) & 0x3fffcu) | 0x3080001u) && ld32t(fp + AVD_V9_WU_BASE) == (((3u * 0x188cu) + 0x27424u) | 0x1c0001u));
    }
}

static void test_v9_validate(void)
{
    struct fake f; u32 len = 0, n, before; u8 *blob; struct avd_v9_job j; struct avd_v9_in *in; struct avd_v9_frame *fr; struct avd_v9_plan plan;
    struct avd_seq_out *out; u8 *frames;
    printf("vp9: input refusals (header, plan, sections, ctl, patches, fp checks) touch no hardware and keep no memory\n");
    if (load_v9("fp", &n)) { g_fail++; return; }
#define MUT(stmt, want) do { blob = v9_blob_n(4, 0, &len); in = (struct avd_v9_in *)(void *)blob; \
        fr = (struct avd_v9_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(*in))); (void)in; (void)fr; stmt; \
        { const char *why = NULL; int sp = avd_v9_split(blob, len, &j); if (!sp) why = avd_v9_validate(&j, &plan); \
          CHECK(sp != 0 || why != NULL); if (want[0] && !sp) { CHECK(why && strstr(why, want)); if (!why || !strstr(why, want)) printf("  got: %s\n", why ? why : "(accepted)"); } } \
        free(blob); } while (0)
    { const char *why; blob = v9_blob_n(4, 0, &len); CHECK(avd_v9_split(blob, len, &j) == 0); why = avd_v9_validate(&j, &plan); if (why) printf("  baseline refused: %s\n", why); CHECK(!why); free(blob); }
    MUT(in->magic = 1, "");
    MUT(in->nframes = 65, "");
    MUT(in->nslots = 0, "plan");
    MUT(in->nslots = 18, "plan");
    MUT(in->flags = 0x100, "flag");
    MUT(in->w = 4, "plan");
    MUT(in->tile_rows_log2 = 3, "plan");
    MUT(in->out_size += 1, "out_size");
    MUT((in->poke_n = 1, in->poke_off[0] = 0x40c), "poke");
    MUT(in->reserved[1] = 1, "reserved");
    MUT(fr[1].head_off = len, "head");
    MUT(fr[1].wu_size = 0x25, "work-unit");
    MUT(fr[3].bs_size = in->bs_max + 1, "bitstream");
    MUT(fr[1].cur_slot = 4, "slot");
    MUT(fr[1].nref = 2, "slot or reference count");
    MUT(fr[2].ref_slot[1] = fr[2].cur_slot, "own slot");
    MUT(fr[0].reserved[2] = 1, "reserved");
    MUT(((struct avd_v9_ctl *)(void *)(blob + fr[1].ctl_off))->tx_mode = 5, "control block");
    MUT(((struct avd_v9_ctl *)(void *)(blob + fr[1].ctl_off))->ndelta += 1, "control block");
    MUT(((struct avd_v9_ctl *)(void *)(blob + fr[1].ctl_off))->probs_idx = 4, "control block");
    MUT(((struct avd_v9_delta *)(void *)(blob + fr[1].ctl_off + sizeof(struct avd_v9_ctl)))[0].off = AVD_V9_CTX, "delta");
    MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].fp_off = 0x5000, "outside the fp head");
    MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].buf = AVD_V9_PIC(9, 0), "not allocated");
    MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].addend = 1u << 30, "addend");
#undef MUT
    /* the driver refuses before any hardware access */
    a2_gate(&f); before = f.n_avd_access;
    blob = v9_blob_n(4, 0, &len); ((struct avd_v9_in *)(void *)blob)->nslots = 18;
    CHECK(run_v9(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 1 && f.n_avd_access == before && f.nalloc == 0);
    free(blob); free(out); free(frames);
    { u32 n0; struct avd_v9_plan p0, p1;   /* the BIG_HDR variant only grows the tile-header stores */
      blob = v9_blob_n(4, 0, &len); CHECK(avd_v9_split(blob, len, &j) == 0 && !avd_v9_validate(&j, &p0)); free(blob);
      blob = v9_blob_n(4, AVD_V9_F_BIG_HDR, &len); CHECK(avd_v9_split(blob, len, &j) == 0 && !avd_v9_validate(&j, &p1)); free(blob);
      for (n0 = 0; n0 < AVD_SEQ_BUF_COUNT; n0++) {
          int hdr = n0 >= AVD_V9_PIC0 && (n0 - AVD_V9_PIC0) % 3 != 0 && n0 < AVD_V9_PIC(4, 0);
          CHECK(p1.size[n0] == (hdr ? 4 * p0.size[n0] : p0.size[n0]));
      } }
    /* the pre-pass refuses a frame whose fp fields do not match the buffers: patched in memory, DART untouched, nothing freed twice */
#define PREPASS(stmt, want, frame) do { blob = v9_blob_n(4, 0, &len); in = (struct avd_v9_in *)(void *)blob; \
        fr = (struct avd_v9_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(*in))); (void)in; (void)fr; stmt; \
        { struct avd_v9_job jj; CHECK(avd_v9_split(blob, len, &jj) == 0 && avd_v9_validate(&jj, &plan) == 0); } \
        CHECK(run_v9(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 4 && out->failed_frame == (frame) && strstr(out->res.msg, want)); \
        if (!strstr(out->res.msg, want)) printf("  got: %s\n", out->res.msg); \
        CHECK(f.live == 0 && f.n_dec == 0 && f.avd[0x1020c00 / 4] == 0 && D.state == AVD_S_STARTED); \
        free(blob); free(out); free(frames); } while (0)
    PREPASS(fr[3].ref_slot[0] = 1, "DPB slot", 3);
    PREPASS(fr[1].cur_slot = 3, "belongs to", 1);
    PREPASS(((struct avd_v9_ctl *)(void *)(blob + fr[2].ctl_off))->probs_idx = 0, "belongs to", 2);     /* fp 0x144 names probs2 */
    PREPASS(fr[1].wu_size = 2 * AVD_V9_WU_SIZE, "work-unit", 1);                                        /* fp[0x1a] = 1 work unit */
    PREPASS(((struct avd_patch *)(void *)(blob + fr[0].patch_off))[2].buf = AVD_V9_FIFO0 + 5, "belongs to", 0);   /* a FIFO field points into another FIFO */
    PREPASS({ struct avd_patch *pp = (struct avd_patch *)(void *)(blob + fr[1].patch_off); u32 q;
              for (q = 0; q < fr[1].npatch; q++) if (pp[q].fp_off == 0x168 || pp[q].fp_off == 0x23c) pp[q].addend += 0x10040; }, "plane", 1);
    PREPASS((in->poke_n = 1, in->poke_off[0] = 0x20, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 0x2000), "fp work-unit", 0);
    PREPASS((in->poke_n = 1, in->poke_off[0] = 0x4, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 1), "codec", 0);
    PREPASS((in->poke_n = 1, in->poke_off[0] = 0x28, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 0x0fff0fff), "picture size", 0);
    fake_free(&f);
}

static void test_v9_poke_and_failures(void)
{
    struct fake f; u32 len = 0, n, s; u8 *blob, *frames; struct avd_seq_out *out; struct avd_v9_in *in;
    printf("vp9: pokes, failed ack (stop / KEEP_GOING), no reply (hard: halt, restore, free), order\n");
    if (load_v9("fp", &n)) { g_fail++; return; }
    memset(g_v9_counts, 0, sizeof(g_v9_counts));
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    blob = v9_blob_n(4, 0, &len);
    CHECK(run_v9(blob, len, &out, &frames) == AVD_ST_ORDER && f.nalloc == 0);
    free(out); free(frames); fake_free(&f);
    a2_gate(&f);
    /* poke fp 0x18 / 0x19 = 0 (AVD.md open item 1): the fake sees the byte and the command word 4 carries it */
    in = (struct avd_v9_in *)(void *)blob; in->poke_n = 1; in->poke_off[0] = 0x18; in->poke_mask[0] = 0xffff; in->poke_val[0] = 0;
    memset(g_v9_fp18, 9, sizeof(g_v9_fp18)); g_v9_cmd_bad = 0;
    s = run_v9(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && out->nframes_done == 4 && g_v9_fp18[0] == 0 && g_v9_fp18[3] == 0 && g_v9_cmd_bad == 0 && (out->cmd0[4] & 3) == 0);
    free(out); free(frames);
    in->poke_n = 0;
    s = run_v9(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && g_v9_fp18[4] == 3 && g_v9_fp18[7] == 3 && (out->cmd0[4] & 3) == 3);
    free(out); free(frames); free(blob);
    f.n_dec = 0; f.fail_dec = 3; f.fail_mode = 2;
    blob = v9_blob_n(6, 0, &len);
    s = run_v9(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 3 && out->failed_frame == 2 && out->fr[2].ack == 2 && out->fr[2].reply[6] == 0x1234 && f.n_dec == 3);
    CHECK(D.state == AVD_S_STARTED && f.live == 0 && f.avd[0x1020c00 / 4] == 0 && !(out->res.flags & AVD_FL_RESTORED));
    free(out); free(frames); free(blob);
    f.n_dec = 0;
    blob = v9_blob_n(6, AVD_V9_F_KEEP_GOING, &len);
    s = run_v9(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 6 && out->failed_frame == 2 && out->fr[3].status == AVD_ST_OK && f.n_dec == 6 && f.live == 0);
    free(out); free(frames); free(blob);
    f.n_dec = 0; f.fail_dec = 2; f.fail_mode = 1;
    blob = v9_blob_n(6, 0, &len);
    s = run_v9(blob, len, &out, &frames);
    CHECK(s == AVD_ST_TIMEOUT && out->nframes_done == 1 && out->failed_frame == 1 && out->res.step == 7 && (out->res.flags & AVD_FL_RESTORED) && D.state == AVD_S_NEW);
    CHECK(f.live == 0 && f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u && D.violations == 0);
    free(out); free(frames); free(blob);
    fake_free(&f);
}

/* ---- AV1 (AVD.md "AV1 driver build (2026-11-26)"): plan / command / CDF bookkeeping against av1_fp.py + av1_prep.py, the driver through a fake M3 ---- */
#define A1_TAG(n) (0x41000000u | (n))
static const char *g_a1base = "obj-a1";
static const char *g_a1names[] = {"s66", "mfmv", "mv"};
static struct a1_seq_file g_a1q;
static struct a1_frame_data g_a1fd[AVD_A1_FRAMES_MAX];
static unsigned char *g_a1cdfs;
static u8 *g_a1_exp[64];                 /* fp.exp per frame (the whole fp as av1_fp.py built it for M3 slot k) */
static u32 g_a1_expn[64];
static u32 g_a1_cdf_seen[64], g_a1_ref_tag[64][7], g_a1_mf_tag[64][3], g_a1_fp_bad, g_a1_fp_tail_bad, g_a1_cmd_bad, g_a1_cdf_pre[64];
static u8 g_a1_tile_byte[64][4];

static void fake_a1(struct fake *f, const u32 *cmd, u64 fp_dva)
{
    const u8 *fp = f->fp_seen;
    u32 n = f->n_dec, k = n - 1, j, i, w, h, ls, x, y, nw, expect[24], tag = A1_TAG(n), z[2];
    u64 a;
    u8 *row, b;
    static u8 ma[AVD_A1_FP_SIZE], mb[AVD_A1_FP_SIZE];
    f->slice_ok = 0;
    f->out_written = 0;
    if (k >= 64 || dma_get(f, fp_dva, f->fp_seen, AVD_A1_FP_SIZE) != 0)
        return;
    avd_a1_build_cmd(expect, fp, fp_dva, (cmd[1] >> 16) & 0x3f, 0);
    if (memcmp(expect, cmd, 96) || cmd[0] != 0xc01u) g_a1_cmd_bad++;
    nw = fp[0x1a] | fp[0x1b] << 8;
    if (g_a1_exp[k]) {   /* the fp, outside the patched DVA fields, is what av1_fp.py built (incl. the PIO headers of M3 slot k) */
        u32 p;
        memcpy(ma, fp, sizeof(ma)); memset(mb, 0, sizeof(mb)); memcpy(mb, g_a1_exp[k], g_a1_expn[k]);
        for (p = 0; p < g_a1fd[k].npatch; p++) { memset(ma + g_a1fd[k].patches[p].fp_off, 0, g_a1fd[k].patches[p].size); memset(mb + g_a1fd[k].patches[p].fp_off, 0, g_a1fd[k].patches[p].size); }
        if (memcmp(ma, mb, sizeof(ma))) g_a1_fp_bad++;
        for (i = AVD_A1_FP_SIZE - 1; i >= AVD_A1_WU_BASE + nw * AVD_A1_WU_SIZE; i--)
            if (fp[i]) { g_a1_fp_tail_bad++; break; }
    }
    /* CDF in: its first word, as it is now; CDF out written below */
    a = fpfld(fp, 0x290, 0x294, 8);
    if (dma_get(f, a, &g_a1_cdf_seen[k], 4)) return;
    a = fpfld(fp, 0x288, 0x28c, 8);
    if (dma_get(f, a, &g_a1_cdf_pre[k], 4)) return;
    if (fp[0x570] & 0x20) { z[0] = tag; z[1] = g_a1_cdf_seen[k]; if (dma_put(f, a, z, 8)) return; }
    for (i = 0; i < 15; i++) if (dma_get(f, fpfld(fp, 0x1d4 + 4 * i, 0x210 + 4 * i, 8), &b, 1)) return;
    for (i = 0; i < 3; i++) if (dma_get(f, fpfld(fp, 0x298 + 4 * i, 0x2a4 + 4 * i, 8), &b, 1)) return;
    for (i = 0; i < 10; i++) if (dma_get(f, fpfld(fp, 0x2e8 + 8 * i, 0x2ec + 8 * i, 8), &b, 1)) return;
    for (j = 0; j < nw && j < 4; j++) {
        const u8 *u = fp + AVD_A1_WU_BASE + j * AVD_A1_WU_SIZE;
        u64 t = ((u64)(u[0x12] | u[0x13] << 8) & 0x3ff) << 32 | ld32t(u + 0x14);
        if (dma_get(f, t, &g_a1_tile_byte[k][j], 1)) return;
    }
    /* references and motion-field sources: the tag written into the luma plane / MV store of the pool slot each one names */
    for (j = 0; j < 7; j++) {
        u32 t = 0;
        a = fpfld(fp, 0x380 + 4 * j + 0x38, 0x380 + 4 * j + 0x54, 7);
        if (a && dma_get(f, a, &t, 4)) return;
        g_a1_ref_tag[k][j] = t;
    }
    for (j = 0; j < 3; j++) {
        u32 t = 0;
        a = fpfld(fp, 0x2c8 + 8 * j, 0x2cc + 8 * j, 8);
        if (a && dma_get(f, a, &t, 4)) return;
        g_a1_mf_tag[k][j] = t;
    }
    if (dma_put(f, fpfld(fp, 0x340, 0x344, 7), &tag, 4)) return;
    if (dma_put(f, fpfld(fp, 0x2c0, 0x2c4, 8), &tag, 4)) return;
    /* output surface */
    w = (ld32t(fp + 0x2c) & 0xffff) + 1; h = (ld32t(fp + 0x2c) >> 16) + 1;
    ls = ((ld32t(fp + 0x368)) >> 6 & 0xfff) << 6;
    row = malloc(ls);
    for (y = 0; y < h; y++) {
        memset(row, 0, ls);
        for (x = 0; x < w; x++) row[x] = (u8)(PAT_Y(x, y) + n);
        if (dma_put(f, fpfld(fp, 0x360, 0x364, 6) + (u64)y * ls, row, ls)) break;
    }
    for (y = 0; y < (h + 1) / 2; y++) {
        memset(row, 0, ls);
        for (x = 0; x < w; x++) row[x] = (u8)(PAT_C(x, y) + n);
        if (dma_put(f, fpfld(fp, 0x36c, 0x370, 6) + (u64)y * ls, row, ls)) break;
    }
    free(row);
    f->out_written = f->dart_fault == 0;
    f->slice_ok = 1;
}

static int load_a1(const char *name, u32 *nrun)
{
    char err[200] = "", p[700], jd[400];
    u32 n, i;
    unsigned char *t;
    snprintf(p, sizeof(p), "%s/%s/seq.txt", g_a1base, name);
    t = avd_job_slurp(p, &n);
    if (!t) return -1;
    if (a1_seq_parse((const char *)t, &g_a1q, err, sizeof(err)) != 0) { printf("  a1 seq parse %s: %s\n", p, err); exit(2); }
    free(t);
    snprintf(jd, sizeof(jd), "%s/%s", g_a1base, name);
    free(g_a1cdfs);
    g_a1cdfs = a1_load_cdfs(jd, err, sizeof(err));
    if (!g_a1cdfs) { printf("  a1 cdfs: %s\n", err); exit(2); }
    for (i = 0; i < AVD_A1_FRAMES_MAX; i++) { a1_frame_free(&g_a1fd[i]); free(g_a1_exp[i]); g_a1_exp[i] = NULL; }
    for (i = 0; i < g_a1q.nframes; i++) {
        char fe[700];
        if (a1_load_frame(jd, &g_a1q.fr[i], &g_a1fd[i], err, sizeof(err)) != 0) { printf("  a1 frame %u: %s\n", i, err); exit(2); }
        snprintf(fe, sizeof(fe), "%s/%s/fp.exp", jd, g_a1q.fr[i].dir);
        g_a1_exp[i] = avd_job_slurp(fe, &g_a1_expn[i]);
    }
    *nrun = g_a1q.nframes;
    return 0;
}

static void *a1_blob_n(u32 n, u32 flags, u32 *len) { return a1_blob(&g_a1q, g_a1fd, g_a1cdfs, n, flags, 0, 100, 0, NULL, len); }

static u32 run_a1(void *blob, u32 len, struct avd_seq_out **outp, u8 **frames)
{
    struct avd_a1_job job;
    struct avd_seq_out *out = calloc(1, sizeof(*out));
    const struct avd_a1_in *in = blob;
    u8 *fr = calloc(1, (size_t)in->nframes * (in->out_size + AVD_A1_CDF) + 1);
    u32 s;
    CHECK(avd_a1_split(blob, len, &job) == 0);
    s = avd_decode_av1(&D, &job, out, fr);
    *outp = out; *frames = fr;
    return s;
}

static const struct avd_a1_ctl *a1_ctl_of(const void *blob, u32 k)
{
    const struct avd_a1_frame *fr = (const struct avd_a1_frame *)(const void *)((const u8 *)blob + AVD_DEC_ALIGN8(sizeof(struct avd_a1_in)));
    return (const struct avd_a1_ctl *)(const void *)((const u8 *)blob + fr[k].ctl_off);
}

/* the buffer the patch list of frame k names for fp field `off` (-1 = none) */
static int a1_patch_buf(u32 k, u32 off)
{
    u32 p;
    for (p = 0; p < g_a1fd[k].npatch; p++) if (g_a1fd[k].patches[p].fp_off == off) return (int)g_a1fd[k].patches[p].buf;
    return -1;
}

static void test_a1_plan(const char *file)
{
    FILE *fh = fopen(file, "r");
    char line[400];
    u32 nc = 0;
    printf("av1: buffer plan against av1_fp.sizes() / ref_layout()\n");
    if (!fh) { printf("  missing %s\n", file); g_fail++; return; }
    while (fgets(line, sizeof(line), fh)) {
        unsigned w, h, sb, v[12], i;
        struct avd_a1_plan p;
        if (line[0] == '#' || sscanf(line, "%u %u %u | %u %u %u %u %u %u %u %u %u %u %u %u", &w, &h, &sb, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11]) != 15) continue;
        CHECK(avd_a1_plan(w & ~1u, h & ~1u, sb, 3, 4096, &p) == 0);
        CHECK(p.raw[AVD_A1_CDF0] == v[0] && p.raw[AVD_A1_SEG0] == v[1] && p.raw[AVD_A1_MV0 + 2] == v[2] && p.raw[AVD_A1_PIC(1, AVD_A1_PIC_HDR_LUMA)] == v[3] &&
              p.raw[AVD_A1_PIC(2, AVD_A1_PIC_HDR_CHROMA)] == v[4] && p.raw[AVD_A1_WC18 + 2] == v[5] && p.raw[AVD_A1_W1668] == v[6]);
        for (i = 0; i < 10; i++) CHECK(p.raw[AVD_A1_WS0 + i] == v[7]);
        CHECK(p.ref_stride == v[8] && p.ref_chroma_off == v[9] && p.ref_total == v[10] && p.out_bytes == v[11]);
        for (i = 0; i < AVD_SEQ_BUF_COUNT; i++) CHECK((p.size[i] != 0) == (i <= AVD_A1_OUT || (i >= AVD_A1_FIFO0 && i < AVD_A1_CDF0 + 3) || (i >= AVD_A1_SEG0 && i < AVD_A1_SEG0 + 3) || (i >= AVD_A1_MV0 && i < AVD_A1_MV0 + 3) ||
                                         (i >= AVD_A1_WC18 && i < AVD_A1_PIC(3, 0))) && (i <= AVD_A1_OUT || !p.size[i] || p.size[i] >= 0x10000u));
        CHECK(p.size[AVD_A1_PIC(0, AVD_A1_PIC_REF)] == p.ref_total + 0x10000u && p.size[AVD_A1_OUT] == p.out_bytes + 0x10000u);
        nc++;
    }
    fclose(fh);
    CHECK(nc >= 12);
    { struct avd_a1_plan p; CHECK(avd_a1_plan(65, 64, 0, 2, 4096, &p) < 0 && avd_a1_plan(64, 64, 2, 2, 4096, &p) < 0 && avd_a1_plan(64, 64, 0, 10, 4096, &p) < 0 && avd_a1_plan(64, 64, 0, 0, 4096, &p) < 0 &&
            avd_a1_plan(64, 64, 0, 2, 0, &p) < 0 && avd_a1_plan(4, 64, 0, 2, 4096, &p) < 0 && avd_a1_plan(8194, 64, 0, 2, 4096, &p) < 0); }
}

static void test_a1_names(void)
{
    printf("av1: patch-list buffer names\n");
    CHECK(avd_a1_buf_id("bitstream") == AVD_A1_BS && avd_a1_buf_id("out") == AVD_A1_OUT && avd_a1_buf_id("vp_fifo14") == AVD_A1_FIFO0 + 14 && avd_a1_buf_id("vp_fifo15") < 0);
    CHECK(avd_a1_buf_id("cdf_q3") == AVD_A1_CDFQ0 + 3 && avd_a1_buf_id("cdf_q4") < 0 && avd_a1_buf_id("cdf8") == AVD_A1_CDF0 + 8 && avd_a1_buf_id("cdf9") < 0 && avd_a1_buf_id("cdf") < 0);
    CHECK(avd_a1_buf_id("segmap0") == AVD_A1_SEG0 && avd_a1_buf_id("mv8") == AVD_A1_MV0 + 8 && avd_a1_buf_id("w_c18_2") == AVD_A1_WC18 + 2 && avd_a1_buf_id("w_c18_3") < 0);
    CHECK(avd_a1_buf_id("w_e28") == AVD_A1_WS0 && avd_a1_buf_id("w_15b8") == AVD_A1_WS0 + 9 && avd_a1_buf_id("w_1668") == AVD_A1_W1668 && avd_a1_buf_id("w_1669") < 0);
    CHECK(avd_a1_buf_id("ref_pic4") == (int)AVD_A1_PIC(4, 0) && avd_a1_buf_id("hdr_luma8") == (int)AVD_A1_PIC(8, 1) && avd_a1_buf_id("hdr_chroma0") == (int)AVD_A1_PIC(0, 2) && avd_a1_buf_id("ref_pic9") < 0);
    CHECK(AVD_A1_BUF_END <= AVD_SEQ_BUF_COUNT);
}

static void test_a1_cmd(const char *file)
{
    FILE *fh = fopen(file, "r");
    char line[1200];
    u32 nc = 0;
    printf("av1: M3 command words against the Python transcription of PrepareM3DecodeCommandAvx\n");
    if (!fh) { printf("  missing %s\n", file); g_fail++; return; }
    while (fgets(line, sizeof(line), fh)) {
        unsigned long long dva;
        unsigned seq, c0, c1, c2, o0, o1, o2, f18, f19, w570, w574, i, want[24], got[24];
        static u8 fp[0x1000];
        char *p;
        int adv = 0;
        if (line[0] == '#') continue;
        if (sscanf(line, "%llx %u %u %u %u %x %x %x %u %u %x %x %n", &dva, &seq, &c0, &c1, &c2, &o0, &o1, &o2, &f18, &f19, &w570, &w574, &adv) < 12 || !adv) continue;
        p = line + adv;
        for (i = 0; i < 24; i++) want[i] = (unsigned)strtoul(p, &p, 16);
        memset(fp, 0, sizeof(fp));
        st32t(fp + 4, 3); fp[0x1a] = (u8)c0; fp[0x1c] = (u8)c1; fp[0x1e] = (u8)c2; st32t(fp + 0x20, o0); st32t(fp + 0x24, o1); st32t(fp + 0x28, o2);
        fp[0x18] = (u8)f18; fp[0x19] = (u8)f19; st32t(fp + 0x570, w570); st32t(fp + 0x574, w574);
        avd_a1_build_cmd(got, fp, dva, seq, 0);
        CHECK(!memcmp(got, want, sizeof(got)));
        nc++;
    }
    fclose(fh);
    CHECK(nc >= 20);
}

static void test_a1_cdf_replay(const char *name)
{
    u32 n, k;
    struct avd_a1_cdfst st;
    printf("av1: CDF slot bookkeeping replay on job %s against the generator's CDF-in choices\n", name);
    if (load_a1(name, &n)) { printf("  missing job %s\n", name); g_fail++; return; }
    avd_a1_cdf_init(&st);
    for (k = 0; k < n; k++) {
        u32 blen = 0; void *blob = a1_blob_n(n, 0, &blen); const struct avd_a1_ctl *c = a1_ctl_of(blob, k);
        u32 cin = avd_a1_cdf_in(&st, c);
        CHECK(!avd_a1_ctl_check(c, 32, AVD_A1_POOL));
        CHECK(cin && (int)cin == a1_patch_buf(k, 0x290) && (int)cin == a1_patch_buf(k, 0x294) && (int)(AVD_A1_CDF0 + c->pool) == a1_patch_buf(k, 0x288));
        CHECK(avd_a1_cdf_idword(cin) == ((u32)(g_a1fd[k].head[0x570] | g_a1fd[k].head[0x571] << 8) >> 6 & 0x1f));
        avd_a1_cdf_done(&st, c, cin);
        free(blob);
    }
    /* unit rules */
    { struct avd_a1_cdfst s; struct avd_a1_ctl c; memset(&c, 0, sizeof(c)); avd_a1_cdf_init(&s); c.pool = 4; c.primary_slot = AVD_A1_NONE; c.qctx = 2; c.fe_update = 1; c.refresh = 0x05;
      CHECK(avd_a1_cdf_in(&s, &c) == AVD_A1_CDFQ0 + 2);
      avd_a1_cdf_done(&s, &c, AVD_A1_CDFQ0 + 2);
      CHECK(s.buf[0] == AVD_A1_CDF0 + 4 && s.buf[2] == AVD_A1_CDF0 + 4 && s.buf[1] == 0 && s.buf[7] == 0);
      c.primary_slot = 1; CHECK(avd_a1_cdf_in(&s, &c) == 0);                 /* nothing saved in slot 1 */
      c.primary_slot = 2; c.pool = 5; c.fe_update = 0; c.refresh = 0x02; CHECK(avd_a1_cdf_in(&s, &c) == AVD_A1_CDF0 + 4);
      avd_a1_cdf_done(&s, &c, AVD_A1_CDF0 + 4); CHECK(s.buf[1] == AVD_A1_CDF0 + 4);   /* no frame-end update: the slot keeps the CDF the frame loaded */
      CHECK(avd_a1_cdf_idword(AVD_A1_CDFQ0 + 3) == 0 && avd_a1_cdf_idword(AVD_A1_CDF0) == 1 && avd_a1_cdf_idword(AVD_A1_CDF0 + 8) == 9); }
}

static void test_a1_fp_pio(const char *name)
{
    u32 n, k;
    printf("av1: kernel PIO headers (job %s) against av1_fp.kernel_pio\n", name);
    if (load_a1(name, &n)) { g_fail++; return; }
    for (k = 0; k < n; k++) {
        static u8 fp[AVD_A1_FP_SIZE];
        u32 nw = g_a1fd[k].wun / AVD_A1_WU_SIZE, nt;
        memset(fp, 0, sizeof(fp));
        memcpy(fp, g_a1fd[k].head, g_a1fd[k].headn);
        memcpy(fp + AVD_A1_WU_BASE, g_a1fd[k].wu, g_a1fd[k].wun);
        avd_a1_fix_pio(fp, k % 6);
        nt = (fp[0x460] | fp[0x461] << 8) * (fp[0x462] | fp[0x463] << 8);
        CHECK(g_a1_exp[k] && g_a1_expn[k] == AVD_A1_WU_BASE + nw * AVD_A1_WU_SIZE && nt == nw);
        if (g_a1_exp[k]) {
            u32 p, bad = 0;
            for (p = 0; p < g_a1_expn[k]; p++) {   /* patched fields are placeholders in fp.exp and still unpatched here */
                u32 q, ign = 0;
                for (q = 0; q < g_a1fd[k].npatch; q++) if (p >= g_a1fd[k].patches[q].fp_off && p < g_a1fd[k].patches[q].fp_off + g_a1fd[k].patches[q].size) ign = 1;
                if (!ign && fp[p] != g_a1_exp[k][p]) bad++;
            }
            CHECK(bad == 0);
        }
    }
    { u8 fp[AVD_A1_FP_SIZE]; memset(fp, 0, sizeof(fp)); fp[0x1a] = 2; fp[0x460] = 2; fp[0x462] = 1; avd_a1_fix_pio(fp, 5);
      CHECK(ld32t(fp) == ((((5u * 0x188cu) + 0x270fcu) & 0x3fffcu) | 0x5700001u) && ld32t(fp + 0x674 + 0xc) == ((((5u * 0x188cu) + 0x27674u) & 0x3fffcu) | 0x40001u) &&
            ld32t(fp + 0x674 + 0x18) == 0 && ld32t(fp + AVD_A1_WU_BASE + 0x24) == (((5u * 0x188cu) + 0x276a4u) | 0x1c0001u) && ld32t(fp + AVD_A1_WU_BASE + 0x48) == 0 &&
            ld32t(fp + 0x578) == 0xdf1c29u && ld32t(fp + 0x65c) == 0x131d09u); }
}

static void test_a1_driver(const char *name)
{
    struct fake f; u32 len = 0, n, k, r, x, y, bad = 0, bpf, s, i; u8 *blob, *frames; struct avd_seq_out *out;
    u32 last_pic[AVD_A1_POOL], last_cdf[AVD_A1_POOL];
    printf("av1: job %s through the fake M3: fp bytes, command, references, motion-field sources, CDF chain, tile windows, dump, 6-slot ring, restore\n", name);
    if (load_a1(name, &n)) { printf("  missing job %s\n", name); g_fail++; return; }
    g_a1_fp_bad = g_a1_fp_tail_bad = g_a1_cmd_bad = 0;
    memset(g_a1_cdf_seen, 0, sizeof(g_a1_cdf_seen)); memset(g_a1_ref_tag, 0, sizeof(g_a1_ref_tag)); memset(g_a1_mf_tag, 0, sizeof(g_a1_mf_tag)); memset(g_a1_cdf_pre, 0xff, sizeof(g_a1_cdf_pre));
    a2_gate(&f);
    blob = a1_blob_n(n, AVD_A1_F_DUMP_CDF, &len);
    s = run_a1(blob, len, &out, &frames);
    if (s != AVD_ST_OK) printf("  status %u step %u frame %u msg %s\n", s, out->res.step, out->failed_frame, out->res.msg);
    CHECK(s == AVD_ST_OK && out->nframes_done == n && out->failed_frame == 0xffffffffu && D.state == AVD_S_STARTED);
    CHECK(f.n_dec == n && f.dart_fault == 0 && f.enable_ttbr_ok == 3 && f.enable_early == 0 && out->dart_levels == 2);
    bpf = g_a1q.out_bytes + AVD_A1_CDF;
    CHECK(out->bytes_per_frame == bpf && g_a1_cmd_bad == 0 && g_a1_fp_tail_bad == 0 && g_a1_fp_bad == 0);
    for (i = 0; i < AVD_A1_POOL; i++) last_pic[i] = last_cdf[i] = 0;
    for (k = 0; k < n; k++) {
        const struct avd_a1_ctl *c = a1_ctl_of(blob, k);
        u32 cin = (u32)a1_patch_buf(k, 0x290), want_seen, want_dump[2];
        CHECK(out->fr[k].status == AVD_ST_OK && out->fr[k].ack == 0 && out->fr[k].reply_valid && out->fr[k].seq == k % 6 && out->fr[k].ring == ((k + 1) & 7));
        for (r = 0; r < 7 && !c->intra; r++) {
            u32 want = last_pic[c->ref_pool[r]];
            if (g_a1_ref_tag[k][r] != want) printf("  frame %u ref %u: saw 0x%x want 0x%x\n", k, r, g_a1_ref_tag[k][r], want);
            CHECK(want && g_a1_ref_tag[k][r] == want);
        }
        for (r = 0; r < 3; r++) CHECK(g_a1_mf_tag[k][r] == (r < c->nmf ? last_pic[c->mf_pool[r]] : 0u) && (r >= c->nmf || last_pic[c->mf_pool[r]]));
        /* the CDF chain: a pool buffer was written (tag, what it saw) by the last frame with frame-end update that owned that pool slot; a default image is the plugin's */
        want_seen = cin >= AVD_A1_CDF0 ? last_cdf[cin - AVD_A1_CDF0] : ld32t(g_a1cdfs + (size_t)(cin - AVD_A1_CDFQ0) * AVD_A1_CDF);
        if (g_a1_cdf_seen[k] != want_seen) printf("  frame %u: CDF-in word 0x%x want 0x%x\n", k, g_a1_cdf_seen[k], want_seen);
        CHECK(cin >= AVD_A1_CDFQ0 && g_a1_cdf_seen[k] == want_seen && (cin < AVD_A1_CDF0 || want_seen));
        CHECK(g_a1_cdf_pre[k] == 0);   /* the driver clears the frame's own CDF buffer before the frame */
        want_dump[0] = c->fe_update ? A1_TAG(k + 1) : 0; want_dump[1] = c->fe_update ? want_seen : 0;
        CHECK(!memcmp(frames + (size_t)k * bpf + g_a1q.out_bytes, want_dump, 8));
        { u32 z = 0; for (i = 8; i < AVD_A1_CDF; i++) z |= frames[(size_t)k * bpf + g_a1q.out_bytes + i]; CHECK(z == 0); }
        for (y = 0; y < g_a1q.h; y++) for (x = 0; x < g_a1q.w; x++) bad += frames[(size_t)k * bpf + y * g_a1q.stride + x] != (u8)(PAT_Y(x, y) + k + 1);
        for (y = 0; y < g_a1q.h / 2; y++) for (x = 0; x < g_a1q.w; x++) bad += frames[(size_t)k * bpf + (size_t)g_a1q.stride * g_a1q.h + y * g_a1q.stride + x] != (u8)(PAT_C(x, y) + k + 1);
        last_pic[c->pool] = A1_TAG(k + 1);
        if (c->fe_update) last_cdf[c->pool] = A1_TAG(k + 1);
        { /* tile windows: the byte the fake read is the first byte of the tile in the frame's bitstream */
          u32 nw = g_a1fd[k].wun / AVD_A1_WU_SIZE, t;
          for (t = 0; t < nw && t < 4; t++) {
              u32 off = ld32t(g_a1fd[k].patches[0].fp_off ? (const u8 *)&g_a1fd[k].patches[0].fp_off : (const u8 *)&g_a1fd[k].patches[0].fp_off), p, o = 0, have = 0;
              (void)off;
              for (p = 0; p < g_a1fd[k].npatch; p++) if (g_a1fd[k].patches[p].fp_off == AVD_A1_WU_BASE + t * AVD_A1_WU_SIZE + 0x14) { o = (u32)g_a1fd[k].patches[p].addend; have = 1; }
              CHECK(have && o < g_a1fd[k].bsn && g_a1_tile_byte[k][t] == g_a1fd[k].bs[o]);
          }
        }
    }
    CHECK(bad == 0);
    CHECK(f.live == 0 && f.nmem == 0 && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u);
    for (k = 0; k < AVD_SEQ_BUF_COUNT; k++) CHECK(!out->dva[k] == !(k < AVD_A1_PIC0 ? (k < AVD_A1_CDF0 + g_a1q.npool || k >= AVD_A1_CDFQ0 + 4) && !(k >= AVD_A1_CDF0 + g_a1q.npool && k < AVD_A1_SEG0) &&
          !(k >= AVD_A1_SEG0 + g_a1q.npool && k < AVD_A1_MV0) && !(k >= AVD_A1_MV0 + g_a1q.npool && k < AVD_A1_WC18) : k < AVD_A1_PIC(g_a1q.npool, 0)));
    free(blob); free(out); free(frames);
    CHECK(avd_power_restore(&D, &R) == AVD_ST_OK && f.ps == PS_OFF && f.n_avd_while_off == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

static void test_a1_validate(void)
{
    struct fake f; u32 len = 0, n, before; u8 *blob; struct avd_a1_job j; struct avd_a1_in *in; struct avd_a1_frame *fr; struct avd_a1_plan plan; struct avd_a1_ctl *c1;
    struct avd_seq_out *out; u8 *frames;
    printf("av1: input refusals (header, plan, sections, ctl, patches, fp checks) touch no hardware and keep no memory\n");
    if (load_a1("mv", &n)) { g_fail++; return; }
#define A1MUT(stmt, want) do { blob = a1_blob_n(4, 0, &len); in = (struct avd_a1_in *)(void *)blob; \
        fr = (struct avd_a1_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(*in))); c1 = (struct avd_a1_ctl *)(void *)(blob + fr[1].ctl_off); (void)in; (void)fr; (void)c1; stmt; \
        { const char *why = NULL; int sp = avd_a1_split(blob, len, &j); if (!sp) why = avd_a1_validate(&j, &plan); \
          CHECK(sp != 0 || why != NULL); if (want[0] && !sp) { CHECK(why && strstr(why, want)); if (!why || !strstr(why, want)) printf("  got: %s\n", why ? why : "(accepted)"); } } \
        free(blob); } while (0)
    { const char *why; blob = a1_blob_n(4, 0, &len); CHECK(avd_a1_split(blob, len, &j) == 0); why = avd_a1_validate(&j, &plan); if (why) printf("  baseline refused: %s\n", why); CHECK(!why); free(blob); }
    A1MUT(in->magic = 1, "");
    A1MUT(in->nframes = 65, "");
    A1MUT(in->npool = 0, "plan");
    A1MUT(in->npool = 10, "plan");
    A1MUT(in->flags = 0x100, "flag");
    A1MUT(in->w = 5, "plan");
    A1MUT(in->sb128 = 2, "plan");
    A1MUT(in->out_size += 1, "out_size");
    A1MUT((in->poke_n = 1, in->poke_off[0] = 0x674), "poke");
    A1MUT(in->reserved[1] = 1, "reserved");
    A1MUT(in->cdf_off = len, "CDF images");
    A1MUT(fr[1].head_off = len, "head");
    A1MUT(fr[1].wu_size = 0x25, "work-unit");
    A1MUT(fr[3].bs_size = in->bs_max + 1, "bitstream");
    A1MUT(fr[0].reserved[2] = 1, "reserved");
    A1MUT(fr[1].ctl_size = 31, "control block");
    A1MUT(c1->pool = 9, "out of range");
    A1MUT(c1->qctx = 4, "out of range");
    A1MUT(c1->ref_pool[2] = c1->pool, "reference pool");
    A1MUT(c1->ref_pool[0] = AVD_A1_NONE, "reference pool");
    A1MUT(c1->nmf = 4, "out of range");
    A1MUT(c1->seg_cur = 8, "segment-map");
    A1MUT(c1->reserved[3] = 1, "reserved");
    A1MUT(((struct avd_a1_ctl *)(void *)(blob + fr[0].ctl_off))->nmf = 1, "intra");
    A1MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].fp_off = 0x5000, "outside the fp head");
    A1MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].buf = AVD_A1_PIC(9, 0), "not allocated");
    A1MUT(((struct avd_patch *)(void *)(blob + fr[1].patch_off))[3].addend = 1u << 30, "addend");
#undef A1MUT
    a2_gate(&f); before = f.n_avd_access;
    blob = a1_blob_n(4, 0, &len); ((struct avd_a1_in *)(void *)blob)->npool = 10;
    CHECK(run_a1(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 1 && f.n_avd_access == before && f.nalloc == 0);
    free(blob); free(out); free(frames);
    { u32 q; struct avd_a1_plan p0, p1;   /* BIG_WORK only grows the ten session work buffers */
      blob = a1_blob_n(4, 0, &len); CHECK(avd_a1_split(blob, len, &j) == 0 && !avd_a1_validate(&j, &p0)); free(blob);
      blob = a1_blob_n(4, AVD_A1_F_BIG_WORK, &len); CHECK(avd_a1_split(blob, len, &j) == 0 && !avd_a1_validate(&j, &p1)); free(blob);
      for (q = 0; q < AVD_SEQ_BUF_COUNT; q++) CHECK(p1.size[q] == ((q >= AVD_A1_WS0 && q < AVD_A1_WS0 + 10) ? 4 * p0.size[q] : p0.size[q])); }
    /* the pre-pass refuses a frame whose fp fields do not match the buffers or the CDF replay: nothing touches the DART, nothing is freed twice */
#define A1PRE(stmt, want, frame) do { blob = a1_blob_n(4, 0, &len); in = (struct avd_a1_in *)(void *)blob; \
        fr = (struct avd_a1_frame *)(void *)(blob + AVD_DEC_ALIGN8(sizeof(*in))); (void)in; (void)fr; stmt; \
        { struct avd_a1_job jj; CHECK(avd_a1_split(blob, len, &jj) == 0 && avd_a1_validate(&jj, &plan) == 0); } \
        CHECK(run_a1(blob, len, &out, &frames) == AVD_ST_INPUT && out->res.step == 4 && out->failed_frame == (frame) && strstr(out->res.msg, want)); \
        if (!strstr(out->res.msg, want)) printf("  got: %s\n", out->res.msg); \
        CHECK(f.live == 0 && f.n_dec == 0 && f.avd[0x1020c00 / 4] == 0 && D.state == AVD_S_STARTED); \
        free(blob); free(out); free(frames); } while (0)
#define CTL(k) ((struct avd_a1_ctl *)(void *)(blob + fr[k].ctl_off))
    A1PRE(CTL(2)->ref_pool[0] = (u8)((CTL(2)->ref_pool[0] + 1) % 4), "does not name the buffer", 2);          /* control block and fp disagree about a reference */
    A1PRE(CTL(1)->pool = 3, "does not name the buffer", 1);
    A1PRE(CTL(1)->primary_slot = 6, "does not name the buffer", 1);                                                        /* the primary slot holds nothing */
    A1PRE(CTL(2)->fe_update ^= 1, "0x568", 2);                                                                   /* frame-end update flag against fp 0x568 */
    A1PRE(CTL(1)->seg_prev = 0, "does not name the buffer", 1);
    A1PRE(fr[1].wu_size = 2 * AVD_A1_WU_SIZE, "work-unit", 1);
    A1PRE(((struct avd_patch *)(void *)(blob + fr[0].patch_off))[2].buf = AVD_A1_FIFO0 + 5, "does not name the buffer", 0);   /* a FIFO field points into another FIFO */
    A1PRE({ struct avd_patch *pp = (struct avd_patch *)(void *)(blob + fr[1].patch_off); u32 q;
              for (q = 0; q < fr[1].npatch; q++) if (pp[q].fp_off == 0x350 || pp[q].fp_off == 0x354) pp[q].addend += 0x100; }, "does not name the buffer", 1);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x20, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 0x2000), "fp work-unit", 0);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x4, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 2), "codec", 0);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x2c, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 0x0fff0fff), "picture size", 0);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x570, in->poke_mask[0] = 0x7c0, in->poke_val[0] = 0x7c0), "0x570", 0);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x574, in->poke_mask[0] = 0x1f, in->poke_val[0] = 0x1f), "0x574", 0);
    A1PRE((in->poke_n = 1, in->poke_off[0] = 0x24c, in->poke_mask[0] = 0xffffffffu, in->poke_val[0] = 0x200000), "FIFO size", 0);
#undef CTL
    fake_free(&f);
}

static void test_a1_poke_and_failures(void)
{
    struct fake f; u32 len = 0, n, s; u8 *blob, *frames; struct avd_seq_out *out; struct avd_a1_in *in;
    printf("av1: pokes, failed ack (stop / KEEP_GOING keeps the CDF replay going), no reply (hard: halt, restore, free), order\n");
    if (load_a1("mfmv", &n)) { g_fail++; return; }
    fake_init(&f, 0x44, PS_OFF); dev_for(&f);
    blob = a1_blob_n(4, 0, &len);
    CHECK(run_a1(blob, len, &out, &frames) == AVD_ST_ORDER && f.nalloc == 0);
    free(out); free(frames); fake_free(&f);
    a2_gate(&f);
    in = (struct avd_a1_in *)(void *)blob; in->poke_n = 1; in->poke_off[0] = 0x18; in->poke_mask[0] = 0xffff; in->poke_val[0] = 0;   /* open item: fp 0x18 / 0x19 = 0 */
    g_a1_cmd_bad = 0; g_a1_fp_bad = 0; { u32 k; for (k = 0; k < 64; k++) { free(g_a1_exp[k]); g_a1_exp[k] = NULL; } }
    s = run_a1(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && out->nframes_done == 4 && g_a1_cmd_bad == 0 && (out->cmd0[4] & 3) == 0);
    free(out); free(frames);
    in->poke_n = 0;
    s = run_a1(blob, len, &out, &frames);
    CHECK(s == AVD_ST_OK && (out->cmd0[4] & 3) == 3);
    free(out); free(frames); free(blob);
    f.n_dec = 0; f.fail_dec = 2; f.fail_mode = 2;
    blob = a1_blob_n(4, 0, &len);
    s = run_a1(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 2 && out->failed_frame == 1 && out->fr[1].ack == 2 && out->fr[1].reply[6] == 0x1234 && f.n_dec == 2);
    CHECK(D.state == AVD_S_STARTED && f.live == 0 && f.avd[0x1020c00 / 4] == 0 && !(out->res.flags & AVD_FL_RESTORED));
    free(out); free(frames); free(blob);
    f.n_dec = 0;
    blob = a1_blob_n(4, AVD_A1_F_KEEP_GOING, &len);
    s = run_a1(blob, len, &out, &frames);
    CHECK(s == AVD_ST_REPLY && out->nframes_done == 4 && out->failed_frame == 1 && out->fr[2].status == AVD_ST_OK && out->fr[3].status == AVD_ST_OK && f.n_dec == 4 && f.live == 0);
    free(out); free(frames); free(blob);
    f.n_dec = 0; f.fail_dec = 3; f.fail_mode = 1;
    blob = a1_blob_n(4, 0, &len);
    s = run_a1(blob, len, &out, &frames);
    CHECK(s == AVD_ST_TIMEOUT && out->nframes_done == 2 && out->failed_frame == 2 && out->res.step == 7 && (out->res.flags & AVD_FL_RESTORED) && D.state == AVD_S_NEW);
    CHECK(f.live == 0 && f.mcpu_ctl_last == 0xe && f.ps == PS_OFF && f.avd[0x1020c00 / 4] == 0 && f.avd[0x1021400 / 4] == 0x336f7bf4u && D.violations == 0);
    free(out); free(frames); free(blob);
    fake_free(&f);
}


/* ---- B1 part 2: one node-1 decode job end to end on the dart-avd0 mirror (agx_avd_mirror.c + avd_mirror_frame) with the fake M3 ---- */
#include "../agx_avd_mirror.h"
struct mx { u64 va, pa, bytes; };
struct mproc { struct mx e[64]; unsigned n; };
static int m_find(void *c, u64 va, struct agx_avd_ext *o, u64 *next)
{
    struct mproc *p = c;
    unsigned i;
    u64 best = AGX_AVD_MT_NONE;
    for (i = 0; i < p->n; i++) {
        if (va >= p->e[i].va && va < p->e[i].va + p->e[i].bytes) { o->va = p->e[i].va; o->pa = p->e[i].pa; o->bytes = p->e[i].bytes; return 1; }
        if (p->e[i].va > va && p->e[i].va < best) best = p->e[i].va;
    }
    *next = best;
    return 0;
}
static struct fake *g_mf;
static u64 *m_tbl_alloc(void *c, u64 *pa) { (void)c; return f_dma_alloc(g_mf, 0x4000, pa); }
static void m_tbl_free(void *c, u64 *va, u64 pa) { (void)c; (void)pa; f_dma_free(g_mf, va, 0x4000); }
static void *m_mem_alloc(void *c, size_t n) { (void)c; return calloc(1, n); }
static void m_mem_free(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }
static const struct agx_avd_mops g_mops = {NULL, m_tbl_alloc, m_tbl_free, m_mem_alloc, m_mem_free};
static u64 m_va(u32 id) { return (id & 1 ? 0x20000000000ull : 0x800000000ull) + (u64)id * 0x2000000ull; } /* below and above 1 TiB: both walk 3 levels */

/* the private data of a node-1 job from the A3 vector: the fp with the patches resolved to the process VAs (FIFO patches skipped: kernel-owned) */
static u8 *m_job(const u64 *va, u32 *len, u64 status_va)
{
    u8 *fp = calloc(1, AVD_FP_MAX), *j;
    u32 i, ns, nw, off;
    memcpy(fp, g_fp, g_fpn);
    for (i = 0; i < g_job.npatch; i++)
        if (g_job.patches[i].buf < AVD_BUF_FIFO0) CHECK(avd_apply_patch(fp, g_fpn, &g_job.patches[i], va[g_job.patches[i].buf]) == 0);
    ns = fp[0x1a] | fp[0x1b] << 8; nw = fp[0x1c] | fp[0x1d] << 8;
    *len = AGX_AVD_H264_BYTES(0, ns, nw);
    j = calloc(1, *len);
    st32t(j, AGX_AVD_JOB_MAGIC); st32t(j + 4, 1); st32t(j + 8, *len); st32t(j + 12, AGX_AVD_CODEC_H264);
    st32t(j + 32, AGX_AVD_H264_HEAD); st32t(j + 36, ns); st32t(j + 40, nw);
    st32t(j + 48, (u32)va[AVD_BUF_BITSTREAM]); st32t(j + 52, (u32)(va[AVD_BUF_BITSTREAM] >> 32)); st32t(j + 56, g_bsn);
    st32t(j + 64, (u32)status_va); st32t(j + 68, (u32)(status_va >> 32)); st32t(j + 72, 0xc0ffee);
    off = 96;
    memcpy(j + off, fp, AGX_AVD_H264_HEAD + ns * AGX_AVD_H264_SLICE);
    memcpy(j + off + AGX_AVD_H264_HEAD + ns * AGX_AVD_H264_SLICE, fp + AGX_AVD_H264_WU_BASE, nw * AGX_AVD_H264_WU);
    free(fp);
    return j;
}

static u32 m_run(struct avd_dev *d, struct agx_avd_mtree *t, u8 *kfp, u64 kfp_pa, u32 *dh, u32 *dw, const u8 *priv, u32 len, struct mproc *pr, int bind,
                 struct avd_mframe *mf, const char **msg)
{
    struct agx_avd_h264_view v;
    struct agx_avd_mapctx mc = {m_find, pr};
    u32 why = agx_avd_h264_parse(priv, len, &v);
    (void)kfp_pa;
    if (why) return 0x100 | why;
    why = agx_avd_h264_build(&v, kfp, dh, dw, d->seq, agx_avd_mapped, &mc, msg);
    if (why) return 0x100 | why;
    memset(mf, 0, sizeof(*mf));
    mf->ttbr = agx_avd_mt_ttbr(t); mf->bind = (u32)bind; mf->tunables = (u32)bind; mf->fp = kfp; mf->fp_dva = AGX_AVD_KVA_FP; mf->timeout_ms = 100;
    return avd_mirror_frame(d, mf);
}

static void test_mirror_e2e(void)
{
    struct fake f;
    struct agx_avd_mtree ta, tb;
    struct mproc pa, pb;
    struct avd_mframe mf;
    struct agx_avd_status st;
    u64 va[AVD_BUF_COUNT] = {0}, pa_[AVD_BUF_COUNT] = {0}, kfp_pa, fifo_pa[15], spa, x;
    u8 *host[AVD_BUF_COUNT] = {0}, *kfp, *fifo[15], *priv, *sbuf;
    u32 i, len, s, dh = 0, dw = 0, sz[AVD_BUF_COUNT];
    int ch;
    const char *msg = NULL;
    printf("B1 part 2: node-1 decode job on the dart-avd0 mirror (DVA = process GPU VA, 3 levels), isolation, flush, refusals\n");
    a2_gate(&f);
    g_mf = &f;
    memset(&pa, 0, sizeof(pa)); memset(&pb, 0, sizeof(pb));
    CHECK(agx_avd_mt_init(&ta, &g_mops) == 0 && agx_avd_mt_init(&tb, &g_mops) == 0);
    /* kernel range: fp + 15 FIFOs, the same pages in both trees */
    kfp = f_dma_alloc(&f, AGX_AVD_KFP_BYTES, &kfp_pa);
    CHECK(kfp && agx_avd_mt_map_kernel(&ta, AGX_AVD_KVA_FP, kfp_pa, AGX_AVD_KFP_BYTES) == 0 && agx_avd_mt_map_kernel(&tb, AGX_AVD_KVA_FP, kfp_pa, AGX_AVD_KFP_BYTES) == 0);
    for (i = 0; i < 15; i++) {
        fifo[i] = f_dma_alloc(&f, AGX_AVD_KFIFO_BYTES, &fifo_pa[i]);
        CHECK(fifo[i] && agx_avd_mt_map_kernel(&ta, AGX_AVD_KVA_FIFO(i), fifo_pa[i], AGX_AVD_KFIFO_BYTES) == 0);
    }
    CHECK(AGX_AVD_KVA_FIFO(14) + AGX_AVD_KFIFO_BYTES <= AGX_AVD_KVA_BASE + AGX_AVD_KVA_SIZE);
    CHECK(agx_avd_mt_map_kernel(&ta, 0x1000000000ull, kfp_pa, 0x4000) == -1); /* only inside the kernel range */
    /* process A's allocations: every buffer of the A3 job except fp / FIFOs, at VAs below and above 1 TiB, synced as UPDATE_PAGE_TABLE would */
    for (i = 1; i < AVD_BUF_FIFO0; i++) {
        sz[i] = i == AVD_BUF_BITSTREAM ? g_bsn + AVD_BS_PAD : g_job.buf_size[i];
        if (!sz[i]) continue;
        sz[i] = (sz[i] + 0x3fff) & ~0x3fffu;
        host[i] = f_dma_alloc(&f, sz[i], &pa_[i]);
        va[i] = m_va(i);
        pa.e[pa.n].va = va[i]; pa.e[pa.n].pa = pa_[i]; pa.e[pa.n].bytes = sz[i]; pa.n++;
        ch = 0;
        CHECK(agx_avd_mt_sync(&ta, va[i], sz[i], m_find, &pa, &ch) == 0 && ch == 0);
    }
    sbuf = f_dma_alloc(&f, 0x4000, &spa);
    pa.e[pa.n].va = 0x900000000ull; pa.e[pa.n].pa = spa; pa.e[pa.n].bytes = 0x4000; pa.n++;
    ch = 0;
    CHECK(agx_avd_mt_sync(&ta, 0x900000000ull, 0x4000, m_find, &pa, &ch) == 0);
    memcpy(host[AVD_BUF_BITSTREAM], g_bs, g_bsn);
    CHECK(agx_avd_mt_get(&ta, va[AVD_BUF_OUT] + 0x123, &x) == 0 && x == pa_[AVD_BUF_OUT] + 0x123);
    CHECK(agx_avd_mt_get(&tb, va[AVD_BUF_OUT], &x) != 0);                         /* process B never sees A's pages */
    CHECK(agx_avd_mt_get(&ta, AGX_AVD_KVA_FP, &x) == 0 && x == kfp_pa);

    /* job 1: bind (TTBR of SIDs 0-2, TCR 1|8, tunables, streams on), decode, status record */
    priv = m_job(va, &len, 0x900000000ull + 0x40);
    s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 1, &mf, &msg);
    if (s != AVD_ST_OK) printf("  job 1: status 0x%x (%s) core msg %s\n", s, msg ? msg : "-", mf.res.msg);
    CHECK(s == AVD_ST_OK && mf.bound == 1 && mf.ack == 0 && mf.reply_valid);
    CHECK(f.n_dec == 1 && f.dart_fault == 0 && f.slice_ok && f.out_written && f.levels == 3);
    CHECK(nv12_pattern_ok(host[AVD_BUF_OUT]));                                    /* the M3 wrote into the process's own output allocation */
    CHECK(f.avd[0x1021400 / 4] == agx_avd_mt_ttbr(&ta) && f.avd[0x1021408 / 4] == agx_avd_mt_ttbr(&ta) && f.avd[0x1021000 / 4] == 9u && (f.avd[0x1020c00 / 4] & 7u) == 7u);
    CHECK(f.fp_seen[4] == 1 && f.fp_seen[0] == 0xfd);                              /* KMD-owned fields as the M3 saw them: codec, slot-0 PIO header */
    { const u8 *fp = f.fp_seen; u64 a = ((u64)(ld32t(fp + 0x268) & 0x3ff) << 32) | (ld32t(fp + 0x5c) & ~0xffu);
      CHECK(a == AGX_AVD_KVA_FIFO(0) && ld32t(fp + 0x98) == AGX_AVD_KFIFO_BYTES); }
    agx_avd_status_fill(&st, 7, 0xc0ffee, 0, s, mf.ack, mf.reply, mf.seq, mf.poll_us);
    CHECK(st.magic == AGX_AVD_STATUS_MAGIC && st.status == AGX_AVD_ST_OK && st.fence == 7 && st.cookie == 0xc0ffee && st.ack == 0);
    free(priv);

    /* job 2: same process, no rebind: the TLB is flushed before the kick; the next M3 slot */
    f.n_flush = 0;
    memset(host[AVD_BUF_OUT], 0, sz[AVD_BUF_OUT]);
    priv = m_job(va, &len, 0);
    s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 0, &mf, &msg);
    CHECK(s == AVD_ST_OK && mf.bound == 0 && f.n_flush == 3 && f.n_dec == 2 && ((f.last_cmd[1] >> 16) & 0x3f) == 1 && nv12_pattern_ok(host[AVD_BUF_OUT]));

    /* the validation, before the hardware (n_dec unchanged): unmapped output, kernel-range pointer, bitstream, DRM, counts */
    { unsigned n0 = f.n_dec; struct mx keep = pa.e[1]; u8 *p2; u32 l2;
      for (i = 0; i < pa.n; i++) if (pa.e[i].va == va[AVD_BUF_OUT]) { keep = pa.e[i]; pa.e[i].bytes = 0; }
      ch = 0;
      CHECK(agx_avd_mt_sync(&ta, va[AVD_BUF_OUT], sz[AVD_BUF_OUT], m_find, &pa, &ch) == 0 && ch == 1);   /* unmap: translations removed -> flush */
      CHECK(agx_avd_mt_get(&ta, va[AVD_BUF_OUT], &x) != 0);
      s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 0, &mf, &msg);
      CHECK(s == (0x100 | AGX_AVD_JOB_E_VA) && msg && strstr(msg, "not mapped"));
      for (i = 0; i < pa.n; i++) if (pa.e[i].va == va[AVD_BUF_OUT]) pa.e[i] = keep;
      ch = 0;
      CHECK(agx_avd_mt_sync(&ta, va[AVD_BUF_OUT], sz[AVD_BUF_OUT], m_find, &pa, &ch) == 0 && ch == 0);   /* remap: no translation removed */
      /* output pointed into the kernel range (the fp buffer) */
      p2 = malloc(len); memcpy(p2, priv, len); l2 = len;
      st32t(p2 + 96 + 0x258, (u32)AGX_AVD_KVA_FP); st32t(p2 + 96 + 0x3e8, (u32)(AGX_AVD_KVA_FP >> 32));
      s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg);
      CHECK(s == (0x100 | AGX_AVD_JOB_E_VA) && msg && strstr(msg, "kernel range"));
      memcpy(p2, priv, len); p2[96 + 0x450] = 1;
      CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg) == (0x100 | AGX_AVD_JOB_E_DRM));
      memcpy(p2, priv, len); st32t(p2 + 52, (u32)((va[AVD_BUF_BITSTREAM] + 0x100000000ull) >> 32));
      CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg) == (0x100 | AGX_AVD_JOB_E_BITSTREAM));
      memcpy(p2, priv, len); st32t(p2 + 56, 4);                                     /* slice window leaves a 4-byte bitstream */
      s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg);
      CHECK(s == (0x100 | AGX_AVD_JOB_E_FP) || s == (0x100 | AGX_AVD_JOB_E_VA));
      memcpy(p2, priv, len); p2[96 + 0x1a] ^= 2;
      CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg) == (0x100 | AGX_AVD_JOB_E_FP));
      memcpy(p2, priv, len); st32t(p2 + 8, len - 4);
      CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg) == (0x100 | AGX_AVD_JOB_E_SIZE));
      memcpy(p2, priv, len); st32t(p2 + 64, 0x900000ffcull & 0xffffffffu); st32t(p2 + 68, 0x9);
      CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, p2, l2, &pa, 0, &mf, &msg) == (0x100 | AGX_AVD_JOB_E_STATUS_VA));
      free(p2);
      CHECK(f.n_dec == n0); }

    /* context switch: process B's tree bound, A's job (A's VAs) faults in the DART: isolation by the tree, a clean ack 2; then A again */
    s = m_run(&D, &tb, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 1, &mf, &msg);
    CHECK(s == AVD_ST_REPLY && mf.ack == 2 && f.dart_fault > 0 && f.avd[0x1021400 / 4] == agx_avd_mt_ttbr(&tb));
    agx_avd_status_fill(&st, 9, 0, 0, s, mf.ack, mf.reply, mf.seq, 0);
    CHECK(st.status == AGX_AVD_ST_FAILED && st.err_status == 0x1234);
    f.dart_fault = 0;
    memset(host[AVD_BUF_OUT], 0, sz[AVD_BUF_OUT]);
    s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 1, &mf, &msg);
    CHECK(s == AVD_ST_OK && f.dart_fault == 0 && nv12_pattern_ok(host[AVD_BUF_OUT]));

    /* no reply: M3 halted, power restored (R3); the next job needs the cold sequence */
    f.dec_mode = 1;
    s = m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 0, &mf, &msg);
    CHECK(s == AVD_ST_TIMEOUT && f.ps == PS_OFF && D.state != AVD_S_STARTED);
    agx_avd_status_fill(&st, 10, 0, 0, s, mf.ack, NULL, mf.seq, 0);
    CHECK(st.status == AGX_AVD_ST_TIMEOUT && st.ack == 0xffffffffu);
    CHECK(m_run(&D, &ta, kfp, kfp_pa, &dh, &dw, priv, len, &pa, 0, &mf, &msg) == AVD_ST_ORDER);
    f.dec_mode = 0;
    free(priv);
    (void)sbuf;
    agx_avd_mt_fini(&ta); agx_avd_mt_fini(&tb);
    for (i = 1; i < AVD_BUF_FIFO0; i++) if (host[i]) f_dma_free(&f, host[i], sz[i]);
    for (i = 0; i < 15; i++) f_dma_free(&f, fifo[i], AGX_AVD_KFIFO_BYTES);
    f_dma_free(&f, kfp, AGX_AVD_KFP_BYTES);
    f_dma_free(&f, sbuf, 0x4000);
    CHECK(f.live == 0 && D.violations == 0 && f.n_other == 0);
    fake_free(&f);
}

int main(int argc, char **argv)
{
    unsigned vi;
    g_data = argc > 1 ? argv[1] : "obj-data";
    g_seqdir = argc > 2 ? argv[2] : "obj-seq";
    g_v9base = argc > 3 ? argv[3] : "obj-v9";
    if (getenv("AVD_V9_ADHOC")) {   /* run only the probability + driver tests on the jobs "fp" and "q16" of the given directory (ad-hoc jobs, e.g. multi-tile / show_existing streams) */
        test_v9_probs("fp"); test_v9_driver("fp"); test_v9_probs("q16"); test_v9_driver("q16");
        printf("%d checks, %d failed\n", g_checks, g_fail);
        return g_fail ? 1 : 0;
    }
    load_job();
    load_seq();
    test_tunables_generated();
    test_power_read_only_pmgr();
    test_no_avd_before_on();
    test_order_after_power();
    test_happy_and_restore();
    test_already_on_no_writes();
    test_power_stuck_restores();
    test_parent_stuck();
    test_identity_fail_restores();
    test_fw_refusals();
    test_m3_no_boot();
    test_no_reply();
    test_power_lost_midway();
    test_dart_tables();
    test_patch_and_cmd();
    test_validate_and_job();
    test_decode_happy();
    test_decode_levels();
    test_decode_fp_dva_check();
    test_decode_failures();
    test_mirror_e2e();
    test_seq_parse();
    test_seq_validate();
    test_seq_ref_check();
    test_seq_happy();
    test_seq_40_commands();
    test_seq_irq_mode();
    test_seq_failures();
    {   char gp[600];
        snprintf(gp, sizeof(gp), "%s/golden.txt", g_v9base);
        test_v9_golden(gp);
        for (vi = 0; vi < sizeof(g_v9names) / sizeof(g_v9names[0]); vi++) { test_v9_probs(g_v9names[vi]); test_v9_driver(g_v9names[vi]); }
        test_v9_fp_pio();
        test_v9_validate();
        test_v9_poke_and_failures();
    }
    {   char gp[600]; unsigned ai;
        g_a1base = argc > 4 ? argv[4] : "obj-a1";
        snprintf(gp, sizeof(gp), "%s/plan.txt", g_a1base); test_a1_plan(gp);
        test_a1_names();
        snprintf(gp, sizeof(gp), "%s/cmd.txt", g_a1base); test_a1_cmd(gp);
        for (ai = 0; ai < sizeof(g_a1names) / sizeof(g_a1names[0]); ai++) { test_a1_cdf_replay(g_a1names[ai]); test_a1_fp_pio(g_a1names[ai]); test_a1_driver(g_a1names[ai]); }
        test_a1_validate();
        test_a1_poke_and_failures();
    }
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
