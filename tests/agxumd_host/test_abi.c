// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Submission blob: builder, round trip, validator rejections (shared with the kernel driver). */
#include <string.h>
#include "agx_test.h"
#include "agxumd_cmd.h"
#include "agx_user_seen.h"
#include "user_block_fill.h"

#define USC_BASE AGX_UMD_USC_EXEC_BASE          /* 2^40 */
#define LIM_MIN  0x0000000100000000ull
#define LIM_MAX  0x0000100000000000ull          /* 2^44: the USC window [2^40, 2^40 + 4 GiB) is inside the user half */
#define S1 AGX_SUBMIT_SIZE(1)
#define S2 AGX_SUBMIT_SIZE(2)
#define S5 AGX_SUBMIT_SIZE(5)
#define S8 AGX_SUBMIT_SIZE(8)

static agx_submit_limits limits(void)
{
    agx_submit_limits l = { LIM_MIN, LIM_MAX, USC_BASE, 4, 4 * AGX_RENDER_REC_BYTES + 64, 0 };
    return l;
}

/* a user block that names a few addresses inside the user half; every other word is zero */
static void good_user(uint8_t *u)
{
    uint64_t v;

    memset(u, 0, AGX_USER_BLOCK_BYTES);
    ub_fill_seen_ref(u);                                  /* the other words: the values of one captured scene (agx_user_seen.h) */
    v = 256ull | 256ull << 32;                            /* render_width / target_width: the 256x256 descriptor of good_pass() (any size is valid, the words must equal the descriptor) */
    memcpy(u + AGX_USER_OFF_RENDER_WIDTH, &v, 8);
    memcpy(u + AGX_USER_OFF_TARGET_WIDTH, &v, 8);
    v = 255ull | 255ull << 16;                            /* zls_width_m1 */
    memcpy(u + 0x3e0, &v, 8);
    v = 0x300000000ull;                                   /* stream_va == vdm_stream.va of good_pass() */
    memcpy(u + AGX_USER_OFF_STREAM_VA, &v, 8);
    v = 0x300020000ull;                                   /* ctxsw_state_va */
    memcpy(u + 0x60, &v, 8);
    v = 0x300028000ull;                                   /* scissor_array_va */
    memcpy(u + 0x3b0, &v, 8);
    /* the other address words that every captured scene has non-zero (agx_user_seen.h: AGX_SUBMIT_E_USER_ADDR_ZERO otherwise) */
    static const uint16_t must[] = { 0x68, 0x228, 0x398, 0x3a8, 0x3b8, 0x4a8, 0x710, 0x720 };
    for (unsigned i = 0; i < sizeof must / sizeof must[0]; i++) {
        v = 0x300030000ull + 0x100u * i;
        memcpy(u + must[i], &v, 8);
    }
}

static agx_cmd_render good_pass(void)
{
    agx_cmd_render r;
    memset(&r, 0, sizeof r);
    r.vdm_stream.va = 0x300000000ull;  r.vdm_stream.size = 0x1000;
    r.state.va = 0x300010000ull;       r.state.size = 0x800;
    r.shaders.va = USC_BASE + 0x10000; r.shaders.size = 0x2000;
    r.color.va = 0x400000000ull;
    r.color.width = 256; r.color.height = 256; r.color.pitch_bytes = 1024;
    r.color.size_bytes = 1024ull * 256;
    r.color.format = AGX_FMT_RGBA8_UNORM; r.color.samples = 1; r.color.layers = 1;
    r.color.layout = AGX_LAYOUT_LINEAR;
    r.bg_program_off = 0x10000;
    r.eot_program_off = 0x10100;
    r.load_action = AGX_LOAD_CLEAR;
    r.utile_w = 32; r.utile_h = 32;
    r.hdr.render_barrier = AGX_SUBMIT_NO_BARRIER;
    r.hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
    return r;
}

static size_t build_n(uint8_t *buf, size_t cap, unsigned n)
{
    agx_submit_builder b;
    agx_cmd_render r = good_pass();
    uint8_t u[AGX_USER_BLOCK_BYTES];
    size_t sz = 0;

    good_user(u);
    CHECK_EQ(agx_submit_begin(&b, buf, cap, USC_BASE), 0);
    for (unsigned i = 0; i < n; i++)
        CHECK_EQ(agx_submit_add_render(&b, &r, u), 0);
    CHECK_EQ(agx_submit_finish(&b, &sz), 0);
    return sz;
}

/* write a little-endian value at an offset of the blob */
static void put32(uint8_t *p, size_t off, uint32_t v) { for (int i = 0; i < 4; i++) p[off + i] = (uint8_t)(v >> (8 * i)); }
static void put16(uint8_t *p, size_t off, uint16_t v) { p[off] = (uint8_t)v; p[off + 1] = (uint8_t)(v >> 8); }
static void put64(uint8_t *p, size_t off, uint64_t v) { for (int i = 0; i < 8; i++) p[off + i] = (uint8_t)(v >> (8 * i)); }
#define REC(i) (sizeof(agx_submit_hdr) + (size_t)(i) * AGX_RENDER_REC_BYTES)
#define USER(i) (REC(i) + sizeof(agx_cmd_render))
#define RENDER_OFF(field) offsetof(agx_cmd_render, field)

TEST(abi_sizes_and_magic_bytes)
{
    uint8_t buf[S1];
    size_t sz = build_n(buf, sizeof buf, 1);

    CHECK_EQ(sizeof(agx_submit_hdr), 32);
    CHECK_EQ(sizeof(agx_cmd_render), 152);
    CHECK_EQ(sizeof(agx_target_desc), 48);
    CHECK_EQ(AGX_USER_BLOCK_BYTES, 0x9d0);
    CHECK_EQ(AGX_RENDER_REC_BYTES, 2664);
    CHECK_EQ(sz, 2696);                         /* private data of one pass */
    CHECK_EQ(AGX_SUBMIT_SIZE(8), 21344);        /* and of eight */
    CHECK(buf[0] == 'A' && buf[1] == 'G' && buf[2] == 'X' && buf[3] == 'S');   /* little-endian magic on the wire */
    CHECK_EQ(buf[4], AGX_SUBMIT_VERSION);
    CHECK_EQ(buf[5], 0);
}

TEST(round_trip_one_pass)
{
    uint8_t buf[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    agx_submit_hdr h;
    agx_cmd_render r, want = good_pass();

    CHECK_EQ(agx_submit_validate(buf, sz, &l), AGX_SUBMIT_OK);
    agx_abi_copy(&h, buf, sizeof h);
    CHECK_EQ(h.pass_count, 1);
    CHECK_EQ(h.total_size, sz);
    CHECK_EQ(h.usc_exec_base, USC_BASE);
    agx_abi_copy(&r, buf + sizeof h, sizeof r);
    CHECK_EQ(r.hdr.type, AGX_CMD_RENDER);
    CHECK_EQ(r.hdr.size, AGX_RENDER_REC_BYTES - sizeof(agx_cmd_hdr));
    CHECK_EQ(r.vdm_stream.va, want.vdm_stream.va);
    CHECK_EQ(r.color.pitch_bytes, 1024);
    CHECK_EQ(r.load_action, AGX_LOAD_CLEAR);
}

TEST(round_trip_max_passes)
{
    uint8_t buf[S5];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 4);

    CHECK_EQ(agx_submit_validate(buf, sz, &l), AGX_SUBMIT_OK);
}

TEST(builder_rejects_overflowing_the_buffer)
{
    uint8_t buf[S1], u[AGX_USER_BLOCK_BYTES];
    agx_submit_builder b;
    agx_cmd_render r = good_pass();

    good_user(u);
    CHECK_EQ(agx_submit_begin(&b, buf, sizeof buf, USC_BASE), 0);
    CHECK_EQ(agx_submit_add_render(&b, &r, u), 0);
    CHECK(agx_submit_add_render(&b, &r, u) != 0);
    CHECK(b.err != 0);
    CHECK(agx_submit_finish(&b, &(size_t){ 0 }) != 0);
}

TEST(builder_rejects_more_than_format_max_passes)
{
    uint8_t buf[S8 + AGX_RENDER_REC_BYTES], u[AGX_USER_BLOCK_BYTES];
    agx_submit_builder b;
    agx_cmd_render r = good_pass();
    int rc = 0;

    good_user(u);
    CHECK_EQ(agx_submit_begin(&b, buf, sizeof buf, USC_BASE), 0);
    for (unsigned i = 0; i < AGX_SUBMIT_MAX_PASSES; i++)
        CHECK_EQ(agx_submit_add_render(&b, &r, u), 0);
    for (unsigned i = 0; i < 1; i++)
        rc |= agx_submit_add_render(&b, &r, u);          /* the ninth, though the buffer has room */
    CHECK(rc != 0);
    CHECK(agx_submit_add_render(&b, &r, u) != 0);        /* sticky error */
}

