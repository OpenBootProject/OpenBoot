// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Render replay: container reader, placement, relocation, knob and mirror fill. See agx_render_replay.h. Pure code. */
#include "agx_render_replay.h"

static uint32_t r32(const uint8_t *b, size_t o) { return b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24; }
static uint64_t r64(const uint8_t *b, size_t o) { return r32(b, o) | (uint64_t)r32(b, o + 4) << 32; }
static void w32(uint8_t *b, size_t o, uint32_t v)
{
    b[o] = (uint8_t)v;
    b[o + 1] = (uint8_t)(v >> 8);
    b[o + 2] = (uint8_t)(v >> 16);
    b[o + 3] = (uint8_t)(v >> 24);
}
static void w64(uint8_t *b, size_t o, uint64_t v)
{
    w32(b, o, (uint32_t)v);
    w32(b, o + 4, (uint32_t)(v >> 32));
}

/* ---- ESL absolute-VA pair: two 8-byte LoadImmediate32 {op, b1, b2, b3, data le32}; half v: v[6:0] = b1 & 0x7f, v[10:7] = data[4:1], v[12:11] = data[11:10],
 * v[24:13] = data[27:16], v[31:25] = b3 >> 1 (openboot-windows-drivers/tools/agxcap/esl_va.py; decoded 2026-11-18 from the user driver's loadAbsolute). The long form is always valid. ---- */
static uint32_t esl_half_get(const uint8_t *p)
{
    uint32_t d = r32(p, 4);

    return (uint32_t)(p[1] & 0x7f) | ((d >> 1) & 0xf) << 7 | ((d >> 10) & 3) << 11 | ((d >> 16) & 0xfff) << 13 | (uint32_t)(p[3] >> 1) << 25;
}

static void esl_half_set(uint8_t *p, uint32_t v)
{
    p[1] = (uint8_t)(0x80 | (v & 0x7f));
    p[3] = (uint8_t)((v >> 24) & 0xfe);
    w32(p, 4, ((v >> 7) & 0xf) << 1 | ((v >> 11) & 3) << 10 | ((v >> 13) & 0xfff) << 16);
}

uint64_t agx_esl_pair_get(const uint8_t *p) { return esl_half_get(p) | (uint64_t)esl_half_get(p + 8) << 32; }

void agx_esl_pair_set(uint8_t *p, uint64_t va)
{
    esl_half_set(p, (uint32_t)va);
    esl_half_set(p + 8, (uint32_t)(va >> 32));
}

/* ---- VDM6: the program address of a 0x4000002e stream command (render-recipe-report.md, 2026-11-20): bits 27:0 of the word at +4 = (VA - 2^40) >> 6, an
 * offset from the data-heap (USC) base 2^40; byte 0 of the word at +0 is a flag byte, not address bits: 0x40 in the two fast-clear launches of r_clear /
 * r2_clrsz_64x64, 0x00 in r2_t0's vertex launch, both naming 0x10000128000 (C). The older reading ((byte 0 << 28 | low) << 6) gives the same VA for the clears
 * only. Targets must lie in [2^40, 2^40 + 2^34). ---- */
uint64_t agx_rpl_vdm6_get(const uint8_t *p) { return (1ull << 40) + ((uint64_t)(r32(p, 4) & 0x0fffffffu) << 6); }

void agx_rpl_vdm6_set(uint8_t *p, uint64_t va) { w32(p, 4, (r32(p, 4) & 0xf0000000u) | ((uint32_t)((va - (1ull << 40)) >> 6) & 0x0fffffffu)); }

/* ---- SHDR: the 10-byte shader-load instruction of an ESL program (AGX3 MC opcode 12942): byte 0 = 0x07 | VA bits 7:6, byte 1 = VA bits 15:8, bytes 6..9 =
 * VA bits 47:16 (the encoder of Apple's libLLVM under emulation, render-recipe-report.md). ---- */
uint64_t agx_rpl_shdr_get(const uint8_t *p) { return (uint64_t)(p[0] & 0xc0) | (uint64_t)p[1] << 8 | (uint64_t)r32(p, 6) << 16; }

void agx_rpl_shdr_set(uint8_t *p, uint64_t va)
{
    p[0] = (uint8_t)((p[0] & 0x3f) | (va & 0xc0));
    p[1] = (uint8_t)(va >> 8);
    w32(p, 6, (uint32_t)(va >> 16));
}

