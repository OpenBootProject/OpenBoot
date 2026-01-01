// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_fbc_view (expected-image file, pixel verdict, ASCII classes, hex) and agx_fbc_rt (uncompressed-target descriptors, pre-fill). */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_fbc.h"
#include "agx_fbc_view.h"
#include "agx_fbc_rt.h"

static void w64(uint8_t *b, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
}
static uint64_t r64(const uint8_t *b)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)b[i] << (8 * i);
    return v;
}

TEST(fbv_rgba_file_roundtrip_and_refusals)
{
    uint8_t px[4 * 3 * 2], f[AGX_RGBA_HDR + sizeof px + 8];
    struct agx_rgba r;
    size_t n = 0;

    for (unsigned i = 0; i < sizeof px; i++)
        px[i] = (uint8_t)(i * 7 + 1);
    CHECK_EQ(agx_rgba_make(3, 2, px, f, sizeof f, &n), AGX_OK);
    CHECK_EQ(n, AGX_RGBA_HDR + sizeof px);
    CHECK_EQ(agx_rgba_open(&r, f, n), AGX_OK);
    CHECK_EQ(r.w, 3);
    CHECK_EQ(r.h, 2);
    CHECK_MEM(r.px, px, sizeof px);
    CHECK_EQ(agx_rgba_open(&r, f, n - 1), AGX_EINVAL);   /* length */
    CHECK_EQ(agx_rgba_open(&r, f, n + 1), AGX_EINVAL);
    f[AGX_RGBA_HDR + 3] ^= 1;
    CHECK_EQ(agx_rgba_open(&r, f, n), AGX_EINVAL);       /* crc */
    f[AGX_RGBA_HDR + 3] ^= 1;
    f[0] = 'X';
    CHECK_EQ(agx_rgba_open(&r, f, n), AGX_EINVAL);       /* magic */
    f[0] = 'A';
    f[8] = 2;
    CHECK_EQ(agx_rgba_open(&r, f, n), AGX_EINVAL);       /* version */
    f[8] = 1;
    CHECK_EQ(agx_rgba_open(&r, f, AGX_RGBA_HDR - 1), AGX_EINVAL);
    CHECK_EQ(agx_rgba_make(3, 2, px, f, n - 1, NULL), AGX_EINVAL);
    CHECK_EQ(agx_rgba_make(0, 2, px, f, sizeof f, NULL), AGX_EINVAL);
    CHECK_EQ(agx_fbv_crc32(0, "123456789", 9), 0xcbf43926u);
}

TEST(fbv_compare_counts_and_first_difference)
{
    uint8_t a[8 * 4 * 4], b[sizeof a], f[AGX_RGBA_HDR + sizeof a];
    struct agx_rgba e;
    struct agx_fbv_res r;

    memset(a, 0x40, sizeof a);
    memcpy(b, a, sizeof a);
    CHECK_EQ(agx_rgba_make(8, 4, b, f, sizeof f, NULL), AGX_OK);
    CHECK_EQ(agx_rgba_open(&e, f, sizeof f), AGX_OK);
    agx_fbv_compare(a, 8, 4, &e, &r);
    CHECK_EQ(r.equal, 32), CHECK_EQ(r.differ, 0);
    a[(2 * 8 + 5) * 4] = 1; /* pixel (5,2) */
    a[(3 * 8 + 1) * 4 + 3] = 9; /* pixel (1,3) */
    agx_fbv_compare(a, 8, 4, &e, &r);
    CHECK_EQ(r.equal, 30), CHECK_EQ(r.differ, 2);
    CHECK_EQ(r.first_x, 5), CHECK_EQ(r.first_y, 2);
    CHECK_EQ(r.first_got, 0x40404001u), CHECK_EQ(r.first_exp, 0x40404040u);
    CHECK_EQ(r.minx, 1), CHECK_EQ(r.maxx, 5), CHECK_EQ(r.miny, 2), CHECK_EQ(r.maxy, 3);
    agx_fbv_compare(a, 4, 4, &e, &r);
    CHECK_EQ(r.size_mismatch, 1), CHECK_EQ(r.differ, 32);
}

