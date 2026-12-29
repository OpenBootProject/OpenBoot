// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_submit_abi.c - validator and low-level builder of the submission blob (see agx_submit_abi.h).
 * Freestanding C: stdint/stddef only, no libc calls, no allocation, no global state, so the kernel driver
 * can compile this file unchanged. */
#include "agx_submit_abi.h"
#include "agx_user_seen.h"

#define USC_WINDOW 0x100000000ull   /* 4 GiB */

/* [va, va+size) lies inside [lo, hi) without wrapping */
static int in_range(uint64_t va, uint64_t size, uint64_t lo, uint64_t hi)
{
    if (size > UINT64_MAX - va)
        return 0;
    return va >= lo && va + size <= hi;
}

static int overlaps(uint64_t a, uint64_t asz, uint64_t b, uint64_t bsz)
{
    if (asz == 0 || bsz == 0)
        return 0;
    return a < b + bsz && b < a + asz;     /* ranges were range-checked, no wrap */
}

/* the same test on the ranges VidMm maps (64 KB pages): neighbouring pools may not share a page */
static int page_overlaps(uint64_t a, uint64_t asz, uint64_t b, uint64_t bsz)
{
    uint64_t ab, ae, bb, be;

    if (asz == 0 || bsz == 0)
        return 0;
    agx_vidmm_range(a, asz, &ab, &ae);
    agx_vidmm_range(b, bsz, &bb, &be);
    return ab < be && bb < ae;
}

const char *agx_submit_status_str(agx_submit_status st)
{
    switch (st) {
    case AGX_SUBMIT_OK: return "ok";
    case AGX_SUBMIT_E_NULL: return "null blob or limits";
    case AGX_SUBMIT_E_SIZE: return "blob size invalid";
    case AGX_SUBMIT_E_MAGIC: return "bad magic";
    case AGX_SUBMIT_E_VERSION: return "unknown version";
    case AGX_SUBMIT_E_HDR_SIZE: return "bad header size";
    case AGX_SUBMIT_E_FLAGS: return "nonzero flags or must-be-zero field";
    case AGX_SUBMIT_E_PASS_COUNT: return "pass count out of range";
    case AGX_SUBMIT_E_TOTAL_SIZE: return "total size mismatch";
    case AGX_SUBMIT_E_USC_BASE: return "usc base differs from the context";
    case AGX_SUBMIT_E_CMD_TYPE: return "unknown or unsupported record type";
    case AGX_SUBMIT_E_CMD_SIZE: return "bad record size";
    case AGX_SUBMIT_E_BARRIER: return "bad barrier index";
    case AGX_SUBMIT_E_RANGE: return "address range outside the user half or wrapping";
    case AGX_SUBMIT_E_ALIGN: return "misaligned address";
    case AGX_SUBMIT_E_OVERLAP: return "ranges of one pass overlap";
    case AGX_SUBMIT_E_TARGET: return "bad render target description";
    case AGX_SUBMIT_E_LOAD_ACTION: return "bad load action";
    case AGX_SUBMIT_E_SHADER_WINDOW: return "shader range outside the USC window";
    case AGX_SUBMIT_E_LAYOUT: return "bad target layout";
    case AGX_SUBMIT_E_USER_ADDR: return "user block address word outside the user half";
    case AGX_SUBMIT_E_USER_STREAM: return "user block stream address differs from the record";
    case AGX_SUBMIT_E_USER_ZERO: return "user block word that must be zero is not";
    case AGX_SUBMIT_E_USER_ADDR_ZERO: return "user block address word that every captured scene has non-zero is zero";
    case AGX_SUBMIT_E_COMPUTE: return "compute record out of range";
    case AGX_SUBMIT_E_USER_VALUE: return "user block word holds a value no captured scene has";
    }
    return "?";
}

static agx_submit_status check_range(const agx_va_range *r, int mandatory, uint32_t align, const agx_submit_limits *lim)
{
    if (r->mbz)
        return AGX_SUBMIT_E_FLAGS;
    if (r->size == 0) {
        if (mandatory)
            return AGX_SUBMIT_E_RANGE;
        if (r->va)                       /* an absent range names no address */
            return AGX_SUBMIT_E_RANGE;
        return AGX_SUBMIT_OK;
    }
    if (!in_range(r->va, r->size, lim->user_va_min, lim->user_va_max))
        return AGX_SUBMIT_E_RANGE;
    if (r->va & (align - 1))
        return AGX_SUBMIT_E_ALIGN;
    return AGX_SUBMIT_OK;
}

#define AGX_USER_OFF_DEPTH_CLEAR 0x638u                       /* depth_clear_value (bits 0..31), stencil_clear_value (bits 32..39), flag_63c_b8 / b9 (agx3_user.xml) */
#define AGX_USER_STENCIL_CLEAR_MASK 0x000000ff00000000ull
#define AGX_USER_DEPTH_CLEAR_DATA_MASK 0x000000ffffffffffull   /* KREJ: depth_clear_value (bits 0..31) + stencil clear byte (bits 32..39): the two values the ZLS writes into the planes */
#define AGX_USER_OFF_TILE_BG_FLAG 0x490u                      /* tile_bg_program_flag (bit 0: fewer than 5 primitives), device_flag_133c (bit 18) */
#define AGX_USER_D16_DEVICE_FLAG 0x40000ull
#define AGX_USER_OFF_ZLS 0x3c8u                              /* ZLS control (agx3_user.xml zls_no_colour_with_depth .. z_format) */
#define AGX_USER_ZLS_S_COMPRESS 0x10ull                       /* bit 4 */
#define AGX_USER_ZLS_S_LOAD 0x4000ull                         /* bit 14 */
#define AGX_USER_ZLS_S_STORE 0x40000ull                       /* bit 18 */
#define AGX_USER_OFF_ZERO_648 0x648u                         /* zero_648 / zero_64c: the qword at +0x648 */
#define AGX_USER_OFF_CLASS_838 0x838u                        /* pipeline_class_838 */
#define AGX_USER_OFF_PASS_FLAGS 0x7d8u                       /* pass_flag_7d8_b0 .. b3 (bytes 0..3), pass_flag_7dc (bits 32..) */
/* G4A K1 (G4DEC 2 / 3 / 4): whole-word values of the 2026-11-27 g3 / g4 macOS trips (CHECKS 0 failed in every case), not in the generated table (agx_user_seen.h predates the trips).
 * Each is a pass Apple's driver submitted: ZLS control 0x000c0155 (g4_d32s8_only: no colour, D32S8 depth + stencil Clear / Store), 0x00080000 (g4_dsrv_small setup: a depth plane under
 * 16 px stored uncompressed), 0x00008044 (g4_dsrv_ro: depth Load, no store), 0x00088044 (g3_rgba8_l_d32_ls, g4_mrt2_d32_ld: depth Load + Store), 0x000cc154 (g4_dsl: depth + stencil Load
 * + Store); pass flags 0x0000000001010000 (g3_rgba8_l_d32_ls, g4_mrt2_d32_ld), 0x0000000101010000 (g4_dsl: + 0x7dc 1), 0x0000000001000001 (g4_dsrv_ro).  The 0x80155 + 0x7dc 1 form
 * (KREJ item 4) was in no capture then; G7DECA (2026-11-28 trip 4) has it, see the next block */