/* ---- JMP: the 10-byte MC opcode 476 that closes the fast-clear launch programs with an absolute 2-aligned heap address (render-recipe-report.md): address bit
 * b (1..47) at instruction bit agx_jmp_pos[b - 1] (each address bit flipped through Apple's encoder under emulation). ---- */
static const uint8_t agx_jmp_pos[47] = {7,  12, 13, 14, 17, 19, 21, 22, 23, 8,  9,  10, 11, 28, 32, 33, 34, 35, 36, 48, 49, 50, 51, 52,
                                        53, 54, 55, 56, 57, 58, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78};

uint64_t agx_rpl_jmp_get(const uint8_t *p)
{
    uint64_t va = 0;

    for (unsigned i = 0; i < 47; i++)
        va |= (uint64_t)((p[agx_jmp_pos[i] >> 3] >> (agx_jmp_pos[i] & 7)) & 1) << (i + 1);
    return va;
}

void agx_rpl_jmp_set(uint8_t *p, uint64_t va)
{
    for (unsigned i = 0; i < 47; i++) {
        uint8_t m = (uint8_t)(1u << (agx_jmp_pos[i] & 7));

        p[agx_jmp_pos[i] >> 3] = (uint8_t)(((va >> (i + 1)) & 1) ? (p[agx_jmp_pos[i] >> 3] | m) : (p[agx_jmp_pos[i] >> 3] & ~m));
    }
}

/* ---- container ---- */
agx_status agx_rpl_open(struct agx_rpl *r, const void *img, size_t len)
{
    static const char magic[8] = {'A', 'G', 'X', 'R', 'P', 'L', '0', '1'};
    const uint8_t *b = img;

    if (!r || !img || len < AGX_RPL_HDR || len > 0xffffffffu)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)magic[i])
            return AGX_EINVAL;
    if (r32(b, 8) != 1)
        return AGX_EINVAL;
    r->img = b;
    r->len = (uint32_t)len;
    r->nseg = r32(b, 0x10);
    r->nrel = r32(b, 0x14);
    r->rec_off = r32(b, 0x18);
    r->rec_len = r32(b, 0x1c);
    r->seg_off = r32(b, 0x20);
    r->rel_off = r32(b, 0x24);
    if (r32(b, 0x28) != len || r->nseg > 4096 || r->nrel > 65536 || r->rec_len > 0x10000)
        return AGX_EINVAL;
    if ((uint64_t)r->seg_off + (uint64_t)r->nseg * AGX_RPL_SEG_BYTES > len || (uint64_t)r->rel_off + (uint64_t)r->nrel * AGX_RPL_REL_BYTES > len ||
        (uint64_t)r->rec_off + r->rec_len > len)
        return AGX_EINVAL;
    for (unsigned i = 0; i < r->nseg; i++) {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(r, i, &s);
        if (s.size == 0 || (s.size & 0xfff) || (s.gpu & 0xfff) || s.kind > AGX_RPL_SEG_GAP)
            return AGX_EINVAL;
        if (s.data_len) {
            if (s.data_off < AGX_RPL_HDR || (uint64_t)s.data_off + s.data_len > len || (uint64_t)s.data_start + s.data_len > s.size)
                return AGX_EINVAL;
        } else if (s.data_off) {
            return AGX_EINVAL;
        }
    }
    for (unsigned i = 0; i < r->nrel; i++) {
        struct agx_rpl_rel x;
        uint32_t lim, wd;

        agx_rpl_rel_get(r, i, &x);
        if (x.kind > AGX_RPL_REL_JMP || (x.seg != AGX_RPL_REC_SEG && x.seg >= r->nseg))
            return AGX_EINVAL;
        wd = x.kind == AGX_RPL_REL_ESL ? 16 : x.kind == AGX_RPL_REL_U32 ? 4 : (x.kind == AGX_RPL_REL_SHDR || x.kind == AGX_RPL_REL_JMP) ? 10 : 8;
        if (x.seg == AGX_RPL_REC_SEG) {
            lim = r->rec_len;
        } else {
            struct agx_rpl_seg s;

            agx_rpl_seg_get(r, x.seg, &s);
            if (x.off < s.data_start || x.off - s.data_start >= s.data_len)
                return AGX_EINVAL; /* sites live in the stored data, never in zero fill */
            lim = s.data_start + s.data_len;
        }
        if ((uint64_t)x.off + wd > lim)
            return AGX_EINVAL;
    }
    return AGX_OK;
}