TEST(validate_null_and_short)
{
    uint8_t buf[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    CHECK_EQ(agx_submit_validate(NULL, sz, &l), AGX_SUBMIT_E_NULL);
    CHECK_EQ(agx_submit_validate(buf, sz, NULL), AGX_SUBMIT_E_NULL);
    CHECK_EQ(agx_submit_validate(buf, 8, &l), AGX_SUBMIT_E_SIZE);
    CHECK_EQ(agx_submit_validate(buf, 0, &l), AGX_SUBMIT_E_SIZE);
    CHECK_EQ(agx_submit_validate(buf, sz - 1, &l), AGX_SUBMIT_E_SIZE);       /* not a multiple of 8 */
    CHECK_EQ(agx_submit_validate(buf, sz - 8, &l), AGX_SUBMIT_E_TOTAL_SIZE); /* header says more */
    CHECK_EQ(agx_submit_validate(buf, sz + 8, &l), AGX_SUBMIT_E_TOTAL_SIZE); /* header says less */
}

TEST(validate_too_large_blob)
{
    uint8_t buf[S5];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 4);

    l.max_total_size = (uint32_t)sz - 8;
    CHECK_EQ(agx_submit_validate(buf, sz, &l), AGX_SUBMIT_E_SIZE);
}

TEST(validate_bad_magic_version_hdrsize)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, 0, 0x12345678u);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_MAGIC);
    memcpy(c, buf, sz); put16(c, 4, 1);                 /* v1 (no user block) is gone */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_VERSION);
    memcpy(c, buf, sz); put16(c, 4, 3);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_VERSION);
    memcpy(c, buf, sz); put16(c, 4, 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_VERSION);
    memcpy(c, buf, sz); put16(c, 6, 40);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_HDR_SIZE);
}

TEST(validate_header_flags_and_mbz)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, offsetof(agx_submit_hdr, flags), 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
    memcpy(c, buf, sz); put32(c, offsetof(agx_submit_hdr, mbz), 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
}

TEST(validate_pass_count)
{
    uint8_t buf[S5], c[S5];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, offsetof(agx_submit_hdr, pass_count), 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_PASS_COUNT);
    sz = build_n(buf, sizeof buf, 5);          /* five records, limit four */
    l.max_total_size = (uint32_t)sizeof buf;
    CHECK_EQ(agx_submit_validate(buf, sz, &l), AGX_SUBMIT_E_PASS_COUNT);
    l.max_passes = AGX_SUBMIT_MAX_PASSES + 1;  /* the KMD cannot raise the format's ceiling */
    {
        uint8_t big[S8], u[AGX_USER_BLOCK_BYTES];
        agx_submit_builder b;
        agx_cmd_render r = good_pass();
        size_t n = 0;
        good_user(u);
        agx_submit_begin(&b, big, sizeof big, USC_BASE);
        b.pass_count = 0;
        for (unsigned i = 0; i < AGX_SUBMIT_MAX_PASSES; i++)
            agx_submit_add_render(&b, &r, u);
        agx_submit_finish(&b, &n);
        l.max_total_size = (uint32_t)sizeof big;
        put32(big, offsetof(agx_submit_hdr, pass_count), AGX_SUBMIT_MAX_PASSES + 1);
        CHECK_EQ(agx_submit_validate(big, n, &l), AGX_SUBMIT_E_PASS_COUNT);
    }
}

TEST(validate_total_size_mismatch)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, offsetof(agx_submit_hdr, total_size), (uint32_t)sz + 8);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TOTAL_SIZE);
    memcpy(c, buf, sz); put32(c, offsetof(agx_submit_hdr, total_size), (uint32_t)sz - 8);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TOTAL_SIZE);
}

TEST(validate_usc_base)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, offsetof(agx_submit_hdr, usc_exec_base), USC_BASE + 0x100000000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USC_BASE);
}

TEST(validate_cmd_type_and_size)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put16(c, REC(0) + 0, AGX_CMD_COMPUTE);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_CMD_TYPE);
    memcpy(c, buf, sz); put16(c, REC(0) + 0, 77);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_CMD_TYPE);
    memcpy(c, buf, sz); put16(c, REC(0) + 2, 100);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_CMD_SIZE);
    memcpy(c, buf, sz); put16(c, REC(0) + 2, 136);      /* the v1 record size */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_CMD_SIZE);
    memcpy(c, buf, sz); put16(c, REC(0) + 2, 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_CMD_SIZE);
}

TEST(validate_barrier_indices)
{
    uint8_t buf[S2], c[S2];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 2);

    memcpy(c, buf, sz); put16(c, REC(1) + 4, 0);                 /* pass 1 waits for pass 0: fine */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put16(c, REC(1) + 4, 1);                 /* waits for itself */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_BARRIER);
    memcpy(c, buf, sz); put16(c, REC(0) + 4, 0);                 /* first pass waits for pass 0 */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_BARRIER);
    memcpy(c, buf, sz); put16(c, REC(1) + 4, 5);                 /* later index */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_BARRIER);
    memcpy(c, buf, sz); put16(c, REC(1) + 6, 0);                 /* compute barrier not allowed in v1 */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_BARRIER);
}

TEST(validate_va_range_out_of_user_half)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), 0x1000);           /* below user_va_min */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), LIM_MAX - 0x800);   /* runs past user_va_max */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), 0xFFFFFFFFFFFFFFF0ull); /* wraps */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(color), LIM_MAX);                /* target at the end */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
}

TEST(validate_va_range_size_zero_stream)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(vdm_stream) + 8, 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);          /* stream is mandatory */
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(state) + 8, 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);          /* an absent range must not name an address */
    put64(c, REC(0) + RENDER_OFF(state), 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);               /* state may be absent */
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(vdm_stream) + 12, 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);          /* range mbz */
}

TEST(validate_alignment)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), 0x300000008ull);   /* stream needs 16 */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_ALIGN);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(color), 0x400000100ull);        /* target needs 16 KiB */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_ALIGN);
}

/* P9HANG round 13: AGX_SUBMIT_LIM_REPLAY (the KMD's file render job only) takes a value no captured scene has and a 4-aligned stream; every other rule stays */
TEST(validate_replay_flag_skips_only_the_value_list_and_the_16_byte_stream_alignment)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits(), rl = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    static const uint16_t off[] = { AGX_USER_SEEN_OFF_TABLE };

    rl.flags = AGX_SUBMIT_LIM_REPLAY;
    memcpy(c, buf, sz); put64(c, USER(0) + off[0], 0x0123456789abcdefull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    CHECK_EQ(agx_submit_validate(c, sz, &rl), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), 0x300000004ull); put64(c, USER(0) + AGX_USER_OFF_STREAM_VA, 0x300000004ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_ALIGN);
    CHECK_EQ(agx_submit_validate(c, sz, &rl), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), 0x300000002ull); put64(c, USER(0) + AGX_USER_OFF_STREAM_VA, 0x300000002ull);
    CHECK_EQ(agx_submit_validate(c, sz, &rl), AGX_SUBMIT_E_ALIGN);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x60, 0);                                  /* an address word every captured scene has: still refused zero */
    CHECK_EQ(agx_submit_validate(c, sz, &rl), AGX_SUBMIT_E_USER_ADDR_ZERO);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(color), 0x400000100ull);        /* the target still needs 16 KiB */
    CHECK_EQ(agx_submit_validate(c, sz, &rl), AGX_SUBMIT_E_ALIGN);
}

TEST(validate_overlap_inside_a_pass)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    /* state inside the stream */
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(state), 0x300000100ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_OVERLAP);
    /* target overlapping the stream */
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(color), 0x300000000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_OVERLAP);
    /* shaders overlapping the state is impossible by window; stream overlapping shaders: put stream in the window */
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(vdm_stream), USC_BASE + 0x10000);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_OVERLAP);
    /* adjacent, touching ranges are fine: state right behind the stream */
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(state), 0x300001000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
}

TEST(validate_overlap_across_passes_is_allowed)
{
    uint8_t buf[S2];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 2);   /* two identical passes: same target, same stream */

    CHECK_EQ(agx_submit_validate(buf, sz, &l), AGX_SUBMIT_OK);
}

TEST(validate_shader_window)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(shaders), 0x300020000ull);        /* outside the window */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_SHADER_WINDOW);
    memcpy(c, buf, sz); put64(c, REC(0) + RENDER_OFF(shaders), USC_BASE + 0x100000000ull - 0x1000);  /* crosses the end */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_SHADER_WINDOW);
    /* program offsets are 32 bit, so every value is inside the 4 GiB window by construction */
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(bg_program_off), 0xFFFFFFFFu);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
}