TEST(fbv_classes_rows_and_hex)
{
    uint8_t img[4 * 2 * 4];
    struct agx_fbv_cls cls[AGX_FBV_MAXCLS];
    uint32_t oth = 99;
    char row[8], hx[8];
    unsigned n;
    static const uint32_t col[8] = {0x11, 0x22, 0x22, 0x33, 0x11, 0x22, 0x44, 0x22};

    for (unsigned i = 0; i < 8; i++)
        for (unsigned b = 0; b < 4; b++)
            img[i * 4 + b] = (uint8_t)(col[i] >> (8 * b));
    n = agx_fbv_classes(img, 4, 2, 0, 0, 4, 2, cls, &oth);
    CHECK_EQ(n, 4), CHECK_EQ(oth, 0);
    CHECK_EQ(cls[0].rgba, 0x22), CHECK_EQ(cls[0].count, 4), CHECK_EQ(cls[0].ch, '.');
    CHECK_EQ(cls[1].rgba, 0x11), CHECK_EQ(cls[1].count, 2), CHECK_EQ(cls[1].ch, 'a');
    CHECK_EQ(cls[2].rgba, 0x33), CHECK_EQ(cls[2].ch, 'b'), CHECK_EQ(cls[3].rgba, 0x44), CHECK_EQ(cls[3].ch, 'c');
    agx_fbv_row(img, 4, 0, 0, 4, cls, n, row);
    CHECK_MEM(row, "a..b", 4);
    agx_fbv_row(img, 4, 1, 1, 3, cls, n, row);
    CHECK_MEM(row, ".c.", 3);
    n = agx_fbv_classes(img, 4, 2, 2, 1, 2, 1, cls, &oth); /* window: pixels (2,1) (3,1) */
    CHECK_EQ(n, 2);
    agx_fbv_hex((const uint8_t *)"\x00\xab\xff", 3, hx);
    CHECK_MEM(hx, "00abff", 6);
    {   /* more colours than classes: the rest counts as other */
        uint8_t big[(AGX_FBV_MAXCLS + 5) * 4];

        for (unsigned i = 0; i < AGX_FBV_MAXCLS + 5; i++)
            big[i * 4] = (uint8_t)i, big[i * 4 + 1] = (uint8_t)(i >> 8), big[i * 4 + 2] = 7, big[i * 4 + 3] = 0;
        n = agx_fbv_classes(big, AGX_FBV_MAXCLS + 5, 1, 0, 0, AGX_FBV_MAXCLS + 5, 1, cls, &oth);
        CHECK_EQ(n, AGX_FBV_MAXCLS), CHECK_EQ(oth, 5);
    }
}