void agx_rpl_seg_get(const struct agx_rpl *r, unsigned i, struct agx_rpl_seg *s)
{
    const uint8_t *p = r->img + r->seg_off + (size_t)i * AGX_RPL_SEG_BYTES;

    s->gpu = r64(p, 0);
    s->size = r32(p, 8);
    s->data_off = r32(p, 12);
    s->data_len = r32(p, 16);
    s->data_start = r32(p, 20);
    s->kind = r32(p, 24);
    s->call = r32(p, 28);
}

void agx_rpl_rel_get(const struct agx_rpl *r, unsigned i, struct agx_rpl_rel *x)
{
    const uint8_t *p = r->img + r->rel_off + (size_t)i * AGX_RPL_REL_BYTES;

    x->seg = r32(p, 0);
    x->off = r32(p, 4);
    x->kind = r32(p, 8);
    x->target = r64(p, 16);
}

const uint8_t *agx_rpl_rec(const struct agx_rpl *r) { return r->img + r->rec_off; }

static int rpl_pinned(const struct agx_rpl_seg *s)
{
    return (s->kind == AGX_RPL_SEG_HEAP && s->gpu == 1ull << 40) || s->gpu < AGX_RPL_PIN_LOW;
}

agx_status agx_rpl_plan(const struct agx_rpl *r, uint64_t base_lo, uint64_t base_hi, uint64_t *dst, uint32_t *off, uint32_t *total)
{
    /* Rebasing moves each class (below / above 4 GiB) by one constant, so the captured distances between segments stay: the clear programs read the
     * descriptor pool through a base biased into the next segment (D0 + 0x8088 with offsets -0x7fe8.., cf-6 faulted at 0x10020028080 when the segments were packed).
     * The USC shader heap at 2^40 never moves: it is the USC execution base and its kernels address each other relative to it (cf-5).
     * A segment below 0x10000 never moves either: the device-level VDM state table at GPU VA 0 (r2_t0 call 26), which the triangle's stream names by a bare
     * 32-bit VA ({0x500, 0x1c0} after the vertex launch; gp-t2 faulted reading 0x1c0, requestor dVDM_SSD). Such words are not relocation sites. */
    uint64_t lo[2] = {~0ull, ~0ull}, base[2] = {base_lo, base_hi}, stage = 0;

    if (!r || !dst || !off || !total)
        return AGX_EINVAL;
    for (unsigned i = 0; i < r->nseg; i++) {
        struct agx_rpl_seg s;
        unsigned c;

        agx_rpl_seg_get(r, i, &s);
        c = s.gpu >= (1ull << 32);
        if (!rpl_pinned(&s) && s.gpu < lo[c])
            lo[c] = s.gpu;
    }
    for (unsigned i = 0; i < r->nseg; i++) {
        struct agx_rpl_seg s;
        unsigned c;

        agx_rpl_seg_get(r, i, &s);
        c = s.gpu >= (1ull << 32);
        if (base[c] == 0 || rpl_pinned(&s)) {
            dst[i] = s.gpu;
        } else {
            if ((base[c] - lo[c]) & 0x3fffull)
                return AGX_EINVAL;
            dst[i] = s.gpu - lo[c] + base[c];
            if (!c && dst[i] + s.size > 0x100000000ull)
                return AGX_EINVAL;
        }
        off[i] = (uint32_t)stage;
        stage += s.size;
        if (stage > 0x7fffffffull)
            return AGX_EINVAL;
    }
    *total = (uint32_t)stage;
    return AGX_OK;
}

static const struct { uint64_t va; uint32_t len; } arena_win[] = AGX_RPL_ARENA_WINS;
#define ARENA_NWIN (sizeof arena_win / sizeof arena_win[0])

int64_t agx_rpl_arena_off(uint64_t va, uint32_t size)
{
    uint32_t base = 0;

    for (unsigned w = 0; w < ARENA_NWIN; base += arena_win[w].len, w++)
        if (va >= arena_win[w].va && va - arena_win[w].va < arena_win[w].len && size <= arena_win[w].len - (va - arena_win[w].va))
            return (int64_t)base + (int64_t)(va - arena_win[w].va);
    return -1;
}

uint64_t agx_rpl_arena_va(uint32_t off)
{
    for (unsigned w = 0; w < ARENA_NWIN; off -= arena_win[w].len, w++)
        if (off < arena_win[w].len)
            return arena_win[w].va + off;
    return ~0ull;
}

