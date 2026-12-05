// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_cs.h: the CS buffer of one compute dispatch.  Byte-for-byte the proven kernel-job encodings of win/gpu/agxkmd/core/agx_chan.c (see the header). */
#include <string.h>
#include "agxumd_cs.h"

static void put32(uint8_t *b, size_t off, uint32_t v)
{
    b[off] = (uint8_t)v; b[off + 1] = (uint8_t)(v >> 8); b[off + 2] = (uint8_t)(v >> 16); b[off + 3] = (uint8_t)(v >> 24);
}
static void put64(uint8_t *b, size_t off, uint64_t v) { put32(b, off, (uint32_t)v); put32(b, off + 4, (uint32_t)(v >> 32)); }

uint64_t agx_cs_table_va(uint64_t cs_va) { return cs_va + AGX_CSB_TABLE; }
uint64_t agx_cs_cbv_va(uint64_t cs_va, uint32_t slot) { return cs_va + AGX_CSB_CBV_POOL + (uint64_t)slot * AGX_CSB_CBV_BYTES; }

/* the absolute-VA immediate pair (agx_esl_patch_va_pair): long form only (a bit >= 7 in the low half, a bit >= 39 overall) */
static void va_half(uint8_t *ins, uint32_t v)
{
    ins[1] = (uint8_t)(0x80u | (v & 0x7fu));
    ins[3] = (uint8_t)((v >> 24) & 0xfeu);
    put32(ins, 4, (v >> 7 & 0xfu) << 1 | (v >> 11 & 3u) << 10 | (v >> 13 & 0xfffu) << 16);
}
static int patch_va_pair(uint8_t *pair, uint64_t va)
{
    if (va >> 48 || !(va >> 7 & 0x1ffffffu) || !(va >> 39 & 0x1ffu))
        return -1;
    va_half(pair, (uint32_t)va);
    va_half(pair + 8, (uint32_t)(va >> 32));
    return 0;
}
static void rld(uint8_t *ins, unsigned dest, unsigned pair_reg, unsigned count)   /* agx_esl_rld_ex */
{
    ins[0] = (uint8_t)((dest & 15u) << 4 | 0xf);
    ins[1] = (uint8_t)(pair_reg << 1);
    ins[2] = (uint8_t)(3u | (dest >> 4) << 6);
    ins[3] = 0;
    ins[4] = (uint8_t)((count + 3) << 5 | 8);
    ins[5] = count == 1 ? 4 : 0x0c;
    ins[6] = 0;
    ins[7] = 0x40;
}
static uint32_t speclm_word(uint32_t tg)   /* agx_speclm_word */
{
    uint32_t units;

    if (tg == 0)
        return 0x0c000007u;
    units = (tg + 63u) / 64u;
    return 0x0c00000fu | (units & 31u) << 11 | (units >> 5) << 19;
}

/* agx_esl_min_block, first 0x1c bytes (SPECLM, LDSHDR with the shader VA, sizes); the class byte is shader_bytes >> 7 capped at 3 (the proven default, not AGX_TAB_CLS) */
/* INTEGRATION.md 013: byte 0 bits 6..7 of the LDSHDR sizes instruction (operand 0xa6) = the sampler-state field of the state block.  M5 captures (2026-11-19): 0 in every kernel without a
 * sampler state (c_atom_*, c_tex_size: GetDimensions only), 1 in c_tex_read (one texture, Load only = one sampler element, the Load sampler at 0: the shape of cstexread), 2 in c_tex_sample
 * (two sampler elements) and c2_tarr_read_cpu.  Ours was always 0 (the empty-kernel value): a kernel that names sampler elements now gets min(elements, 3) [1 captured for 1 element, 2 for 2;
 * 3 unproven]. */
uint8_t agx_cs_sampler_field(uint32_t pairs, uint32_t nsmp, uint32_t load_sampler)
{
    uint32_t n = nsmp;

    if (!(pairs & AGX_CS_PAIR_SMP))
        return 0;
    if ((pairs & AGX_CS_PAIR_TEX) && load_sampler + 1 > n)
        n = load_sampler + 1;
    if (n == 0)
        n = 1;
    return (uint8_t)(n > 3 ? 3 : n);
}