static const uint64_t user_trip_zls[] = { 0x000c0155ull, 0x00080000ull, 0x00008044ull, 0x00088044ull, 0x000cc154ull };
static const uint64_t user_trip_pass_flags[] = { 0x0000000001010000ull, 0x0000000101010000ull, 0x0000000001000001ull };
/* G7IMPLA1 (G7DECA 1 / 2 / 5, captures ./scratch/agxcap-m5-2026-11-28-g7/scenes/, CHECKS clean): the exact words of the depth-only / small-plane passes, each tied to its context:
 *  - ZLS 0x00080155 (g7_d32s8_dclear_skeep, g7_d32s8_dclear_sdc: no colour, D32S8, depth stored, stencil attached but neither loaded nor stored) and 0x000c4155 (g7_d32s8_dclear_stest: the same with
 *    the stencil Loaded and Stored for a stencil test); both only with pass flags 0x0000000100010001 (+0x7dc 1), the pair all three captures have;
 *  - ZLS 0x00088000 (g7_cdr_dload_8, g7_cdr_dload_12: a depth Load of an uncompressed plane under 16 px, Z Load + Z store, no 0x44 bits) only with pass flags 0x0000000001010000 (depth Load);
 *  - ZLS 0x04080001 (g7_d16_copy: an uncompressed D16 plane under 16 px, D16 format + Z store, no colour) only with pass flags 0x0000000000010001 (that capture's +0x7d8).
 * Any other pairing of these values is refused. They name no address or size: the plane addresses stay under the depth_* address checks and the size words under the checks above */
static const struct { uint64_t zls, flags; } user_trip_zls_pair[] = {
    { 0x00080155ull, 0x0000000100010001ull },   /* g7_d32s8_dclear_skeep / _sdc */
    { 0x000c4155ull, 0x0000000100010001ull },   /* g7_d32s8_dclear_stest */
    { 0x00088000ull, 0x0000000001010000ull },   /* g7_cdr_dload_8 / _12 */
    { 0x04080001ull, 0x0000000000010001ull },   /* g7_d16_copy */
    /* ZVAL (ZVAL-DECODE.md, g8 trip 2026-11-28, ./scratch/agxcap-m5-2026-11-29-g8/scenes/, CHECKS 0 failed): the exact (ZLS, pass flags) pairs of the S1 depth / stencil passes, each read from the record
     * of the LAST armed commit (d002 of the 4-dump cases):
     *  - 0x000c8155 + 0x01010001: g8_d32s8_dload_sclear_draw (no colour, D32S8, depth Load + Store, stencil Clear + Store, one draw)   [clear_depth_stencil_view 1: our pass is the same with a zero-area draw];
     *  - 0x00088155 + 0x0000000101010000: g8_d32s8_dload_sload_draw (depth Load + Store, stencil attached Load + Store but untested / unwritten: no stencil bits, + 0x7dc 1);
     *  - 0x00088045 + 0x01010000: g8_d32_only_dload (no colour, D32 64x64, depth Load + Store, one draw)   [depth_clip 3 of 5];
     *  - 0x00080001 + 0x00010001: g8_d32_small_only (8x8), g8_d32_small_2x1 (2x1), g8_fdepth_d32_small (8x8): a D32 plane under 16 px, Clear + draw + Store, no colour   [clear_during_render 2]. */
    { 0x000c8155ull, 0x0000000001010001ull },   /* g8_d32s8_dload_sclear_draw */
    { 0x00088155ull, 0x0000000101010000ull },   /* g8_d32s8_dload_sload_draw */
    { 0x00088045ull, 0x0000000001010000ull },   /* g8_d32_only_dload */
    { 0x00080001ull, 0x0000000000010001ull },   /* g8_d32_small_only / _small_2x1 / g8_fdepth_d32_small */
    { 0x00080045ull, 0x0000000000010001ull },   /* ZVAL3: g10_darr_32_m2 / g10_dcube_32_m2 colourless slice / level passes (with +0x3f8 = +0x420 = 0xbc000, see below) */
    /* KREJ3 (g13 trip 2026-11-30, ./scratch/agxcap-m5-2026-11-29-g13/scenes/g13_d32s8_dload_stest_inc and _keep, d002 = the capture pass, CHECKS 0 failed): no colour, D32S8, depth Load + Store, stencil Load
     * with an active stencil test (Equal 0x5a); _inc writes it (IncrementClamp, write mask 0xff: S store, bit 18) = 0x000cc155, _keep (write mask 0, all ops Keep) does not = 0x0008c155; both with +0x7d8
     * 0x0000000101010000 (+0x7dc 1) and +0x370 / +0x6e8 = 0.  Other flag words with these ZLS words stay refused */
    { 0x000cc155ull, 0x0000000101010000ull },   /* g13_d32s8_dload_stest_inc */
    { 0x0008c155ull, 0x0000000101010000ull },   /* g13_d32s8_dload_stest_keep */
};
/* CAPIMPL4 P2: the pass without attachments of the 2026-11-27 g4 trip (g4_psuav_noatt, ./scratch/agxcap-m5-2026-11-27-g4/scenes/g4_psuav_noatt, CHECKS 0 failed; the user block of the record with
 * the highest pass id, test data openboot-windows-drivers/tests/agxumd_host/data/capimpl3_cap.h): +0x638 = 0x000001003f800000 (depth clear 1.0, stencil 0, flag_63c_b8 1, b9 0). Allowed as the whole word, and only with
 * ZLS control +0x3c8 = 0 (no depth / stencil plane is loaded or stored, as in that pass): the value reaches no plane */
/* G7IMPLA2 (G7DECA 4): +0x3f8 and +0x420 (regs 0x15400 / 0x15420, agx3_user.xml zero_reg15400 / zero_reg15420; both on the zero list) are 0x4001 in the render passes into slice 2, level 0 and level 1, of g7_dsrv_arrmip
 * (D32F 64x64, an array of 3 x 4 levels; ./scratch/agxcap-m5-2026-11-28-g7/scenes/g7_dsrv_arrmip, CHECKS clean; ZLS control 0x80044 in both passes).  Allowed as the whole word, at those two
 * offsets, only equal in both words, and only with ZLS control +0x3c8 = 0x80044 (the captured depth store of those passes); the value 1 of an array slice pass (G3DEC 6) rides the same rule */