agx_status agx_rpl_plan_arena(const struct agx_rpl *r, uint64_t *dst, uint32_t *off, uint32_t *total)
{
    if (!r || !dst || !off || !total)
        return AGX_EINVAL;
    for (unsigned i = 0; i < r->nseg; i++) {
        struct agx_rpl_seg s;
        int64_t o;

        agx_rpl_seg_get(r, i, &s);
        o = agx_rpl_arena_off(s.gpu, s.size);
        if (o < 0)
            return AGX_EINVAL;
        off[i] = (uint32_t)o;
        dst[i] = s.gpu;
    }
    *total = AGX_RPL_ARENA_BYTES;
    return AGX_OK;
}

static int seg_of(const struct agx_rpl *r, uint64_t va, struct agx_rpl_seg *s)
{
    for (unsigned i = 0; i < r->nseg; i++) {
        agx_rpl_seg_get(r, i, s);
        /* a segment's captured extent is its mapped size (data never lies beyond it) */
        if (va >= s->gpu && va - s->gpu < s->size)
            return (int)i;
    }
    return -1;
}

agx_status agx_rpl_apply(const struct agx_rpl *r, const uint64_t *dst, const uint32_t *off, uint8_t *stage, uint8_t *rec_out, struct agx_rpl_stats *st)
{
    struct agx_rpl_stats z = {0};

    if (!r || !dst || !off || !stage || !rec_out)
        return AGX_EINVAL;
    for (unsigned i = 0; i < r->nseg; i++) {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(r, i, &s);
        for (uint32_t k = 0; k < s.size; k++)
            stage[off[i] + k] = 0;
        z.zeroed += s.size;
        if (s.data_len) {
            for (uint32_t k = 0; k < s.data_len; k++)
                stage[off[i] + s.data_start + k] = r->img[s.data_off + k];
            z.copied++;
        }
    }
    for (uint32_t k = 0; k < r->rec_len; k++)
        rec_out[k] = r->img[r->rec_off + k];
    for (unsigned i = 0; i < r->nrel; i++) {
        struct agx_rpl_rel x;
        struct agx_rpl_seg ts;
        uint8_t *site;
        uint64_t nv;
        int t;

        agx_rpl_rel_get(r, i, &x);
        t = seg_of(r, x.target, &ts);
        if (t < 0) {
            z.unresolved++;
            continue;
        }
        nv = dst[t] + (x.target - ts.gpu);
        site = x.seg == AGX_RPL_REC_SEG ? rec_out + x.off : stage + off[x.seg] + x.off;
        if (x.kind == AGX_RPL_REL_U32 ? (r32(site, 0) == 0 && (x.target & 0xffffffffull)) : r64(site, 0) == 0) {
            z.zero++; /* a site the caller cleared (a zero pointer stays zero) */
            continue;
        }
        if (z.bad == 0)
            z.bad_first = i;
        if (x.kind == AGX_RPL_REL_Q64) {
            w64(site, 0, r64(site, 0) - x.target + nv);
        } else if (x.kind == AGX_RPL_REL_ESL) {
            if (agx_esl_pair_get(site) != x.target) {
                z.bad++;
                continue;
            }
            agx_esl_pair_set(site, nv);
        } else if (x.kind == AGX_RPL_REL_SH4) {
            uint64_t w = r64(site, 0);

            if ((w & AGX_RPL_SH4_MASK) << 4 != x.target || (nv & 0xf) || (nv >> 44)) {
                z.bad++;
                continue;
            }
            w64(site, 0, (w & ~AGX_RPL_SH4_MASK) | nv >> 4);
        } else if (x.kind == AGX_RPL_REL_VDM6) {
            if (agx_rpl_vdm6_get(site) != x.target || (nv & 0x3f) || nv < (1ull << 40) || nv - (1ull << 40) >= (1ull << 34)) {
                z.bad++;
                continue;
            }
            agx_rpl_vdm6_set(site, nv);
        } else if (x.kind == AGX_RPL_REL_SHDR) {
            if (agx_rpl_shdr_get(site) != x.target || (nv & 0x3f) || (nv >> 48)) {
                z.bad++;
                continue;
            }
            agx_rpl_shdr_set(site, nv);
        } else if (x.kind == AGX_RPL_REL_JMP) {
            if (agx_rpl_jmp_get(site) != x.target || (nv & 1) || (nv >> 48)) {
                z.bad++;
                continue;
            }
            agx_rpl_jmp_set(site, nv);
        } else {
            uint64_t nw = (uint64_t)r32(site, 0) - x.target + nv;

            if (nw > 0xffffffffull) {
                z.bad++;
                continue;
            }
            w32(site, 0, (uint32_t)nw);
        }
        z.relocs++;
    }
    if (st)
        *st = z;
    return z.bad ? AGX_EINVAL : AGX_OK;
}