TEST(validate_target_fields)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    size_t t = REC(0) + RENDER_OFF(color);

    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, width), 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, height), AGX_SUBMIT_MAX_DIM + 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, pitch_bytes), 1020);    /* < width * 4 */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put64(c, t + offsetof(agx_target_desc, size_bytes), 1024 * 255);  /* < pitch * height */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, format), 99);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, samples), 4);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, layers), 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_TARGET);
    /* the extent claims more than the user half holds */
    memcpy(c, buf, sz); put64(c, t + offsetof(agx_target_desc, size_bytes), LIM_MAX);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
}

TEST(validate_load_action_flags_mbz)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(load_action), 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_LOAD_ACTION);
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(flags), 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(mbz), 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
    memcpy(c, buf, sz); put32(c, REC(0) + RENDER_OFF(mbz) + 4, 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
}

TEST(validate_unaligned_blob_is_fine)
{
    uint8_t raw[S1 + 1];
    agx_submit_limits l = limits();
    size_t sz = build_n(raw + 1, S1, 1);

    CHECK_EQ(agx_submit_validate(raw + 1, sz, &l), AGX_SUBMIT_OK);
}

TEST(validate_status_strings_exist)
{
    for (int s = AGX_SUBMIT_OK; s <= AGX_SUBMIT_E_USER_ZERO; s++)
        CHECK(agx_submit_status_str((agx_submit_status)s)[0] != 0);
    CHECK_STR(agx_submit_status_str(AGX_SUBMIT_OK), "ok");
}

TEST(validate_survives_every_single_byte_corruption)
{
    /* no crash and never out-of-bounds access (ASan/UBSan build) for any one-byte change */
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    unsigned ok = 0;

    for (size_t i = 0; i < sz; i++) {
        for (unsigned v = 0; v < 256; v += 51) {
            memcpy(c, buf, sz);
            c[i] = (uint8_t)v;
            if (agx_submit_validate(c, sz, &l) == AGX_SUBMIT_OK)
                ok++;
        }
    }
    CHECK(ok > 0);   /* e.g. clear colour bytes are informational */
}

/* ---------------- ABI v2: target layout, user block ---------------- */

TEST(v2_target_layout)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    size_t t = REC(0) + RENDER_OFF(color);

    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, layout), AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, layout), 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_LAYOUT);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, layout), 0xffffffffu);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_LAYOUT);
    memcpy(c, buf, sz); put32(c, t + offsetof(agx_target_desc, mbz), 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
}

TEST(v2_user_block_stream_address_must_match_the_record)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, USER(0) + AGX_USER_OFF_STREAM_VA, 0x300000010ull);   /* inside the stream, but not its start */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_STREAM);
    memcpy(c, buf, sz); put64(c, USER(0) + AGX_USER_OFF_STREAM_VA, 0);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_STREAM);
}

TEST(v2_user_block_address_table_is_sane)
{
    static const uint16_t tab[] = { AGX_USER_ADDR_WORD_TABLE };

    CHECK_EQ(sizeof tab / sizeof tab[0], AGX_USER_ADDR_WORD_COUNT);
    CHECK_EQ(AGX_USER_ADDR_WORD_COUNT, 29);
    CHECK_EQ(AGX_USER_UNKNOWN_WORD_COUNT, 26);
    CHECK_EQ(AGX_USER_ZERO_WORD_COUNT, 220);
    CHECK_EQ(AGX_USER_MIXED_WORD_COUNT, 22);
    CHECK_EQ(AGX_USER_KNOWN_WORD_COUNT, 17);
    CHECK_EQ(AGX_USER_ADDR_WORD_COUNT + AGX_USER_KNOWN_WORD_COUNT + AGX_USER_ZERO_WORD_COUNT + AGX_USER_MIXED_WORD_COUNT + AGX_USER_UNKNOWN_WORD_COUNT, AGX_USER_WORDS);
    CHECK_EQ(AGX_USER_WORDS * 8, AGX_USER_BLOCK_BYTES);
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        CHECK((tab[i] & 7) == 0);
        CHECK(tab[i] + 8u <= AGX_USER_BLOCK_BYTES);
        if (i)
            CHECK(tab[i] > tab[i - 1]);
    }
    CHECK_EQ(tab[0], AGX_USER_OFF_STREAM_VA);
    /* the words the replay containers' relocation sites cover in the user block (s2_r6_both_own: 0x0 0x60 0x68 0x228 0x378 0x398 0x3a8 0x3b0 0x3b8 0x4a8 0x6f0 0x710 0x720 0x830) are all address words */
    static const uint16_t site[] = { 0x0, 0x60, 0x68, 0x228, 0x378, 0x398, 0x3a8, 0x3b0, 0x3b8, 0x4a8, 0x6f0, 0x710, 0x720, 0x830 };
    for (unsigned j = 0; j < sizeof site / sizeof site[0]; j++) {
        int found = 0;
        for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++)
            found |= tab[i] == site[j];
        CHECK(found);
    }
    /* the zero table: ascending, aligned, disjoint from the address table */
    static const uint16_t ztab[] = { AGX_USER_ZERO_WORD_TABLE };
    CHECK_EQ(sizeof ztab / sizeof ztab[0], AGX_USER_ZERO_WORD_COUNT);
    for (unsigned i = 0; i < AGX_USER_ZERO_WORD_COUNT; i++) {
        CHECK((ztab[i] & 7) == 0);
        CHECK(ztab[i] + 8u <= AGX_USER_BLOCK_BYTES);
        if (i)
            CHECK(ztab[i] > ztab[i - 1]);
        for (unsigned j = 0; j < AGX_USER_ADDR_WORD_COUNT; j++)
            CHECK(ztab[i] != tab[j]);
    }
}

TEST(v2_address_words_that_every_captured_scene_has_non_zero_refuse_zero)
{
    static const uint16_t tab[] = { AGX_USER_ADDR_WORD_TABLE };
    static const uint8_t zok[] = { AGX_USER_ADDR_ZERO_OK_TABLE };
    /* the words that refuse zero, as found over the 475 captured sets (zero_ok = 0); a regeneration that changes this list must be looked at */
    static const uint16_t must[] = { 0x0, 0x60, 0x68, 0x228, 0x398, 0x3a8, 0x3b0, 0x3b8, 0x4a8, 0x710, 0x720 };
    unsigned n = 0;

    CHECK_EQ(sizeof zok / sizeof zok[0], AGX_USER_ADDR_WORD_COUNT);
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        int is_must = 0;

        for (unsigned j = 0; j < sizeof must / sizeof must[0]; j++)
            is_must |= must[j] == tab[i];
        CHECK_EQ(zok[i], !is_must);
        n += !zok[i];
    }
    CHECK_EQ(n, sizeof must / sizeof must[0]);
}

TEST(v2_every_user_address_word_is_checked)
{
    static const uint16_t tab[] = { AGX_USER_ADDR_WORD_TABLE };
    static const uint8_t zok[] = { AGX_USER_ADDR_ZERO_OK_TABLE };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        if (tab[i] == AGX_USER_OFF_STREAM_VA)
            continue;                                              /* checked against the record, test above */
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], LIM_MAX);                      /* one past the end */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ADDR);
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], LIM_MIN - 1);                  /* below the start, non-zero */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ADDR);
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], 0xffff800000000040ull);        /* a kernel-half style value */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ADDR);
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], LIM_MIN);                      /* first legal address */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], LIM_MAX - 1);                  /* last legal address */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + tab[i], 0);                            /* unused: zero is allowed where a captured scene has zero (F1 of review 2) */
        CHECK_EQ(agx_submit_validate(c, sz, &l), zok[i] ? AGX_SUBMIT_OK : AGX_SUBMIT_E_USER_ADDR_ZERO);
    }
}

TEST(v2_user_address_check_runs_in_every_pass_with_its_own_block)
{
    uint8_t buf[S2], c[S2];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 2);

    memcpy(c, buf, sz); put64(c, USER(1) + 0x3b0, LIM_MAX + 0x1000);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ADDR);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3b0, LIM_MAX + 0x1000);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ADDR);
}

TEST(v2_every_zero_only_user_word_must_be_zero)
{
    static const uint16_t ztab[] = { AGX_USER_ZERO_WORD_TABLE };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    for (unsigned i = 0; i < AGX_USER_ZERO_WORD_COUNT; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + ztab[i], 1);                          /* the lowest bit of the word */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
        memcpy(c, buf, sz); put64(c, USER(0) + ztab[i], 0x8000000000000000ull);      /* the highest bit */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    }
    memcpy(c, buf, sz); put64(c, USER(0) + 0x10, 0xdeadbeefdeadbeefull);             /* zero_u2: kernel-consumed in the core's knob map */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
}