TEST(fbrt_descriptor_scan_patches_the_three_marks_of_every_descriptor_naming_the_target)
{
    uint8_t seg[0x400] = {0};
    struct agx_fbc_rt_stat st;
    const uint64_t rt = 0x10000080000ull;

    /* the words of the capture (fb-compress-report.md section 6): texture state at +0x20 / +0x320, PBE store state at +0x220; one record naming another target at +0x120 */
    w64(seg + 0x20, 0x2001f803f6880a22ull), w64(seg + 0x28, 0x8000001000008000ull), w64(seg + 0x30, 0x1000008400ull);
    w64(seg + 0x220, 0x20001f803fe40a22ull), w64(seg + 0x228, 0x8000001000008000ull), w64(seg + 0x230, 0x1000008400ull);
    w64(seg + 0x120, 0x2001f803f6880a22ull), w64(seg + 0x128, 0x8000002000008000ull), w64(seg + 0x130, 0x2000008400ull);
    w64(seg + 0x320, 0x2001f803f6880a22ull), w64(seg + 0x328, 0x8000001000008000ull), w64(seg + 0x330, 0x1000008400ull);
    CHECK_EQ(agx_fbc_rt_desc_scan(seg, sizeof seg, rt, 0x8000, 0, &st), AGX_OK); /* count only */
    CHECK_EQ(st.seen, 3), CHECK_EQ(st.patched, 0), CHECK_EQ(st.n_tex, 2), CHECK_EQ(st.n_store, 1);
    CHECK_EQ(st.off[0], 0x20), CHECK_EQ(st.off[1], 0x220), CHECK_EQ(st.off[2], 0x320);
    CHECK_EQ(r64(seg + 0x20), 0x2001f803f6880a22ull);
    CHECK_EQ(agx_fbc_rt_desc_scan(seg, sizeof seg, rt, 0x8000, AGX_FBC_UNC_DESC, &st), AGX_OK);
    CHECK_EQ(st.patched, 3);
    CHECK_EQ(r64(seg + 0x20), 0x0001f803f6880a22ull);   /* bit 61 clear, the rest kept */
    CHECK_EQ(r64(seg + 0x28), 0x0000001000008000ull);   /* bit 63 clear */
    CHECK_EQ(r64(seg + 0x30), 0);                        /* tag-plane word zero */
    CHECK_EQ(r64(seg + 0x220), 0x00001f803fe40a22ull);
    CHECK_EQ(r64(seg + 0x120), 0x2001f803f6880a22ull);  /* another target: untouched */
    CHECK_EQ(r64(seg + 0x130), 0x2000008400ull);
    CHECK_EQ(agx_fbc_rt_desc_scan(seg, sizeof seg, rt, 0x8000, AGX_FBC_UNC_DESC, &st), AGX_OK);
    CHECK_EQ(st.seen, 0);                                /* idempotent: nothing left that is marked */
    w64(seg + 0x20, 0x2001f803f6880a22ull), w64(seg + 0x28, 0x8000001000008000ull), w64(seg + 0x30, 0x1000008400ull);
    CHECK_EQ(agx_fbc_rt_desc_scan(seg, sizeof seg, rt, 0x8000, AGX_FBC_UNC_DESC | AGX_FBC_UNC_KEEPTAG, &st), AGX_OK);
    CHECK_EQ(st.patched, 1);
    CHECK_EQ(r64(seg + 0x30), 0x1000008400ull);          /* marks only: the tag word stays */
    CHECK_EQ(agx_fbc_rt_desc_scan(seg, 0x3ff, rt, 0x8000, 0, &st), AGX_EINVAL);
    CHECK_EQ(agx_fbc_rt_desc_scan(NULL, 8, rt, 0x8000, 0, &st), AGX_EINVAL);
}