/* ---- knobs from the user block: knob, offset in the block, width in bytes. user[n] = rec + 8n; the 3D "common" record starts at rec + 0x2d0 (C_x = rec + 0x2d0 + x). ---- */
static const struct { uint16_t k, off; uint8_t w; } rmap[] = {
    {AGX_RK_U0, 0x000, 8}, {AGX_RK_U2, 0x010, 8}, {AGX_RK_U3, 0x018, 8}, {AGX_RK_U0C, 0x060, 8}, {AGX_RK_U0D, 0x068, 8}, {AGX_RK_U14, 0x0a0, 8}, {AGX_RK_U17, 0x0b8, 8},
    {AGX_RK_U18, 0x0c0, 2}, {AGX_RK_U2D, 0x168, 8}, {AGX_RK_U3E, 0x1f0, 8}, {AGX_RK_U3F, 0x1f8, 8}, {AGX_RK_U40, 0x200, 8}, {AGX_RK_U41, 0x208, 8}, {AGX_RK_U42, 0x210, 8},
    {AGX_RK_U44, 0x220, 8}, {AGX_RK_U45, 0x228, 8}, {AGX_RK_U46, 0x230, 4}, {AGX_RK_U47, 0x238, 8}, {AGX_RK_U4B, 0x258, 8}, {AGX_RK_U50, 0x280, 8}, {AGX_RK_U51, 0x288, 8},
    {AGX_RK_U52, 0x290, 8}, {AGX_RK_U53, 0x298, 8}, {AGX_RK_U54, 0x2a0, 8}, {AGX_RK_U55, 0x2a8, 8}, {AGX_RK_U56, 0x2b0, 8},
#define CM(id, x) {AGX_RK_##id, 0x2d0 + (x), 8}
    CM(C_A0, 0xa0), CM(C_A8, 0xa8), CM(C_C0, 0xc0), CM(C_C8, 0xc8), CM(C_D0, 0xd0), CM(C_D8, 0xd8), CM(C_F8, 0xf8), CM(C_100, 0x100), CM(C_108, 0x108), CM(C_110, 0x110),
    CM(C_118, 0x118), CM(C_120, 0x120), CM(C_128, 0x128), CM(C_130, 0x130), CM(C_138, 0x138), CM(C_140, 0x140), CM(C_148, 0x148), CM(C_150, 0x150), CM(C_158, 0x158),
    CM(C_160, 0x160), CM(C_168, 0x168), CM(C_170, 0x170), CM(C_178, 0x178), CM(C_180, 0x180), CM(C_188, 0x188), CM(C_190, 0x190), CM(C_198, 0x198), CM(C_1A0, 0x1a0),
    CM(C_1A8, 0x1a8), CM(C_1B0, 0x1b0), CM(C_1B8, 0x1b8), CM(C_1C0, 0x1c0), CM(C_1C8, 0x1c8), CM(C_1D0, 0x1d0), CM(C_1D8, 0x1d8), CM(C_2A8, 0x2a8), CM(C_3A0, 0x3a0),
    CM(C_3A8, 0x3a8), CM(C_3B0, 0x3b0), CM(C_3B8, 0x3b8), CM(C_3C0, 0x3c0), CM(C_3C8, 0x3c8), CM(C_3D0, 0x3d0),
#undef CM
    {AGX_RK_U818, 0x818, 8}, {AGX_RK_C_368, 0x2d0 + 0x368, 4}, {AGX_RK_X_7DC, 0x2d0 + 0x36c, 4}, {AGX_RK_X_4F0, 0x6c0, 8}, {AGX_RK_X_4F8, 0x7e8, 8}, {AGX_RK_X_500, 0x7f0, 8}, {AGX_RK_X_508, 0x7f8, 8},
    /* 3D lists 1-3 (agx_render.c spm_list): the user words processRenderSetup kext copies into the descriptor */
    {AGX_RK_UB_6E8, 0x6e8, 8}, {AGX_RK_UB_6F0, 0x6f0, 8}, {AGX_RK_UB_708, 0x708, 8}, {AGX_RK_UB_710, 0x710, 8}, {AGX_RK_UB_7A8, 0x7a8, 8}, {AGX_RK_UB_7B0, 0x7b0, 8},
    {AGX_RK_UB_7B8, 0x7b8, 8}, {AGX_RK_UB_7C0, 0x7c0, 8}, {AGX_RK_UB_7C8, 0x7c8, 8}, {AGX_RK_UB_7D0, 0x7d0, 8}, {AGX_RK_UB_7D8, 0x7d8, 4}, {AGX_RK_C_F0, 0x2d0 + 0xf0, 8},
    /* object shader payload buffer (render-open3-report.md): user +0x248 bit 0 -> R+0x15f0 -> TA reg 0x1ca48 */
    {AGX_RK_UB_248, 0x248, 4},
};