#define AGX_USER_OFF_REG15400 0x3f8u
#define AGX_USER_OFF_REG15420 0x420u
static const uint64_t user_trip_reg15400_arrmip = 0x4001ull;
static const uint64_t user_trip_reg15400_slice = 0x1ull;           /* G3DEC 6 (g3_d32arr4_s2, slice 2 of an array of 4, the same ZLS word) */
static const uint64_t user_trip_reg15400_zls = 0x80044ull;
/* ZVAL3 (g10 trip 2026-11-29, ./scratch/agxcap-m5-2026-11-29-g10/scenes/g10_darr_32_m2 and g10_dcube_32_m2, CHECKS clean, CAPTRIPG10.md): the depth-only (NO colour) pass into one slice / level of a 32 x 32 two-level
 * D32 array of 6 (and the cube of 6 faces, word-identical): ZLS control +0x3c8 = 0x80045, pass flags +0x7d8 = 0x10001, and +0x3f8 = +0x420 = 0xbc000 in all 8 captured passes (slices 0, 1, 2, 5 x levels 0, 1).
 * Allowed as that whole word, at those two offsets, only equal in both words, and only with that ZLS control + those pass flags */
static const uint64_t user_trip_reg15400_nocol_arrmip = 0xbc000ull;
static const uint64_t user_trip_nocol_arrmip_zls = 0x80045ull;
static const uint64_t user_trip_nocol_arrmip_flags = 0x10001ull;
static const uint64_t user_trip_noatt_depth_clear = 0x000001003f800000ull;
/* LAYERED4 (R10; LAYERPASS, test_layered_rendering): +0x898 (layer_count, the RTM+0x98 layers word) = 8 as Apple's driver submitted it for a render pass into a whole 8-slice array: g8_layer_vs_rgba32f and
 * g9_layer_vs_level1 (./scratch/agxcap-m5-2026-11-29-g8/scenes/g8_layer_vs_rgba32f, ./scratch/agxcap-m5-2026-11-29-g9/scenes/g9_layer_vs_level1, whole qword read from rec0-rec.bin; CHECKS clean).  The
 * generated table has 1 and 4 (g8_layer_vs_rgba8, r2_f_layered), not 8.  Allowed as the whole word, only together with the captured neighbour +0x890 = 0x2000000020 (tile_width, the same in all the layered
 * captures); the word names no address and no size: it is the number of array slices the pass writes and the KMD gate (agx_gpu_submit.c) takes only 1, 4 and 8 and only equal to this word */
#define AGX_USER_OFF_LAYER_COUNT 0x898u
#define AGX_USER_OFF_TILE_WIDTH 0x890u
static const uint64_t user_trip_layer_count = 8ull;
static const uint64_t user_trip_layer_tile = 0x2000000020ull;
static const uint16_t user_addr_off[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_WORD_TABLE };
static const uint16_t user_zero_off[AGX_USER_ZERO_WORD_COUNT] = { AGX_USER_ZERO_WORD_TABLE };
static const uint8_t user_addr_zero_ok[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_ZERO_OK_TABLE };
static const uint16_t user_seen_off[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_OFF_TABLE };
static const uint8_t user_seen_cnt[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_CNT_TABLE };
static const uint64_t user_seen_val[AGX_USER_SEEN_VALUE_COUNT] = { AGX_USER_SEEN_VAL_TABLE };