/* G7IMPLA2 (G7DECA 4): +0x3f8 / +0x420 = 0x4001 (g7_dsrv_arrmip slice 2 level 0 / 1) and 1 (g3_d32arr4_s2): both words, equal, with the captured ZLS 0x80044 only */
TEST(g7impla2_array_chain_pass_words_are_allowed_only_as_captured)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    static const uint64_t ok[2] = { 0x4001ull, 1ull };

    for (int k = 0; k < 2; k++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80044ull); put64(c, USER(0) + 0x3f8, ok[k]); put64(c, USER(0) + 0x420, ok[k]);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80044ull); put64(c, USER(0) + 0x3f8, ok[k]);                     /* one word alone */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x3f8, ok[k]); put64(c, USER(0) + 0x420, ok[k]);   /* another ZLS word */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    }
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80044ull); put64(c, USER(0) + 0x3f8, 0x4003ull); put64(c, USER(0) + 0x420, 0x4003ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
}

/* ZVAL3 (g10_darr_32_m2 / g10_dcube_32_m2): the colourless slice / level pass: ZLS 0x80045 + flags 0x10001 + both words 0xbc000.  Accepted only as that whole context; any change is refused */
TEST(zval3_colourless_arrmip_pass_words_are_allowed_only_as_captured)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x7d8, 0x10001ull); put64(c, USER(0) + 0x3f8, 0xbc000ull); put64(c, USER(0) + 0x420, 0xbc000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x7d8, 0x10001ull); put64(c, USER(0) + 0x3f8, 0xbc000ull);                    /* one word alone */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80044ull); put64(c, USER(0) + 0x7d8, 0x10001ull); put64(c, USER(0) + 0x3f8, 0xbc000ull); put64(c, USER(0) + 0x420, 0xbc000ull);   /* other ZLS */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x7d8, 0x1010000ull); put64(c, USER(0) + 0x3f8, 0xbc000ull); put64(c, USER(0) + 0x420, 0xbc000ull); /* other flags */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x7d8, 0x10001ull); put64(c, USER(0) + 0x3f8, 0xbc001ull); put64(c, USER(0) + 0x420, 0xbc001ull);   /* other value */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_ZERO);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80045ull); put64(c, USER(0) + 0x7d8, 0x10001ull);                                                          /* the pair alone, zero words */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
}

/* F2 of review 2: every word that is neither an address word nor must-be-zero holds one of the values a captured scene has in it (a bring-up restriction,
 * AGX UNRESOLVED(user-block-unknown-words)); any other value is refused */
TEST(v2_every_other_user_word_must_hold_a_value_some_captured_scene_has)
{
    static const uint16_t off[] = { AGX_USER_SEEN_OFF_TABLE };
    static const uint8_t cnt[] = { AGX_USER_SEEN_CNT_TABLE };
    static const uint64_t val[] = { AGX_USER_SEEN_VAL_TABLE };
    static const uint64_t ref[] = { AGX_USER_SEEN_REF_TABLE };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    unsigned k = 0, total = 0;

    CHECK_EQ(sizeof off / sizeof off[0], AGX_USER_SEEN_WORD_COUNT);
    CHECK_EQ(sizeof cnt / sizeof cnt[0], AGX_USER_SEEN_WORD_COUNT);
    CHECK_EQ(sizeof val / sizeof val[0], AGX_USER_SEEN_VALUE_COUNT);
    CHECK_EQ(sizeof ref / sizeof ref[0], AGX_USER_SEEN_WORD_COUNT);
    CHECK_EQ(AGX_USER_SEEN_WORD_COUNT + 3u, AGX_USER_KNOWN_WORD_COUNT + AGX_USER_MIXED_WORD_COUNT + AGX_USER_UNKNOWN_WORD_COUNT);   /* + the three size words (0x3e0, 0x498, 0x840: checked against the target descriptor) */
    for (unsigned i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++) {
        uint64_t bad = 0x0123456789abcdefull;

        CHECK(cnt[i] >= 1 && cnt[i] <= 64);
        for (unsigned j = 0; j < cnt[i]; j++) {
            CHECK(j == 0 || val[k + j] > val[k + j - 1]);                         /* sorted, no duplicates */
            memcpy(c, buf, sz); put64(c, USER(0) + off[i], val[k + j]);           /* every listed value is accepted */
            CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
            while (val[k + j] == bad)
                bad++;
        }
        for (unsigned j = 0; j < cnt[i]; j++)
            while (val[k + j] == bad)
                bad++;
        memcpy(c, buf, sz); put64(c, USER(0) + off[i], bad);                       /* a value no captured scene has */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
        memcpy(c, buf, sz); put64(c, USER(0) + off[i], ~ref[i]);                   /* and one bit pattern away from the reference: refused unless listed */
        {
            int listed = 0;
            for (unsigned j = 0; j < cnt[i]; j++)
                listed |= val[k + j] == ~ref[i];
            CHECK_EQ(agx_submit_validate(c, sz, &l), listed ? AGX_SUBMIT_OK : AGX_SUBMIT_E_USER_VALUE);
        }
        k += cnt[i];
        total += cnt[i];
    }
    CHECK_EQ(total, AGX_USER_SEEN_VALUE_COUNT);
    /* TEXCOUNT: pipeline_class_838 = 4 (g7_frag_tex50 / g8_frag_tex64 / g8_frag_tex100 C) is accepted, 1 and 5 are not */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x838, 4);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x838, 5);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x838, 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    /* UAV (R10): +0x648 = bit 32 (g7_psuav_* C) only with pipeline_class_838 3 / 4; the low-half value 1 (the old UMD word) and other combinations stay refused */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 0x100000000ull); put64(c, USER(0) + 0x838, 4);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 0x100000000ull); put64(c, USER(0) + 0x838, 3);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 0x100000000ull); put64(c, USER(0) + 0x838, 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 0x100000000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);          /* the reference block has 838 = 0 */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 1ull); put64(c, USER(0) + 0x838, 4);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x648, 0x300000000ull); put64(c, USER(0) + 0x838, 4);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    /* the words that carry sizes, flags and register values of the core's knobs: refused with a value outside the list */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x498, 0x8000000080000000ull);      /* render width / height */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    /* any size is valid when the three size words and the descriptor agree, a mismatch of any of them is refused */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x498, 255ull | 256ull << 32);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x840, 256ull | 255ull << 32);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3e0, 255ull | 254ull << 16);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3e0, 0);                         /* no depth plane: zero is fine */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x238, 0xdeadbeefdeadbeefull);      /* unknown meaning */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x370, 0xffff800000000040ull);      /* background_program_word: this value IS listed (captured) */
    {
        const uint64_t v = 0xffff800000000040ull;
        int listed = 0;
        unsigned kk = 0;

        for (unsigned i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++) {
            if (off[i] == 0x370)
                for (unsigned j = 0; j < cnt[i]; j++)
                    listed |= val[kk + j] == v;
            kk += cnt[i];
        }
        CHECK(listed);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    }
}

/* agx-tex8c (the research notes Q2 item 2): the 3D pool request words ideal_pool (0x558) and word2 (0x560) step up above 64 staging bytes (0x3eb8000 / 0x30b for k16 on a 32x32 tile at 4 bytes per
 * pixel; no captured set has them): accepted up to a bound (128 MiB / 0x1000), above it refused as any unlisted value; the other pool words stay on the captured list */
TEST(v2_the_pool_request_words_accept_apples_larger_derivation_up_to_a_bound)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, USER(0) + 0x558, 0x3eb8000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x560, 0x30bull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x558, 0x8000000ull); put64(c, USER(0) + 0x560, 0x1000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x558, 0x8000001ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x560, 0x1001ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x550, 0xa48000ull);                /* KREJ: min pool, the same derivation (test_fp_specials / multiple_render_targets on the M5) */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x550, 0x8000000ull); put64(c, USER(0) + 0x558, 0x8000000ull);   /* the bound, with an ideal pool that is not below it */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x550, 0x8000000ull);               /* I188: a min pool above the ideal pool (every captured set has min <= ideal) is refused */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x550, 0xb88000ull);                /* the largest captured min pool, below every captured ideal pool */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x550, 0x8000001ull);               /* above the bound */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x590, 0x3eb8000ull);               /* self reserve: same */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