uint32_t agx_rpl_ptc_max(uint32_t word2)
{
    uint32_t v = word2 / 3;

    return v < 0x60 ? 0x60 : v > 0x200 ? 0x200 : v;
}

uint64_t agx_rnd_ptc_reg(uint64_t max_count) { return max_count ? max_count << 32 | 0x400020 : 0x6000400020ull; }

unsigned agx_rpl_knobs(const uint8_t *rec, size_t rec_len, struct agx_rnd_cfg *c) { return agx_rpl_knobs_keep(rec, rec_len, c, 0); }

unsigned agx_rpl_knobs_keep(const uint8_t *rec, size_t rec_len, struct agx_rnd_cfg *c, unsigned keep)
{
    unsigned n = 0;

    if (!rec || !c || rec_len < 0x9d0)
        return 0;
    for (unsigned i = 0; i < sizeof rmap / sizeof rmap[0]; i++) {
        uint64_t v = rmap[i].w == 8 ? r64(rec, rmap[i].off) : rmap[i].w == 4 ? r32(rec, rmap[i].off) : (uint64_t)(rec[rmap[i].off] | (uint32_t)rec[rmap[i].off + 1] << 8);

        if (keep && c->set[rmap[i].k])
            continue;
        if (agx_rnd_cfg_set(c, rmap[i].k, v) == AGX_OK)
            n++;
    }
    {
        uint64_t sz = r64(rec, 0x498), tw = r32(rec, 0x890), th = r32(rec, 0x894);

        /* rec + 0x498 = {width, height} u32 each (r_clear 0x40 x 0x40, r_clear50 50 x 37); rec + 0x890 = {tile width, tile height} (32 x 32; 32 x 16 with 4 samples) */
        if ((uint32_t)sz && (sz >> 32) && !(keep && (c->set[AGX_RK_RT_W] || c->set[AGX_RK_RT_H]))) {
            n += agx_rnd_cfg_set(c, AGX_RK_RT_W, (uint32_t)sz) == AGX_OK;
            n += agx_rnd_cfg_set(c, AGX_RK_RT_H, sz >> 32) == AGX_OK;
        }
        if ((tw == 16 || tw == 32) && (th == 16 || th == 32) && !(keep && (c->set[AGX_RK_TILE_W] || c->set[AGX_RK_TILE_H]))) {
            n += agx_rnd_cfg_set(c, AGX_RK_TILE_W, tw) == AGX_OK;
            n += agx_rnd_cfg_set(c, AGX_RK_TILE_H, th) == AGX_OK;
        }
    }
    { /* rec + 0x898 = RTM+0x98 layers (1 in every set but r2_f_layered: 4 slices); one layer keeps the default */
        uint32_t ly = r32(rec, 0x898);

        if (ly > 1 && ly <= 2048 && !(keep && c->set[AGX_RK_LAYERS]))
            n += agx_rnd_cfg_set(c, AGX_RK_LAYERS, ly) == AGX_OK;
    }
    { /* more than one sample: REC+0x848 = RTM+0x48 samples, REC+0x84c.. = RTM+0x4c.. one u32 per x / y position (r_ms4: 6,2 14,6 2,10 10,14); one sample keeps the old values */
        uint32_t smp = r32(rec, 0x848);

        if ((smp == 2 || smp == 4 || smp == 8) && !(keep && c->set[AGX_RK_SAMPLES])) {
            uint64_t pos = 0;

            for (unsigned k = 2; k < 2 * smp; k++)
                pos |= (uint64_t)(r32(rec, 0x84c + 4 * k) & 0xf) << (4 * k);
            n += agx_rnd_cfg_set(c, AGX_RK_SAMPLES, smp) == AGX_OK;
            n += agx_rnd_cfg_set(c, AGX_RK_GEO_4C, r32(rec, 0x84c) & 0xf) == AGX_OK;
            n += agx_rnd_cfg_set(c, AGX_RK_GEO_50, r32(rec, 0x850) & 0xf) == AGX_OK;
            n += agx_rnd_cfg_set(c, AGX_RK_GEO_SPOS, pos) == AGX_OK;
        }
    }
    /* 3D words the kext takes from the user block (generateRegisterListFor3D kext, processRenderSetup K:0xb9102c:1353-1356):
     * 0x101e8 = user+0x808 & 0x7f (R3+0xac8), 0x10038 = 0x280 | user+0x820 bit 0 << 16 (R3+0x8c5; one layer). t3e-3: with both set the 3D pass runs
     * (background and end-of-tile programs write the render target); with 0 / 0x280 it shades no tile. */
    if (!(keep && c->set[AGX_RK_K3_AC8]))
        n += agx_rnd_cfg_set(c, AGX_RK_K3_AC8, rec[0x808] & 0x7f) == AGX_OK;
    if (!(keep && c->set[AGX_RK_K3_10038])) {
        /* LAYERED5: bit 0 = `1 < layers` (R3+0x928 = RTM+0x98 = rec + 0x898), the kext's (ulong)(1 < uVar8) term of the same expression (bdb114:641); it was dropped here for every layered pass (the agx_render.c default
         * 0x280 | (layers > 1) never applies: this knob is always set from the record), so a layered pass ran with the 3D layer mode off. */
        const uint32_t lyn = r32(rec, 0x898);

        n += agx_rnd_cfg_set(c, AGX_RK_K3_10038, 0x280u | (uint64_t)(lyn > 1 ? 1u : 0u) | (uint64_t)(rec[0x820] & 1) << 16) == AGX_OK;
    }
    { /* UMA: the per-job MAX_COUNT of regs 0xa5a8 (3D, rec+0x560 = common+0x290) and 0xa5a0 (TA, rec+0x150). UMA_FIXED 0 = derived from the block, 1 = the constant 0x60 (nothing set),
       * >= 2 = that value (clamped 0x60..0x200) for both regs (T4: UmaReserveFixed 0x200 = Apple's n = 1 value) */
        const uint64_t fx = c->set[AGX_RK_UMA_FIXED] ? c->v[AGX_RK_UMA_FIXED] : 0;

        if (fx != 1) {
            const uint64_t m3 = fx ? (fx < 0x60 ? 0x60 : fx > 0x200 ? 0x200 : fx) : agx_rpl_ptc_max(r32(rec, 0x560));
            const uint64_t mt = fx ? m3 : agx_rpl_ptc_max(r32(rec, 0x150));

            if (!(keep && c->set[AGX_RK_K3_828]))
                n += agx_rnd_cfg_set(c, AGX_RK_K3_828, m3) == AGX_OK;
            if (!(keep && c->set[AGX_RK_TA_PTC]))
                n += agx_rnd_cfg_set(c, AGX_RK_TA_PTC, mt) == AGX_OK;
        }
    }
    return n;
}