/* user: the AGX_USER_BLOCK_BYTES bytes behind the record head, read 8 bytes at a time (may be unaligned) */
static agx_submit_status check_user_block(const agx_cmd_render *r, const unsigned char *user, const agx_submit_limits *lim)
{
    uint32_t i;
    uint64_t w;

    agx_abi_copy(&w, user + AGX_USER_OFF_STREAM_VA, sizeof w);
    if (w != r->vdm_stream.va)
        return AGX_SUBMIT_E_USER_STREAM;
    for (i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        agx_abi_copy(&w, user + user_addr_off[i], sizeof w);
        if (w == 0 && !user_addr_zero_ok[i]) /* F1 of review 2: zero is allowed only where a captured scene has zero (agx_user_seen.h) */
            return AGX_SUBMIT_E_USER_ADDR_ZERO;
        if (w != 0 && (w < lim->user_va_min || w >= lim->user_va_max))
            return AGX_SUBMIT_E_USER_ADDR;
    }
    for (i = 0; i < AGX_USER_ZERO_WORD_COUNT; i++) {
        agx_abi_copy(&w, user + user_zero_off[i], sizeof w);
        if (w == user_trip_reg15400_nocol_arrmip && (user_zero_off[i] == AGX_USER_OFF_REG15400 || user_zero_off[i] == AGX_USER_OFF_REG15420)) {
            uint64_t zls, fl, a, b;

            agx_abi_copy(&zls, user + AGX_USER_OFF_ZLS, sizeof zls);
            agx_abi_copy(&fl, user + AGX_USER_OFF_PASS_FLAGS, sizeof fl);
            agx_abi_copy(&a, user + AGX_USER_OFF_REG15400, sizeof a);
            agx_abi_copy(&b, user + AGX_USER_OFF_REG15420, sizeof b);
            if (zls == user_trip_nocol_arrmip_zls && fl == user_trip_nocol_arrmip_flags && a == b)
                continue;
        }
        if (w != 0 && (user_zero_off[i] == AGX_USER_OFF_REG15400 || user_zero_off[i] == AGX_USER_OFF_REG15420) && (w == user_trip_reg15400_arrmip || w == user_trip_reg15400_slice)) {
            uint64_t zls, a, b;

            agx_abi_copy(&zls, user + AGX_USER_OFF_ZLS, sizeof zls);
            agx_abi_copy(&a, user + AGX_USER_OFF_REG15400, sizeof a);
            agx_abi_copy(&b, user + AGX_USER_OFF_REG15420, sizeof b);
            if (zls == user_trip_reg15400_zls && a == b)
                continue;
        }
        if (w != 0)
            return AGX_SUBMIT_E_USER_ZERO;
    }
    /* render-target-size task: the size words (render_width / target_width, one qword = width | height << 32; zls_width_m1) are not on the captured-values list: they must say what the record's
     * target descriptor says (any size 1..AGX_SUBMIT_MAX_DIM; the descriptor is bounded by check_render, the core compares the knobs again) */
    {
        const uint64_t want = (uint64_t)r->color.width | (uint64_t)r->color.height << 32;

        agx_abi_copy(&w, user + AGX_USER_OFF_RENDER_WIDTH, sizeof w);
        if (w != want)
            return AGX_SUBMIT_E_USER_VALUE;
        agx_abi_copy(&w, user + AGX_USER_OFF_TARGET_WIDTH, sizeof w);
        if (w != want)
            return AGX_SUBMIT_E_USER_VALUE;
        agx_abi_copy(&w, user + 0x3e0, sizeof w);                 /* zls_width_m1: ((width - 1) | (height - 1) << 16) of the depth plane (same size as the colour target), 0 without depth */
        if (w != 0 && w != ((uint64_t)(r->color.width - 1) | (uint64_t)(r->color.height - 1) << 16))
            return AGX_SUBMIT_E_USER_VALUE;
    }
    if (!(lim->flags & AGX_SUBMIT_LIM_REPLAY)) { /* F2 of review 2: every remaining word is one of the values a captured scene has (a bring-up restriction, see agx_user_seen.h) */
        uint32_t k = 0, j;

        for (i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++) {
            int found = 0;

            agx_abi_copy(&w, user + user_seen_off[i], sizeof w);
            for (j = 0; j < user_seen_cnt[i]; j++)
                found |= user_seen_val[k + j] == w;
            /* CAPTURE-G-GEN 10: the stencil clear byte (+0x63c, bits 32..39 of the depth clear word 0x638) is a plain 8-bit value the ZLS writes into the stencil plane: any byte is allowed
             * with a depth clear value / flag combination some captured scene has (the captured stencil bytes 0 / 1 / 0x0a / 0x5a / 0xfe were the only ones before) */
            /* CAPTURE-G-GEN 10: ZLS control (0x3c8) bit 14 = S Load (Mesa's ZLS layout; no capture loads a plane): allowed on a captured value whose stencil plane is compressed (bit 4) and
             * stored (bit 18), i.e. the load reads the plane the same pass writes back */
            if (!found && user_seen_off[i] == AGX_USER_OFF_ZLS && (w & AGX_USER_ZLS_S_LOAD) && (w & AGX_USER_ZLS_S_COMPRESS) && (w & AGX_USER_ZLS_S_STORE))
                for (j = 0; j < user_seen_cnt[i]; j++)
                    found |= user_seen_val[k + j] == (w & ~AGX_USER_ZLS_S_LOAD);
            /* CAPTURE-G-GEN 10: +0x490 bit 18 = the D16 device flag (agx3_user.xml device_flag_133c; captured only with the bit-0 value of a pass of < 5 primitives, r_dep_d16): allowed with every
             * captured value of the word, as bit 0 (the primitive count flag) is with D32 */
            if (!found && user_seen_off[i] == AGX_USER_OFF_TILE_BG_FLAG && (w & AGX_USER_D16_DEVICE_FLAG))
                for (j = 0; j < user_seen_cnt[i]; j++)
                    found |= user_seen_val[k + j] == (w & ~AGX_USER_D16_DEVICE_FLAG);
            /* KREJ: the depth clear value (bits 0..31, reg 0x15300: f32 bits, D16 unorm) is a plain data value too, like the stencil byte: the ZLS writes it into the depth plane, whose
             * addresses are the depth_* address words (checked against staged memory); it names no address, size or mode. The captured sets already hold five depth values (0, 0.3, 0.5,
             * 1.0, D16 0xffff) with the rest of the word equal. So any depth value and any stencil byte are allowed with the flag bits (40, 41) of a captured non-zero value. Wine
             * test_depth_bias / clear_depth_stencil_view / early_depth_stencil clear to 0.25, 0.6, ...: every such pass was refused (KREJ.md) */
            if (!found && user_seen_off[i] == AGX_USER_OFF_DEPTH_CLEAR)
                for (j = 0; j < user_seen_cnt[i]; j++)
                    found |= (user_seen_val[k + j] & ~AGX_USER_DEPTH_CLEAR_DATA_MASK) == (w & ~AGX_USER_DEPTH_CLEAR_DATA_MASK) && user_seen_val[k + j] != 0;
            /* agx-tex8c (the research notes Q2 item 2): the pool request grows with the staging bytes of the pixel program (Apple: t438 = id42 + id38 x depth; above 64 staging bytes the ideal pool
             * and word2 step up: 0x3eb8000 / 0x30b for k16 on a 32x32 tile at 4 bytes per pixel, no captured set has them).  Both words only size a pool request: bounded, not on the list */
            /* KREJ: the pool request word 0 (min pool) grows with the same staging terms (agxumd_props.c agx_props_uma_3d c14, Apple's formula; 0xa48000 for test_fp_specials /
             * multiple_render_targets, no captured set has it): it only sizes the same pool request, bounded like the ideal pool */
            if (!found && user_seen_off[i] == AGX_USER_OFF_DEPTH_CLEAR && w == user_trip_noatt_depth_clear) {
                uint64_t zls;

                agx_abi_copy(&zls, user + AGX_USER_OFF_ZLS, sizeof zls);
                found = zls == 0;
            }
            if (!found && user_seen_off[i] == AGX_USER_OFF_ZLS)
                for (j = 0; j < sizeof user_trip_zls / sizeof user_trip_zls[0]; j++)
                    found |= user_trip_zls[j] == w;
            if (!found && user_seen_off[i] == AGX_USER_OFF_PASS_FLAGS)
                for (j = 0; j < sizeof user_trip_pass_flags / sizeof user_trip_pass_flags[0]; j++)
                    found |= user_trip_pass_flags[j] == w;
            /* G7IMPLA1: the G7DECA words only as the (ZLS, pass flags) pair of their capture (user_trip_zls_pair): such a ZLS word needs its own pass flags, and the pass flags 0x100010001
             * (in no other table) need one of the two stencil-kept ZLS words. Both words are read from the block, so the order of the two words does not matter */
            if (!found && (user_seen_off[i] == AGX_USER_OFF_ZLS || user_seen_off[i] == AGX_USER_OFF_PASS_FLAGS)) {
                uint64_t zw, fw;

                agx_abi_copy(&zw, user + AGX_USER_OFF_ZLS, sizeof zw);
                agx_abi_copy(&fw, user + AGX_USER_OFF_PASS_FLAGS, sizeof fw);
                for (j = 0; j < sizeof user_trip_zls_pair / sizeof user_trip_zls_pair[0]; j++)
                    found |= zw == user_trip_zls_pair[j].zls && fw == user_trip_zls_pair[j].flags && w == (user_seen_off[i] == AGX_USER_OFF_ZLS ? zw : fw);
            }
            if (!found && user_seen_off[i] == AGX_USER_OFF_UMA3D_MIN_POOL && w <= AGX_USER_UMA3D_IDEAL_POOL_MAX)
                found = 1;
            if (!found && user_seen_off[i] == AGX_USER_OFF_UMA3D_IDEAL_POOL && w <= AGX_USER_UMA3D_IDEAL_POOL_MAX)
                found = 1;
            if (!found && user_seen_off[i] == AGX_USER_OFF_UMA3D_WORD2 && w <= AGX_USER_UMA3D_WORD2_MAX)
                found = 1;
            /* TEXCOUNT (R10): pipeline_class_838 = 4, the whole word, as Apple's driver submitted it in g7_frag_tex50 (50 textures + 2 samplers), g8_frag_tex64 / g8_frag_tex100 (64 / 100 textures)
             * and g7_psuav_r32s_early (RW reads) (./scratch/agxcap-m5-2026-11-29-g8/scenes/, ./scratch/agxcap-m5-2026-11-28-g7/scenes/; TEXCOUNT-DECODE 1a, gpudb facts 2585 / 2586); the generated table
             * has 0 / 2 / 3 only (predates the g7 / g8 trips); 4 names no address and no size */
            if (!found && user_seen_off[i] == AGX_USER_OFF_LAYER_COUNT && w == user_trip_layer_count) {   /* LAYERED4 (R10): g8_layer_vs_rgba32f / g9_layer_vs_level1, with their tile word */
                uint64_t tw;

                agx_abi_copy(&tw, user + AGX_USER_OFF_TILE_WIDTH, sizeof tw);
                found = tw == user_trip_layer_tile;
            }
            if (!found && user_seen_off[i] == AGX_USER_OFF_CLASS_838 && w == 4ull)
                found = 1;
            /* UAV (R10): the qword at +0x648 = 0x100000000 (byte +0x64c = 1, status U in agx3_user.xml) as Apple's driver submitted it for the pixel programs with plain RW-texture image operations: g7_psuav_r32u_ld /
             * g7_psuav_r32s_early / g7_psuav_r32s_late (pipeline_class_838 = 4) and g7_psuav_uavonly (838 = 3), g4_psuav_tex (838 = 4, ./scratch/agxcap-m5-2026-11-27-g4/scenes/) and g9_psimg_texarr (838 = 4, ./scratch/agxcap-m5-2026-11-29-g9/scenes/) (the g7 ones in ./scratch/agxcap-m5-2026-11-28-g7/scenes/, G7DECB 2c, "+0x648 (b4) = 1");
             * the other captured values at +0x648 (0, bit 40, bit 48) are in the generated table.  Only together with a pipeline_class_838 of 3 or 4 (every captured pass that has it); it names no address and
             * no size.  The UMD wrote 1 into the low half (zero_648, wrong field): that word stays refused */
            if (!found && user_seen_off[i] == AGX_USER_OFF_ZERO_648 && w == 0x100000000ull) {
                uint64_t c838;

                agx_abi_copy(&c838, user + AGX_USER_OFF_CLASS_838, sizeof c838);
                found = c838 == 3ull || c838 == 4ull;
            }
            if (!found)
                return AGX_SUBMIT_E_USER_VALUE;
            k += user_seen_cnt[i];
        }
    }
    /* I188: every captured set has uma3d_min_pool (0xa20000..0xb88000) below uma3d_ideal_pool (>= 0x3248000), as the same derivation makes it (agxumd_props.c: min is the c14 term, ideal the c18
     * term); the KREJ relaxation only bounded the min word, so a min above the ideal pool is a request no driver derives: refused */
    {
        uint64_t mn, id;

        agx_abi_copy(&mn, user + AGX_USER_OFF_UMA3D_MIN_POOL, sizeof mn);
        agx_abi_copy(&id, user + AGX_USER_OFF_UMA3D_IDEAL_POOL, sizeof id);
        if (mn > id)
            return AGX_SUBMIT_E_USER_VALUE;
    }
    return AGX_SUBMIT_OK;
}