TEST(v2_value_list_check_runs_in_every_pass_with_its_own_block)
{
    uint8_t buf[S2], c[S2];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 2);

    memcpy(c, buf, sz); put64(c, USER(1) + 0x238, 0xdeadbeefdeadbeefull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x238, 0xdeadbeefdeadbeefull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

TEST(v2_usc_base_is_two_to_the_forty)
{
    CHECK_EQ(AGX_UMD_USC_EXEC_BASE, 1ull << 40);
    CHECK_EQ(AGX_UMD_USC_EXEC_BASE & 0xffffffffull, 0);
}

TEST(v2_builder_refuses_null_user_block)
{
    uint8_t buf[S1];
    agx_submit_builder b;
    agx_cmd_render r = good_pass();

    CHECK_EQ(agx_submit_begin(&b, buf, sizeof buf, USC_BASE), 0);
    CHECK(agx_submit_add_render(&b, &r, NULL) != 0);
}

TEST(v2_user_block_is_copied_byte_for_byte)
{
    uint8_t buf[S1];
    uint8_t u[AGX_USER_BLOCK_BYTES];
    size_t sz = build_n(buf, sizeof buf, 1);

    good_user(u);
    CHECK_EQ(sz, S1);
    CHECK_MEM(buf + USER(0), u, AGX_USER_BLOCK_BYTES);
}

/* the VidMm rule (task agx-tex item 1): the mapped validator refuses a target that shares a 64 KB page with the stream / state / shader ranges, the plain one (no VidMm in the way: bare metal)
 * accepts it */
TEST(v2_mapped_validator_refuses_a_target_that_shares_a_64kb_page)
{
    uint8_t buf[S1];
    agx_submit_limits lim = limits();
    agx_submit_builder b;
    agx_cmd_render r = good_pass();
    uint8_t u[AGX_USER_BLOCK_BYTES];
    size_t sz = 0;

    good_user(u);
    r.color.va = 0x300014000ull;                                    /* 16 KiB aligned, behind the state record (0x300010000 +0x800) in the same 64 KB page */
    r.color.size_bytes = 0x40000;
    CHECK_EQ(agx_submit_begin(&b, buf, sizeof buf, USC_BASE), 0);
    CHECK_EQ(agx_submit_add_render(&b, &r, u), 0);
    CHECK_EQ(agx_submit_finish(&b, &sz), 0);
    CHECK_EQ(agx_submit_validate(buf, sz, &lim), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_validate_mapped(buf, sz, &lim), AGX_SUBMIT_E_OVERLAP);
    r.color.va = 0x300020000ull;                                    /* the next page: both accept */
    CHECK_EQ(agx_submit_begin(&b, buf, sizeof buf, USC_BASE), 0);
    CHECK_EQ(agx_submit_add_render(&b, &r, u), 0);
    CHECK_EQ(agx_submit_finish(&b, &sz), 0);
    CHECK_EQ(agx_submit_validate_mapped(buf, sz, &lim), AGX_SUBMIT_OK);
}

/* ---- compute blob (COMPUTE.md) ---- */
static agx_cmd_compute good_compute(void)
{
    agx_cmd_compute c;

    memset(&c, 0, sizeof c);
    c.cs.va = USC_BASE + 0x20000000ull; c.cs.size = AGX_CS_BYTES;
    c.groups[0] = 4; c.groups[1] = c.groups[2] = 1;
    c.local[0] = 64; c.local[1] = c.local[2] = 1;
    c.ndata = 2;
    c.data[0].va = 0x500000000ull; c.data[0].size = 0x4000;
    c.data[1].va = 0x500010000ull; c.data[1].size = 0x100;
    return c;
}

TEST(compute_blob_round_trip_and_rejections)
{
    uint8_t b[AGX_SUBMIT_COMPUTE_SIZE], c[AGX_SUBMIT_COMPUTE_SIZE];
    agx_submit_limits l = limits();
    agx_cmd_compute r = good_compute();
    size_t sz = 0;
    const size_t R = sizeof(agx_submit_hdr);     /* the record starts here */

    CHECK_EQ(sizeof(agx_cmd_compute), 192);
    CHECK_EQ(agx_submit_build_compute(b, sizeof b, USC_BASE, &r, &sz), 0);
    CHECK_EQ(sz, AGX_SUBMIT_COMPUTE_SIZE);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_validate_mapped(b, sz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_build_compute(b, 100, USC_BASE, &r, &sz), -1);

    r = good_compute(); r.cs.va += 0x1000;                                  /* not 64 KiB aligned */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_ALIGN);
    r = good_compute(); r.cs.va = USC_BASE + 0x100000000ull;                /* outside the USC window */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_SHADER_WINDOW);
    r = good_compute(); r.cs.size = 0x8000;
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.groups[0] = 0;
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.local[0] = 2000;
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.local[0] = 32; r.local[1] = 64;                   /* product 2048 */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.tgmem_bytes = 32769;
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.ndata = 3;                                        /* ndata names an absent extent */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.data[2].va = 0x500020000ull; r.data[2].size = 16;  /* an extent past ndata */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    r = good_compute(); r.data[0].va = r.cs.va + 0x100;                      /* a data extent inside the CS buffer */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_OVERLAP);
    r = good_compute(); r.data[0].va = 0x10;                                 /* below the user half */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_RANGE);
    r = good_compute(); r.flags = AGX_CMD_COMPUTE_F_CMPR;                    /* RTVSUB: the one defined flag is accepted */
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    r = good_compute(); r.flags = 2;
    agx_submit_build_compute(c, sizeof c, USC_BASE, &r, &sz); CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_COMPUTE);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, pass_count), 2);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_PASS_COUNT);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, flags), 0);          /* a compute record in a render blob */
    CHECK(agx_submit_validate(c, sz, &l) != AGX_SUBMIT_OK);
    memcpy(c, b, sz); put32(c, R + offsetof(agx_cmd_compute, hdr), 0);       /* type 0 and size 0 */
    CHECK(agx_submit_validate(c, sz, &l) != AGX_SUBMIT_OK);
    memcpy(c, b, sz); c[R + 6] = 0;                                          /* barrier index */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_BARRIER);
}

/* PERF.md item 2: the cache hints of a compute blob: valid on compute, refused on render, only the hint bits can be set */
TEST(compute_cache_hints_are_compute_only)
{
    uint8_t b[AGX_SUBMIT_COMPUTE_SIZE], rb[S1];
    agx_submit_limits l = limits();
    agx_cmd_compute r = good_compute();
    agx_submit_hdr h;
    size_t sz = 0, rsz;

    CHECK_EQ(agx_submit_build_compute(b, sizeof b, USC_BASE, &r, &sz), 0);
    CHECK_EQ(agx_submit_set_cache_hints(b, sz, AGX_SUBMIT_FLAGS_CACHE_HINTS), 0);
    memcpy(&h, b, sizeof h);
    CHECK_EQ(h.flags, AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS | AGX_SUBMIT_FLAGS_NO_CPU_READ);
    CHECK_EQ(agx_submit_validate_mapped(b, sz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_cache_hints(b, sz, 8), -1);                     /* not a hint bit */
    rsz = build_n(rb, sizeof rb, 1);
    CHECK_EQ(agx_submit_set_cache_hints(rb, rsz, AGX_SUBMIT_FLAGS_NO_CPU_READ), -1); /* a render blob */
    put32(rb, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_NO_CPU_READ);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_E_FLAGS);
}

/* PERF.md section 6: a chain blob (COMPUTE | CHAIN, n records): round trip, hints, and the refusals (count, size, overlaps between records, CHAIN without COMPUTE) */
TEST(compute_chain_blob_round_trip_and_rejections)
{
    uint8_t b[AGX_SUBMIT_COMPUTE_SIZE_N(AGX_CS_RING + 1)], c[sizeof b];
    agx_submit_limits l = limits();
    agx_cmd_compute r[AGX_CS_RING + 1], back;
    agx_submit_hdr h;
    size_t sz = 0;
    uint32_t i;

    for (i = 0; i < AGX_CS_RING + 1; i++) {
        r[i] = good_compute();
        r[i].cs.va += (uint64_t)i * AGX_CS_VA_STRIDE;
        r[i].groups[0] = 1 + i;
    }
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, 3, &sz), 0);
    CHECK_EQ(sz, AGX_SUBMIT_COMPUTE_SIZE_N(3));
    memcpy(&h, b, sizeof h);
    CHECK_EQ(h.flags, AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CHAIN);
    CHECK_EQ(h.pass_count, 3u);
    CHECK_EQ(h.total_size, (uint32_t)sz);
    CHECK_EQ(agx_submit_validate_mapped(b, sz, &l), AGX_SUBMIT_OK);
    memcpy(&back, b + sizeof h + 2 * sizeof back, sizeof back);
    CHECK_EQ(back.cs.va, r[2].cs.va);
    CHECK_EQ(back.groups[0], 3u);
    CHECK_EQ(agx_submit_set_cache_hints(b, sz, AGX_SUBMIT_FLAGS_CACHE_HINTS), 0);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, 1, &sz), -1);              /* a chain is 2.. */
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, AGX_CS_RING + 1, &sz), -1);
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, AGX_CS_RING, &sz), 0);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, pass_count), AGX_CS_RING + 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_PASS_COUNT);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, pass_count), 1);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_PASS_COUNT);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, total_size), (uint32_t)sz - 192);
    CHECK_EQ(agx_submit_validate(c, sz - 192, &l), AGX_SUBMIT_E_TOTAL_SIZE);
    memcpy(c, b, sz); put32(c, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_CHAIN);         /* a chain is a compute blob */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_FLAGS);
    r[1].data[1].va = r[0].cs.va + 0x40;                                                          /* a data extent over another record's CS buffer */
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, 2, &sz), 0);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_E_OVERLAP);
    r[1] = good_compute();                                                                         /* two records on one CS buffer */
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, 2, &sz), 0);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_E_OVERLAP);
    r[1].cs.va += AGX_CS_VA_STRIDE;
    r[1].groups[0] = 0;                                                                            /* every record is checked */
    CHECK_EQ(agx_submit_build_compute_chain(b, sizeof b, USC_BASE, r, 2, &sz), 0);
    CHECK_EQ(agx_submit_validate(b, sz, &l), AGX_SUBMIT_E_COMPUTE);
}

