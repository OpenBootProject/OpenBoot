// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_pipe.c - see agxumd_pipe.h.  Generator v2: pipeline words derived from the compiler's properties and the binding contract.  Portable C.
 *
 * Status letters as in the rest of the generator: P = a capture (corpus census of the blob store, 230 pipelines of 271 scenes) shows exactly this, H = fitted over the captures without a
 * capture of the exact shape, U = our choice (the binding contract's, nothing captured). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_bind.h"
#include "agxumd_gg.h"
#include "agxumd_pipe.h"

static int pfail(char *why, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (why && cap) {
        va_start(ap, fmt);
        vsnprintf(why, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

uint32_t agx_pipe_outputs_word(uint32_t n) { return (n & 0xffu) | (n & 0xffu) << 8; }

uint32_t agx_pipe_class_byte(uint32_t size)
{
    uint32_t c;

    if (size < 128 || size % 64)
        return 0;
    c = size / 128 - 1;
    return 0x40u | (c > 3 ? 3u : c) << 3;
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* CF binding table (record in the USC heap; BLOBPACK pipeline.code_2800, hardware fact)                                                                  */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* Shape seen in the 7 distinct tables of the corpus (cf.py over 230 pipelines): u16 record size, zeros to +0x40, then three identical blocks (one per ...: not known), each
 *   { h, h, 0, 0 }  { 0x0c, 0, 0, 0 }  entry...        h = 1 + interpolated components, entry = { 0x1c | (components - 1), a, a, 0 }, a = 1 + components before it
 * P: one vec4 (05 05 .. 1f 01 01), one vec2 (03 03 .. 1d 01 01), eight vec4 (21 21 .. 1f 01 01, 1f 05 05, ... 1f 1d 1d).  H: every other mix of vector sizes (fs_half has 4 + 2 half components with
 * other second / third bytes: 1f 03 01, 1d 01 05; not fitted: that capture is half precision). */
/* A pixel program with flat or noperspective varyings (VARYINGS.md 2.3).  Entries are one per run of consecutive slots of one location and mode: { flags, source slot, destination cf register, 0 }, source =
 * the slot of the vertex output (outputs - 3), destination = the cf register the program reads (agx3c_varying.cf: W = cf0 only when a smooth varying exists, then smooth, flat, noperspective).
 * Entries in destination order.  Header { 1 + total components, total + (1 if smooth), 0, 0 }; the W entry { 0x0c, 0, 0, 0 } only with a smooth varying.  Flags (captures): smooth 0x1c | (n - 1),
 * noperspective 0x0c | (n - 1), flat per block (n - 1) | { 0x00, 0x18, 0x08 }.  What the three blocks select is not known (smooth writes them identically): the flat forms are the captured ones.
 * Shapes with a capture: flat only (r2_f_interp_flat), noperspective only (r2_f_interp_noperspective), 4 smooth + 1 flat (r_depth_out); anything else is flagged unproven.
 * A textured program (first slot 3) gets the template's coordinate entry { 1d, 1, 1 } in front (D.17: cf numbering from the oracle, the table bytes are the same fitted rule, unproven). */
static int build_cf_modes(const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t cap)
{
    struct ent { uint32_t mode, n, src, dst; } e[AGX_PIPE_MAX_VARYING];
    uint32_t ne = 0, i, j, k, tot[3] = { 0, 0, 0 }, total = 0, hdr, hdr2, blk, nsm;
    uint8_t *b;
    uint32_t lead = in->fs_nvarying && in->fs_varying[0].slot > 1 ? in->fs_varying[0].slot - 1 : 0;

    /* D.17: a textured pixel program (the fs_tex coordinate template): slots 1, 2 are the template's coordinate, a smooth vec2 read from cf1, cf2 (W = cf0), source = destination as in build_cf.
     * The compiler numbers the program's own registers after it (W, coordinate, smooth, flat, noperspective: the oracle's order for the same shaders, test_texvary.py). */
    if (lead) {
        if (lead != 2)
            return pfail(why, cap, "the pixel program's first interpolation slot is %u: the template's coordinate varying has 2 components (slots 1, 2)", lead + 1);
        e[0].mode = 0; e[0].n = 2; e[0].src = 1; e[0].dst = 1;
        ne = 1;
        tot[0] += 2;
        total += 2;
    }
    for (i = 0; i < in->fs_nvarying; i++) {
        const agx_pipe_varying *v = &in->fs_varying[i];

        if (v->mode > 2)
            return pfail(why, cap, "interpolation mode %u", v->mode);
        if (i && e[ne - 1].mode == v->mode && e[ne - 1].src + e[ne - 1].n == v->slot && e[ne - 1].dst + e[ne - 1].n == v->cf && v->location == in->fs_varying[i - 1].location) {
            e[ne - 1].n++;
        } else {
            if (ne == AGX_PIPE_MAX_VARYING - 1)
                return pfail(why, cap, "more than %u varying locations", AGX_PIPE_MAX_VARYING);
            e[ne].mode = v->mode; e[ne].n = 1; e[ne].src = v->slot; e[ne].dst = v->cf;
            ne++;
        }
        tot[v->mode]++;
        total++;
    }
    for (i = 0; i < ne; i++) {
        if (e[i].n > 4)
            return pfail(why, cap, "varying location with %u components in one mode (a vector has 1..4)", e[i].n);
    }
    for (i = 0; i < ne; i++)
        for (j = i + 1; j < ne; j++)
            if (e[j].dst < e[i].dst) {
                struct ent t = e[i];
                e[i] = e[j]; e[j] = t;
            }
    nsm = tot[0] ? 1u : 0u;
    /* FRAGW (g13_fragpos_zw / _zw_smooth): a program that reads gl_FragCoord.w has the W entry at cf0 and its varyings from cf1, also when none of them is smooth.  The z entry (the
     * noperspective ZPOS varying) comes first, the W entry behind it; the PPP fragment record then must say entries + W (gen1 takes pl->fs_cf_count, vc_wfrag), not the vertex formula. */
    uint32_t wfrag = 0;

    if (!nsm && ne && (agx_gg_bits() & AGX_GG_FRAGW)) {
        uint32_t mn = e[0].dst;

        for (i = 1; i < ne; i++)
            if (e[i].dst < mn)
                mn = e[i].dst;
        if (mn == 1u)
            nsm = wfrag = 1u;
    }
    out->wfrag = wfrag;
    /* INTEGRATION.md 015: one entry per run of up to 4 cf registers (cf_pack), so that the binding count = entries + W */
    {
        struct ent r[AGX_PIPE_MAX_VARYING];
        uint32_t nr = 0, need = 0;

        for (i = 0; i < ne; i = j) {
            uint32_t run = e[i].n;

            for (j = i + 1; j < ne && e[j].mode == e[i].mode && e[j].src == e[j - 1].src + e[j - 1].n && e[j].dst == e[j - 1].dst + e[j - 1].n; j++)
                run += e[j].n;
            need += (run + 3) / 4;
        }
        if (need < ne) {
            for (i = 0; i < ne; i = j) {
                uint32_t run = e[i].n, o;

                for (j = i + 1; j < ne && e[j].mode == e[i].mode && e[j].src == e[j - 1].src + e[j - 1].n && e[j].dst == e[j - 1].dst + e[j - 1].n; j++)
                    run += e[j].n;
                for (o = 0; o < run; o += 4) {
                    r[nr].mode = e[i].mode; r[nr].n = run - o > 4 ? 4 : run - o; r[nr].src = e[i].src + o; r[nr].dst = e[i].dst + o;
                    nr++;
                }
            }
            memcpy(e, r, nr * sizeof *e);
            ne = nr;
        }
    }
    out->smooth_comps = tot[0];
    out->flat_comps = tot[1];
    out->nop_comps = tot[2];
    out->cf_count = ne + nsm;
    hdr = 1 + total;
    hdr2 = total + nsm;
    blk = 4 + 4 * nsm + 4 * ne;
    out->cf_len = (0x40 + 3 * blk + 63) & ~63u;
    if (out->cf_len > AGX_PIPE_CF_MAX)
        return pfail(why, cap, "CF table of %u bytes", out->cf_len);
    memset(out->cf_record, 0, out->cf_len);
    out->cf_record[0] = (uint8_t)out->cf_len;
    out->cf_record[1] = (uint8_t)(out->cf_len >> 8);
    b = out->cf_record + 0x40;
    for (k = 0; k < 3; k++) {
        static const uint8_t flatbits[3] = { 0x00, 0x18, 0x08 };

        *b++ = (uint8_t)hdr; *b++ = (uint8_t)hdr2; *b++ = 0; *b++ = 0;
        if (nsm && !wfrag) {
            *b++ = 0x0c; *b++ = 0; *b++ = 0; *b++ = 0;
        }
        for (j = 0; j < ne; j++) {
            *b++ = (uint8_t)((e[j].mode == 0 ? 0x1cu : e[j].mode == 2 ? (wfrag ? 0x2cu : 0x0cu) : flatbits[k]) | (e[j].n - 1));      /* FRAGW: with the W entry a noperspective entry is Apple's z entry 0x2c (g13_fragpos_zw) */
            *b++ = (uint8_t)e[j].src;
            *b++ = (uint8_t)e[j].dst;
            *b++ = 0;
        }
        if (wfrag) {      /* g13_fragpos_zw: the z entry first, the W entry behind it */
            *b++ = 0x0c; *b++ = 0; *b++ = 0; *b++ = 0;
        }
    }
    {
        int cap_shape = (tot[0] == 0 && tot[2] == 0 && ne >= 1) || (tot[0] == 0 && tot[1] == 0 && ne >= 1) || (tot[0] == 4 && tot[1] == 1 && tot[2] == 0 && ne == 2);

        if (!cap_shape)
            out->unproven |= 1;
    }
    return 0;
}

/* smooth entries (destination = source slot, in slot order): re-cut runs of consecutive slots into entries of up to 4 registers when that gives fewer entries; returns the component total */
static uint32_t cf_pack(uint32_t *dest, uint32_t *comps, uint32_t *n, uint32_t total)
{
    uint32_t nd[AGX_PIPE_MAX_VARYING], nc[AGX_PIPE_MAX_VARYING], m = 0, need = 0, i, j;

    for (i = 0; i < *n; i = j) {
        uint32_t run = comps[i];

        for (j = i + 1; j < *n && dest[j] == dest[j - 1] + comps[j - 1]; j++)
            run += comps[j];
        need += (run + 3) / 4;
    }
    if (need >= *n)
        return total;
    for (i = 0; i < *n; i = j) {
        uint32_t run = comps[i], o;

        for (j = i + 1; j < *n && dest[j] == dest[j - 1] + comps[j - 1]; j++)
            run += comps[j];
        for (o = 0; o < run; o += 4) {
            nd[m] = dest[i] + o;
            nc[m] = run - o > 4 ? 4 : run - o;
            m++;
        }
    }
    memcpy(dest, nd, m * sizeof *dest);
    memcpy(comps, nc, m * sizeof *comps);
    *n = m;
    return total;
}

static int build_cf(const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t cap)
{
    /* agx-tex-fix (ub_v2_3 diagnosis): the compiler's varying list of a textured pixel program does NOT contain the texture coordinate: the entries start at slot k + 1 + frag_slot_base
     * (3 for the textured class, agx3_binding.h), slots 1, 2 are the template's coordinate varying.  The table must still bind them: dest slot 1.., source = the vertex varying after the
     * listed ones (vs base COL_UV: colour = varying 0, uv = varying 1).  Captured form (fs_half, 4 + 2 components): { 1f 03 01 }, { 1d 01 05 } = { 0x1c | n - 1, dest slot, source + 1 }, in
     * source order, header 1 + all components.  Without this the table of ps_textured described 4 components (one vec4 at slot 1) and the program read its coordinate from the colour. */
    uint32_t loc_comps[AGX_PIPE_MAX_VARYING], loc_id[AGX_PIPE_MAX_VARYING], loc_dest[AGX_PIPE_MAX_VARYING], nloc = 0, i, j, k, total = 0, blk, hdr, lead = 0, listed = 0;
    uint8_t *b;
    int all4 = 1, onev = 0;

    for (i = 0; i < in->fs_nvarying; i++)
        if (in->fs_varying[i].mode != 0)
            return build_cf_modes(in, out, why, cap);
    memset(loc_comps, 0, sizeof loc_comps);
    /* the list is in slot order; consecutive slots of one location are one vector */
    for (i = 0; i < in->fs_nvarying; i++) {
        const agx_pipe_varying *v = &in->fs_varying[i];

        if (i == 0 && v->slot > 1)
            lead = v->slot - 1;                                 /* slots 1 .. lead belong to the template's coordinate varying */
        for (j = 0; j < nloc; j++)
            if (loc_id[j] == v->location)
                break;
        if (j == nloc) {
            if (nloc == AGX_PIPE_MAX_VARYING - 1)
                return pfail(why, cap, "more than %u varying locations", AGX_PIPE_MAX_VARYING);
            loc_id[nloc] = v->location;
            loc_dest[nloc] = v->slot;
            nloc++;
        }
        loc_comps[j]++;
    }
    listed = in->fs_nvarying;
    if (!lead && !in->fs_nvarying && in->fs_has_tex && !in->fs_gentex)
        lead = 2;    /* INTEGRATION.md 021: a textured program whose only varying is the coordinate (ps_tex): the list is empty, the coordinate is still interpolated from slots 1, 2 (vs base UV: 2 varying components) */
    if (lead) {                                                 /* the implicit coordinate: a location after the listed ones, its source follows their components */
        uint32_t maxloc = 0;

        if (lead != 2)
            return pfail(why, cap, "the pixel program's first interpolation slot is %u: the template's coordinate varying has 2 components (slots 1, 2)", lead + 1);
        for (j = 0; j < nloc; j++)
            if (loc_id[j] >= maxloc)
                maxloc = loc_id[j] + 1;
        loc_id[nloc] = maxloc;
        loc_dest[nloc] = 1;
        loc_comps[nloc] = lead;
        nloc++;
    }
    /* 026: entries in destination order (the proven bridge-v2-fix3 table is `1d 01 01 | 1f 03 03`: uv first); src below = dest (the template vertex program stores uv at slots 1, 2, colour at 3..6) */
    for (i = 0; i < nloc; i++)
        for (j = i + 1; j < nloc; j++)
            if (loc_dest[j] < loc_dest[i]) {
                uint32_t t;
                t = loc_id[i]; loc_id[i] = loc_id[j]; loc_id[j] = t;
                t = loc_comps[i]; loc_comps[i] = loc_comps[j]; loc_comps[j] = t;
                t = loc_dest[i]; loc_dest[i] = loc_dest[j]; loc_dest[j] = t;
            }
    for (j = 0; j < nloc; j++) {
        if (loc_comps[j] < 1 || loc_comps[j] > 4)
            return pfail(why, cap, "varying location %u has %u components (a vector has 1..4)", loc_id[j], loc_comps[j]);
        total += loc_comps[j];
        all4 &= loc_comps[j] == 4;
    }
    (void)listed;
    /* INTEGRATION.md 015 (vary4 on the M5: the LAST entry of `1f 01 01 | 1d 05 05 | 1c 07 07 | 1d 08 08` read 0, cf count 4): the PPP fragment record's count is the number of CF
     * BINDINGS (entries + W; hardware fact calls it 'CF bindings' and its ceil(components / 4) + 1 rule fits because Apple packs every run of cf registers into vec4 entries).  Locations with
     * fewer than 4 components left more entries than that rule: a contiguous run of slots is re-cut into entries of up to 4 registers (slots 1..9: 1f 01 01 | 1f 05 05 | 1c 09 09), only when
     * that lowers the entry count, so every table that already fits (the proven bridge-v2-fix3 `1d 01 01 | 1f 03 03`) stays byte-identical. */
    total = cf_pack(loc_dest, loc_comps, &nloc, total);
    onev = nloc == 1 && (loc_comps[0] == 2 || loc_comps[0] == 4);
    out->smooth_comps = total;
    out->cf_count = total ? nloc + 1 : 0;
    if (!total) {
        out->cf_len = 0;
        return 0;
    }
    hdr = 1 + total;
    blk = 8 + 4 * nloc;
    out->cf_len = (0x40 + 3 * blk + 63) & ~63u;
    if (out->cf_len > AGX_PIPE_CF_MAX)
        return pfail(why, cap, "CF table of %u bytes", out->cf_len);
    memset(out->cf_record, 0, out->cf_len);
    out->cf_record[0] = (uint8_t)out->cf_len;
    out->cf_record[1] = (uint8_t)(out->cf_len >> 8);
    b = out->cf_record + 0x40;
    for (k = 0; k < 3; k++) {
        *b++ = (uint8_t)hdr; *b++ = (uint8_t)hdr; *b++ = 0; *b++ = 0;
        *b++ = 0x0c; *b++ = 0; *b++ = 0; *b++ = 0;
        for (j = 0; j < nloc; j++) {
            *b++ = (uint8_t)(0x1c | (loc_comps[j] - 1));
            *b++ = (uint8_t)loc_dest[j];
            *b++ = (uint8_t)loc_dest[j];  /* source slot == destination register (M2-PREP 15 / bridge-v2-fix3 model); was 1 + src[j] */
            *b++ = 0;
        }
    }
    if (!(onev || (all4 && nloc <= 8)))
        out->unproven |= 1;
    return 0;
}


#include "agxumd_vendor_data.h"

int agx_pipe_fs_esl_blend(uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_off, char *why, size_t whycap)
{
    if (!AGXUMD_VENDOR_DATA)
        return pfail(why, whycap, "vendor data not supplied (agxumd_vendor_data.h)");
    if (cap < AGX_PIPE_FS_ESL_BLEND_LEN)
        return pfail(why, whycap, "buffer too small");
    memcpy(out, k_fs_esl_blend, AGX_PIPE_FS_ESL_BLEND_LEN);
    *len = AGX_PIPE_FS_ESL_BLEND_LEN;
    *shdr_off = AGX_PIPE_FS_ESL_BLEND_SHDR;
    return 0;
}

int agx_pipe_derive(const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap)
{
    uint32_t uni;

    if (!in || !out)
        return pfail(why, whycap, "no input");
    memset(out, 0, sizeof *out);
    /* VARYINGS.md: the outputs word is n | n << 8 and the varying count of the VA0 table is n - 4 for every n; captured counts are 4, 5, 6, 8, 9, 10 and 36 (corpus census), the others use the same rule (unproven bit 3) */
    if (in->vs_nouts < 4 || in->vs_nouts > 36)
        return pfail(why, whycap, "vertex outputs %u: 4 .. 36 (py rules.output_class)", in->vs_nouts);
    uni = in->vs_uni_words ? in->vs_uni_words : AGX_PIPE_UNI_WORDS_MIN;
    if (uni < AGX_PIPE_UNI_WORDS_MIN || (uni > AGX_PIPE_UNI_WORDS_MAX && uni != AGX_PIPE_UNI_WORDS_XL))
        return pfail(why, whycap, "uniform window of %u words", uni);
    /* vertex launch: the corpus census (230 pipelines): flag word 0, word 2 0x1000000 (0x1000040 only vs_geo / tess), tail 0 (0x24 only the driver clear kernel); outputs = n | n << 8 (P, VERTEX.md) */
    out->vs_flag_word = 0;
    out->vs_word2 = 0x1000000u;
    out->vs_tail_word = 0;
    out->vs_outputs_word = agx_pipe_outputs_word(in->vs_nouts);
    /* fragment record: w0 0x1000000, w3 0, w4 0x1000000 (0x1000040: depth output / render-target index shaders, not in the class), w6 0 (1 / 3: discard, sample mask: not in the class); w1 = cf count << 16 | 0x100 */
    if (build_cf(in, out, why, whycap))
        return -1;
    out->fs_w0 = 0x1000000u;
    out->fs_w1 = out->cf_count ? (out->cf_count << 16 | 0x100u) : 0;
    out->fs_w3 = 0;
    out->fs_w4 = in->fs_blend_const ? 0x1000040u : 0x1000000u;      /* r_bl_const: 0x1000040 (P: stream diff r_bl_off -> r_bl_const, the only fragment record word besides the CF table address) */
    out->fs_w6 = 0;
    out->vs_vpslot = in->vs_vpslot ? 1u : 0u;
    if (in->vs_vpslot && in->fs_vpread)
        out->fs_w4 |= 0x40u;        /* GEO4 VPARRAY: g10_vp_psread (the pixel program reads the index) PppFs unk_4 0x1000040; without the read (g8_viewports) 0x1000000 */
    if (in->fs_ms_w6) {     /* MSBLW6: g8_ms4_blend / g8_ms4_blend3 captures (MSAA-DECODE.md 2.2): every 4x tile-reading pipeline has w4 0x1000040 and w6 1 (the opaque 4x pipeline 0x1000000 / 0) */
        out->fs_w4 |= 0x40u;
        out->fs_w6 = in->fs_ms_w6;
    }
    if (in->fs_ms_loop)     /* MSLOOP4 (g10_ms4_psatom C: PppFs unk_6 = 3 = the program has a backward branch; unk_4 stays 0x1000000) */
        out->fs_w6 = 3;
    {   /* CAPTURE-P9-DIFF.md 5: Apple writes 1 for texture-sampling pixel programs and 3 for programs with a backward branch / loop; AGXUMD_FS_W6=<0..15> overrides it per process (default 0: unchanged) */
        const char *e = getenv("AGXUMD_FS_W6");
        char *end = NULL;
        unsigned long v = e && e[0] ? strtoul(e, &end, 10) : 0ul;

        if (e && e[0] && end && !*end && v <= 15ul)
            out->fs_w6 = (uint32_t)v;
    }
    if (out->smooth_comps + out->flat_comps + out->nop_comps + 4 + out->vs_vpslot + (in->vs_psize ? 1u : 0u) > in->vs_nouts)
        return pfail(why, whycap, "the pixel program interpolates %u components, the vertex program writes %u outputs (%u varying components)", out->smooth_comps + out->flat_comps + out->nop_comps, in->vs_nouts, in->vs_nouts - 4);
    out->vs_uni_words = uni;
    if (uni > AGX_PIPE_UNI_WORDS_MIN)
        out->unproven |= 2;
    if (!(in->vs_nouts == 4 || in->vs_nouts == 5 || in->vs_nouts == 6 || in->vs_nouts == 8 || in->vs_nouts == 9 || in->vs_nouts == 10 || in->vs_nouts == 36))
        out->unproven |= 8;
    return 0;
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* vertex ESL block                                                                                                                                    */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* agx_esl_rld_ex of the core (win/gpu/agxkmd/core/agx_chan.c): r<dest>.. = count words at [r<pair>:r<pair+1>] (the compute-state-block form, hardware-proven for compute) */
static void put_rld(uint8_t *ins, unsigned dest, unsigned pair, unsigned count)
{
    ins[0] = (uint8_t)((dest & 15u) << 4 | 0xf);
    ins[1] = (uint8_t)(pair << 1);
    ins[2] = (uint8_t)(3u | (dest >> 4) << 6);
    ins[3] = 0;
    ins[4] = (uint8_t)((count + 3) << 5 | 8);
    ins[5] = count == 1 ? 4 : 0x0c;
    ins[6] = 0;
    ins[7] = 0x40;
}

#define ESL_TPL_LEN 160u
int agx_pipe_vs_esl(const uint8_t *t, uint32_t tl, uint32_t n, uint8_t *out, uint32_t cap, uint32_t *len, char *why, size_t whycap)
{
    static const uint8_t rld0[8] = { 0xaf, 0x04, 0x03, 0x00, 0xa8, 0x0c, 0x00, 0x40 }, rld1[8] = { 0xcf, 0x18, 0x03, 0x00, 0xa8, 0x0c, 0x00, 0x40 };
    uint32_t o = 0, i, nw, c1, c2, npair;
    uint8_t *w;

    /* tl == 160: the plain triangle class; tl > 160 (a multiple of 16): the form of a Load donor (LOAD.md, r2_f_fbfetch: the same prefix, then tail blocks behind the end program: a second class block
     * with a helper-call site); the tail is copied unchanged, behind the longer window */
    if (!t || tl < ESL_TPL_LEN || tl > 512 || (tl & 15u) || t[0] != 0x2c || t[8] != 0x3c || t[16] != 0xcc || t[24] != 0xdc || memcmp(t + 0x20, rld0, 8) || memcmp(t + 0x28, rld1, 8) || t[0x80] != 0x0b || t[0x90 + 8] != 0x0e)
        return pfail(why, whycap, "the pack's vertex ESL block is not the 160-byte form (or the longer form of a Load donor) this derivation knows (2 address pairs, 2 rld, class block, 4 moves, end program, tail)");
    if (n < AGX_PIPE_UNI_WORDS_MIN || (n > AGX_PIPE_UNI_WORDS_MAX && n != AGX_PIPE_UNI_WORDS_XL))
        return pfail(why, whycap, "uniform window of %u words", n);
    if (n == AGX_PIPE_UNI_WORDS_XL) {
        /* BINDLIM: U0..U31.  The template's two pairs (D0 + 0xa0 -> r2:r3, the vs_const table -> r12:r13) and a third (r4:r5 = table + 0x10: the 10-word form's site layout, unused by the loads),
         * `rld r10 <- [D0 + 0xa0] n=2`, then the 30 table words U2..U31 in the pixel block's 32-word form (Apple's dwm9lit): rld r(12 + 4k) <- [r12 + 0x10 k], k descending so that k = 0
         * overwrites the pair last (byte 7 = 0x40 | offset >> 3), the template's body, moves U0..U31 = r10..r41 (U16..: index bits 4..5 at byte 2 bits 6..7), the end program.
         * UNPROVEN: no vertex capture loads more than 10 words (the pixel form is Apple's) */
        uint32_t k, need;

        if (tl != ESL_TPL_LEN)
            return pfail(why, whycap, "the 32-word vertex window is derived for the 160-byte vertex ESL block only (this one has %u bytes)", tl);
        need = 3 * 16 + 8 + 8 * 8 + (0x80 - 0x30) + 4 * n + (tl - 0x90);
        need = (need + 15) & ~15u;
        if (cap < need)
            return pfail(why, whycap, "buffer too small");
        memset(out, 0, need);
        w = out;
        memcpy(w + o, t, 32); o += 32;
        memcpy(w + o, t + 16, 16);
        w[o] = 0x4c; w[o + 8] = 0x5c;
        o += 16;
        memcpy(w + o, rld0, 8); o += 8;
        for (k = 8; k-- > 0;) {                                         /* 30 words: k = 7 loads 2 (U30, U31), the others 4 */
            put_rld(w + o, 12 + 4 * k, 12, k == 7 ? 2u : 4u);
            w[o + 7] = (uint8_t)(0x40 | (0x10 * k) >> 3);
            o += 8;
        }
        memcpy(w + o, t + 0x30, 0x80 - 0x30); o += 0x80 - 0x30;
        for (i = 0; i < n; i++) {
            w[o++] = (uint8_t)(i << 4 | 0x0b);
            w[o++] = (uint8_t)((10 + i) << 1);
            w[o++] = (uint8_t)(0x09 | (i >> 4) << 6);
            w[o++] = i == 0 ? 0x44 : 0x04;
        }
        memcpy(w + o, t + 0x90, tl - 0x90); o += tl - 0x90;
        o = (o + 15) & ~15u;
        *len = o;
        return 0;
    }
    if (n == AGX_PIPE_UNI_WORDS_MIN) {
        if (cap < tl)
            return pfail(why, whycap, "buffer too small");
        memcpy(out, t, tl);
        *len = tl;
        return 0;
    }
    if (tl > ESL_TPL_LEN && n != AGX_PIPE_UNI_WORDS_MAX)
        return pfail(why, whycap, "the Load donor's vertex ESL block (%u bytes) is derived for the 4 and the 10 word window only (a window of %u words has no 16-byte aligned tail)", tl, n);
    nw = n - 2;                                    /* words of the table at vs_const + 0x20 (U2..) */
    c1 = nw > 4 ? 4 : nw;
    c2 = nw - c1;
    npair = c2 ? 3u : 2u;
    {
        uint32_t need = npair * 16 + npair * 8 + (0x80 - 0x30) + 4 * n + (tl - 0x90);

        need = (need + 15) & ~15u;
        if (cap < need)
            return pfail(why, whycap, "buffer too small");
        memset(out, 0, need);
        w = out;
        memcpy(w + o, t, 32); o += 32;                                  /* pair 0 (descriptor D0+0xa0 -> r2:r3), pair 1 (table -> r12:r13) */
        if (c2) {                                                       /* pair 2: r4:r5 = table + 0x10 (the site's target is set by the caller) */
            memcpy(w + o, t + 16, 16);
            w[o] = 0x4c; w[o + 8] = 0x5c;
            o += 16;
        }
        memcpy(w + o, rld0, 8); o += 8;                                  /* r10:r11 = [D0 + 0xa0] (vertex buffer 0) */
        put_rld(w + o, 12, 12, c1); o += 8;                              /* r12.. = table words 0..c1-1 */
        if (c2) {
            put_rld(w + o, 16, 4, c2);                                   /* r16.. = table words 4.. */
            o += 8;
        }
        memcpy(w + o, t + 0x30, 0x80 - 0x30); o += 0x80 - 0x30;         /* speclm, ldshdr, sizes, the macOS tail: the template's */
        for (i = 0; i < n; i++) {                                       /* u<i> = r<10+i> (agx_esl_tab_block_ex) */
            w[o++] = (uint8_t)(i << 4 | 0x0b);
            w[o++] = (uint8_t)((10 + i) << 1);
            w[o++] = 0x09;
            w[o++] = i == 0 ? 0x44 : 0x04;
        }
        memcpy(w + o, t + 0x90, tl - 0x90); o += tl - 0x90;              /* the end program (and, for a Load donor, the tail blocks behind it) */
        o = (o + 15) & ~15u;
        *len = o;
    }
    return 0;
}

/* CAPIMPL (G4DEC 1e, g4_vs_cb14 C): the 32-word vertex window loaded from the per-launch D0 table.  The template's pairs (D0 + 0xa0 -> r2:r3, vs_const -> r12:r13) and the BINDLIM
 * third pair (unused here), then eight lddev.4 r(10 + 4k) <- [r2:r3 + 0x10 k], k = 7 first (Apple's vertex ESL loads its 14 buffer pointers this way: seven lddev.4, offsets 0x60 .. 0,
 * byte for byte the same instructions as k = 6 .. 0 here), the template's body, moves U0..U31 = r10..r41, the end program.  The table is D0 + 0xa0 + 8 e = U2e / U2e+1 (agx_pipe_d0_table_xl). */
int agx_pipe_vs_esl_d0(const uint8_t *t, uint32_t tl, uint8_t *out, uint32_t cap, uint32_t *len, char *why, size_t whycap)
{
    const uint32_t n = AGX_PIPE_UNI_WORDS_XL, need = 3 * 16 + 8 * 8 + (0x80 - 0x30) + 4 * n + (ESL_TPL_LEN - 0x90);
    uint32_t o = 0, i, k;

    if (agx_pipe_vs_esl(t, tl, AGX_PIPE_UNI_WORDS_MIN, out, cap, len, why, whycap))     /* the template checks */
        return -1;
    if (tl != ESL_TPL_LEN)
        return pfail(why, whycap, "the D0-table vertex window is derived for the 160-byte vertex ESL block only (this one has %u bytes)", tl);
    if (cap < need)
        return pfail(why, whycap, "buffer too small");
    memset(out, 0, need);
    memcpy(out + o, t, 32); o += 32;
    memcpy(out + o, t + 16, 16);
    out[o] = 0x4c; out[o + 8] = 0x5c;
    o += 16;
    for (k = 8; k-- > 0;) {
        put_rld(out + o, 10 + 4 * k, 2, 4);
        out[o + 7] = (uint8_t)(0x40 | (0x10 * k) >> 3);
        o += 8;
    }
    memcpy(out + o, t + 0x30, 0x80 - 0x30); o += 0x80 - 0x30;
    for (i = 0; i < n; i++) {
        out[o++] = (uint8_t)(i << 4 | 0x0b);
        out[o++] = (uint8_t)((10 + i) << 1);
        out[o++] = (uint8_t)(0x09 | (i >> 4) << 6);
        out[o++] = i == 0 ? 0x44 : 0x04;
    }
    memcpy(out + o, t + 0x90, ESL_TPL_LEN - 0x90); o += ESL_TPL_LEN - 0x90;
    *len = o;
    return 0;
}

/* CAPIMPL: the D0 table entries 1..15 (U2..U31; entry 0 = U0/U1 is D0 + 0xa0, the vertex buffer word the generator writes) into tab[0x78] = D0 + 0xa8.. */
void agx_pipe_d0_table_xl(const uint32_t uni[10], const uint32_t unix_[22], uint8_t tab[AGX_PIPE_D0_TABLE_XL_LEN - 8])
{
    uint32_t i;

    for (i = 2; i < AGX_PIPE_UNI_WORDS_XL; i++) {
        uint32_t v = i < 10 ? uni[i] : unix_[i - 10], off = 4 * (i - 2);

        tab[off] = (uint8_t)v;
        tab[off + 1] = (uint8_t)(v >> 8);
        tab[off + 2] = (uint8_t)(v >> 16);
        tab[off + 3] = (uint8_t)(v >> 24);
    }
}

int agx_pipe_uni_table_xl(const uint32_t uni[10], const uint32_t unix_[22], uint8_t *rec, uint32_t reclen)
{
    uint32_t i;

    if (reclen < AGX_PIPE_UNI_TABLE_OFF + 4 * (AGX_PIPE_UNI_WORDS_XL - 2))
        return -1;
    for (i = 2; i < AGX_PIPE_UNI_WORDS_XL; i++) {
        uint32_t off = AGX_PIPE_UNI_TABLE_OFF + 4 * (i - 2), v = i < 10 ? uni[i] : unix_[i - 10];

        rec[off] = (uint8_t)v;
        rec[off + 1] = (uint8_t)(v >> 8);
        rec[off + 2] = (uint8_t)(v >> 16);
        rec[off + 3] = (uint8_t)(v >> 24);
    }
    return 0;
}

void agx_pipe_uni_table(const uint32_t uni[10], uint32_t words, uint8_t *rec, uint32_t reclen)
{
    uint32_t i;

    for (i = 2; i < words && i < 10; i++) {
        uint32_t off = AGX_PIPE_UNI_TABLE_OFF + 4 * (i - 2);

        if (off + 4 > reclen)
            return;
        rec[off] = (uint8_t)uni[i];
        rec[off + 1] = (uint8_t)(uni[i] >> 8);
        rec[off + 2] = (uint8_t)(uni[i] >> 16);
        rec[off + 3] = (uint8_t)(uni[i] >> 24);
    }
}


/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* pixel ESL block with a constant-buffer window (PS CBV)                                                                                              */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

static void put_pair(uint8_t *o, unsigned dest)
{
    unsigned k;

    for (k = 0; k < 2; k++) {                       /* two LoadImmediate32 halves {dest nibble | 0xc, 0x80, 2 | dest >> 4 << 6, 0, data}: the VA is written by the relocation (agx_esl_pair_set) */
        unsigned d = dest + k;

        o[8 * k] = (uint8_t)((d & 15u) << 4 | 0xc);
        o[8 * k + 1] = 0x80;
        o[8 * k + 2] = (uint8_t)(2u | (d >> 4) << 6);
        o[8 * k + 3] = 0;
    }
}

/* D3D11-PATH D.27: the op16926 word of a pixel ESL block (`x7 00 00 0d`, x = 0 plain, 2 discard, 4 texture), the first one before the block's end program; -1 when there is none */
int agx_pipe_fs_esl_tex_word(const uint8_t *b, uint32_t len)
{
    uint32_t q;

    if (!b)
        return -1;
    for (q = 0; q + 4 <= len; q++) {
        if (b[q] == 0x9f && q + 4 <= len && b[q + 1] == 0x17 && b[q + 2] == 0x00 && b[q + 3] == 0x04)
            return -1;
        if ((b[q] & 0x1f) == 0x07 && b[q + 1] <= 0x20 && b[q + 2] == 0 && b[q + 3] == 0x0d)     /* byte 1 = the staging size (P9HANG.md round 2: 0 in the templates, up to 4 here) */
            return (int)q;
    }
    return -1;
}

uint32_t agx_pipe_fs_stack_bytes(uint32_t ustage_end, int textured_class, int old)
{
    return old ? (textured_class ? 8u : 0u) : 4u * ustage_end;
}

int agx_pipe_fs_esl(const uint8_t *t, uint32_t tl, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap)
{
    return agx_pipe_fs_esl_ex(t, tl, 0, out, cap, len, shdr_delta, had_d5, why, whycap);
}

/* discard (INTEGRATION.md 015 / 016.3 / 026): the program has the discard frame: the 0x27 / 0x47 op16926 word and the 0x97 end program of capture G's discard pipelines.  Until 024 this
 * also added a ninth window word U8 = 0 (LoadImmediate32 r18 = 0; u8 = r18) for the frame's fourth source; since 026 the program makes that half itself (ldimm 0x100) and reads no U8. */
int agx_pipe_fs_esl_ex(const uint8_t *t, uint32_t tl, int discard, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap)
{
    return agx_pipe_fs_esl_win(t, tl, discard, AGX_PIPE_FS_UNI_WORDS, out, cap, len, shdr_delta, had_d5, why, whycap);
}

int agx_pipe_fs_esl_win(const uint8_t *t, uint32_t tl, int discard, uint32_t nwin, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap)
{
    uint32_t e, head, nold, body_len, o = 0, i, j, endlen, bo;
    int d5;

    if (nwin != AGX_PIPE_FS_UNI_WORDS && nwin != AGX_PIPE_FS_UNI_WORDS_X && nwin != AGX_PIPE_FS_UNI_WORDS_XL)
        return pfail(why, whycap, "pixel window of %u words (8, 12 or 32)", nwin);
    bo = nwin == AGX_PIPE_FS_UNI_WORDS_XL ? 96u : nwin == AGX_PIPE_FS_UNI_WORDS_X ? 72u : 48u;     /* where the template's body lands */

    if (!t || tl < 64 || tl > AGX_PIPE_FS_ESL_MAX)
        return pfail(why, whycap, "the pack's pixel ESL block has %u bytes (derivation knows 96 plain / 144 textured, and the Load pass form of up to %u bytes: the plain head, its end, a tail program)", tl,
                     AGX_PIPE_FS_ESL_MAX);
    d5 = t[0] == 0x2c && t[8] == 0x3c && t[0x10] == 0xaf;
    head = d5 ? 0x18u : 0u;
    nold = d5 ? 4u : 0u;
    e = 0;
    if (tl > 160 && !d5 && t[0] != 0x17) {
        /* MSLOAD: the 4x MSAA Load templates (g3_ms4_ls / g3_ms4_lr: 384 / 368 bytes) carry Apple's own CBV head in front of the plain block: two address pairs (r10:r11, r14:r15), two rld, then the
         * plain head (`17 00 00 ..`, ldshdr at +8) up to its eight window moves U0..U7 (U0 / U1 = r0, U2.. = r10..r15), the end program `9f 17 00 04` (2-byte aligned: +0xa6) and the tail
         * program.  The derivation drops the prefix and the head's moves and builds its own pairs / rld / moves (as for the plain form); the plain body, the end and the tail are Apple's bytes.
         * had_d5 = 2: the block had three relocation sites (its two pairs and the ldshdr) */
        uint32_t pq, em;

        for (pq = 0x20; pq <= 0x40 && !(t[pq] == 0x17 && t[pq + 1] == 0 && t[pq + 2] == 0 && t[pq + 8] == 0x87); pq += 2)
            ;
        for (em = pq + 44; em + 4 <= tl && em <= 0x100; em += 2)
            if (t[em] == 0x9f && t[em + 1] == 0x17 && t[em + 2] == 0x00 && t[em + 3] == 0x04)
                break;
        if (pq <= 0x40 && em + 4 <= tl && em <= 0x100) {
            int moves = 1;

            for (i = 0; i < 8; i++) {
                const uint8_t *m = t + em - 32 + 4 * i;

                if (m[0] != (uint8_t)(i << 4 | 0x0b) || (m[3] & 0xbf) != 0x04)
                    moves = 0;
            }
            if (moves) {
                d5 = 2;
                head = pq;
                nold = 8;
                e = em;
            }
        }
    }
    if (d5 == 2) {
        ;
    } else if (tl <= 160) {
        for (e = (tl - 4) & ~3u; e >= 4; e -= 4)                   /* the end program starts at the last `9f 17 00 04` */
            if (t[e] == 0x9f && t[e + 1] == 0x17 && t[e + 2] == 0x00 && t[e + 3] == 0x04)
                break;
    } else {
        /* D3D11-PATH D.14: the pixel ESL block of Apple's Load passes (r2_clrdraw_L_S, r2_f_fbfetch: 384 bytes) is the plain head (specLM, ldshdr, specTPR, the cluster address), its end
         * (op14763 #0x2f3 `9f 17 00 04`, copy, op706) and behind that end a tail program (moves U0..U47 = R10..R52, rld, lddev: no relocation site, nothing in the head refers to it).  Apple's
         * own CBV form puts the pairs, rld and moves in the head; the end and the tail are carried behind it unchanged, moved with the head (the first `9f 17 00 04` is the head's end). */
        for (e = 4; e + 4 <= tl; e += 4)
            if (t[e] == 0x9f && t[e + 1] == 0x17 && t[e + 2] == 0x00 && t[e + 3] == 0x04)
                break;
        if (e + 4 > tl || e > 160)
            e = 0;
    }
    if (e < 4)
        return pfail(why, whycap, "the pack's pixel ESL block has no end program");
    if (e < head + 4 * nold)
        return pfail(why, whycap, "the pack's pixel ESL block is shorter than its own window");
    body_len = e - head - 4 * nold;
    if (d5 == 1) {
        for (i = 0; i < nold; i++) {
            const uint8_t *m = t + e - 4 * (nold - i);

            if ((m[0] & 0xf) != 0xb || m[1] != (uint8_t)((10 + i) << 1))
                return pfail(why, whycap, "the pack's textured pixel ESL block does not carry the moves U0..U3 = r10..r13");
        }
    } else if (t[head] != 0x17) {
        return pfail(why, whycap, "the pack's plain pixel ESL block does not start with the class block");
    }
    for (endlen = tl - e; endlen > 1 && t[e + endlen - 1] == 0; endlen--)
        ;
    {
        uint32_t need = bo + body_len + 4 * nwin + 12 + endlen + 16;

        if (cap < need)
            return pfail(why, whycap, "buffer too small");
        memset(out, 0, need);
    }
    put_pair(out + o, 2); o += 16;                                  /* D5 pointer -> r2:r3 (the template's own pair when it has one: same bytes) */
    if (nwin == AGX_PIPE_FS_UNI_WORDS_XL) {
        /* P9HANG round 11 / 12: the 32-word window U0..U31 (Apple's dwm9lit: 28 preloaded words U4..U31) in Apple's form (CAPTURE-DWM-DIFF.md, FS record +0x010..+0x05c of
         * g_p9_dwm9lit): one pair r14:r15 = record + 0x10, then seven lddev r(14 + 4k)..r(17 + 4k) = [r14 + 0x10 k] in descending k (k = 6 first: the last load overwrites the pair
         * itself), byte 7 = 0x40 | offset >> 3.  U4 + i sits at record + 0x10 + 4 i (U4..U31 = +0x10..+0x7f; the record stays 0x80 bytes) */
        put_pair(out + o, 14); o += 16;
        put_rld(out + o, 10, 2, 4); out[o + 7] = 0x40; o += 8;       /* r10..r13 = [D5 + 0xb80] (U0..U3, as below) */
        for (i = 7; i-- > 0;) {
            put_rld(out + o, 14 + 4 * i, 14, 4); out[o + 7] = (uint8_t)(0x40 | (0x10 * i) >> 3); o += 8;
        }
    } else {
    put_pair(out + o, 14); o += 16;                                 /* ETAB table pointer -> r14:r15 */
    if (nwin == AGX_PIPE_FS_UNI_WORDS_X) {                           /* P9HANG round 4: the third pair r4:r5 = table + 0x10 (as the vertex block's 10-word form) */
        put_pair(out + o, 4); o += 16;
    }
    put_rld(out + o, 10, 2, 4); out[o + 7] = 0x40; o += 8;           /* r10..r13 = [D5 + 0xb80] (P: r_tex_cube) */
    put_rld(out + o, 14, 14, 4); out[o + 7] = 0x40; o += 8;          /* r14..r17 = the table (P: r_tex_cube) */
    if (nwin == AGX_PIPE_FS_UNI_WORDS_X) {
        put_rld(out + o, 18, 4, 4); out[o + 7] = 0x40; o += 8;       /* r18..r21 = table words 4..7 (U8..U11) */
    }
    }
    memcpy(out + o, t + head, body_len); o += body_len;              /* speclm, ldshdr, sizes, the template's tail */
    for (j = 0; j < nwin; j++) {                                     /* u<i> = r<10+i>; the 32-word window in Apple's order: U0..U3, then U28..U31, U24..U27, .., U4..U7 (round 12) */
        i = nwin == AGX_PIPE_FS_UNI_WORDS_XL && j >= 4 ? 4 * (7 - (j - 4) / 4) + (j & 3u) : j;
        out[o++] = (uint8_t)(i << 4 | 0x0b);
        out[o++] = (uint8_t)((10 + i) << 1);
        out[o++] = (uint8_t)(0x09 | (i >> 4) << 6);                  /* U16..U31: bits 4..5 of the index at bits 6..7 (agx3 encoder: U16 = `0b344904`) */
        out[o++] = i == 0 ? 0x44 : 0x04;
    }
    memcpy(out + o, t + e, endlen);
    if (discard) {
        /* INTEGRATION 016.3, the discard pipelines of capture G (g_c_discard_vary: no texture, g_c_discard: texture) against their plain twins (g_r_flat, g_c_fsbytes): the end
         * program starts with 0x97 instead of 0x9f, and the op16926 word behind ldshdr has 0x27 (no texture; 0x47 with a texture) instead of 0x07 */
        uint32_t q;

        out[o] = 0x97;
        for (q = bo; q + 4 <= bo + body_len; q++)
            if (out[q] == 0x07 && out[q + 1] == 0x00 && out[q + 2] == 0x00 && out[q + 3] == 0x0d) {
                out[q] = d5 == 1 ? 0x47 : 0x27;
                break;
            }
    }
    o += endlen;
    o = (o + 15) & ~15u;
    *len = o;
    *shdr_delta = bo - head;                                         /* the body moves from `head` to 48 (72: the 12-word window) */
    *had_d5 = d5;
    return 0;
}

void agx_pipe_fs_table(const uint32_t fs_uni[AGX_PIPE_FS_UNI_WORDS], uint8_t *rec, uint32_t reclen)
{
    uint32_t i;

    if (reclen < AGX_PIPE_FS_ETAB_LEN)
        return;
    memset(rec, 0, AGX_PIPE_FS_ETAB_LEN);
    rec[0] = (uint8_t)AGX_PIPE_FS_ETAB_LEN;
    rec[1] = (uint8_t)(AGX_PIPE_FS_ETAB_LEN >> 8);
    for (i = 4; i < AGX_PIPE_FS_UNI_WORDS; i++) {
        uint32_t off = AGX_PIPE_FS_TABLE_OFF + 4 * (i - 4);

        rec[off] = (uint8_t)fs_uni[i];
        rec[off + 1] = (uint8_t)(fs_uni[i] >> 8);
        rec[off + 2] = (uint8_t)(fs_uni[i] >> 16);
        rec[off + 3] = (uint8_t)(fs_uni[i] >> 24);
    }
}

void agx_pipe_fs_table_ovr(const uint32_t *words, uint32_t n, uint8_t *rec, uint32_t reclen)
{
    uint32_t i;

    if (reclen < AGX_PIPE_FS_ETAB_LEN || !words)
        return;
    for (i = 0; i < n && i < AGX_PIPE_FS_OVR_UNI_MAX; i++) {
        uint32_t off = n > 8 ? AGX_PIPE_FS_TABLE3_OFF + 4 * i : AGX_PIPE_FS_TABLE_OFF + 4 * i;     /* round 12: the 32-word window (n > 8) has U4.. at +0x10 (Apple's form), the others at +0x20 */

        rec[off] = (uint8_t)words[i];
        rec[off + 1] = (uint8_t)(words[i] >> 8);
        rec[off + 2] = (uint8_t)(words[i] >> 16);
        rec[off + 3] = (uint8_t)(words[i] >> 24);
    }
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* apply to an opened pack                                                                                                                             */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

static int getenv_flag(const char *name)
{
    const char *e = getenv(name);

    return e && *e == '1';
}

static uint8_t *own(agx_progpack *pp, const uint8_t *src, size_t len)
{
    uint8_t *b;

    if (pp->nowned >= sizeof pp->owned / sizeof pp->owned[0])
        return NULL;
    b = (uint8_t *)calloc(len ? len : 1, 1);
    if (!b)
        return NULL;
    if (src)
        memcpy(b, src, len);
    pp->owned[pp->nowned++] = b;
    return b;
}

/* the ldshdr site of an ESL item (the one that references the code record item) */
static int find_shdr(const agx_progpack *pp, const agx_pp_item *it, int32_t code_item)
{
    uint32_t k;

    for (k = 0; k < it->n_sites; k++) {
        const agx_pp_site *s = &pp->sites[it->first_site + k];

        if (s->form == AGX_PP_FORM_SHDR && (s->flags & AGX_PP_SITE_RECORD) && s->ref_item == code_item)
            return (int)(it->first_site + k);
    }
    return -1;
}

/* the vertex ESL block of the pack for the derived uniform window and the class byte of the compiled vertex record (shared by the colour-class and the zonly derivation) */
static int apply_vs_esl(agx_progpack *pp, agx_pp_item *ve, int sv, const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap)
{
    uint32_t cb = agx_pipe_class_byte(in->vs_record_size);
    if (!cb)
        return pfail(why, whycap, "vertex code record of %u bytes (not a multiple of 0x40, at least 0x80)", in->vs_record_size);
    {
        uint8_t buf[512];
        uint32_t len = 0, shdr_off = pp->sites[sv].offset, ns;
        uint8_t *b;
        agx_pp_site *ns_arr;

        const int d0t = out->vs_uni_words == AGX_PIPE_UNI_WORDS_XL && (agx_gg_bits() & AGX_GG_CAPIMPL);     /* CAPIMPL: the D0-table form */
        uint32_t site_delta = 24u;

        if (d0t ? agx_pipe_vs_esl_d0(ve->payload, ve->length, buf, sizeof buf, &len, why, whycap) : agx_pipe_vs_esl(ve->payload, ve->length, out->vs_uni_words, buf, sizeof buf, &len, why, whycap))
            return -1;
        if (d0t)
            site_delta = 64u;                                                         /* third pair + 8 lddev.4 in place of the template's 2 rld */
        if (out->vs_uni_words > AGX_PIPE_UNI_WORDS_MIN)
            shdr_off += d0t ? 64u : out->vs_uni_words == AGX_PIPE_UNI_WORDS_XL ? 72u : 24u;      /* XL (BINDLIM): third pair + 8 rld in place of the template's 2 rld + 1 */                                                /* the third address pair and the third rld sit before the block of the class */
        if (shdr_off + 2 >= len)
            return pfail(why, whycap, "ldshdr site outside its ESL block");
        buf[shdr_off + 2] = (uint8_t)cb;
        if (in->vs_sizes_x) {      /* LINKAGE2 VSEXP: the sizes word of the vertex block (`?7 00 00 0d`, specTPR: lo = 0x07 | flag << 5 | X << 6, byte 1 = X >> 2) declares the staging words, as the pixel block does */
            const int q = agx_pipe_fs_esl_tex_word(buf, len);

            if (q < 0)
                return pfail(why, whycap, "the vertex ESL block has no op16926 word (`?7 00 00 0d`) for the staging size");
            if ((uint32_t)(buf[q] >> 6 | buf[q + 1] << 2) < in->vs_sizes_x) {
                buf[q] = (uint8_t)((buf[q] & 0x3f) | (in->vs_sizes_x & 3u) << 6);
                buf[q + 1] = (uint8_t)(in->vs_sizes_x >> 2);
            }
        }
        b = own(pp, buf, len);
        if (!b)
            return pfail(why, whycap, "out of memory");
        if (out->vs_uni_words > AGX_PIPE_UNI_WORDS_MIN) {
            /* new sites: [0] descriptor pair, [1] table pair, [2] table pair 2 (appended), [ldshdr] moved; the item's sites must be contiguous: copy them to the end of the array */
            uint32_t k, base = pp->nsites;
            const agx_pp_site *old = pp->sites + ve->first_site;
            int tail = ve->n_sites == 4;

            if (ve->n_sites != 3 && ve->n_sites != 4)
                return pfail(why, whycap, "the pack's vertex ESL block has %u relocation sites (expected 3, or 4 for the Load donor form)", ve->n_sites);
            ns_arr = (agx_pp_site *)realloc(pp->sites, (base + 5) * sizeof *pp->sites);
            if (!ns_arr)
                return pfail(why, whycap, "out of memory");
            pp->sites = ns_arr;
            old = pp->sites + ve->first_site;
            for (k = 0; k < 3; k++)
                pp->sites[base + k] = old[k];
            ns = base;
            pp->sites[ns + 0].offset = 0;
            pp->sites[ns + 1].offset = 16;
            pp->sites[ns + 3] = old[2];
            pp->sites[ns + 3].offset = old[2].offset + site_delta;
            pp->sites[ns + 2] = old[1];                                     /* the same record, 16 bytes further */
            pp->sites[ns + 2].offset = 32;
            pp->sites[ns + 2].ref_off = old[1].ref_off + 16;
            pp->sites[ns + 2].target = old[1].target + 16;
            pp->nsites = base + 4;
            ve->first_site = ns;
            ve->n_sites = 4;
            if (tail) {      /* Load donor form: the site behind the end program moves with the tail */
                pp->sites[base + 4] = old[3];
                pp->sites[base + 4].offset = old[3].offset + (len - ve->length);
                pp->nsites = base + 5;
                ve->n_sites = 5;
            }
        }
        ve->payload = b;
        ve->length = len;
    }
    pp->vs_uni_words = out->vs_uni_words;
    pp->vs_d0_table = out->vs_uni_words == AGX_PIPE_UNI_WORDS_XL && (agx_gg_bits() & AGX_GG_CAPIMPL) ? 1u : 0u;
    return 0;
}

/* GG2SPEC A.2 item 1: the derivation for a pack whose pipeline has NO fragment function (the zonly template, a depth-only pass): the vertex half of agx_pipe_apply and nothing of the pixel half
 * (no fragment record, ESL block, CF table or code record).  The pipeline's fragment words stay zero; flags bit 0 / 1 stay clear, so the generator writes no fragment record. */
static int apply_zonly(agx_progpack *pp, agx_pp_pipe *pl, const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap)
{
    agx_pp_item *ve;
    int sv;

    if (pl->vs_esl < 0 || pl->vs_code < 0 || pl->vs_const < 0)
        return pfail(why, whycap, "the zonly pack's pipeline lacks the vertex ESL block, code record or constants record");
    if (agx_pipe_derive(in, out, why, whycap))
        return -1;
    if (out->cf_count)
        return pfail(why, whycap, "a pipeline without a pixel shader has no varyings to interpolate");
    ve = &pp->items[pl->vs_esl];
    sv = find_shdr(pp, ve, pl->vs_code);
    if (sv < 0)
        return pfail(why, whycap, "the vertex ESL block of the pack has no ldshdr site into its code record");
    pp->spill_valid = 0;
    if (in->props_valid) {
        struct agx_reply_stage rv = agx_props_reply_from_agx3c(in->vs_frame_words, in->vs_stack_bytes, in->vs_stack_bytes, 0);
        struct agx_reply_stage rf = agx_props_reply_from_agx3c(0, 0, 0, 0);

        pp->spill_vs = agx_props_stage_from_reply(&rv, 1);
        pp->spill_fs = agx_props_stage_from_reply(&rf, 1);
        pp->spill_valid = 1;
    }
    pl->vs_flag_word = out->vs_flag_word;
    pl->vs_word2 = out->vs_word2;
    pl->vs_outputs_word = out->vs_outputs_word;
    pl->vs_tail_word = out->vs_tail_word;
    pl->vc_flat = pl->vc_nop = pl->vc_wfrag = 0;
    pl->vc_hwlayer = 0;
    pl->vc_psize = 0;
    pl->vs_vpslot = 0;
    pl->fs_cf_count = 0;
    pl->flags &= ~3u;
    pp->fs_has_tex = 2;
    return apply_vs_esl(pp, ve, sv, in, out, why, whycap);
}

/* CAPIMPL3 P2: Apple's late-frame pixel ESL block of g4_psuav_noatt: 224 bytes, the plain head at +0x38 (0x50 bytes, ldshdr at +0x40) */
#define NOATT_FS_ESL_LEN  224u
#define NOATT_FS_HEAD     0x38u
#define NOATT_FS_HEAD_LEN 0x50u

static int pp_key_has(const agx_progpack *pp, const char *s)
{
    const size_t n = strlen(s);
    size_t i;

    for (i = 0; pp->key && i + n <= pp->key_len; i++)
        if (!memcmp(pp->key + i, s, n))
            return 1;
    return 0;
}

int agx_pipe_apply(agx_progpack *pp, const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap)
{
    agx_pp_pipe *pl;
    agx_pp_item *ve, *fe;
    int sv, sf, bc_win;
    uint32_t cb, fs_uni_words;

    if (!pp || !in || !out)
        return pfail(why, whycap, "no input");
    if (pp->npipes != 1)
        return pfail(why, whycap, "the pack has %u pipeline launches (derivation: 1)", pp->npipes);
    pl = &pp->pipes[0];
    if (pl->fs_esl < 0 && pl->fs_code < 0 && !(pl->flags & 1))
        return apply_zonly(pp, pl, in, out, why, whycap);
    if (pl->vs_esl < 0 || pl->fs_esl < 0 || pl->vs_code < 0 || pl->fs_code < 0 || pl->vs_const < 0 || !(pl->flags & 1))
        return pfail(why, whycap, "the pack's pipeline lacks an ESL block, a code record, the vertex constants record or the fragment record");
    if (agx_pipe_derive(in, out, why, whycap))
        return -1;
    ve = &pp->items[pl->vs_esl];
    fe = &pp->items[pl->fs_esl];
    sv = find_shdr(pp, ve, pl->vs_code);
    sf = find_shdr(pp, fe, pl->fs_code);
    if (sv < 0 || sf < 0)
        return pfail(why, whycap, "an ESL block of the pack has no ldshdr site into its code record");
    if (pp_key_has(pp, "\"noatt\":true") && fe->length == NOATT_FS_ESL_LEN && fe->payload[NOATT_FS_HEAD] == 0x17 && pp->sites[sf].offset == NOATT_FS_HEAD + 8) {
        /* CAPIMPL3 P2: the no-attachment template (g4_psuav_noatt C) carries the vendor's late-frame pixel block: the D5 table pairs (+0x00..+0x38), the plain head (specLM, ldshdr, specTPR, the
         * cluster address: +0x38..+0x88), the moves of its own window, the end op14763 #0x2fe and the DepthOutBlock tail.  Our late frame reads no DepthOutBlock (agx3c clamps z to [0, 1]), so
         * the block becomes the plain template's form: the head + the plain end (`9f 17 00 04` 00 00) + op706, the ldshdr site moved with it; the window derivation below adds our moves */
        static const uint8_t tail[10] = { 0x9f, 0x17, 0x00, 0x04, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00 };   /* the plain end and op706: our own template's encoding */
        uint8_t blk[96];
        uint8_t *b;

        memset(blk, 0, sizeof blk);
        memcpy(blk, fe->payload + NOATT_FS_HEAD, NOATT_FS_HEAD_LEN);
        memcpy(blk + NOATT_FS_HEAD_LEN, tail, sizeof tail);
        b = own(pp, blk, sizeof blk);
        if (!b)
            return pfail(why, whycap, "out of memory");
        fe->payload = b;
        fe->length = sizeof blk;
        pp->sites[sf].offset -= NOATT_FS_HEAD;
        fe->first_site = (uint32_t)sf;
        fe->n_sites = 1;
    }
    if ((in->load_apple & 1) && ve->length > ESL_TPL_LEN) {
        /* P9HANG.md round 9: Apple's Load pass keeps the vertex launch block of its Clear pass (160 bytes, end program at +0x90, zero to +0xa0); the Load donor's tail behind the end
         * program (from +0x9c, with the helper-call jmp site) is dropped */
        uint8_t *b = own(pp, ve->payload, ESL_TPL_LEN);

        if (!b)
            return pfail(why, whycap, "out of memory");
        memset(b + 0x9c, 0, ESL_TPL_LEN - 0x9c);
        ve->payload = b;
        ve->length = ESL_TPL_LEN;
        while (ve->n_sites && pp->sites[ve->first_site + ve->n_sites - 1].offset >= ESL_TPL_LEN)
            ve->n_sites--;
    }
    if ((in->load_apple & 2) && fe->length > 160) {
        /* P9HANG.md round 9: Apple's Load pass keeps the pixel ESL block of its Clear pass: the Load donor's block is cut behind its end program (op14763 `9f 17 00 04` + 12 bytes;
         * the move tail behind it goes) and the end's op610 byte 0x23 becomes the Clear pass's 0x43 */
        uint32_t e;
        uint8_t *b;

        for (e = 4; e + 16 <= fe->length && e <= 160; e += 4)
            if (fe->payload[e] == 0x9f && fe->payload[e + 1] == 0x17 && fe->payload[e + 2] == 0x00 && fe->payload[e + 3] == 0x04)
                break;
        if (e + 16 > fe->length || e > 160 || fe->payload[e + 6] != 0x23)
            return pfail(why, whycap, "LoadApple: the Load donor's pixel ESL block has no end program with the op610 byte 0x23 in its first 160 bytes");
        b = own(pp, fe->payload, e + 16);
        if (!b)
            return pfail(why, whycap, "out of memory");
        b[e + 6] = 0x43;
        fe->payload = b;
        fe->length = e + 16;
    }
    /* pool-request inputs (agxumd_props): stage inputs from the compiler's properties; depth = maxCallStackDepth of the pipeline descriptor (default 1) */
    pp->spill_valid = 0;
    if (in->props_valid) {
        struct agx_reply_stage rv = agx_props_reply_from_agx3c(in->vs_frame_words, in->vs_stack_bytes, in->vs_stack_bytes, 0);
        struct agx_reply_stage rf = agx_props_reply_from_agx3c(in->fs_frame_words, in->fs_stack_bytes, in->fs_stack_bytes, in->fs_info0);

        pp->spill_vs = agx_props_stage_from_reply(&rv, 1);
        pp->spill_fs = agx_props_stage_from_reply(&rf, 1);
        pp->spill_valid = 1;
    }
    /* pipeline words */
    pl->vs_flag_word = out->vs_flag_word;
    pl->vs_word2 = out->vs_word2;
    pl->vs_outputs_word = out->vs_outputs_word;
    pl->vs_tail_word = out->vs_tail_word;
    pl->fs_words[0] = out->fs_w0;
    pl->fs_words[1] = out->fs_w1;
    pl->fs_words[3] = out->fs_w3;
    pl->fs_words[4] = out->fs_w4;
    pl->fs_words[6] = out->fs_w6;
    pl->fs_cf_count = out->cf_count;
    pl->vs_vpslot = out->vs_vpslot;
    pl->vc_flat = out->flat_comps;
    pl->vc_nop = out->nop_comps;
    pl->vc_wfrag = out->wfrag;
    pl->vc_hwlayer = in->vs_hwlayer ? 1u : 0u;
    pl->vc_psize = in->vs_psize ? 1u : 0u;      /* GSPOINT POINTS */
    pl->flags = (pl->flags & ~2u) | (out->cf_count ? 2u : 0u);
    /* CF table item */
    if (out->cf_count) {
        agx_pp_item *ci;
        uint8_t *b;

        if (pl->cf_table < 0)
            return pfail(why, whycap, "the pixel program has varyings, the pack has no CF table item");
        ci = &pp->items[pl->cf_table];
        if (ci->n_sites || ci->n_holes)
            return pfail(why, whycap, "the pack's CF table item has sites / holes");
        b = own(pp, out->cf_record, out->cf_len);
        if (!b)
            return pfail(why, whycap, "out of memory");
        ci->payload = b;
        ci->length = out->cf_len;
    }
    /* ldshdr class bytes (py s1.class_byte): the fragment block in place, the vertex block below */
    cb = agx_pipe_class_byte(in->fs_record_size);
    if (!cb)
        return pfail(why, whycap, "fragment code record of %u bytes (not a multiple of 0x40, at least 0x80)", in->fs_record_size);
    {
        uint32_t off = pp->sites[sf].offset + 2;
        uint8_t *b;

        if (off >= fe->length)
            return pfail(why, whycap, "ldshdr site outside its ESL block");
        if (fe->payload[off] != cb) {
            b = own(pp, fe->payload, fe->length);
            if (!b)
                return pfail(why, whycap, "out of memory");
            b[off] = (uint8_t)cb;
            fe->payload = b;
        }
    }
    if (in->fs_zero_word && in->fs_blend_const)
        return pfail(why, whycap, "a pixel program with the discard frame and the blend constant (no capture; both change the pixel ESL block)");
    /* round 28: a program that reads a constant buffer AND the blend constant is refused by the compiler (both are U4..U7); the window the textured Load class always takes (D.25) carries the constants */
    pp->fs_blend_key = in->fs_blend_key;
    pp->fs_blend_tile = in->fs_blend_tile;
    pp->fs_discard = in->fs_zero_word;
    pp->fs_depth_out = in->fs_depth_out;
    pp->fs_ms_loop = in->fs_ms_loop;
    pp->fs_rt0_unwritten = in->fs_rt0_unwritten;
    pp->fs_rt_cmask = in->fs_rt_cmask;
    pp->fs_psuav = in->fs_psuav;
    pp->fs_ps_img = in->fs_ps_img;
    pp->fs_ps_imgf = in->fs_ps_imgf;
    pp->vs_tex = in->vs_tex;
    pp->vs_ntex = in->vs_ntex;
    pp->vs_nsmp = in->vs_nsmp;
    if (in->fs_depth_out && in->fs_blend_const)
        return pfail(why, whycap, "a pixel program with the depth frame and the blend constant (both change the pixel ESL block)");
    pp->fs_blend_const = in->fs_blend_const;
    pp->fs_write_mask = in->fs_write_mask;
    pp->fs_gentex = in->fs_gentex;
    pp->fs_has_tex = in->fs_has_tex ? 1u : 2u;     /* D.24: 2 = derived, the program does not sample (0 = a template pack's own program: unknown) */
    pp->fs_load_sampler = in->fs_load_sampler;
    pp->fs_smp_used = in->fs_smp_used;
    pp->fs_tex_reg1 = in->fs_tex_reg1;
    pp->fs_smp_reg1 = in->fs_smp_reg1;
    if (in->fs_const_words && (in->fs_const_words > 64 || in->fs_const_slot >= AGX_BIND_PS_CBV_SLOTS || !in->fs_uni_words))
        return pfail(why, whycap, "pixel constant data of %u words at CBV slot %u (at most 64 words, a pixel CBV slot of the window U4..U7)", in->fs_const_words, in->fs_const_slot);
    pp->fs_const_slot = in->fs_const_slot;
    pp->fs_const_words = in->fs_const_words;
    memcpy(pp->fs_const_data, in->fs_const_data, sizeof pp->fs_const_data);
    /* P9HANG round 28 (oracle bc_tex / bc_tex_full / bc_tex2, Apple's G17X compiler): Apple's fragment program receives the four RAW blend constants in U4..U7 (r, g, b, a: its preamble reads
     * #0x8 / #0xa / #0xc / #0xe and saturates them into U4..U6 (plain) or U8..U11 (a sampling program)).  Our programs read U4..U6 / U7 (AGX3_PS_UNI_BLEND_R / _A) and the UMD clamps, so the
     * textured / Load / textured Load packs (whose pixel ESL block is not the plain one) take the 8-word window block: the fs_const record's U4..U7 are the clamped constants (scene: fs_uni[4..7]) */
    fs_uni_words = in->fs_uni_words;
    bc_win = in->fs_blend_const && (in->fs_uni_words || fe->length > 160 || fe->n_sites != 1 || pp->sites[sf].form != AGX_PP_FORM_SHDR);
    /* MSBCWIN (MSAABC): msblend `bc` at 4x hung the GPU on hardware (render error + 2 TDRs) while the other twelve 4x blend modes pass: the 1x r_bl_const block (240 B) replaced the pack's pixel ESL block
     * and dropped its 4x words (byte 6 0x98 and byte 15 0x70 of the 4x donor's 96-byte block against 0x18 / 0x30 of the 1x block).  With the bit the 8-word window block is derived from the pack's own block
     * (Apple's g10_ms4_blend_bc reads the constants from the pixel window too): U4..U7 of the per-draw fs_const record.  Hardware (m9bc, dev lane): the 4x pass then renders, covered pixels exact (3d 3d 2e 75);
     * the same bit also fixes the 1x pass of msblend's reference (a second launch read zero constants from the D5 slot of the first), so the front sets fs_bcwin for the 4x pipelines and the single-target 1x ones; a 1x MRT pipeline keeps the r_bl_const block (Wine test_independent_blend targets 4 / 5 read the factor wrongly in the window block: WORSE on hardware) */
    if (in->fs_blend_const && in->fs_bcwin)
        bc_win = 1;
    if (bc_win) {
        if (in->fs_uni_ovr_n)
            return pfail(why, whycap, "override uniform words and the blend constant (both are U4..U7)");
        fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        pp->fs_blend_win = 1;
        out->fs_blend_win = 1;
    }
    if (in->fs_blend_const && !bc_win) {
        /* the pixel ESL block of r_bl_const: its sites become [D5 pair, ETAB pair (the fs_const record the generator writes), ldshdr]; round 28: the ETAB pair names the record's word U7 (+12),
         * so the one word the block loads into U7 is the blend constant's alpha (fs_uni[7]), Apple's U7 */
        uint8_t buf[256];
        uint32_t len = 0, shoff = 0, base;
        uint8_t *b;
        agx_pp_site *arr, shdr, dsite, esite;

        if (agx_pipe_fs_esl_blend(buf, sizeof buf, &len, &shoff, why, whycap))
            return -1;
        shdr = pp->sites[sf];
        shdr.offset = shoff;
        memset(&dsite, 0, sizeof dsite);
        dsite.offset = 0; dsite.form = AGX_PP_FORM_ESL; dsite.flags = AGX_PP_SITE_PARAM | AGX_PP_SITE_TARGET; dsite.target = 0xb80; dsite.role = "FDATA"; dsite.ref = NULL; dsite.ref_item = -1;
        esite = dsite;
        esite.offset = 16; esite.flags = AGX_PP_SITE_TARGET; esite.target = AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF + 12u; esite.role = "ETAB"; esite.ref = NULL; esite.ref_item = -1; esite.ref_off = 0;
        base = pp->nsites;
        arr = (agx_pp_site *)realloc(pp->sites, (base + 3) * sizeof *pp->sites);
        if (!arr)
            return pfail(why, whycap, "out of memory");
        pp->sites = arr;
        pp->sites[base] = dsite;
        pp->sites[base + 1] = esite;
        pp->sites[base + 2] = shdr;
        pp->nsites = base + 3;
        fe->first_site = base;
        fe->n_sites = 3;
        buf[shoff + 2] = (uint8_t)agx_pipe_class_byte(in->fs_record_size);
        b = own(pp, buf, len);
        if (!b)
            return pfail(why, whycap, "out of memory");
        fe->payload = b;
        fe->length = len;
        pp->fs_uni_words = AGX_PIPE_FS_UNI_WORDS;       /* the generator writes the (zero) fs_const record the block's second pair names */
        out->fs_blend_const = 1;
        out->unproven |= 8;
    }
    if (fs_uni_words) {
        /* PS CBV (round 28: or the blend constant of a textured / Load pack): the pixel ESL block with the 8-word window; its sites become [D5 pair, ETAB pair (the fs_const record the generator writes), ldshdr moved] */
        uint8_t buf[AGX_PIPE_FS_ESL_MAX + 400];
        uint32_t len = 0, delta = 0, base;
        int d5 = 0;
        uint8_t *b;
        agx_pp_site *arr, shdr, dsite, esite, xsite;
        const uint32_t nwin = in->fs_uni_ovr_n > 8 || in->fs_xl ? AGX_PIPE_FS_UNI_WORDS_XL : in->fs_uni_ovr_n > 4 ? AGX_PIPE_FS_UNI_WORDS_X : AGX_PIPE_FS_UNI_WORDS;
        const uint32_t nsx = nwin == AGX_PIPE_FS_UNI_WORDS_X ? 4u : 3u;

        if (fs_uni_words != AGX_PIPE_FS_UNI_WORDS)
            return pfail(why, whycap, "pixel window of %u words (the contract has %u)", fs_uni_words, AGX_PIPE_FS_UNI_WORDS);
        if (in->fs_xl && (in->fs_uni_ovr_n || in->fs_const_words || bc_win))
            return pfail(why, whycap, "the 32-word CBV window (BINDLIM) together with override words, pixel constant data or the blend constant (all of them are U4..)");
        if (in->fs_uni_ovr_n > AGX_PIPE_FS_OVR_UNI_MAX || (in->fs_uni_ovr_n && in->fs_const_words))
            return pfail(why, whycap, "%u override uniform words (at most %u, not with pixel constant data: both are U4..)", in->fs_uni_ovr_n, AGX_PIPE_FS_OVR_UNI_MAX);
        /* CAPTURE-G-COMPILER 19: a depth-out program has the coverage-writing ESL words too (INTEGRATION 016 corpus check: r_depth_out end 0x97, op16926 0x47 with the D5 pair) */
        if (agx_pipe_fs_esl_win(fe->payload, fe->length, (int)(in->fs_zero_word || in->fs_depth_out), nwin, buf, sizeof buf, &len, &delta, &d5, why, whycap))
            return -1;
        if (in->fs_speclm) {   /* MSAA6 B1 (MSSTORE2): byte 7 of the body's specLM word (Apple's 3-target 4x pixel block `17 00 00 1c 00 00 98 10`, capture g10_ms4_x3_sar_st; the 1-target donor has 0x08) */
            const uint32_t sbo = nwin == AGX_PIPE_FS_UNI_WORDS_XL ? 96u : nwin == AGX_PIPE_FS_UNI_WORDS_X ? 72u : 48u;

            if (sbo + 8 <= len && buf[sbo] == 0x17 && buf[sbo + 1] == 0 && buf[sbo + 2] == 0 && buf[sbo + 3] == 0x1c)
                buf[sbo + 7] = (uint8_t)in->fs_speclm;
        }
        if (fe->n_sites != (d5 == 2 ? 3u : d5 ? 2u : 1u) || pp->sites[sf].form != AGX_PP_FORM_SHDR)
            return pfail(why, whycap, "the pack's pixel ESL block has %u relocation sites (expected %u)", fe->n_sites, d5 == 2 ? 3u : d5 ? 2u : 1u);
        shdr = pp->sites[sf];
        shdr.offset += delta;
        if (shdr.offset + 2 >= len)
            return pfail(why, whycap, "ldshdr site outside its pixel ESL block");
        memset(&dsite, 0, sizeof dsite);
        dsite.offset = 0; dsite.form = AGX_PP_FORM_ESL; dsite.flags = AGX_PP_SITE_PARAM | AGX_PP_SITE_TARGET; dsite.target = 0xb80; dsite.role = "FDATA"; dsite.ref = NULL; dsite.ref_item = -1;
        if (d5 == 1)
            dsite = pp->sites[fe->first_site];
        esite = dsite;
        esite.offset = 16; esite.flags = AGX_PP_SITE_TARGET; esite.target = AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF; esite.role = "ETAB"; esite.ref = NULL; esite.ref_item = -1; esite.ref_off = 0;
        if (nwin == AGX_PIPE_FS_UNI_WORDS_XL)
            esite.target = AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE3_OFF;    /* P9HANG round 11: the 32-word window's one pair names record + 0x10 */
        xsite = esite;
        xsite.offset = 32; xsite.target = AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE2_OFF;      /* P9HANG round 4: the 12-word window's third pair (U8..U11) */
        base = pp->nsites;
        arr = (agx_pp_site *)realloc(pp->sites, (base + nsx) * sizeof *pp->sites);
        if (!arr)
            return pfail(why, whycap, "out of memory");
        pp->sites = arr;
        pp->sites[base] = dsite;
        pp->sites[base + 1] = esite;
        if (nsx == 4)
            pp->sites[base + 2] = xsite;
        pp->sites[base + nsx - 1] = shdr;
        pp->nsites = base + nsx;
        fe->first_site = base;
        fe->n_sites = nsx;
        buf[shdr.offset + 2] = (uint8_t)agx_pipe_class_byte(in->fs_record_size);
        b = own(pp, buf, len);
        if (!b)
            return pfail(why, whycap, "out of memory");
        fe->payload = b;
        fe->length = len;
        pp->fs_uni_words = fs_uni_words;
        out->fs_uni_words = fs_uni_words;
        if (bc_win)
            out->fs_blend_const = 1;
        pp->fs_uni_ovr_n = in->fs_uni_ovr_n;
        memcpy(pp->fs_uni_ovr, in->fs_uni_ovr, sizeof pp->fs_uni_ovr);
        pp->fs_xl = in->fs_xl;
        out->unproven |= 4;
    }
    if (in->fs_spectpr_old && (in->fs_has_tex || in->fs_gentex) && in->fs_tex_bit) {
        /* D3D11-PATH D.29: a general-path program (fs_gentex) samples too, but the compiler reports has_tex = 0 for it (ps_gentex_scan: tex_on = false, the template's coordinate shape is
         * absent), so 107 asked for the bit (fs_tex_bit) and this test dropped it: dwm_mask's general-path Load pass kept 0x07 and failed on the M5 (613 hard mismatches) */
        /* D3D11-PATH D.27: a sampling program needs the texture bit (0x40) of the op16926 word behind ldshdr: the textured template's block (r_tex_aniso, s3_tex_own) has 0x47, the plain and the
         * Load templates 0x07.  A sampling pipeline derived from the Load template (the textured Load class 9 of D.24) kept 0x07, and on the M5 every sample of dwm_quads' Load pass read zeros
         * (104: r = t.a = 0 in the txa quads).  The caller asks for it (fs_tex_bit) for the textured Load class; a block that already has it is unchanged. */
        const int q = agx_pipe_fs_esl_tex_word(fe->payload, fe->length);

        if (q < 0)
            return pfail(why, whycap, "the pixel ESL block has no op16926 word (`?7 00 00 0d` before its end) to carry the texture bit");
        if (!(fe->payload[q] & 0x40)) {
            uint8_t *b = NULL;

            for (uint32_t k = 0; k < pp->nowned; k++)
                if (pp->owned[k] == fe->payload)
                    b = pp->owned[k];
            if (!b && !(b = own(pp, fe->payload, fe->length)))
                return pfail(why, whycap, "out of memory");
            b[q] = 0x47;          /* the captured textured value (also of the textured discard pipeline g_c_discard, INTEGRATION 016.3) */
            fe->payload = b;
        }
    }
    if (in->fs_spectpr_old && in->fs_ustage_end >> 3) {
        /* P9HANG.md round 2: the pixel program stages above U7 (AGX3_TEX8_WIN: a window per sample, Apple's k8 U0..U15): the sizes word says how much, byte 1 = ustage_end >> 3 as in
         * compute (IMGSTORE.md 6, hardware-proven there: a window above the size drops the access) and in the pixel captures rb_dpre_b_1080p / g_r_tex9 (U0..U7 staged: `07 01 00 0d`) */
        const int q = agx_pipe_fs_esl_tex_word(fe->payload, fe->length);
        const uint32_t b1 = in->fs_ustage_end >> 3 > 8 ? 8u : in->fs_ustage_end >> 3;

        if (q < 0)
            return pfail(why, whycap, "the pixel ESL block has no op16926 word (`?7 00 00 0d`) for the staging size %u", in->fs_ustage_end);
        if (fe->payload[q + 1] < b1) {
            uint8_t *b = NULL;

            for (uint32_t k = 0; k < pp->nowned; k++)
                if (pp->owned[k] == fe->payload)
                    b = pp->owned[k];
            if (!b && !(b = own(pp, fe->payload, fe->length)))
                return pfail(why, whycap, "out of memory");
            b[q + 1] = (uint8_t)b1;
            fe->payload = b;
        }
        out->fs_sizes_b1 = b1;
    }
    if (!in->fs_spectpr_old) {
        /* the research notes Q2 item 1 (agx-tex8c): the pixel sizes word is Apple's specTPR: lo = 0x07 | flag << 5 | X << 6 over the u16, X = (staging words + 1) >> 1 (an 11-bit field at bit 6: the
         * texture bit 0x40 is X bit 0, byte 1 is X >> 2); the template's low 6 bits are kept.  Applies to a textured program (the textured template has 0x47 = X 1) and to any program that
         * stages U0..U7 or more (the old domain of byte 1); a plain program staging less keeps its template word.  A textured program that stages nothing keeps the old texture bit only.
         * k16 / kx8 `07 04`, k8 `07 02`, the old two-window programs `87 00`, k5 `47 01`, k7 `c7 01`.  AGXUMD_SPECTPR_OLD=1 (fs_spectpr_old) brings back the agx-int-138 encoding. */
        const int q = agx_pipe_fs_esl_tex_word(fe->payload, fe->length);
        const int want_tex = (in->fs_has_tex || in->fs_gentex) && in->fs_tex_bit;
        const uint32_t e = in->fs_ustage_end, x = (e + 1) >> 1;

        if (q < 0) {
            if (want_tex)
                return pfail(why, whycap, "the pixel ESL block has no op16926 word (`?7 00 00 0d` before its end) to carry the texture bit");
            if (e >> 3)
                return pfail(why, whycap, "the pixel ESL block has no op16926 word (`?7 00 00 0d`) for the staging size %u", e);
        } else {
            uint8_t lo = fe->payload[q], hi = fe->payload[q + 1];
            const uint8_t olo = lo, ohi = hi;

            if (e && (e >> 3 || want_tex || (lo & 0x40))) {
                if (x > 1023u)
                    return pfail(why, whycap, "the pixel staging size %u words does not fit the specTPR field (X %u > 1023)", e, x);
                lo = (uint8_t)((lo & 0x3f) | (x & 3u) << 6);
                hi = (uint8_t)(x >> 2);
            } else if (want_tex && !(lo & 0x40))
                lo = 0x47;            /* the captured textured value (also of the textured discard pipeline g_c_discard, INTEGRATION.md 016.3) */
            if (lo != olo || hi != ohi) {
                uint8_t *b = NULL;

                for (uint32_t k = 0; k < pp->nowned; k++)
                    if (pp->owned[k] == fe->payload)
                        b = pp->owned[k];
                if (!b && !(b = own(pp, fe->payload, fe->length)))
                    return pfail(why, whycap, "out of memory");
                b[q] = lo;
                b[q + 1] = hi;
                fe->payload = b;
            }
            if (e && (e >> 3 || want_tex || (lo & 0x40)))
                out->fs_sizes_b1 = hi;
        }
    }
    if (in->fs_pre_empty && !getenv_flag("AGXUMD_FSEND_KEEP")) {
        /* P9HANG.md round 12: the pixel ESL block's end is op14763 (`9f 17 00 04 00 00`) followed by a copy of the program's preamble (ours `43 00 07 02 22 20 a0 02` op610 + `0e 00`, the
         * bytes of the code record at +0x40).  Apple's g_p9_dwm9lit, whose preamble is empty, ends `9f 17 00 04 00 00 0e 00` (k16 / pk: the op610 form).  A program with an empty preamble
         * (the shader override's .pre) gets that end; AGXUMD_FSEND_KEEP=1 keeps the op610 copy (agx-int-162's bytes).  Only a block with nothing behind the end (no Load tail). */
        uint32_t e, k;

        for (e = 4; e + 16 <= fe->length; e += 4)
            if (fe->payload[e] == 0x9f && fe->payload[e + 1] == 0x17 && fe->payload[e + 2] == 0x00 && fe->payload[e + 3] == 0x04)
                break;
        if (e + 16 <= fe->length && fe->payload[e + 4] == 0 && fe->payload[e + 5] == 0 && (fe->payload[e + 6] & 0x0f) == 3 && fe->payload[e + 7] == 0 && fe->payload[e + 8] == 0x07 &&
            fe->payload[e + 14] == 0x0e && fe->payload[e + 15] == 0) {
            for (k = e + 16; k < fe->length && !fe->payload[k]; k++)
                ;
            if (k == fe->length) {
                uint8_t *b = own(pp, fe->payload, fe->length);

                if (!b)
                    return pfail(why, whycap, "out of memory");
                memset(b + e + 6, 0, fe->length - e - 6);
                b[e + 6] = 0x0e;
                fe->payload = b;
                out->fs_end_empty = 1;
            }
        }
    }
    {   /* the specTPR bytes the pixel pipeline ends up with (logged per pipeline by the front end) */
        const int q = agx_pipe_fs_esl_tex_word(fe->payload, fe->length);

        if (q >= 0) {
            out->fs_sp_valid = 1;
            out->fs_sp_lo = fe->payload[q];
            out->fs_sp_hi = fe->payload[q + 1];
            out->fs_sp_x = (uint32_t)(fe->payload[q] >> 6) | (uint32_t)fe->payload[q + 1] << 2;
        }
    }
    return apply_vs_esl(pp, ve, sv, in, out, why, whycap);
}