static agx_submit_status check_render(const agx_cmd_render *r, const unsigned char *user, uint32_t index, const agx_submit_limits *lim, int pages)
{
    agx_submit_status st;
    const agx_target_desc *t = &r->color;
    uint64_t usc_end = lim->usc_exec_base + USC_WINDOW;

    if (r->hdr.type != AGX_CMD_RENDER)
        return AGX_SUBMIT_E_CMD_TYPE;
    if (r->hdr.size != AGX_RENDER_REC_BYTES - sizeof(agx_cmd_hdr))
        return AGX_SUBMIT_E_CMD_SIZE;
    if (r->hdr.compute_barrier != AGX_SUBMIT_NO_BARRIER)
        return AGX_SUBMIT_E_BARRIER;
    if (r->hdr.render_barrier != AGX_SUBMIT_NO_BARRIER && r->hdr.render_barrier >= index)
        return AGX_SUBMIT_E_BARRIER;
    if (r->flags || r->mbz[0] || r->mbz[1])
        return AGX_SUBMIT_E_FLAGS;
    if (r->load_action != AGX_LOAD_LOAD && r->load_action != AGX_LOAD_CLEAR)
        return AGX_SUBMIT_E_LOAD_ACTION;

    if ((st = check_range(&r->vdm_stream, 1, (lim->flags & AGX_SUBMIT_LIM_REPLAY) ? 4 : 16, lim)) != AGX_SUBMIT_OK) return st;
    if ((st = check_range(&r->state, 0, 16, lim)) != AGX_SUBMIT_OK) return st;
    if ((st = check_range(&r->shaders, 0, 16, lim)) != AGX_SUBMIT_OK) return st;
    if (r->shaders.size && !in_range(r->shaders.va, r->shaders.size, lim->usc_exec_base, usc_end))
        return AGX_SUBMIT_E_SHADER_WINDOW;

    /* target: fields first, then its address extent */
    if (t->mbz)
        return AGX_SUBMIT_E_FLAGS;
    if (t->layout != AGX_LAYOUT_LINEAR && t->layout != AGX_LAYOUT_COMPRESSED)
        return AGX_SUBMIT_E_LAYOUT;
    if (agx_fmt_bpp(t->format) == 0 || t->samples != 1 || t->layers != 1)
        return AGX_SUBMIT_E_TARGET;
    if (t->width == 0 || t->height == 0 || t->width > AGX_SUBMIT_MAX_DIM || t->height > AGX_SUBMIT_MAX_DIM)
        return AGX_SUBMIT_E_TARGET;
    if (t->pitch_bytes < t->width * agx_fmt_bpp(t->format))
        return AGX_SUBMIT_E_TARGET;
    if (t->size_bytes < (uint64_t)t->pitch_bytes * t->height)
        return AGX_SUBMIT_E_TARGET;
    if (!in_range(t->va, t->size_bytes, lim->user_va_min, lim->user_va_max))
        return AGX_SUBMIT_E_RANGE;
    if (t->va & (AGX_GPU_PAGE_SIZE - 1))
        return AGX_SUBMIT_E_ALIGN;

    if (overlaps(r->vdm_stream.va, r->vdm_stream.size, r->state.va, r->state.size) ||
        overlaps(r->vdm_stream.va, r->vdm_stream.size, r->shaders.va, r->shaders.size) ||
        overlaps(r->state.va, r->state.size, r->shaders.va, r->shaders.size) ||
        overlaps(r->vdm_stream.va, r->vdm_stream.size, t->va, t->size_bytes) ||
        overlaps(r->state.va, r->state.size, t->va, t->size_bytes) ||
        overlaps(r->shaders.va, r->shaders.size, t->va, t->size_bytes) ||
        (pages && (page_overlaps(r->vdm_stream.va, r->vdm_stream.size, t->va, t->size_bytes) ||
                                page_overlaps(r->state.va, r->state.size, t->va, t->size_bytes) ||
                                page_overlaps(r->shaders.va, r->shaders.size, t->va, t->size_bytes))))
        return AGX_SUBMIT_E_OVERLAP;
    return check_user_block(r, user, lim);
}