/* INTEGRATION.md 029: the render range table (AGX_SUBMIT_FLAGS_RANGES): appended to a finished render blob, validated (size, every range in the user window), read back; refused on a compute blob,
 * twice, beyond AGX_SUBMIT_MAX_RANGES, or with a range outside the window */
TEST(render_range_table_round_trip_and_rejections)
{
    uint8_t rb[S1 + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES + 1)], cb[AGX_SUBMIT_COMPUTE_SIZE + 64];
    agx_submit_limits l = limits();
    agx_va_range cl[2] = { { LIM_MIN + 0x10000, 0x8000, 0 }, { LIM_MIN + 0x40000, 0x10000, 0 } }, iv = { LIM_MIN + 0x80000, 0x4000, 0 }, many[AGX_SUBMIT_MAX_RANGES + 1];
    agx_cmd_compute r = good_compute();
    agx_cache_ranges t;
    const unsigned char *ent = NULL;
    agx_va_range back;
    size_t rsz, nl = 0, csz = 0;

    l.max_total_size = sizeof rb;
    rsz = build_n(rb, sizeof rb, 1);
    CHECK_EQ(agx_submit_get_ranges(rb, rsz, &t, &ent), 0);
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, rsz, cl, 2, &iv, 1, &nl), 0);
    CHECK_EQ(nl, rsz + AGX_SUBMIT_RANGES_BYTES(3));
    CHECK_EQ(agx_submit_validate(rb, nl, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_get_ranges(rb, nl, &t, &ent), 1);
    CHECK_EQ(t.nclean, 2u);
    CHECK_EQ(t.ninval, 1u);
    memcpy(&back, ent + 2 * sizeof back, sizeof back);
    CHECK_EQ(back.va, iv.va);
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, nl, cl, 1, NULL, 0, NULL), -1);          /* already has one */
    CHECK_EQ(agx_submit_validate(rb, nl - 16, &l), AGX_SUBMIT_E_TOTAL_SIZE);                  /* cut short */
    put32(rb, offsetof(agx_submit_hdr, total_size), (uint32_t)(nl - 16));
    CHECK_EQ(agx_submit_validate(rb, nl - 16, &l), AGX_SUBMIT_E_TOTAL_SIZE);
    rsz = build_n(rb, sizeof rb, 1);
    cl[1].va = LIM_MAX;                                                                        /* outside the window */
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, rsz, cl, 2, NULL, 0, &nl), 0);
    CHECK_EQ(agx_submit_validate(rb, nl, &l), AGX_SUBMIT_E_RANGE);
    rsz = build_n(rb, sizeof rb, 1);
    for (unsigned i = 0; i < AGX_SUBMIT_MAX_RANGES + 1; i++) {
        many[i].va = LIM_MIN + 0x10000ull * i;
        many[i].size = 0x1000;
        many[i].mbz = 0;
    }
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, rsz, many, AGX_SUBMIT_MAX_RANGES + 1, NULL, 0, &nl), -1);
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, rsz, many, AGX_SUBMIT_MAX_RANGES, NULL, 0, &nl), 0);
    CHECK_EQ(agx_submit_validate(rb, nl, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_build_compute(cb, sizeof cb, USC_BASE, &r, &csz), 0);
    put32(cb, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_RANGES);   /* the flag without a table behind the record */
    CHECK_EQ(agx_submit_validate(cb, csz, &l), AGX_SUBMIT_E_TOTAL_SIZE);
}

/* PERF.md section 7 (compute cache scope): the same table behind a compute record and behind a chain; the size, the window and the hint bits are kept; a second table and an overflowing one refused */
TEST(compute_range_table_round_trip_and_rejections)
{
    uint8_t cb[AGX_SUBMIT_COMPUTE_SIZE_N(3) + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES)];
    agx_submit_limits l = limits();
    agx_va_range cl = { LIM_MIN + 0x10000, 0x8000, 0 }, iv[2] = { { LIM_MIN + 0x80000, 0x100000, 0 }, { LIM_MIN + 0x400000, 0x4000, 0 } }, back, bad = { LIM_MAX, 0x1000, 0 };
    agx_cmd_compute r[3];
    agx_cache_ranges t;
    const unsigned char *ent = NULL;
    agx_submit_hdr h;
    size_t csz = 0, nl = 0;

    l.max_total_size = sizeof cb;
    for (unsigned i = 0; i < 3; i++) {
        r[i] = good_compute();
        r[i].cs.va += 0x100000ull * i;
    }
    CHECK_EQ(agx_submit_build_compute(cb, sizeof cb, USC_BASE, &r[0], &csz), 0);
    CHECK_EQ(agx_submit_set_cache_hints(cb, csz, AGX_SUBMIT_FLAGS_NO_CPU_READ), 0);
    CHECK_EQ(agx_submit_get_ranges(cb, csz, &t, &ent), 0);
    CHECK_EQ(agx_submit_add_ranges(cb, sizeof cb, csz, &cl, 1, iv, 2, &nl), 0);
    CHECK_EQ(nl, AGX_SUBMIT_COMPUTE_SIZE + AGX_SUBMIT_RANGES_BYTES(3));
    CHECK_EQ(agx_submit_validate(cb, nl, &l), AGX_SUBMIT_OK);
    memcpy(&h, cb, sizeof h);
    CHECK_EQ(h.flags, AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_NO_CPU_READ | AGX_SUBMIT_FLAGS_RANGES);
    CHECK_EQ(h.total_size, nl);
    CHECK_EQ(agx_submit_get_ranges(cb, nl, &t, &ent), 1);
    CHECK_EQ(t.nclean, 1u);
    CHECK_EQ(t.ninval, 2u);
    memcpy(&back, ent + 1 * sizeof back, sizeof back);
    CHECK_EQ(back.va, iv[0].va);
    CHECK_EQ(back.size, iv[0].size);
    CHECK_EQ(agx_submit_add_ranges(cb, sizeof cb, nl, &cl, 1, NULL, 0, NULL), -1);           /* already has one */
    CHECK_EQ(agx_submit_validate(cb, nl - 16, &l), AGX_SUBMIT_E_TOTAL_SIZE);
    /* a chain of three with an inval-only table */
    CHECK_EQ(agx_submit_build_compute_chain(cb, sizeof cb, USC_BASE, r, 3, &csz), 0);
    CHECK_EQ(agx_submit_add_ranges(cb, sizeof cb, csz, NULL, 0, iv, 1, &nl), 0);
    CHECK_EQ(nl, AGX_SUBMIT_COMPUTE_SIZE_N(3) + AGX_SUBMIT_RANGES_BYTES(1));
    CHECK_EQ(agx_submit_validate(cb, nl, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_get_ranges(cb, nl, &t, &ent), 1);
    CHECK_EQ(t.nclean, 0u);
    CHECK_EQ(t.ninval, 1u);
    /* a range outside the window */
    CHECK_EQ(agx_submit_build_compute(cb, sizeof cb, USC_BASE, &r[0], &csz), 0);
    CHECK_EQ(agx_submit_add_ranges(cb, sizeof cb, csz, NULL, 0, &bad, 1, &nl), 0);
    CHECK_EQ(agx_submit_validate(cb, nl, &l), AGX_SUBMIT_E_RANGE);
}