/* record offset, offset inside the user's 3D common record (rec + 0x2d0), width */
static const struct { uint16_t dst, src, w; } mir[] = {
    {0x768, 0x88, 8},   {0x778, 0x98, 8},   {0x788, 0xa8, 8},   {0x798, 0x1f8, 8},  {0x1d20, 0xe8, 8},  {0x1d30, 0xe0, 8},  {0x1d50, 0xf0, 8},  {0x1d58, 0x0, 8},
    {0x1d60, 0x8, 8},   {0x1d68, 0x10, 8},  {0x1d70, 0x18, 8},  {0x1d78, 0x20, 8},  {0x1d80, 0x28, 8},  {0x1d88, 0x30, 8},  {0x1d90, 0x38, 8},  {0x1d98, 0x40, 8},
    {0x1da0, 0x48, 8},  {0x1da8, 0x50, 8},  {0x1db0, 0x58, 8},  {0x1db8, 0x60, 8},  {0x1dc0, 0x68, 8},  {0x1dc8, 0x70, 8},  {0x1dd0, 0x78, 8},  {0x1e58, 0x80, 8},
    {0x1e68, 0x90, 8},  {0x1e78, 0xa0, 8},  {0x1eb8, 0xf8, 8},  {0x1ec0, 0x100, 8}, {0x1ec8, 0x118, 8}, {0x1ed0, 0x128, 8}, {0x1ed8, 0x138, 8}, {0x1ef8, 0x168, 8},
    {0x1f00, 0x178, 8}, {0x1f08, 0x188, 8}, {0x1f40, 0x1c0, 8}, {0x1f50, 0x1d0, 8}, {0x1f68, 0xb0, 8},  {0x1f7c, 0xc8, 8},  {0x1fa8, 0x368, 8}, {0x1fc0, 0x1f8, 8},
    {0x1fd0, 0x110, 8},
};