/* IMGSTORE.md 6: LDSHDR sizes byte 1 = the program's uniform staging size in 8-word units, (highest staged word + 1) >> 3.  M5 compute captures, every one: c_tex_read (U0/8 windows) 0,
 * c_tex3d (U0/16 + U4/16) and c2_twr_* / c2_trw_* (U0/32) 1, g_k_tex (U0/32, U8/32, U16/8) 2, c_tex_write (U0, U8, U16 /32 + U24/8) 3, c2_tmip_write (U0 .. U24 /32) 4; the only
 * capture above the rule is Apple's own c2_tblit_priv (two stores on exclusive branches, 1 where the rule gives 2).  Byte 1 = 0 with a window above it drops the store (hardware: Apple's
 * csimgwrite program with byte 1 = 0, M2-PREP 74 / 77; our U24/32 store with byte 1 = 1, M2-PREP 77; the U16 coordinate windows of INTEGRATION.md 015 / M2-PREP 48 / 54).
 * An image-only kernel (RW texture writes, no SRV texture) gets Apple's sampler field 0 (c2_twr_*: `07 01 00 0d`). */
int agx_cs_secprobe_parse(const char *text, uint64_t *va)
{
    uint64_t v = 0;
    unsigned n = 0;

    if (text == NULL || va == NULL)
        return -1;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    for (; *text != 0; text++, n++) {
        const char c = *text;
        const unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;

        if (d > 15 || n >= 16)
            return -1;
        v = v << 4 | d;
    }
    if (n == 0)
        return -1;
    *va = v;
    return 0;
}

unsigned agx_cs_secprobe_apply(agx_cs_desc *cd, const char *slot0, const char *slot1)
{
    uint64_t v;
    unsigned m = 0;

    if (cd == NULL)
        return 0;
    if (cd->nslots > 0 && agx_cs_secprobe_parse(slot0, &v) == 0) {
        cd->slot[0] = v;
        m |= 1u;
    }
    if (cd->nslots > 1 && agx_cs_secprobe_parse(slot1, &v) == 0) {
        cd->slot[1] = v;
        m |= 2u;
    }
    return m;
}

void agx_cs_set_sizes(agx_cs_desc *d, uint32_t ustage_end, int image_only)
{
    d->sizes_b1 = (uint8_t)(ustage_end >> 3 > 0xffu ? 0xffu : ustage_end >> 3);
    d->sizes_smp0 = image_only ? 1 : 0;
    d->sizes_img_on = d->sizes_b1 || d->sizes_smp0;
}

static void min_block_head(uint8_t *o, uint64_t sva, size_t shader_bytes, uint8_t smp_field)
{
    static const uint8_t speclm[8] = {0x07, 0x00, 0x00, 0x0c, 0, 0, 0, 0};
    static const uint8_t sizes[10] = {0x07, 0x00, 0x00, 0x0d, 0, 0, 0, 0, 0, 0};
    unsigned cls = shader_bytes >> 7 > 3 ? 3u : (unsigned)(shader_bytes >> 7);

    memcpy(o, speclm, 8);
    o += 8;
    o[0] = (uint8_t)((sva & 0xffc0) | 0x07);
    o[1] = (uint8_t)((sva & 0xffc0) >> 8);
    o[2] = (uint8_t)(0x40 | cls << 3);
    o[3] = 0x0e;
    o[4] = o[5] = 0;
    o[6] = (uint8_t)(sva >> 16); o[7] = (uint8_t)(sva >> 24); o[8] = (uint8_t)(sva >> 32); o[9] = (uint8_t)(sva >> 40);
    memcpy(o + 10, sizes, 10);
    o[10] = (uint8_t)(sizes[0] | (smp_field & 3u) << 6);
}

/* CDM launch word 0 [capture: ~220 launch records of the M5 corpora 2026-11-19 / -20 / -24, c_d2_* / c_d3_* dispatch-shape scenes; ./scratch/agx-fix10-build/cdm-yz-findings.md]: bit 19 is set exactly
 * when the threadgroup has more than one thread in Y or Z (2-D and 3-D groups alike: Z has no bit of its own); bits 18:16 never set.  Bit 23 is a per-kernel property Apple sets on 1-D and 2-D
 * dispatches alike (not a dimension bit, meaning unknown): left 0 as in every hardware-proven kernel of ours. */