/* PERF.md section 8: INVAL_DEFER and CODE_SAME are render-blob flags; INVAL_DEFER rides on a range table */
TEST(render_defer_and_code_same_flags_are_render_only_and_defer_needs_a_table)
{
    uint8_t rb[S1 + AGX_SUBMIT_RANGES_BYTES(4)], cb[AGX_SUBMIT_COMPUTE_SIZE + 64];
    agx_submit_limits l = limits();
    agx_va_range cl = { LIM_MIN + 0x10000, 0x8000, 0 };
    agx_cmd_compute r = good_compute();
    size_t rsz, nl = 0, csz = 0;

    l.max_total_size = sizeof rb;
    rsz = build_n(rb, sizeof rb, 1);
    CHECK_EQ(agx_submit_set_render_flags(rb, rsz, AGX_SUBMIT_FLAGS_CODE_SAME), 0);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_render_flags(rb, rsz, AGX_SUBMIT_FLAGS_INVAL_DEFER), -1);         /* no table */
    put32(rb, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_INVAL_DEFER);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_E_FLAGS);                             /* forged without a table */
    rsz = build_n(rb, sizeof rb, 1);
    CHECK_EQ(agx_submit_add_ranges(rb, sizeof rb, rsz, &cl, 1, NULL, 0, &nl), 0);
    CHECK_EQ(agx_submit_set_render_flags(rb, nl, AGX_SUBMIT_FLAGS_INVAL_DEFER | AGX_SUBMIT_FLAGS_CODE_SAME), 0);
    CHECK_EQ(agx_submit_validate(rb, nl, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_render_flags(rb, nl, AGX_SUBMIT_FLAGS_RANGES), -1);                 /* only the two bits */
    CHECK_EQ(agx_submit_build_compute(cb, sizeof cb, USC_BASE, &r, &csz), 0);
    CHECK_EQ(agx_submit_set_render_flags(cb, csz, AGX_SUBMIT_FLAGS_CODE_SAME), -1);              /* a compute blob */
    put32(cb, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CODE_SAME);
    CHECK_EQ(agx_submit_validate(cb, csz, &l), AGX_SUBMIT_E_FLAGS);
}

/* CHAIN stage 1: CHAINOK is a render-blob flag (a KMD-side scheduling request: no GPU-visible word), set by agx_submit_set_render_flags, refused on a compute blob, independent of the range table and the other render flags */
TEST(render_chainok_flag_is_render_only_and_rides_with_the_other_render_flags)
{
    uint8_t rb[S1 + AGX_SUBMIT_RANGES_BYTES(4)], cb[AGX_SUBMIT_COMPUTE_SIZE + 64];
    agx_submit_limits l = limits();
    agx_cmd_compute r = good_compute();
    agx_submit_hdr h;
    size_t rsz, csz = 0;

    l.max_total_size = sizeof rb;
    rsz = build_n(rb, sizeof rb, 1);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_render_flags(rb, rsz, AGX_SUBMIT_FLAGS_CHAINOK), 0);
    memcpy(&h, rb, sizeof h);
    CHECK_EQ(h.flags, AGX_SUBMIT_FLAGS_CHAINOK);
    CHECK_EQ(h.flags, 128u);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_validate_mapped(rb, rsz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_render_flags(rb, rsz, AGX_SUBMIT_FLAGS_CODE_SAME), 0);               /* with another render flag */
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_submit_set_render_flags(rb, rsz, 256u), -1);                                    /* no other new bit */
    put32(rb, offsetof(agx_submit_hdr, flags), 256u);
    CHECK_EQ(agx_submit_validate(rb, rsz, &l), AGX_SUBMIT_E_FLAGS);
    CHECK_EQ(agx_submit_build_compute(cb, sizeof cb, USC_BASE, &r, &csz), 0);
    CHECK_EQ(agx_submit_set_render_flags(cb, csz, AGX_SUBMIT_FLAGS_CHAINOK), -1);                /* a compute blob */
    put32(cb, offsetof(agx_submit_hdr, flags), AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CHAINOK);
    CHECK_EQ(agx_submit_validate(cb, csz, &l), AGX_SUBMIT_E_FLAGS);
    CHECK_EQ(AGX_SUBMIT_FLAGS_MASK & AGX_SUBMIT_FLAGS_CHAINOK, AGX_SUBMIT_FLAGS_CHAINOK);
}

/* CAPTURE-G-GEN 10 + KREJ: the stencil clear byte (+0x63c) and the depth clear value (+0x638 bits 0..31) take any value with the captured flag bits; the flags and the bits above the byte
 * stay on the captured list, and the all-zero word (no depth target) does not lend its zero depth to a stencil byte */
TEST(v2_depth_and_stencil_clear_values_take_any_value_with_the_captured_flags)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    for (unsigned b = 0; b < 256; b++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3003f800000ull | (uint64_t)b << 32);        /* depth 1.0, stencil b */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x30000000000ull | (uint64_t)b << 32);        /* depth 0.0 (captured with the flags), stencil b */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    }
    /* KREJ: the depth value is a data value too: 0.25 / 0.6 / 0.75 (Wine clear_depth_stencil_view, early_depth_stencil on the M5), D16 0x8000, with any stencil byte */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3003e800000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3003f19999aull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3373f400000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3ff00008000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3f400000ull);            /* a depth value without the flags: the flags stay on the captured list */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x1373f800000ull);         /* depth 1.0 with only one of the two flag bits */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x10003f800000ull);        /* a bit above the flags */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x638, 0x3700000000ull);          /* a stencil byte without the flags and depth: the zero word is "no depth target" */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

/* CAPTURE-G-GEN 10: ZLS control bit 14 (S Load) on a captured value with the stencil plane compressed and stored; refused without the stencil store, without the compressed plane, and bit 15 (Z Load) */
TEST(v2_zls_stencil_load_bit_needs_a_stored_compressed_stencil)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0xc0154ull | 0x4000ull);      /* depth + stencil compressed, both stored, S Load */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x40110ull | 0x4000ull);      /* stencil alone, stored, S Load */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80154ull | 0x4000ull);      /* stencil not stored */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x80044ull | 0x4000ull);      /* no stencil plane */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0xc0154ull | 0x8000ull);      /* Z Load: not allowed */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

/* G4A K1 (G4DEC 3 / 4 / 2): the ZLS control and pass-flag words of the g3 / g4 trip passes are allowed as whole words; the KREJ depth-only D32S8 form with the stencil not stored
 * (0x80155 + 0x7dc 1) and other neighbours stay refused */
TEST(g4a_k1_trip_zls_and_pass_flag_words_are_allowed)
{
    static const uint64_t zls_ok[] = { 0x000c0155ull, 0x00080000ull, 0x00008044ull, 0x00088044ull, 0x000cc154ull };
    static const uint64_t pf_ok[] = { 0x0000000001010000ull, 0x0000000101010000ull, 0x0000000001000001ull, 0x0000000000010001ull };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    uint32_t i;

    for (i = 0; i < sizeof zls_ok / sizeof zls_ok[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, zls_ok[i]);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    }
    for (i = 0; i < sizeof pf_ok / sizeof pf_ok[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x7d8, pf_ok[i]);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    }
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x000c8154ull);         /* Z Load of D32S8 without the S Load: no capture */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, 0x100c0155ull);         /* a bit beside the captured word */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

/* G7IMPLA1 (G7DECA 1 / 2 / 5): the depth-only / small-plane words of the 2026-11-28 g7 trip, allowed only as the (ZLS 0x3c8, pass flags 0x7d8) pair of their capture; every other pairing and every
 * neighbouring word stays refused (the KMD validator is the GPU's security boundary) */