static agx_submit_status check_compute(const agx_cmd_compute *c, const agx_submit_limits *lim)
{
    uint32_t i, prod = 1;

    if (c->hdr.type != AGX_CMD_COMPUTE)
        return AGX_SUBMIT_E_CMD_TYPE;
    if (c->hdr.size != sizeof *c - sizeof c->hdr)
        return AGX_SUBMIT_E_CMD_SIZE;
    if (c->hdr.render_barrier != AGX_SUBMIT_NO_BARRIER || c->hdr.compute_barrier != AGX_SUBMIT_NO_BARRIER)
        return AGX_SUBMIT_E_BARRIER;
    if ((c->flags & ~AGX_CMD_COMPUTE_F_CMPR) || c->mbz || c->cs.mbz || c->cs.size != AGX_CS_BYTES)
        return AGX_SUBMIT_E_COMPUTE;
    if (c->cs.va & (AGX_CS_BYTES - 1))
        return AGX_SUBMIT_E_ALIGN;
    if (!in_range(c->cs.va, c->cs.size, lim->user_va_min, lim->user_va_max))
        return AGX_SUBMIT_E_RANGE;
    if (c->cs.va < lim->usc_exec_base || c->cs.va + c->cs.size > lim->usc_exec_base + USC_WINDOW)
        return AGX_SUBMIT_E_SHADER_WINDOW;
    for (i = 0; i < 3; i++) {
        if (c->groups[i] == 0 || c->groups[i] > 65535u || c->local[i] == 0 || c->local[i] > 0x7ffu)
            return AGX_SUBMIT_E_COMPUTE;
        prod *= c->local[i];
        if (prod > AGX_CS_MAX_LOCAL)
            return AGX_SUBMIT_E_COMPUTE;
    }
    if (c->tgmem_bytes > 32768u || c->ndata > AGX_CS_MAX_DATA)
        return AGX_SUBMIT_E_COMPUTE;
    for (i = 0; i < AGX_CS_MAX_DATA; i++) {
        agx_submit_status st = check_range(&c->data[i], 0, 1, lim);

        if (st != AGX_SUBMIT_OK)
            return st;
        if ((i < c->ndata) != (c->data[i].size != 0))
            return AGX_SUBMIT_E_COMPUTE;
        if (c->data[i].size && overlaps(c->data[i].va, c->data[i].size, c->cs.va, c->cs.size))
            return AGX_SUBMIT_E_OVERLAP;
    }
    return AGX_SUBMIT_OK;
}

/* the range table of a blob whose records end at base (INTEGRATION.md 029 render, PERF.md section 7 compute): size, mbz, every range in the user window */
static agx_submit_status check_table(const void *blob, size_t len, size_t base, const agx_submit_limits *lim)
{
    agx_cache_ranges t;

    if (len < base + sizeof t)
        return AGX_SUBMIT_E_TOTAL_SIZE;
    agx_abi_copy(&t, (const unsigned char *)blob + base, sizeof t);
    if (t.mbz)
        return AGX_SUBMIT_E_FLAGS;
    if ((uint64_t)t.nclean + t.ninval > AGX_SUBMIT_MAX_RANGES || len != base + AGX_SUBMIT_RANGES_BYTES((size_t)t.nclean + t.ninval))
        return AGX_SUBMIT_E_TOTAL_SIZE;
    for (uint32_t i = 0; i < t.nclean + t.ninval; i++) {
        agx_va_range r;
        agx_submit_status st;

        agx_abi_copy(&r, (const unsigned char *)blob + base + sizeof t + (size_t)i * sizeof r, sizeof r);
        if ((st = check_range(&r, 1, 1, lim)) != AGX_SUBMIT_OK)
            return st;
    }
    return AGX_SUBMIT_OK;
}

/* where the records of a blob end (the range table starts there): render pass_count records, compute one record or a chain of pass_count */
static size_t records_end(const agx_submit_hdr *h)
{
    if (h->flags & AGX_SUBMIT_FLAGS_COMPUTE)
        return AGX_SUBMIT_COMPUTE_SIZE_N((size_t)((h->flags & AGX_SUBMIT_FLAGS_CHAIN) ? h->pass_count : 1u));
    return AGX_SUBMIT_SIZE((size_t)h->pass_count);
}