/* CSFIX (G6DEC 1a, g6_cs_dir_4x2x1_t32 w0 0x00880000, genmips 1 x 1 0x00800000): bit 19 = the grid has more than one thread in Y or Z.  A one-row group repeated in Y / Z is the case only the grid
 * sees; without AGX_GG_CSFIX agx_cs_build refuses it, so every launch built then has the same word as under the old local-only rule. */
uint32_t agx_cs_launch_word0(const uint32_t threads[3], const uint32_t local[3])
{
    return (threads[1] > 1 || threads[2] > 1 || local[1] > 1 || local[2] > 1) ? 1u << 19 : 0u;
}

/* GEOMISC: the 4-stream GS kernel is 17512 bytes; agxumd_cfront raises the cap to the code area (AGX_CSB_CODE_MAX) under SOSTREAMS */
uint32_t agx_cs_code_cap = 0x4000u;

int agx_cs_build(const agx_cs_desc *d, uint8_t *image, agx_cmd_compute *rec)
{
    static const uint8_t cprog[8] = {0x23, 0x00, 0x07, 0x02, 0x42, 0x20, 0xa0, 0x02};   /* the constant program of every table kernel: one instruction, kept as an encoding fact */
    const uint64_t cs = d ? d->cs_va : 0, sva = cs + AGX_CSB_CODE, usc = cs + AGX_CSB_USC;
    uint32_t nbuf, nq, g_n, o, tgslot, cnt[3];
    uint8_t *st;

    if (!d || !image)
        return AGX_CS_E_ARG;
    if ((cs & (AGX_CS_BYTES - 1)) || !(cs >> 39 & 0x1ffu))
        return AGX_CS_E_VA;
    if (!d->code || !d->code_size || (d->code_size & 3) || d->code_size > AGX_CSB_CODE_MAX || d->code_size > agx_cs_code_cap)
        return AGX_CS_E_CODE;
    if (d->nslots > AGX_CS_MAX_SLOTS || d->tgmem_bytes > 32768u)
        return AGX_CS_E_SLOTS;
    {
        const uint32_t np = (d->pairs & 1u) + (d->pairs >> 1 & 1u) + (d->pairs >> 2 & 1u);

        if ((d->pairs & ~7u) || np > d->nslots || d->ntex > AGX_CS_MAX_TEX || d->nsmp > AGX_CS_MAX_SMP || ((d->pairs & AGX_CS_PAIR_TEX) && d->load_sampler >= AGX_CS_MAX_SMP))
            return AGX_CS_E_SLOTS;
        for (uint32_t k = 0; k < np; k++)
            if (d->cbv_words[k])
                return AGX_CS_E_SLOTS;          /* a descriptor pair is never a root-constant buffer */
    }
    for (unsigned i = 0; i < 3; i++) {
        uint64_t c;

        if (!d->groups[i] || !d->local[i] || d->local[i] > 0x7ffu || d->groups[i] > 65535u)
            return AGX_CS_E_DIMS;
        c = (uint64_t)d->groups[i] * d->local[i];
        if (c >> 32)
            return AGX_CS_E_DIMS;
        cnt[i] = (uint32_t)c;
    }
    /* CSFIX: a one-row group repeated in Y / Z is launched (launch word 0 bit 19 from the grid, agx_cs_launch_word0) */
    if ((uint64_t)d->local[0] * d->local[1] * d->local[2] > AGX_CS_MAX_LOCAL)
        return AGX_CS_E_DIMS;
    nbuf = d->nslots < 2 ? 2u : d->nslots;
    tgslot = d->tgmem_bytes != 0;
    nq = nbuf + tgslot;
    g_n = (nq + 1) / 2;
    memset(image, 0, AGX_CS_BYTES);

    /* CDM stream: agx_cdm_build_launch_at + agx_cdm_set_dims_ex; word 0 = agx_cs_launch_word0 */
    put32(image, 0, agx_cs_launch_word0(cnt, d->local));
    put32(image, 4, (uint32_t)(usc >> 38 & 0x3ff) << 22);
    put32(image, 8, (uint32_t)(usc >> 6));
    put32(image, 12, 0x40000001u);
    for (unsigned i = 0; i < 3; i++) {
        put32(image, 16 + 4 * i, cnt[i]);
        put32(image, 28 + 4 * i, d->local[i]);
    }
    put32(image, 40, 0x60000160u | (d->barrier_or & AGX_CS_BARRIER_IMG_WRITE));
    put32(image, 44, 0x40000000u);

    /* shader and the constant-program line in front of it (agx_ktab_place_at) */
    memcpy(image + AGX_CSB_CODE, d->code, d->code_size);
    for (unsigned i = 0; i < 0x40; i++)
        image[AGX_CSB_CODE - 0x40 + i] = (uint8_t)(i < 8 ? cprog[i] : i == 8 ? 0x0e : i < 12 ? 0 : (i & 1) ? 0 : 0x06);

    /* E1: the descriptor-pair arrays (texture states, image states, sampler words) */
    for (uint32_t i = 0; i < d->ntex; i++) {
        memcpy(image + AGX_CSB_TEXSTATE + AGX_CS_TEX_STATE_BYTES * i, d->tex_state[i], AGX_CS_TEX_STATE_BYTES);
        memcpy(image + AGX_CSB_IMGSTATE + AGX_CS_IMG_STATE_BYTES * i, d->img_state[i], AGX_CS_IMG_STATE_BYTES);
    }
    for (uint32_t i = 0; i < d->nsmp; i++)
        put64(image, AGX_CSB_SMPSTATE + AGX_CS_SMP_STRIDE * i, d->smp_state[i]);
    if (d->pairs & AGX_CS_PAIR_TEX)
        put64(image, AGX_CSB_SMPSTATE + AGX_CS_SMP_STRIDE * d->load_sampler, AGX_CS_LOAD_SAMPLER_WORD);

    /* the pointer table and the root-constant pool; the pair slots first (tex, img, smp: agx3_binding.h) */
    for (unsigned k = 0; k < nbuf; k++) {
        uint64_t v = k < d->nslots ? d->slot[k] : 0;
        unsigned pk = 0;

        for (unsigned bit = 0; bit < 3; bit++)
            if (d->pairs >> bit & 1u) {
                if (pk == k)
                    v = cs + (bit == 0 ? AGX_CSB_TEXSTATE : bit == 1 ? AGX_CSB_IMGSTATE : AGX_CSB_SMPSTATE);
                pk++;
            }

        if (k < d->nslots && d->cbv_words[k]) {
            if (d->cbv_words[k] > 64)
                return AGX_CS_E_SLOTS;
            v = agx_cs_cbv_va(cs, k);
            for (uint32_t w = 0; w < d->cbv_words[k]; w++)
                put32(image, AGX_CSB_CBV_POOL + (size_t)k * AGX_CSB_CBV_BYTES + 4 * w, d->cbv_data[k][w]);
        }
        put64(image, AGX_CSB_TABLE + 8 * k, v);
    }

    /* the state block (agx_esl_tab_block_ex, flags 0): g_n address pairs, g_n loads, the minimal head with SPECLM / specTPR, one move per loaded register, the constant program, end */
    st = image + AGX_CSB_USC;
    for (unsigned g = 0; g < g_n; g++) {
        uint8_t *q = st + 16 * g;

        q[0] = (uint8_t)((2 + 2 * g) << 4 | 0xc); q[1] = 0xa0; q[2] = 0x02;
        q[8] = (uint8_t)((3 + 2 * g) << 4 | 0xc); q[9] = 0x80; q[10] = 0x02;
        if (patch_va_pair(q, agx_cs_table_va(cs) + 16 * g))
            return AGX_CS_E_VA;
    }
    o = 16 * g_n;
    for (unsigned g = 0; g < g_n; g++) {
        rld(st + o, 10 + 4 * g, 2 + 2 * g, nq - 2 * g >= 2 ? 4u : 2u);
        o += 8;
    }
    min_block_head(st + o, sva, d->code_size, agx_cs_sampler_field(d->pairs, d->nsmp, d->load_sampler));
    if (d->sizes_img_on) {   /* IMGSTORE.md: sizes instruction byte 1 (0 in every read / buffer kernel; c2_twr_* 1, g_k_tex 2, c_tex_write 3) and, image-only, Apple's sampler field 0 */
        st[o + 19] = d->sizes_b1;
        if (d->sizes_smp0)
            st[o + 18] &= 0x3fu;
    }
    put32(st, o, speclm_word(d->tgmem_bytes));
    if (d->frame_words) {
        for (unsigned i = 0; i < 2; i++) {
            st[o + 0x18 + 2 * i] = (uint8_t)d->frame_words;
            st[o + 0x19 + 2 * i] = (uint8_t)(d->frame_words >> 8);
        }
    }
    o += 0x1c;
    for (unsigned i = 0; i < 2 * nq; i++) {
        st[o++] = (uint8_t)(i << 4 | 0x0b);
        st[o++] = (uint8_t)((10 + i) << 1);
        st[o++] = 0x09;
        st[o++] = i == 0 ? 0x44 : 0x04;
    }
    for (unsigned i = 0; i < 8; i++)
        st[o++] = cprog[i];
    st[o++] = 0x0e;
    if (o > AGX_CSB_TABLE - AGX_CSB_USC)
        return AGX_CS_E_SLOTS;

    if (rec) {
        memset(rec, 0, sizeof *rec);
        rec->hdr.type = AGX_CMD_COMPUTE;
        rec->hdr.size = (uint16_t)(sizeof *rec - sizeof rec->hdr);
        rec->hdr.render_barrier = rec->hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
        rec->cs.va = cs;
        rec->cs.size = AGX_CS_BYTES;
        memcpy(rec->groups, d->groups, sizeof rec->groups);
        memcpy(rec->local, d->local, sizeof rec->local);
        rec->tgmem_bytes = d->tgmem_bytes;
    }
    return AGX_CS_OK;
}