TEST(fbrt_fill_modes_decode_back)
{
    static uint8_t rt[0x8000], out[64 * 64 * 4];
    struct agx_fbc_surf s;
    struct agx_fbc_stats st;
    const uint8_t px[4] = {0x11, 0x22, 0x33, 0x44};
    uint32_t to = 0;

    memset(rt, 0xee, sizeof rt);
    CHECK_EQ(agx_fbc_layout(&s, 64, 64, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(agx_fbc_rt_fill(rt, sizeof rt, 64, 64, AGX_FBC_RGBA8, px, AGX_FBC_FILL_SOLID, &to), AGX_OK);
    CHECK_EQ(to, 0x4000);
    CHECK_EQ(rt[0x4000], 0x03), CHECK_EQ(rt[0x407f], 0x03), CHECK_EQ(rt[0x4080], 0xee); /* the tail is not touched */
    CHECK_EQ(agx_fbc_decode(&s, rt, 0x4000, rt + 0x4000, 128, out, sizeof out, &st), AGX_OK);
    CHECK_EQ(st.solid, 128);
    CHECK_EQ(out[4095 * 4], 0x11), CHECK_EQ(out[4095 * 4 + 3], 0x44);
    CHECK_EQ(agx_fbc_rt_fill(rt, sizeof rt, 64, 64, AGX_FBC_RGBA8, px, AGX_FBC_FILL_RAW, &to), AGX_OK);
    CHECK_EQ(rt[0x4000], 0x7f);
    CHECK_EQ(agx_fbc_decode(&s, rt, 0x4000, rt + 0x4000, 128, out, sizeof out, &st), AGX_OK);
    CHECK_EQ(st.raw, 128);
    CHECK_EQ(out[0], 0x11);
    CHECK_EQ(agx_fbc_rt_fill(rt, sizeof rt, 64, 64, AGX_FBC_RGBA8, px, AGX_FBC_FILL_PLAIN, &to), AGX_OK);
    CHECK_EQ(rt[0x4000], 0), CHECK_EQ(rt[0x407f], 0), CHECK_EQ(rt[0x4080], 0xee);
    CHECK_EQ(rt[4], 0x11), CHECK_EQ(rt[8 + 3], 0x44);
    CHECK_EQ(agx_fbc_rt_fill(rt, 0x4000, 64, 64, AGX_FBC_RGBA8, px, AGX_FBC_FILL_SOLID, &to), AGX_EINVAL); /* no room for the tag plane */
    CHECK_EQ(agx_fbc_rt_fill(rt, 0x4000, 64, 64, AGX_FBC_RGBA8, px, AGX_FBC_FILL_PLAIN, &to), AGX_EINVAL);
    CHECK_EQ(agx_fbc_rt_fill(rt, sizeof rt, 64, 64, AGX_FBC_RGBA8, px, 9, &to), AGX_EINVAL);
}

TEST(fbrt_replay_prep_scans_every_segment_but_the_target_and_fills)
{
    static uint8_t stage[0x4000 + 0x4000 + 0x8000];
    const uint32_t off[3] = {0, 0x4000, 0x8000}, size[3] = {0x4000, 0x4000, 0x8000};
    struct agx_fbc_rt_stat st;
    const uint64_t rt = 0x10000080000ull;

    memset(stage, 0, sizeof stage);
    w64(stage + 0x20, 0x2001f803f6880a22ull), w64(stage + 0x28, 0x8000001000008000ull), w64(stage + 0x30, 0x1000008400ull);
    w64(stage + 0x4000 + 0x220, 0x20001f803fe40a22ull), w64(stage + 0x4000 + 0x228, 0x8000001000008000ull), w64(stage + 0x4000 + 0x230, 0x1000008400ull);
    /* a lookalike inside the target segment itself must be left alone */
    w64(stage + 0x8000 + 0x100, 0x2001f803f6880a22ull), w64(stage + 0x8000 + 0x108, 0x8000001000008000ull);
    CHECK_EQ(agx_fbc_rt_replay_prep(stage, off, size, 3, 0x8000, 0x8000, rt, 64, 64, AGX_FBC_UNC_DESC | AGX_FBC_UNC_PLAIN, 0x44332211u, &st), AGX_OK);
    CHECK_EQ(st.seen, 2), CHECK_EQ(st.patched, 2), CHECK_EQ(st.n_tex, 1), CHECK_EQ(st.n_store, 1);
    CHECK_EQ(r64(stage + 0x28), 0x0000001000008000ull);
    CHECK_EQ(r64(stage + 0x4000 + 0x230), 0);
    CHECK_EQ(stage[0x8000], 0x11), CHECK_EQ(stage[0x8003], 0x44), CHECK_EQ(stage[0x8000 + 0x4000], 0);
    CHECK_EQ(agx_fbc_rt_replay_prep(stage, off, size, 3, 0x8000, 0, rt, 64, 64, 1, 0, &st), AGX_EINVAL);
}