TEST(g7impla1_trip_zls_pass_flag_pairs_are_allowed_only_together)
{
    static const struct { uint64_t zls, pf; } ok[] = {
        { 0x00080155ull, 0x0000000100010001ull },   /* g7_d32s8_dclear_skeep / _sdc */
        { 0x000c4155ull, 0x0000000100010001ull },   /* g7_d32s8_dclear_stest */
        { 0x00088000ull, 0x0000000001010000ull },   /* g7_cdr_dload_8 / _12 */
        { 0x04080001ull, 0x0000000000010001ull },   /* g7_d16_copy */
    };
    static const struct { uint64_t zls, pf; } bad[] = {
        { 0x00080155ull, 0x0000000000010001ull },   /* the stencil-kept ZLS without its +0x7dc 1 */
        { 0x000c4155ull, 0x0000000101010000ull },
        { 0x00088000ull, 0x0000000000010001ull },   /* a depth Load ZLS with the clear pass's flags */
        { 0x00088000ull, 0x0000000100010001ull },
        { 0x04080001ull, 0x0000000001010000ull },
        { 0x04080001ull, 0x0000000100010001ull },
        { 0x00080045ull, 0x0000000100010001ull },   /* +0x7dc 1 with the stencil-less depth-only ZLS (r3_d32_only has 7dc 0) */
        { 0x00080044ull, 0x0000000100010001ull },
        { 0x00000000ull, 0x0000000100010001ull },
        { 0x00080155ull | 0x8000ull, 0x0000000100010001ull },   /* a bit beside the captured word */
        { 0x00080155ull | 0x40000ull, 0x0000000100010001ull },  /* S store with the not-stored flags */
        { 0x00088000ull | 0x40ull, 0x0000000001010000ull },
        { 0x04080001ull | 0x100ull, 0x0000000000010001ull },
        { 0x04080000ull, 0x0000000000010001ull },   /* D16 with a colour target: no capture */
    };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    uint32_t i;

    for (i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls); put64(c, USER(0) + 0x7d8, ok[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls);          /* the ZLS word alone, with the base block's pass flags */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, bad[i].zls); put64(c, USER(0) + 0x7d8, bad[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
    memcpy(c, buf, sz); put64(c, USER(0) + 0x7d8, 0x0000000100010001ull);   /* the flags alone with the base block's ZLS */
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

/* ZVAL (R10 review 2026-11-29): the four (ZLS 0x3c8, pass flags 0x7d8) pairs of the g8 depth-Load / small-plane captures, allowed only together; mispairs and neighbouring bits stay refused */
TEST(zval_trip_zls_pass_flag_pairs_are_allowed_only_together)
{
    static const struct { uint64_t zls, pf; } ok[] = {
        { 0x000c8155ull, 0x0000000001010001ull },   /* g8_d32s8_dload_sclear_draw */
        { 0x00088155ull, 0x0000000101010000ull },   /* g8_d32s8_dload_sload_draw */
        { 0x00088045ull, 0x0000000001010000ull },   /* g8_d32_only_dload */
        { 0x00080001ull, 0x0000000000010001ull },   /* g8_d32_small_only / _small_2x1, g8_fdepth_d32_small */
    };
    static const struct { uint64_t zls, pf; } bad[] = {
        { 0x000c8155ull, 0x0000000001010000ull },
        { 0x000c8155ull, 0x0000000101010000ull },
        { 0x000c8155ull, 0x0000000000010001ull },
        { 0x00088155ull, 0x0000000001010000ull },
        { 0x00088155ull, 0x0000000001010001ull },
        { 0x00088155ull, 0x0000000100010001ull },
        { 0x00088045ull, 0x0000000001010001ull },
        { 0x00088045ull, 0x0000000000010001ull },
        { 0x00088045ull, 0x0000000101010000ull },
        { 0x00080001ull, 0x0000000001010000ull },
        { 0x00080001ull, 0x0000000100010001ull },
        { 0x00080001ull, 0x0000000001010001ull },
        { 0x00088045ull | 0x100ull,  0x0000000001010000ull },   /* a bit beside the captured word */
        { 0x00080001ull | 0x4000ull, 0x0000000000010001ull },
    };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    uint32_t i;

    for (i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls); put64(c, USER(0) + 0x7d8, ok[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls);          /* the ZLS word alone, with the base block's pass flags */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
        if ((ok[i].zls | 0x4000ull) != 0x0008c155ull) {   /* 0x8c155 + 0x101010000 is the g13 _keep pair (KREJ3 test below) */
            memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls | 0x4000ull); put64(c, USER(0) + 0x7d8, ok[i].pf);   /* + S Load: the CAPTURE-G-GEN 10 relaxation does not reach the pair table */
            CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
        }
    }
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, bad[i].zls); put64(c, USER(0) + 0x7d8, bad[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
}

/* KREJ3 (R10, g13 trip): the (ZLS, pass flags) pairs of g13_d32s8_dload_stest_inc (0xcc155) and _keep (0x8c155), both with 0x101010000; mispairs and neighbouring bits stay refused */
TEST(krej3_stencil_test_dload_pairs_allowed_only_together)
{
    static const struct { uint64_t zls, pf; } ok[] = {
        { 0x000cc155ull, 0x0000000101010000ull },   /* g13_d32s8_dload_stest_inc */
        { 0x0008c155ull, 0x0000000101010000ull },   /* g13_d32s8_dload_stest_keep */
    };
    static const struct { uint64_t zls, pf; } bad[] = {
        { 0x000cc155ull, 0x0000000001010000ull },
        { 0x000cc155ull, 0x0000000001010001ull },
        { 0x000cc155ull, 0x0000000100010001ull },
        { 0x000cc155ull, 0x0000000101010001ull },
        { 0x0008c155ull, 0x0000000001010001ull },
        { 0x0008c155ull, 0x0000000101010001ull },
        { 0x000cc155ull | 0x1000000ull, 0x0000000101010000ull },   /* a bit beside the captured word */
        { 0x0004c155ull, 0x0000000101010000ull },
        { 0x000ec155ull, 0x0000000101010000ull },
    };
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    uint32_t i;

    for (i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls); put64(c, USER(0) + 0x7d8, ok[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, ok[i].zls);          /* the ZLS word alone */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x3c8, bad[i].zls); put64(c, USER(0) + 0x7d8, bad[i].pf);
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
}

/* CAPTURE-G-GEN 10: the D16 device flag (+0x490 bit 18) with both values of the primitive-count bit; the word without a captured base stays refused */
TEST(v2_d16_device_flag_with_either_primitive_count_bit)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);

    memcpy(c, buf, sz); put64(c, USER(0) + 0x490, 0x14c001ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x490, 0x14c000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x490, 0x148000ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
}

/* DWMHANG.md Q4: the per-pass log record of a built blob (agx_pass_record_fmt, agxumd_cmd.c) */
TEST(pass_record_names_target_and_ranges_of_a_built_pass)
{
    uint8_t buf[S1 * 2];
    char rec[320];
    size_t sz = build_n(buf, sizeof buf, 2), n;

    n = agx_pass_record_fmt(rec, sizeof rec, buf, sz, 1);
    CHECK(n == strlen(rec));
    CHECK(strcmp(rec, "target 0x400000000+0x40000 256x256 pitch 1024 fmt 1 layout 0 load 1 stream 0x300000000+0x1000 state 0x300010000+0x800 shaders 0x10000010000+0x2000 barrier 65535") == 0);
    CHECK_EQ(agx_pass_record_fmt(rec, sizeof rec, buf, sz, 2), 0);   /* no third pass */
    CHECK(rec[0] == 0);
    CHECK_EQ(agx_pass_record_fmt(rec, sizeof rec, buf, 16, 0), 0);   /* shorter than a header */
    CHECK_EQ(agx_pass_record_fmt(rec, 8, buf, sz, 0), 7);            /* truncated, terminated */
    CHECK(strlen(rec) == 7);
}

/* LAYERED4 (R10): user +0x898 = 8 (g8_layer_vs_rgba32f, g9_layer_vs_level1; 1 and 4 are in the generated table) only with the captured +0x890 = 0x2000000020; every other count is refused; the KMD gate
 * takes 1, or 4 / 8 equal to the user word */
TEST(layered4_layer_count_word_8_is_allowed_only_as_captured)
{
    uint8_t buf[S1], c[S1];
    agx_submit_limits l = limits();
    size_t sz = build_n(buf, sizeof buf, 1);
    static const uint64_t bad[] = { 2, 3, 5, 6, 7, 9, 16, 0x100000008ull, 0 };

    memcpy(c, buf, sz); put64(c, USER(0) + 0x890, 0x2000000020ull); put64(c, USER(0) + 0x898, 8ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);
    memcpy(c, buf, sz); put64(c, USER(0) + 0x890, 0x2000000020ull); put64(c, USER(0) + 0x898, 4ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);                      /* g8_layer_vs_rgba8 */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x890, 0x2000000020ull); put64(c, USER(0) + 0x898, 1ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_OK);                      /* g8_layer_slice */
    memcpy(c, buf, sz); put64(c, USER(0) + 0x890, 0x1000000010ull); put64(c, USER(0) + 0x898, 8ull);
    CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);            /* another tile word: not the captured context */
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(c, buf, sz); put64(c, USER(0) + 0x890, 0x2000000020ull); put64(c, USER(0) + 0x898, bad[i]);
        if (bad[i] == 0) { agx_submit_validate(c, sz, &l); continue; }            /* 0 is not a layer count of any set (listed or not: the generic table decides) */
        CHECK_EQ(agx_submit_validate(c, sz, &l), AGX_SUBMIT_E_USER_VALUE);
    }
    CHECK(agx_submit_layers_ok(1, 1) && agx_submit_layers_ok(1, 8) && agx_submit_layers_ok(4, 4) && agx_submit_layers_ok(8, 8));
    CHECK(!agx_submit_layers_ok(4, 8) && !agx_submit_layers_ok(8, 4) && !agx_submit_layers_ok(8, 1));
    for (uint32_t n = 0; n < 40; n++)
        if (n != 1 && n != 4 && n != 8)
            CHECK(!agx_submit_layers_ok(n, n));
}