/* GENMIPS4: the stream of Apple's generateMipmaps (g6_genmips_up, 6 launches, 71 words): a leading 0x60000160, every launch except the last followed by TWO 0x60001160 (bit 12 = image write), the last launch
 * directly followed by the end word.  Our chain stream (agx_cs_chain_stream) has no leading barrier, one 0x600fffff between launches (never captured) and a 0x60000160 behind the last launch. */
int agx_cs_chain_stream_img(uint8_t *image, const uint8_t launch[][AGX_CS_LAUNCH_BYTES], uint32_t n)
{
    size_t o = AGX_CSB_CDM;

    if (!image || !launch || n == 0 || n > AGX_CS_CHAIN_MAX)
        return AGX_CS_E_ARG;
    put32(image, o, AGX_CS_BARRIER_SINGLE);
    o += 4;
    for (uint32_t i = 0; i < n; i++) {
        memcpy(image + o, launch[i], AGX_CS_LAUNCH_BYTES);
        o += AGX_CS_LAUNCH_BYTES;
        if (i + 1 < n) {
            put32(image, o, AGX_CS_BARRIER_IMG);
            put32(image, o + 4, AGX_CS_BARRIER_IMG);
            o += 8;
        }
    }
    put32(image, o, AGX_CS_STREAM_END);
    return (int)(o + 4 - AGX_CSB_CDM);
}

int agx_cs_chain_stream(uint8_t *image, const uint8_t launch[][AGX_CS_LAUNCH_BYTES], uint32_t n, uint32_t barrier)
{
    size_t o = AGX_CSB_CDM;

    if (!image || !launch || n == 0 || n > AGX_CS_CHAIN_MAX)
        return AGX_CS_E_ARG;
    for (uint32_t i = 0; i < n; i++) {
        memcpy(image + o, launch[i], AGX_CS_LAUNCH_BYTES);
        put32(image, o + AGX_CS_LAUNCH_BYTES, i + 1 < n ? barrier : AGX_CS_BARRIER_SINGLE);
        o += AGX_CS_CHAIN_REC;
    }
    put32(image, o, AGX_CS_STREAM_END);
    return (int)(o + 4 - AGX_CSB_CDM);
}