static agx_submit_status validate(const void *blob, size_t len, const agx_submit_limits *lim, int pages)
{
    agx_submit_hdr h;
    uint32_t max_passes, i;
    size_t off;

    if (!blob || !lim)
        return AGX_SUBMIT_E_NULL;
    if (len < sizeof h || (len & 7) || len > lim->max_total_size)
        return AGX_SUBMIT_E_SIZE;
    agx_abi_copy(&h, blob, sizeof h);
    if (h.magic != AGX_SUBMIT_MAGIC)
        return AGX_SUBMIT_E_MAGIC;
    if (h.version != AGX_SUBMIT_VERSION)
        return AGX_SUBMIT_E_VERSION;
    if (h.hdr_size != sizeof h)
        return AGX_SUBMIT_E_HDR_SIZE;
    if ((h.flags & ~AGX_SUBMIT_FLAGS_MASK) || h.mbz)
        return AGX_SUBMIT_E_FLAGS;
    if ((h.flags & AGX_SUBMIT_FLAGS_CACHE_HINTS) && !(h.flags & AGX_SUBMIT_FLAGS_COMPUTE))
        return AGX_SUBMIT_E_FLAGS; /* the hints are defined for compute blobs only */
    if ((h.flags & AGX_SUBMIT_FLAGS_CHAIN) && !(h.flags & AGX_SUBMIT_FLAGS_COMPUTE))
        return AGX_SUBMIT_E_FLAGS; /* a chain is a compute blob */
    if ((h.flags & (AGX_SUBMIT_FLAGS_INVAL_DEFER | AGX_SUBMIT_FLAGS_CODE_SAME | AGX_SUBMIT_FLAGS_CHAINOK)) && (h.flags & AGX_SUBMIT_FLAGS_COMPUTE))
        return AGX_SUBMIT_E_FLAGS; /* PERF.md section 8, CHAIN stage 1: render blobs only */
    if ((h.flags & AGX_SUBMIT_FLAGS_INVAL_DEFER) && !(h.flags & AGX_SUBMIT_FLAGS_RANGES))
        return AGX_SUBMIT_E_FLAGS; /* the deferral rides on the range table */
    if (h.flags & AGX_SUBMIT_FLAGS_COMPUTE) {
        agx_cmd_compute cc, co;
        const uint32_t n = (h.flags & AGX_SUBMIT_FLAGS_CHAIN) ? h.pass_count : 1u;
        uint32_t j, k;

        if ((h.flags & AGX_SUBMIT_FLAGS_CHAIN) ? (h.pass_count < 2 || h.pass_count > AGX_CS_RING) : h.pass_count != 1)
            return AGX_SUBMIT_E_PASS_COUNT;
        if (h.total_size != len)
            return AGX_SUBMIT_E_TOTAL_SIZE;
        if (h.flags & AGX_SUBMIT_FLAGS_RANGES) {   /* PERF.md section 7: the compute cache scope table behind the records */
            agx_submit_status st = check_table(blob, len, AGX_SUBMIT_COMPUTE_SIZE_N((size_t)n), lim);

            if (st != AGX_SUBMIT_OK)
                return st;
        } else if (len != AGX_SUBMIT_COMPUTE_SIZE_N((size_t)n))
            return AGX_SUBMIT_E_TOTAL_SIZE;
        if (h.usc_exec_base != lim->usc_exec_base || (h.usc_exec_base & (USC_WINDOW - 1)))
            return AGX_SUBMIT_E_USC_BASE;
        for (j = 0; j < n; j++) {
            agx_submit_status st;

            agx_abi_copy(&cc, (const unsigned char *)blob + sizeof h + (size_t)j * sizeof cc, sizeof cc);
            if ((st = check_compute(&cc, lim)) != AGX_SUBMIT_OK)
                return st;
            for (k = 0; k < n; k++) {   /* PERF.md section 6: no data extent over the CS buffer of another record, no two records on one CS buffer */
                if (k == j)
                    continue;
                agx_abi_copy(&co, (const unsigned char *)blob + sizeof h + (size_t)k * sizeof co, sizeof co);
                if (overlaps(cc.cs.va, cc.cs.size, co.cs.va, co.cs.size))
                    return AGX_SUBMIT_E_OVERLAP;
                for (i = 0; i < cc.ndata; i++)
                    if (overlaps(cc.data[i].va, cc.data[i].size, co.cs.va, co.cs.size))
                        return AGX_SUBMIT_E_OVERLAP;
            }
        }
        return AGX_SUBMIT_OK;
    }
    max_passes = lim->max_passes < AGX_SUBMIT_MAX_PASSES ? lim->max_passes : AGX_SUBMIT_MAX_PASSES;
    if (h.pass_count == 0 || h.pass_count > max_passes)
        return AGX_SUBMIT_E_PASS_COUNT;
    if (h.flags & AGX_SUBMIT_FLAGS_RANGES) {   /* INTEGRATION.md 029 */
        agx_submit_status st;

        if (h.total_size != len)
            return AGX_SUBMIT_E_TOTAL_SIZE;
        if ((st = check_table(blob, len, AGX_SUBMIT_SIZE((size_t)h.pass_count), lim)) != AGX_SUBMIT_OK)
            return st;
    } else if (h.total_size != len || (uint64_t)h.total_size != AGX_SUBMIT_SIZE((uint64_t)h.pass_count))
        return AGX_SUBMIT_E_TOTAL_SIZE;
    if (h.usc_exec_base != lim->usc_exec_base || (h.usc_exec_base & (USC_WINDOW - 1)))
        return AGX_SUBMIT_E_USC_BASE;

    off = sizeof h;
    for (i = 0; i < h.pass_count; i++) {
        agx_cmd_render r;
        agx_submit_status st;

        agx_abi_copy(&r, (const unsigned char *)blob + off, sizeof r);
        st = check_render(&r, (const unsigned char *)blob + off + sizeof r, i, lim, pages);
        if (st != AGX_SUBMIT_OK)
            return st;
        off += AGX_RENDER_REC_BYTES;
    }
    return AGX_SUBMIT_OK;
}

agx_submit_status agx_submit_validate(const void *blob, size_t len, const agx_submit_limits *lim)
{
    return validate(blob, len, lim, 0);
}

agx_submit_status agx_submit_validate_mapped(const void *blob, size_t len, const agx_submit_limits *lim)
{
    return validate(blob, len, lim, 1);
}

int agx_submit_begin(agx_submit_builder *b, void *buf, size_t cap, uint64_t usc_exec_base)
{
    agx_submit_hdr h;
    size_t i;

    if (!b)
        return -1;
    b->buf = (uint8_t *)buf;
    b->cap = cap;
    b->used = 0;
    b->pass_count = 0;
    b->err = 0;
    if (!buf || cap < sizeof h) {
        b->err = 1;
        return -1;
    }
    for (i = 0; i < sizeof h; i++)
        ((unsigned char *)&h)[i] = 0;
    h.magic = AGX_SUBMIT_MAGIC;
    h.version = AGX_SUBMIT_VERSION;
    h.hdr_size = sizeof h;
    h.usc_exec_base = usc_exec_base;
    agx_abi_copy(b->buf, &h, sizeof h);
    b->used = sizeof h;
    return 0;
}

int agx_submit_add_render(agx_submit_builder *b, const agx_cmd_render *r, const void *user)
{
    agx_cmd_render c;

    if (!b || !r || !user || b->err)
        return -1;
    if (b->pass_count >= AGX_SUBMIT_MAX_PASSES || b->cap - b->used < AGX_RENDER_REC_BYTES) {
        b->err = 1;
        return -1;
    }
    c = *r;
    c.hdr.type = AGX_CMD_RENDER;
    c.hdr.size = AGX_RENDER_REC_BYTES - sizeof c.hdr;
    agx_abi_copy(b->buf + b->used, &c, sizeof c);
    agx_abi_copy(b->buf + b->used + sizeof c, user, AGX_USER_BLOCK_BYTES);
    b->used += AGX_RENDER_REC_BYTES;
    b->pass_count++;
    return 0;
}

int agx_submit_finish(agx_submit_builder *b, size_t *out_size)
{
    agx_submit_hdr h;

    if (!b || !out_size || b->err || b->pass_count == 0)
        return -1;
    agx_abi_copy(&h, b->buf, sizeof h);
    h.pass_count = b->pass_count;
    h.total_size = (uint32_t)b->used;
    agx_abi_copy(b->buf, &h, sizeof h);
    *out_size = b->used;
    return 0;
}