void agx_rpl_mirror(const uint8_t *rec, size_t rec_len, uint8_t *rec3d)
{
    if (!rec || !rec3d || rec_len < 0x2d0 + 0x3f0)
        return;
    for (unsigned i = 0; i < sizeof mir / sizeof mir[0]; i++)
        w64(rec3d, mir[i].dst, r64(rec, 0x2d0 + mir[i].src));
}

agx_status agx_rpl_append(uint8_t *dst, size_t cap, size_t *len, const void *piece, size_t plen)
{
    struct agx_rpl a, b;
    uint64_t pos, dpos, spos, rpos, end;
    uint32_t na, nb, ra, rb;

    if (!dst || !len || !piece || agx_rpl_open(&a, dst, *len) != AGX_OK || agx_rpl_open(&b, piece, plen) != AGX_OK || b.rec_len != 0 || cap > 0xffffffffu)
        return AGX_EINVAL;
    na = a.nseg;
    nb = b.nseg;
    ra = a.nrel;
    rb = b.nrel;
    for (unsigned i = 0; i < nb; i++)
        for (unsigned k = 0; k < na; k++) {
            struct agx_rpl_seg x, y;

            agx_rpl_seg_get(&b, i, &x);
            agx_rpl_seg_get(&a, k, &y);
            if (x.gpu < y.gpu + y.size && y.gpu < x.gpu + x.size)
                return AGX_EINVAL;
        }
    pos = (*len + 15) & ~15ull;
    dpos = pos;
    for (unsigned i = 0; i < nb; i++) {
        struct agx_rpl_seg x;

        agx_rpl_seg_get(&b, i, &x);
        dpos += (x.data_len + 15ull) & ~15ull;
    }
    spos = dpos;
    rpos = spos + (uint64_t)(na + nb) * AGX_RPL_SEG_BYTES;
    end = rpos + (uint64_t)(ra + rb) * AGX_RPL_REL_BYTES;
    if (end > cap || end > 0xffffffffu)
        return AGX_EINVAL;
    for (uint64_t k = *len; k < pos; k++)
        dst[k] = 0;
    /* new tables first (they read the old ones), data after: nothing of the old file is overwritten except dead space past *len */
    {
        uint64_t d = pos;

        for (unsigned i = 0; i < nb; i++) {
            struct agx_rpl_seg x;
            uint8_t *t = dst + spos + (uint64_t)(na + i) * AGX_RPL_SEG_BYTES;

            agx_rpl_seg_get(&b, i, &x);
            for (uint32_t k = 0; k < x.data_len; k++)
                dst[d + k] = b.img[x.data_off + k];
            for (uint64_t k = d + x.data_len; k < d + ((x.data_len + 15ull) & ~15ull); k++)
                dst[k] = 0;
            w64(t, 0, x.gpu);
            w32(t, 8, x.size);
            w32(t, 12, x.data_len ? (uint32_t)d : 0);
            w32(t, 16, x.data_len);
            w32(t, 20, x.data_start);
            w32(t, 24, x.kind);
            w32(t, 28, x.call);
            d += (x.data_len + 15ull) & ~15ull;
        }
    }
    for (unsigned i = 0; i < na * AGX_RPL_SEG_BYTES; i++)
        dst[spos + i] = a.img[a.seg_off + i];
    for (unsigned i = 0; i < ra * AGX_RPL_REL_BYTES; i++)
        dst[rpos + i] = a.img[a.rel_off + i];
    for (unsigned i = 0; i < rb; i++) {
        struct agx_rpl_rel x;
        uint8_t *t = dst + rpos + (uint64_t)(ra + i) * AGX_RPL_REL_BYTES;

        agx_rpl_rel_get(&b, i, &x);
        w32(t, 0, x.seg + na);
        w32(t, 4, x.off);
        w32(t, 8, x.kind);
        w32(t, 12, 0);
        w64(t, 16, x.target);
    }
    w32(dst, 0x10, na + nb);
    w32(dst, 0x14, ra + rb);
    w32(dst, 0x20, (uint32_t)spos);
    w32(dst, 0x24, (uint32_t)rpos);
    w32(dst, 0x28, (uint32_t)end);
    *len = (size_t)end;
    return agx_rpl_open(&a, dst, *len);
}