int agx_submit_build_compute(void *buf, size_t cap, uint64_t usc_exec_base, const agx_cmd_compute *c, size_t *out_size)
{
    agx_submit_hdr h;
    agx_cmd_compute r;
    size_t i;

    if (!buf || !c || !out_size || cap < AGX_SUBMIT_COMPUTE_SIZE)
        return -1;
    for (i = 0; i < sizeof h; i++)
        ((unsigned char *)&h)[i] = 0;
    h.magic = AGX_SUBMIT_MAGIC;
    h.version = AGX_SUBMIT_VERSION;
    h.hdr_size = sizeof h;
    h.pass_count = 1;
    h.total_size = AGX_SUBMIT_COMPUTE_SIZE;
    h.usc_exec_base = usc_exec_base;
    h.flags = AGX_SUBMIT_FLAGS_COMPUTE;
    r = *c;
    r.hdr.type = AGX_CMD_COMPUTE;
    r.hdr.size = (uint16_t)(sizeof r - sizeof r.hdr);
    r.hdr.render_barrier = AGX_SUBMIT_NO_BARRIER;
    r.hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
    agx_abi_copy(buf, &h, sizeof h);
    agx_abi_copy((unsigned char *)buf + sizeof h, &r, sizeof r);
    *out_size = AGX_SUBMIT_COMPUTE_SIZE;
    return 0;
}

int agx_submit_build_compute_chain(void *buf, size_t cap, uint64_t usc_exec_base, const agx_cmd_compute *c, uint32_t n, size_t *out_size)
{
    agx_submit_hdr h;
    size_t one = 0;

    if (!buf || !c || !out_size || n < 2 || n > AGX_CS_RING || cap < AGX_SUBMIT_COMPUTE_SIZE_N((size_t)n))
        return -1;
    for (uint32_t j = 0; j < n; j++) {   /* each record as agx_submit_build_compute writes it, the headers rewritten below */
        unsigned char tmp[AGX_SUBMIT_COMPUTE_SIZE];

        if (agx_submit_build_compute(tmp, sizeof tmp, usc_exec_base, &c[j], &one) != 0)
            return -1;
        if (j == 0)
            agx_abi_copy(buf, tmp, sizeof h);
        agx_abi_copy((unsigned char *)buf + sizeof h + (size_t)j * sizeof(agx_cmd_compute), tmp + sizeof h, sizeof(agx_cmd_compute));
    }
    agx_abi_copy(&h, buf, sizeof h);
    h.pass_count = n;
    h.total_size = AGX_SUBMIT_COMPUTE_SIZE_N(n);
    h.flags = AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CHAIN;
    agx_abi_copy(buf, &h, sizeof h);
    *out_size = AGX_SUBMIT_COMPUTE_SIZE_N((size_t)n);
    return 0;
}

int agx_submit_set_cache_hints(void *buf, size_t len, uint32_t hints)
{
    agx_submit_hdr h;

    if (!buf || len < sizeof h || (hints & ~AGX_SUBMIT_FLAGS_CACHE_HINTS))
        return -1;
    agx_abi_copy(&h, buf, sizeof h);
    if (!(h.flags & AGX_SUBMIT_FLAGS_COMPUTE))
        return -1;
    h.flags |= hints;
    agx_abi_copy(buf, &h, sizeof h);
    return 0;
}

int agx_submit_set_render_flags(void *buf, size_t len, uint32_t flags)
{
    agx_submit_hdr h;

    if (!buf || len < sizeof h || (flags & ~(AGX_SUBMIT_FLAGS_INVAL_DEFER | AGX_SUBMIT_FLAGS_CODE_SAME | AGX_SUBMIT_FLAGS_CHAINOK)))
        return -1;
    agx_abi_copy(&h, buf, sizeof h);
    if ((h.flags & AGX_SUBMIT_FLAGS_COMPUTE) || ((flags & AGX_SUBMIT_FLAGS_INVAL_DEFER) && !(h.flags & AGX_SUBMIT_FLAGS_RANGES)))
        return -1;
    h.flags |= flags;
    agx_abi_copy(buf, &h, sizeof h);
    return 0;
}

int agx_submit_add_ranges(void *buf, size_t cap, size_t len, const agx_va_range *clean, uint32_t nclean, const agx_va_range *inval, uint32_t ninval, size_t *out_len)
{
    agx_submit_hdr h;
    agx_cache_ranges t;
    size_t need;
    uint32_t i;

    if (!buf || len < sizeof h || (uint64_t)nclean + ninval > AGX_SUBMIT_MAX_RANGES || (nclean && !clean) || (ninval && !inval))
        return -1;
    agx_abi_copy(&h, buf, sizeof h);
    if ((h.flags & AGX_SUBMIT_FLAGS_RANGES) || h.total_size != len || len != records_end(&h))
        return -1;
    need = len + AGX_SUBMIT_RANGES_BYTES((size_t)nclean + ninval);
    if (need > cap)
        return -1;
    t.nclean = nclean;
    t.ninval = ninval;
    t.mbz = 0;
    agx_abi_copy((unsigned char *)buf + len, &t, sizeof t);
    for (i = 0; i < nclean; i++)
        agx_abi_copy((unsigned char *)buf + len + sizeof t + (size_t)i * 16u, &clean[i], 16u);
    for (i = 0; i < ninval; i++)
        agx_abi_copy((unsigned char *)buf + len + sizeof t + (size_t)(nclean + i) * 16u, &inval[i], 16u);
    h.flags |= AGX_SUBMIT_FLAGS_RANGES;
    h.total_size = (uint32_t)need;
    agx_abi_copy(buf, &h, sizeof h);
    if (out_len)
        *out_len = need;
    return 0;
}

int agx_submit_get_ranges(const void *blob, size_t len, agx_cache_ranges *tab, const unsigned char **entries)
{
    agx_submit_hdr h;
    size_t base;

    if (!blob || len < sizeof h)
        return 0;
    agx_abi_copy(&h, blob, sizeof h);
    if (!(h.flags & AGX_SUBMIT_FLAGS_RANGES))
        return 0;
    base = records_end(&h);
    if (len < base + sizeof *tab)
        return 0;
    agx_abi_copy(tab, (const unsigned char *)blob + base, sizeof *tab);
    if ((uint64_t)tab->nclean + tab->ninval > AGX_SUBMIT_MAX_RANGES || len < base + AGX_SUBMIT_RANGES_BYTES((size_t)tab->nclean + tab->ninval))
        return 0;
    if (entries)
        *entries = (const unsigned char *)blob + base + sizeof *tab;
    return 1;
}
