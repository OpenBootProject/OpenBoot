// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Milestone M2, kernel side (core/agx_m2.c, the alias + extent list of core/agx_ptxlat.c): the fixed-VA policy, the private data checks, the extent list, the replay of extents, the submission queue with
 * its watchdog. The glue (wddm/agx_wddm.c) cannot be compiled on the host: its use of these is pinned as source text in test_glue.c ("M2" tests) and compiled against the WDK by check_wdk_syntax.sh. */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_ptxlat.h"
#include "agx_chan.h"

/* ---- 1. fixed VAs ---- */
TEST(reservations_are_leaf_multiples_disjoint_and_the_driver_ones_match_the_range6_windows) {
    struct agx_m2_resv rv[AGX_M2_MAX_RESV];
    unsigned n = agx_m2_reservations(rv), user = 0;

    CHECK_EQ(n, AGX_M2_MAX_RESV);
    for (unsigned i = 0; i < n; i++) {
        CHECK_EQ(rv[i].base % AGX_M2_LEAF_COVER, 0);
        CHECK_EQ(rv[i].size % AGX_M2_LEAF_COVER, 0);
        CHECK(rv[i].base != 0 && rv[i].base + rv[i].size <= (1ull << 42)); /* never root entry 0, never bank 1 */
        for (unsigned j = i + 1; j < n; j++)
            CHECK(rv[i].base + rv[i].size <= rv[j].base || rv[j].base + rv[j].size <= rv[i].base);
        if (rv[i].user_map)
            user++;
        else /* the driver windows are exactly the ones agx_gpuva_range_ok refuses */
            CHECK(!agx_gpuva_range_ok(rv[i].base, 0x1000, NULL) && !agx_gpuva_range_ok(rv[i].base + rv[i].size - 0x1000, 0x1000, NULL));
    }
    CHECK_EQ(user, 2);
    /* the layout's fixed regions are inside a user-mappable reservation, the alias window included */
    CHECK(rv[0].base == AGX_M2_LOW_ALIAS_BASE && AGX_M2_LOW_ALIAS_BASE + AGX_M2_LOW_LIMIT <= rv[0].base + rv[0].size);
    CHECK(rv[1].base == (1ull << 40) && 0x100002b0000ull < rv[1].base + rv[1].size); /* RT 0x10000080000 .. pools up to 0x100002b0000 (M2-PREP section 3) */
    CHECK_EQ(AGX_KSM_GPU_R6_BASE, 0x7200000000ull); /* agx_m2.c repeats the constant */
    CHECK_EQ(rv[5].base, AGX_KSM_VAWIN_BASE); /* SECFIX1 F7: the KSM user window is reserved, driver only; agx_m2.c repeats the constants */
    CHECK_EQ(rv[5].size, AGX_KSM_VAWIN_BYTES);
    CHECK(!rv[5].user_map);
}

TEST(alias_window_translation) {
    CHECK(agx_m2_in_alias(AGX_M2_LOW_ALIAS_BASE, 0x10000));
    CHECK(agx_m2_in_alias(AGX_M2_LOW_ALIAS_BASE + 0x18000, 0x8000));
    CHECK(!agx_m2_in_alias(AGX_M2_LOW_ALIAS_BASE - 0x10000, 0x10000));
    CHECK(!agx_m2_in_alias(AGX_M2_LOW_ALIAS_BASE + AGX_M2_LOW_LIMIT - 0x10000, 0x20000)); /* sticks out */
    CHECK(!agx_m2_in_alias(0x18000, 0x1000));
    CHECK_EQ(agx_m2_alias_to_low(AGX_M2_LOW_ALIAS_BASE + 0x18000), 0x18000);
    CHECK(agx_m2_va_ok(0, 0x10000) && agx_m2_va_ok(1ull << 40, 0x580000) && !agx_m2_va_ok(AGX_KSM_GPU_R6_BASE + 0x1000, 0x1000) && !agx_m2_va_ok(1ull << 42, 0x1000) && !agx_m2_va_ok(0, 0));
}

/* ---- 2. private data ---- */
static agx_alloc_priv good_target(void)
{
    agx_alloc_priv p;

    memset(&p, 0, sizeof p);
    p.size_bytes = 0x10000;
    p.magic = AGX_ALLOC_MAGIC;
    p.version = AGX_PRIV_VERSION;
    p.kind = AGX_ALLOC_KIND_TARGET;
    p.flags = AGX_ALLOC_FLAG_CPU_VISIBLE | AGX_ALLOC_FLAG_FIXED_VA;
    p.layout = AGX_LAYOUT_COMPRESSED;
    p.width = 64;
    p.height = 64;
    p.format = AGX_FMT_RGBA8_UNORM;
    p.fixed_va = 0x10000080000ull;
    return p;
}

static agx_alloc_priv good_buffer(void)
{
    agx_alloc_priv p;

    memset(&p, 0, sizeof p);
    p.size_bytes = 0x4000;
    p.magic = AGX_ALLOC_MAGIC;
    p.version = AGX_PRIV_VERSION;
    p.kind = AGX_ALLOC_KIND_BUFFER;
    p.flags = AGX_ALLOC_FLAG_CPU_VISIBLE | AGX_ALLOC_FLAG_READBACK;
    return p;
}

static enum agx_m2_priv_why chk(const agx_alloc_priv *p, size_t len)
{
    enum agx_m2_priv_why w = AGX_M2P_OK;
    agx_status st = agx_m2_alloc_priv_check(p, len, NULL, &w);

    CHECK_EQ(st == AGX_OK, w == AGX_M2P_OK);
    return w;
}

TEST(alloc_priv_accepts_what_the_umd_sends) {
    agx_alloc_priv t = good_target(), b = good_buffer(), v0 = good_buffer();
    struct agx_m2_alloc d;

    CHECK_EQ(chk(&t, sizeof t), AGX_M2P_OK);
    CHECK_EQ(chk(&b, sizeof b), AGX_M2P_OK);
    v0.flags |= AGX_ALLOC_FLAG_FIXED_VA; /* the VA 0 window: fixed_va 0 with the flag */
    v0.size_bytes = 0x10000;
    CHECK_EQ(chk(&v0, sizeof v0), AGX_M2P_OK);
    CHECK_EQ(agx_m2_alloc_priv_check(&t, sizeof t, &d, NULL), AGX_OK);
    CHECK(d.size_bytes == 0x10000 && d.kind == AGX_ALLOC_KIND_TARGET && d.width == 64 && d.fixed_va == 0x10000080000ull && d.layout == AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(sizeof t, 56); /* the layout rule: size first, 56 bytes */
}

/* agx-rtsize: the six 8-bit target formats, any size 1..AGX_SUBMIT_MAX_DIM, a target of 1000 x 600 / 1920 x 1080 / 3840 x 2160; an id outside the six and a size outside the range are refused */
TEST(alloc_priv_accepts_the_six_formats_at_any_size_and_refuses_the_rest) {
    static const uint32_t fm[] = { AGX_FMT_RGBA8_UNORM, AGX_FMT_BGRA8_UNORM, AGX_FMT_RGBA8_SRGB, AGX_FMT_RGBA8_SNORM, AGX_FMT_R8_UNORM, AGX_FMT_RG8_UNORM };
    static const uint32_t sz[][2] = { { 1, 1 }, { 17, 33 }, { 256, 256 }, { 1000, 600 }, { 1920, 1080 }, { 3840, 2160 }, { 16384, 16384 } };
    agx_alloc_priv p;
    struct agx_m2_alloc out;
    enum agx_m2_priv_why why;

    for (unsigned f = 0; f < 6; f++)
        for (unsigned i = 0; i < 7; i++) {
            p = good_target();
            p.format = fm[f];
            p.width = sz[i][0];
            p.height = sz[i][1];
            p.size_bytes = 0x40000000ull + 0x1000000ull;        /* any 64 KB multiple below 2^36 */
            p.flags = AGX_ALLOC_FLAG_CPU_VISIBLE; p.fixed_va = 0; /* no fixed VA here */
            CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_OK);
            CHECK_EQ(out.format, fm[f]);
            CHECK_EQ(out.width, sz[i][0]);
        }
    p = good_target(); p.format = 8;                               /* 7 is the depth plane since agx-depth: 8 is the first id that is none */
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_EINVAL);
    CHECK_EQ(why, AGX_M2P_TEXTURE);
    p = good_target(); p.format = AGX_FMT_D32_FLOAT;               /* the depth plane (agx-depth): accepted compressed, refused linear */
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_OK);
    CHECK_EQ(out.format, AGX_FMT_D32_FLOAT);
    p.layout = AGX_LAYOUT_LINEAR; p.pitch_bytes = p.width * 4;
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_EINVAL);
    CHECK_EQ(why, AGX_M2P_LAYOUT);
    p = good_target(); p.width = 16385;
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_EINVAL);
    CHECK_EQ(why, AGX_M2P_TEXTURE);
    p = good_target(); p.height = 0;
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_EINVAL);
    /* the target of the proven 256 x 256 layout is at the layout VA with its own allocation size (0x44000 rounded to the 64 KB pages VidMm maps) */
    p = good_target(); p.width = p.height = 256; p.size_bytes = 0x50000;
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_OK);
}

TEST(alloc_priv_refuses_every_malformed_form_with_its_own_reason) {
    agx_alloc_priv p;

    CHECK_EQ(agx_m2_alloc_priv_check(NULL, 56, NULL, NULL), AGX_EINVAL);
    p = good_target(); CHECK_EQ(chk(&p, 55), AGX_M2P_SIZE);
    p = good_target(); CHECK_EQ(chk(&p, 64), AGX_M2P_SIZE);
    p = good_target(); p.magic ^= 1; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_MAGIC);
    p = good_target(); p.version = 2; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_VERSION);
    p = good_target(); p.kind = 0; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_KIND);
    p = good_target(); p.kind = 3; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_KIND);
    p = good_target(); p.flags |= 0x100; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FLAGS);
    p = good_target(); p.flags &= ~AGX_ALLOC_FLAG_FIXED_VA; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FLAGS); /* fixed_va without the flag */
    p = good_target(); p.prefill = 1; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_MBZ); /* a pre-fill without AGX_ALLOC_FLAG_PREFILL */
    p = good_target(); p.layout = 2; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_LAYOUT);
    p = good_buffer(); p.layout = AGX_LAYOUT_COMPRESSED; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_LAYOUT);
    p = good_target(); p.size_bytes = 0; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_EXTENT);
    p = good_target(); p.size_bytes = (1ull << 36) + 1; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_EXTENT);
    p = good_target(); p.size_bytes = 0x14000; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_EXTENT); /* a fixed-VA allocation is whole 64 KB pages */
    p = good_target(); p.width = 0; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE);
    p = good_target(); p.height = AGX_SUBMIT_MAX_DIM + 1; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE);
    p = good_target(); p.format = 8; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE);
    p = good_target(); p.pitch_bytes = 256; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE); /* compressed: pitch 0 */
    p = good_target(); p.layout = AGX_LAYOUT_LINEAR; p.pitch_bytes = 100; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE); /* the pitch cannot hold a row */
    p = good_buffer(); p.width = 4; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_TEXTURE);
    p = good_target(); p.fixed_va = 0x10000080400ull; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FIXED_VA);
    p = good_target(); p.fixed_va = AGX_KSM_GPU_R6_BASE; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FIXED_VA); /* a driver window */
    p = good_target(); p.fixed_va = (1ull << 42) - 0x10000; p.size_bytes = 0x20000; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FIXED_VA); /* reaches bank 1 */
}

/* swap2: the shared swapchain back buffer is retried GPU-only (no CpuVisible) with the tag-plane pre-fill the KMD writes at first residency */
TEST(gpu_only_target_with_prefill_is_accepted_and_handed_out) {
    agx_alloc_priv p = good_target();
    struct agx_m2_alloc out;
    enum agx_m2_priv_why why;

    /* 64 x 64 rgba8: data 0x4000, tag plane 0x80 */
    p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA;
    p.prefill = AGX_PREFILL_PACK(0x4000, 0x80, 0x7f);
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_OK);
    CHECK_EQ(out.prefill, p.prefill);
    CHECK_EQ(AGX_PREFILL_DATA_BYTES(out.prefill), 0x4000);
    CHECK_EQ(AGX_PREFILL_TAG_BYTES(out.prefill), 0x80);
    CHECK_EQ(AGX_PREFILL_TAG(out.prefill), 0x7f);
    p.flags = AGX_ALLOC_FLAG_GPU_ONLY; p.fixed_va = 0; p.prefill = 0;   /* GPU-only without a pre-fill (a linear or any-VA target) */
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &out, &why), AGX_OK);
    CHECK_EQ(out.prefill, 0);
}

/* D3D11-PATH D.9: the CreateAllocation answer of a shared target's GPU-only retry no longer depends on SharedGpuOnly (079d: with 0 every shared texture failed, dxgmms2 rule 0x33bb) */
TEST(gpu_only_request_is_answered_cpu_invisible_whatever_the_knob) {
    agx_alloc_priv p = good_target();
    struct agx_m2_alloc d;
    struct agx_m2_alloc_ans ans;
    enum agx_m2_priv_why why;

    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &d, &why), AGX_OK);   /* an ordinary CPU-visible target */
    agx_m2_alloc_answer(&d, &ans);
    CHECK(ans.cpu_visible && !ans.gpu_only && !ans.explicit_residency && !ans.prefill_pending);
    p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA;
    p.prefill = AGX_PREFILL_PACK(0x4000, 0x80, 0x7f);
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &d, &why), AGX_OK);
    agx_m2_alloc_answer(&d, &ans);
    CHECK(!ans.cpu_visible && ans.gpu_only && ans.explicit_residency && ans.prefill_pending);
    p.flags = AGX_ALLOC_FLAG_GPU_ONLY; p.fixed_va = 0; p.prefill = 0;   /* any VA, no pre-fill */
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &d, &why), AGX_OK);
    agx_m2_alloc_answer(&d, &ans);
    CHECK(!ans.cpu_visible && ans.gpu_only && !ans.explicit_residency && !ans.prefill_pending);
    p = good_target(); p.flags = AGX_ALLOC_FLAG_PRIMARY | AGX_ALLOC_FLAG_GPU_ONLY; p.fixed_va = 0;  /* a primary after the retry */
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &d, &why), AGX_OK);
    agx_m2_alloc_answer(&d, &ans);
    CHECK(!ans.cpu_visible && ans.gpu_only);
}

TEST(gpu_only_and_prefill_misuse_is_refused) {
    agx_alloc_priv p;

    p = good_target(); p.flags |= AGX_ALLOC_FLAG_GPU_ONLY; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                   /* with CPU_VISIBLE */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA; p.prefill = AGX_PREFILL_PACK(0x4000, 0x80, 0x7f);
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                                                                              /* PREFILL without GPU_ONLY */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA; p.prefill = AGX_PREFILL_PACK(0xF000, 0x2000, 0x7f);
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                                                                              /* does not fit the 64 KB */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA; p.prefill = AGX_PREFILL_PACK(0x4000, 0, 0x7f);
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                                                                              /* no tag plane */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA; p.prefill = AGX_PREFILL_PACK(0x4000, 0x80, 0x7f) | (1ull << 56);
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                                                                              /* reserved top byte */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL | AGX_ALLOC_FLAG_FIXED_VA; p.layout = AGX_LAYOUT_LINEAR; p.pitch_bytes = 256;
    p.prefill = AGX_PREFILL_PACK(0x4000, 0x80, 0x7f); CHECK_EQ(chk(&p, sizeof p), AGX_M2P_PREFILL);                                          /* a linear target has no tag plane */
}

TEST(prefill_image_is_zero_data_tag_plane_then_zero_for_any_window) {
    const uint64_t pf = AGX_PREFILL_PACK(0x100, 0x80, 0x3f);
    uint8_t whole[0x200], part[0x40];

    memset(whole, 0xaa, sizeof whole);
    agx_m2_prefill_apply(pf, 0, whole, sizeof whole);
    for (unsigned i = 0; i < sizeof whole; i++)
        CHECK_EQ(whole[i], (i >= 0x100 && i < 0x180) ? 0x3f : 0);
    /* a window that starts in the data plane and ends inside the tag plane, as one 4 KB page of a larger allocation would */
    memset(part, 0xaa, sizeof part);
    agx_m2_prefill_apply(pf, 0xe0, part, sizeof part);
    for (unsigned i = 0; i < sizeof part; i++)
        CHECK_EQ(part[i], whole[0xe0 + i]);
    memset(part, 0xaa, sizeof part);
    agx_m2_prefill_apply(pf, 0x170, part, sizeof part); /* tag plane end -> zero tail */
    for (unsigned i = 0; i < sizeof part; i++)
        CHECK_EQ(part[i], whole[0x170 + i]);
    agx_m2_prefill_apply(pf, 0, NULL, 16); /* no destination: nothing */
}

TEST(ctx_priv_checks) {
    agx_ctx_priv c;
    struct agx_m2_ctx o;
    enum agx_m2_priv_why w;

    memset(&c, 0, sizeof c);
    c.magic = AGX_CTX_MAGIC;
    c.version = AGX_SUBMIT_VERSION;
    c.usc_exec_base = AGX_UMD_USC_EXEC_BASE;
    CHECK_EQ(sizeof c, 24);
    CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_OK);
    CHECK_EQ(o.usc_exec_base, AGX_UMD_USC_EXEC_BASE);
    CHECK_EQ(agx_m2_ctx_priv_check(NULL, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_NULL);
    CHECK_EQ(agx_m2_ctx_priv_check(&c, 8, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_SIZE);
    c.magic = 0; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_MAGIC); c.magic = AGX_CTX_MAGIC;
    c.version = 1; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_VERSION); c.version = AGX_SUBMIT_VERSION;
    c.node = 1; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_KIND); c.node = 0;
    CHECK_EQ(o.compl_va, 0);                                                                           /* an old UMD: the process word at AGX_COMPL_VA */
    c.compl_va = 0x6280030000ull; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_OK); CHECK_EQ(o.compl_va, 0x6280030000ull);   /* D.15: a VidMm-chosen VA */
    c.compl_va = 0x6280030008ull; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_COMPL);
    c.compl_va = 0x10000ull; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_COMPL);            /* the low window */
    c.compl_va = (1ull << 42) - 0x1000; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_COMPL); /* past the 42-bit space */
    CHECK(agx_m2_priv_why_str(AGX_M2P_COMPL)[0] != '?');
    c.compl_va = 0;
    c.usc_exec_base = 0x200000000ull; CHECK_EQ(agx_m2_ctx_priv_check(&c, sizeof c, &o, &w), AGX_EINVAL); CHECK_EQ(w, AGX_M2P_USC);
}

/* ---- 3. extents ---- */
TEST(vmap_merges_splits_and_covers) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    CHECK_EQ(agx_vmap_add(&m, 0x10000, 0x900010000ull, 0x10000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&m, 0x30000, 0x900030000ull, 0x10000), AGX_OK);
    CHECK_EQ(m.n, 2);
    CHECK_EQ(agx_vmap_add(&m, 0x20000, 0x900020000ull, 0x10000), AGX_OK); /* joins both: continues in VA and PA */
    CHECK_EQ(m.n, 1);
    CHECK(m.e[0].va == 0x10000 && m.e[0].bytes == 0x30000);
    CHECK_EQ(agx_vmap_add(&m, 0x40000, 0xa00000000ull, 0x10000), AGX_OK); /* touches in VA, not in PA: its own extent */
    CHECK_EQ(m.n, 2);
    CHECK_EQ(agx_vmap_add(&m, 0x18000, 0x1000, 0x1000), AGX_EINVAL); /* overlap */
    CHECK_EQ(agx_vmap_add(&m, 0x80001, 0x1000, 0x1000), AGX_EINVAL); /* not 4 KB aligned */
    CHECK_EQ(agx_vmap_add(&m, 0x80000, 0x1000, 0), AGX_EINVAL);
    CHECK(agx_vmap_covers(&m, 0x10000, 0x40000) && agx_vmap_covers(&m, 0x18000, 0x30000) && !agx_vmap_covers(&m, 0xf000, 0x2000) && !agx_vmap_covers(&m, 0x4f000, 0x2000) && agx_vmap_covers(&m, 0x123, 0));
    CHECK_EQ(agx_vmap_remove(&m, 0x20000, 0x10000), AGX_OK); /* splits the first */
    CHECK_EQ(m.n, 3);
    CHECK(m.e[0].va == 0x10000 && m.e[0].bytes == 0x10000 && m.e[1].va == 0x30000 && m.e[1].pa == 0x900030000ull && m.e[1].bytes == 0x10000);
    CHECK(!agx_vmap_covers(&m, 0x20000, 0x1000));
    CHECK_EQ(agx_vmap_remove(&m, 0x38000, 0x10000), AGX_OK); /* cuts the end of one and the start of the next */
    CHECK(m.e[1].bytes == 0x8000 && m.e[2].va == 0x48000 && m.e[2].pa == 0xa00008000ull && m.e[2].bytes == 0x8000);
    CHECK_EQ(agx_vmap_remove(&m, 0, 0x100000), AGX_OK);
    CHECK_EQ(m.n, 0);
    CHECK_EQ(agx_vmap_remove(&m, 0, 0x1000), AGX_OK); /* nothing recorded: ignored */
}

TEST(vmap_full_table_refuses_and_changes_nothing) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    for (unsigned i = 0; i < AGX_VMAP_MAX; i++)
        CHECK_EQ(agx_vmap_add(&m, 0x10000ull * 2 * i, 0x100000000ull + 0x30000ull * i, 0x10000), AGX_OK); /* gaps in VA: no merging */
    CHECK_EQ(m.n, AGX_VMAP_MAX);
    CHECK_EQ(agx_vmap_add(&m, 0x10000ull * 2 * AGX_VMAP_MAX, 0x1000, 0x1000), AGX_ENOMEM);
    CHECK_EQ(m.n_overflow, 1);
    CHECK_EQ(agx_vmap_remove(&m, 0x4000, 0x1000), AGX_ENOMEM); /* a split needs a slot */
    CHECK_EQ(m.n, AGX_VMAP_MAX);
    CHECK_EQ(m.e[0].bytes, 0x10000);
}

/* ---- the alias through agx_xl_apply ---- */
static fake_os f;
static struct agx_uat base, cu;
static struct agx_xl_ctx xc;
static struct agx_vmap vm;
static const struct agx_xl_seg seg[1] = {{0x1000000000ull, 0x900000000ull, 0x10000000ull}};

static void setup(void)
{
    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&base, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &f.os), AGX_OK);
    agx_xl_init(&xc, &cu, seg, 1, 1);
    agx_vmap_init(&vm);
    xc.vm = &vm;
    xc.alias = 1;
}

static uint64_t leaf_pa(uint64_t va)
{
    const unsigned top = va >> 36 & 63, pd = va >> 25 & 2047, pt = va >> 14 & 2047;
    uint64_t pa = 0;
    enum agx_uat_class cls;
    _Bool b1;

    if (!cu.leaf[0][top] || !cu.leaf[0][top][pd] || !agx_uat_pte_decode(cu.leaf[0][top][pd][pt], &pa, &cls, &b1))
        return 0;
    return pa;
}

static void upd64(uint64_t va, unsigned num, uint64_t seg_off, _Bool valid)
{
    struct agx_xl_pte e[8];
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = va, .num = num, .e = e};
    struct agx_xl_res res;

    for (unsigned i = 0; i < num; i++)
        e[i] = (struct agx_xl_pte){.valid = valid, .segment = 1, .page_addr = (0x1000000000ull + seg_off + 0x10000ull * i) >> 12};
    CHECK_EQ(agx_xl_apply(&xc, &u, &res), AGX_OK);
}

TEST(a_mapping_in_the_alias_window_is_written_at_the_low_va_too_and_recorded_once) {
    const uint64_t alias = AGX_M2_LOW_ALIAS_BASE + 0x10000;

    setup();
    upd64(alias, 2, 0x200000, 1); /* the UMD's pool at 0x10000 .. 0x30000 */
    for (unsigned k = 0; k < 8; k++) { /* 16 KiB leaves: every one at the alias VA and at the low VA, same physical page */
        CHECK_EQ(leaf_pa(alias + 0x4000ull * k), 0x900200000ull + 0x4000ull * k);
        CHECK_EQ(leaf_pa(0x10000 + 0x4000ull * k), 0x900200000ull + 0x4000ull * k);
        CHECK_EQ(leaf_pa(AGX_M2_HW_ALIAS + 0x10000 + 0x4000ull * k), 0x900200000ull + 0x4000ull * k); /* run5: the TA reads the stream at VA + 2^36 too */
    }
    CHECK_EQ(xc.n_alias, 1);
    CHECK_EQ(vm.n, 1);
    CHECK(vm.e[0].va == alias && vm.e[0].pa == 0x900200000ull && vm.e[0].bytes == 0x20000); /* primary VA only: the low copy is derived */
    /* outside the window: no duplicate */
    upd64(0x10000080000ull, 1, 0x300000, 1);
    CHECK_EQ(leaf_pa(0x10000080000ull), 0x900300000ull);
    CHECK_EQ(leaf_pa(0x80000), 0);
    CHECK_EQ(xc.n_alias, 1);
    CHECK_EQ(vm.n, 2);
    /* an unmap clears both and forgets the extent */
    upd64(alias, 2, 0, 0);
    CHECK_EQ(leaf_pa(alias), 0);
    CHECK_EQ(leaf_pa(0x10000), 0);
    CHECK_EQ(leaf_pa(AGX_M2_HW_ALIAS + 0x10000), 0);
    CHECK_EQ(vm.n, 1);
    CHECK_EQ(vm.e[0].va, 0x10000080000ull);
}

TEST(the_va0_window_maps_at_alias_base_and_appears_at_va_0) {
    setup();
    upd64(AGX_M2_LOW_ALIAS_BASE, 1, 0x400000, 1); /* the 64 KiB table: UMD at the alias base, the GPU reads VA 0 */
    CHECK_EQ(leaf_pa(0), 0x900400000ull);
    CHECK_EQ(leaf_pa(0xc000), 0x90040c000ull);
    CHECK_EQ(leaf_pa(0x10000), 0);
}

TEST(an_alias_that_cannot_be_written_leaves_nothing_behind) {
    struct agx_xl_pte e = {.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x200000) >> 12};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = AGX_M2_LOW_ALIAS_BASE + 0x10000, .num = 1, .e = &e};
    struct agx_xl_res res;

    setup();
    upd64(0x10000, 1, 0x100000, 1); /* something already at the low VA (a driver window mapping: here a plain mapping) */
    CHECK_EQ(agx_xl_apply(&xc, &u, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_XL_E_GPUVA);
    CHECK_EQ(leaf_pa(AGX_M2_LOW_ALIAS_BASE + 0x10000), 0); /* the primary mapping was taken back */
    CHECK_EQ(leaf_pa(0x10000), 0x900100000ull);            /* the earlier one is untouched */
    CHECK_EQ(vm.n, 1);
}

TEST(replay_maps_the_recorded_extents_into_a_later_context) {
    struct agx_uat cu2;
    struct agx_gpuva_res gr;

    setup();
    upd64(AGX_M2_LOW_ALIAS_BASE + 0x10000, 1, 0x200000, 1);
    upd64(0x10000080000ull, 1, 0x300000, 1);
    CHECK_EQ(agx_uat_ctx_init(&cu2, &base, &f.os), AGX_OK);
    CHECK_EQ(agx_vmap_replay(&vm, &cu2, AGX_UAT_CLASS_NORMAL, &gr), AGX_OK);
    {
        const unsigned top = 0x10000080000ull >> 36 & 63, pd = 0x10000080000ull >> 25 & 2047, pt = 0x10000080000ull >> 14 & 2047;
        uint64_t pa = 0;
        enum agx_uat_class cls;
        _Bool b1;

        CHECK(cu2.leaf[0][top] && cu2.leaf[0][top][pd] && agx_uat_pte_decode(cu2.leaf[0][top][pd][pt], &pa, &cls, &b1) && pa == 0x900300000ull);
        CHECK(cu2.leaf[0][0] && cu2.leaf[0][0][0] && agx_uat_pte_decode(cu2.leaf[0][0][0][0x10000 >> 14], &pa, &cls, &b1) && pa == 0x900200000ull); /* the low copy */
    }
}

/* ---- 4. the submission queue ---- */
TEST(subq_runs_in_order_one_at_a_time_and_reports_each_fence_once) {
    struct agx_subq q;
    int a, b, c;

    agx_subq_init(&q);
    a = agx_subq_push(&q, 1, 0, 0, NULL, NULL, 0);
    b = agx_subq_push(&q, 2, 0, 0, NULL, NULL, 0);
    CHECK(a >= 0 && b >= 0 && a != b);
    c = agx_subq_take(&q, 100);
    CHECK_EQ(c, a);
    CHECK_EQ(agx_subq_take(&q, 100), -1); /* the core serialises: nothing else runs */
    CHECK_EQ(agx_subq_finish(&q, a, AGX_OK), AGX_SQR_COMPLETED);
    CHECK_EQ(agx_subq_finish(&q, a, AGX_OK), AGX_SQR_NONE); /* not twice */
    agx_subq_release(&q, a);
    CHECK_EQ(agx_subq_take(&q, 101), b);
    CHECK_EQ(agx_subq_finish(&q, b, AGX_EINVAL), AGX_SQR_FAULTED); /* any failure of the core is a fault */
    CHECK_EQ(q.last_reported_fence, 2);
    agx_subq_release(&q, b);
    CHECK_EQ(q.n, 0);
    CHECK(q.n_ok == 1 && q.n_failed == 1 && q.n_queued == 2);
}

/* 140c: the DisplayMode 3 frame fence. 140b's boot recovered a hang (ResetEngine: 2 requests aborted) and the glue counted done only after a finished job or a watchdog end, so
 * "pushed 20 ran 18" stayed for the whole boot and every flip waited out the 100 ms fence cap (9.3 flips/s). The marks count every release path: finished, hung + reset, queued +
 * reset, flushed (preemption drop / stop), hung + watchdog; an empty fence-order entry (no blob) counts on neither side. */
TEST(subq_render_marks_meet_after_every_release_path) {
    struct agx_subq q;
    int blob[8], out[AGX_SUBQ_MAX], i0, i1, i2, i3, e;
    uint32_t ab = 0;
    unsigned n, k;

    agx_subq_init(&q);
    i0 = agx_subq_push(&q, 1, 0, 0, NULL, &blob[0], 4);
    i1 = agx_subq_push(&q, 2, 0, 0, NULL, &blob[1], 4);
    e = agx_subq_push(&q, 3, 0, 0, NULL, NULL, 0); /* an empty present / flip packet kept in fence order */
    i2 = agx_subq_push(&q, 4, 0, 0, NULL, &blob[2], 4);
    CHECK(i0 >= 0 && i1 >= 0 && e >= 0 && i2 >= 0);
    CHECK_EQ(q.n_render_in, 3);
    CHECK_EQ(q.n_render_out, 0);
    /* finished */
    CHECK_EQ(agx_subq_take(&q, 10), i0);
    CHECK_EQ(agx_subq_finish(&q, i0, AGX_OK), AGX_SQR_COMPLETED);
    agx_subq_release(&q, i0);
    CHECK_EQ(q.n_render_out, 1);
    /* hung, then the engine reset aborts it and everything queued behind it (the 140b boot) */
    CHECK_EQ(agx_subq_take(&q, 11), i1);
    CHECK_EQ(agx_subq_mark_hung(&q, i1), 1);
    n = agx_subq_reset(&q, out, &ab);
    CHECK_EQ(n, 3);
    CHECK_EQ(ab, 2);
    for (k = 0; k < n; k++)
        agx_subq_release(&q, out[k]);
    CHECK_EQ(q.n_render_out, 3); /* the empty entry is not a render request */
    CHECK_EQ(q.n_render_in, q.n_render_out);
    /* flushed (a preemption drop or the thread stop) */
    i3 = agx_subq_push(&q, 5, 0, 0, NULL, &blob[3], 4);
    CHECK(i3 >= 0);
    n = agx_subq_flush(&q, out);
    CHECK_EQ(n, 1);
    agx_subq_release(&q, out[0]);
    CHECK_EQ(q.n_render_in, 4);
    CHECK_EQ(q.n_render_out, 4);
    /* hung, ended by the backstop watchdog (the slot is DONE there) */
    i3 = agx_subq_push(&q, 6, 0, 0, NULL, &blob[4], 4);
    CHECK_EQ(agx_subq_take(&q, 100), i3);
    CHECK_EQ(agx_subq_mark_hung(&q, i3), 1);
    CHECK_EQ(agx_subq_watchdog(&q, 100000, 1000), i3);
    agx_subq_release(&q, i3);
    CHECK_EQ(q.n_render_in, 5);
    CHECK_EQ(q.n_render_out, 5);
    agx_subq_release(&q, i3); /* a second release of a free slot counts nothing */
    CHECK_EQ(q.n_render_out, 5);
}

TEST(subq_watchdog_reports_an_overdue_job_once_and_drops_the_late_result) {
    struct agx_subq q;
    int a = 0;

    agx_subq_init(&q);
    CHECK_EQ(agx_subq_push(&q, 7, 0, 0, NULL, NULL, 0), 0);
    CHECK_EQ(agx_subq_watchdog(&q, 10000, 100), -1); /* queued, not running: not the watchdog's */
    CHECK_EQ(agx_subq_take(&q, 1000), 0);
    CHECK_EQ(agx_subq_watchdog(&q, 1999, 1000), -1);
    a = agx_subq_watchdog(&q, 2000, 1000);
    CHECK_EQ(a, 0);
    CHECK_EQ(agx_subq_watchdog(&q, 9000, 1000), -1); /* once */
    CHECK_EQ(q.n_watchdog, 1);
    CHECK_EQ(agx_subq_finish(&q, 0, AGX_OK), AGX_SQR_NONE); /* the late success is dropped, dxgkrnl was told */
    CHECK_EQ(q.n_late, 1);
    agx_subq_release(&q, 0);
    CHECK_EQ(q.n, 0);
}

/* M2R: a hung request is not reported; the engine reset aborts it and what is queued, silently, and names the hung fence */
TEST(subq_hung_request_is_kept_running_unreported_and_the_reset_aborts_it_and_the_queue) {
    struct agx_subq q;
    int out[AGX_SUBQ_MAX], a, b, c;
    uint32_t f = 0, ab = 99;

    agx_subq_init(&q);
    a = agx_subq_push(&q, 10, 0, 0, NULL, NULL, 0);
    b = agx_subq_push(&q, 11, 0, 0, NULL, NULL, 0);
    c = agx_subq_push(&q, 12, 0, 0, NULL, NULL, 0);
    CHECK(!agx_subq_hung_fence(&q, &f));
    CHECK_EQ(agx_subq_take(&q, 100), a);
    CHECK(agx_subq_running(&q));
    CHECK(agx_subq_mark_hung(&q, a));
    CHECK(agx_subq_hung_fence(&q, &f) && f == 10);
    CHECK_EQ(q.r[a].reported, AGX_SQR_NONE); /* nothing is told to dxgkrnl: its own timeout detection decides */
    CHECK_EQ(agx_subq_take(&q, 200), -1);    /* the queue is blocked behind it */
    CHECK_EQ(agx_subq_watchdog(&q, 100 + 59999, 60000), -1);
    CHECK_EQ(agx_subq_reset(&q, out, &ab), 3);
    CHECK_EQ(ab, 10); /* LastAbortedFenceId = the hung fence */
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(q.r[out[i]].reported, AGX_SQR_ABORTED);
    CHECK_EQ(q.last_aborted_fence, 10);
    CHECK(!agx_subq_hung_fence(&q, &f));
    agx_subq_release(&q, a);
    agx_subq_release(&q, b);
    agx_subq_release(&q, c);
    CHECK_EQ(q.n, 0);
    CHECK(!agx_subq_running(&q));
    /* an idle reset: nothing aborted, no hung fence (the glue answers with the last completed fence) */
    CHECK_EQ(agx_subq_reset(&q, out, &ab), 0);
    CHECK_EQ(ab, 0);
}

TEST(subq_hung_request_backstop_watchdog_ends_the_slot_and_a_running_request_survives_a_reset) {
    struct agx_subq q;
    int out[AGX_SUBQ_MAX], a, b;
    uint32_t ab = 0;

    agx_subq_init(&q);
    a = agx_subq_push(&q, 5, 0, 0, NULL, NULL, 0);
    CHECK_EQ(agx_subq_take(&q, 0), a);
    CHECK(agx_subq_mark_hung(&q, a));
    CHECK_EQ(agx_subq_watchdog(&q, 60000, 60000), a);
    CHECK_EQ(q.r[a].reported, AGX_SQR_FAULTED);
    CHECK_EQ(q.r[a].state, AGX_SQ_DONE); /* no core call is running for it: the slot ends */
    agx_subq_release(&q, a);
    /* a running (not hung) request is the thread's: the reset leaves it, aborts only what is queued behind it */
    a = agx_subq_push(&q, 6, 0, 0, NULL, NULL, 0);
    b = agx_subq_push(&q, 7, 0, 0, NULL, NULL, 0);
    CHECK_EQ(agx_subq_take(&q, 0), a);
    CHECK_EQ(agx_subq_reset(&q, out, &ab), 1);
    CHECK_EQ(out[0], b);
    CHECK_EQ(ab, 0);
    CHECK_EQ(q.r[a].state, AGX_SQ_RUNNING);
    CHECK_EQ(agx_subq_finish(&q, a, AGX_OK), AGX_SQR_COMPLETED);
    CHECK(!agx_subq_mark_hung(&q, a)); /* not RUNNING any more */
}

/* D3D11-PATH D.30: a DisplayMode 3 boot as 107 had it: the CDD's empty presents kept in fence order (blob NULL), two devices of dwm, ShellHost, explorer and msedge on one node. Each context's
 * state names what its oldest entry waits on; the stuck watchdog (2 s) names the reason and only an entry that nothing but the thread holds is kicked; everything drains in fence order. */
TEST(subq_dm3_mix_of_cdd_dwm_and_other_processes_names_each_wait_and_drains_in_fence_order) {
    struct agx_subq q;
    struct agx_subq_ctxstate st[AGX_SUBQ_MAX];
    int cdd = 1, dwm1 = 2, dwm2 = 3, shell = 4, expl = 5, edge = 6, blob = 0; /* distinct addresses as context handles / a non-NULL blob */
    void *ctx_of[8] = {&dwm1, &cdd, &expl, &dwm2, &edge, &shell, &cdd, NULL};
    int idx[8], k, s;
    unsigned n;
    uint32_t on = 0, last = 0;
    uint64_t age = 0;
    enum agx_subq_wait why = AGX_SQW_NONE;

    agx_subq_init(&q);
    for (k = 0; k < 7; k++) {
        idx[k] = agx_subq_push(&q, (uint32_t)k + 1, 0, 0, ctx_of[k], ctx_of[k] == &cdd ? NULL : &blob, 0);
        CHECK(idx[k] >= 0);
        agx_subq_stamp(&q, idx[k], 1000 + (uint64_t)k);
    }
    CHECK_EQ(agx_subq_take(&q, 1010), idx[0]); /* dwm's first frame runs */
    n = agx_subq_ctx_states(&q, 1500, 0, st);
    CHECK_EQ(n, 6);
    CHECK(st[0].ctx == &dwm1 && st[0].running == 1 && st[0].queued == 0 && st[0].wait == AGX_SQW_CORE && st[0].oldest_age_ms == 500);
    CHECK(st[1].ctx == &cdd && st[1].queued == 2 && st[1].empty == 2 && st[1].oldest_fence == 2 && st[1].wait == AGX_SQW_RUNNING && st[1].wait_fence == 1);
    CHECK(st[2].ctx == &expl && st[3].ctx == &dwm2 && st[4].ctx == &edge && st[5].ctx == &shell && st[5].oldest_fence == 6 && st[5].empty == 0);
    /* nothing is stuck before 2 s; then the oldest QUEUED one behind the running request is named and only logged (the core's own wait bounds the running one) */
    CHECK_EQ(agx_subq_stuck(&q, 2999, 2000, 0, &why, &on, &age), -1);
    s = agx_subq_stuck(&q, 3001, 2000, 0, &why, &on, &age);
    CHECK(s == idx[1] && why == AGX_SQW_RUNNING && on == 1 && age == 2000 && agx_subq_unblock_action(why) == AGX_SQU_LOG);
    s = agx_subq_stuck(&q, 3010, 2000, 0, &why, &on, &age); /* the running one itself, past 2 s in the core */
    CHECK(s == idx[0] && why == AGX_SQW_CORE && agx_subq_unblock_action(why) == AGX_SQU_LOG);
    CHECK_EQ(agx_subq_finish(&q, idx[0], AGX_OK), AGX_SQR_COMPLETED);
    agx_subq_release(&q, idx[0]);
    /* nothing runs: an engine reset holds it (logged), else only the thread does (kicked) */
    s = agx_subq_stuck(&q, 3100, 2000, 1, &why, &on, &age);
    CHECK(s == idx[1] && why == AGX_SQW_TDR_HOLD && on == 0 && agx_subq_unblock_action(why) == AGX_SQU_LOG);
    s = agx_subq_stuck(&q, 3100, 2000, 0, &why, &on, &age);
    CHECK(s == idx[1] && why == AGX_SQW_THREAD && agx_subq_unblock_action(why) == AGX_SQU_KICK);
    n = agx_subq_ctx_states(&q, 3100, 0, st);
    CHECK(n == 5 && st[0].ctx == &cdd && st[0].wait == AGX_SQW_THREAD);
    /* the kicked thread drains the rest in fence order, the CDD's empty entries included */
    for (k = 1; k < 7; k++) {
        const int t = agx_subq_take(&q, 3200 + (uint64_t)k);

        CHECK_EQ(t, idx[k]);
        CHECK_EQ(q.r[t].fence, (uint32_t)k + 1);
        CHECK(q.r[t].fence > last);
        last = q.r[t].fence;
        CHECK_EQ(agx_subq_finish(&q, t, AGX_OK), AGX_SQR_COMPLETED);
        agx_subq_release(&q, t);
    }
    CHECK(q.n == 0 && q.last_reported_fence == 7 && agx_subq_ctx_states(&q, 4000, 0, st) == 0);
    CHECK_EQ(agx_subq_stuck(&q, 99999, 2000, 0, &why, &on, &age), -1);
    /* a hung dwm frame: it is dxgkrnl's (not named stuck itself); the CDD's present behind it waits on HUNG, logged only */
    idx[0] = agx_subq_push(&q, 8, 0, 0, &dwm2, &blob, 0);
    agx_subq_stamp(&q, idx[0], 5000);
    CHECK_EQ(agx_subq_take(&q, 5000), idx[0]);
    CHECK(agx_subq_mark_hung(&q, idx[0]));
    idx[1] = agx_subq_push(&q, 9, 0, 0, &cdd, NULL, 0);
    agx_subq_stamp(&q, idx[1], 5001);
    s = agx_subq_stuck(&q, 8000, 2000, 0, &why, &on, &age);
    CHECK(s == idx[1] && why == AGX_SQW_HUNG && on == 8 && agx_subq_unblock_action(why) == AGX_SQU_LOG);
    n = agx_subq_ctx_states(&q, 8000, 0, st);
    CHECK(n == 2 && st[0].wait == AGX_SQW_HUNG && st[1].wait == AGX_SQW_HUNG && st[1].wait_fence == 8);
    /* an entry that was never stamped is never called stuck */
    agx_subq_init(&q);
    (void)agx_subq_push(&q, 1, 0, 0, &shell, &blob, 0);
    CHECK_EQ(agx_subq_stuck(&q, 99999, 2000, 0, &why, &on, &age), -1);
    /* the full node depth of mixed contexts: one state per context, never more than the queue */
    agx_subq_init(&q);
    for (k = 0; k < (int)AGX_SUBQ_MAX; k++)
        agx_subq_stamp(&q, agx_subq_push(&q, (uint32_t)k + 1, 0, 0, ctx_of[k % 7], ctx_of[k % 7] == &cdd ? NULL : &blob, 0), 10);
    n = agx_subq_ctx_states(&q, 20, 0, st);
    CHECK(n == 6 && st[0].queued + st[1].queued + st[2].queued + st[3].queued + st[4].queued + st[5].queued == AGX_SUBQ_MAX);
    CHECK(strcmp(agx_subq_wait_str(AGX_SQW_THREAD), "?") != 0 && strcmp(agx_subq_wait_str((enum agx_subq_wait)77), "?") == 0);
}

TEST(subq_full_and_flush) {
    struct agx_subq q;
    int out[AGX_SUBQ_MAX];

    agx_subq_init(&q);
    for (unsigned i = 0; i < AGX_SUBQ_MAX; i++)
        CHECK(agx_subq_push(&q, i + 1, 0, 0, NULL, NULL, 0) >= 0);
    CHECK_EQ(agx_subq_push(&q, 99, 0, 0, NULL, NULL, 0), -1);
    CHECK_EQ(agx_subq_take(&q, 5), 0); /* the oldest runs */
    CHECK_EQ(agx_subq_flush(&q, out), AGX_SUBQ_MAX - 1); /* the running one is not flushed */
    for (unsigned i = 0; i < AGX_SUBQ_MAX - 1; i++) {
        CHECK_EQ(q.r[out[i]].reported, AGX_SQR_FAULTED);
        agx_subq_release(&q, out[i]);
    }
    CHECK_EQ(q.n, 1);
    CHECK_EQ(agx_subq_finish(&q, 0, AGX_OK), AGX_SQR_COMPLETED);
}

/* DISPLAY.md 2A: PRIMARY marks a scan-out surface; legal on a 2-D target (compressed, linear, GPU-only), refused on a buffer */
TEST(primary_flag_is_a_target_only_flag) {
    agx_alloc_priv p;
    struct agx_m2_alloc d;

    p = good_target(); p.flags |= AGX_ALLOC_FLAG_PRIMARY; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_OK);
    CHECK_EQ(agx_m2_alloc_priv_check(&p, sizeof p, &d, NULL), AGX_OK);
    CHECK(d.flags & AGX_ALLOC_FLAG_PRIMARY);
    p = good_target(); p.flags = AGX_ALLOC_FLAG_PRIMARY | AGX_ALLOC_FLAG_CPU_VISIBLE; p.fixed_va = 0; p.layout = AGX_LAYOUT_LINEAR; p.pitch_bytes = 256;
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_OK);                                                       /* a standard allocation of dxgkrnl (linear, any VA) */
    p = good_target(); p.flags = AGX_ALLOC_FLAG_PRIMARY | AGX_ALLOC_FLAG_GPU_ONLY; p.fixed_va = 0;  /* a DWM / flip-model primary after the GPU-only retry */
    CHECK_EQ(chk(&p, sizeof p), AGX_M2P_OK);
    p = good_buffer(); p.flags |= AGX_ALLOC_FLAG_PRIMARY; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FLAGS);
    p = good_target(); p.flags |= 0x80u; CHECK_EQ(chk(&p, sizeof p), AGX_M2P_FLAGS);               /* the next bit is still unknown */
}

/* D3D11-PATH D.13: dxgmms2 keeps up to 16 packets of a node at the driver; a full queue refuses the DDI and dxgkrnl marks the app's device in error */
TEST(subq_holds_the_dxgkrnl_node_depth) {
    struct agx_subq q;

    CHECK(AGX_SUBQ_MAX >= AGX_SUBQ_DXGK_NODE_DEPTH);
    agx_subq_init(&q);
    CHECK(agx_subq_push(&q, 1, 0, 0, NULL, (void *)1, 8) >= 0);   /* a render request in flight */
    CHECK_EQ(agx_subq_take(&q, 1), 0);
    for (unsigned i = 1; i < AGX_SUBQ_DXGK_NODE_DEPTH; i++)      /* fifteen empty (CDD / paging) submissions kept in fence order behind it */
        CHECK(agx_subq_push(&q, i + 1, 0, 0, NULL, NULL, 0) >= 0);
    CHECK_EQ(q.n, AGX_SUBQ_DXGK_NODE_DEPTH);
}

/* D3D11-PATH D.13: what AgxDdiSubmitCommandVirtual refuses (each one is a device removal by dxgkrnl, so each is logged by name) */
TEST(scv_check_names_every_refusal) {
    CHECK_EQ(agx_scv_check(1, 1, 2696, 21616, 21616), AGX_SCV_OK);
    CHECK_EQ(agx_scv_check(0, 1, 2696, 21616, 21616), AGX_SCV_NO_CONTEXT);
    CHECK_EQ(agx_scv_check(1, 0, 2696, 21616, 21616), AGX_SCV_NO_PRIV);
    CHECK_EQ(agx_scv_check(1, 1, 0, 21616, 21616), AGX_SCV_UMD_EMPTY);
    CHECK_EQ(agx_scv_check(1, 1, 4000, 2696, 21616), AGX_SCV_UMD_OVER_PRIV);
    CHECK_EQ(agx_scv_check(1, 1, 30000, 40000, 21616), AGX_SCV_UMD_OVER_MAX);
    for (int w = AGX_SCV_OK; w <= AGX_SCV_UMD_OVER_MAX; w++)
        CHECK(agx_scv_why_str((enum agx_scv_why)w)[0] != '?');
}

/* 140b: a present / flip packet without UMD work is completed empty; a render submission (UMD data) and an empty non-present one keep agx_scv_check's answer */
TEST(scv_present_without_umd_work_is_completed_empty) {
    CHECK(agx_scv_present_no_work(0, 1, 0));
    CHECK(agx_scv_present_no_work(1, 0, 0));
    CHECK(!agx_scv_present_no_work(1, 1, 2696));
    CHECK(!agx_scv_present_no_work(0, 0, 0));
}

/* D3D11-PATH D.13: the completion word is found through the extent that holds all 8 bytes, at its offset */
TEST(compl_locate_finds_the_word_inside_one_extent_only) {
    struct agx_vmap m;
    uint64_t pa = 0;
    const uint64_t cva = (1ull << 40) + 0xFFF0000ull;

    agx_vmap_init(&m);
    CHECK_EQ(agx_compl_locate(&m, cva, &pa), 0);                          /* nothing mapped */
    CHECK_EQ(agx_vmap_add(&m, 0x10000000000ull, 0x10b00000000ull, 0x10000), AGX_OK);
    CHECK_EQ(agx_compl_locate(&m, cva, &pa), 0);                          /* another buffer of the window */
    CHECK_EQ(agx_vmap_add(&m, cva, 0x10b12340000ull, 0x10000), AGX_OK);
    CHECK_EQ(agx_compl_locate(&m, cva, &pa), 1);
    CHECK_EQ(pa, 0x10b12340000ull);
    CHECK_EQ(agx_compl_locate(&m, cva + 0x10000 - 8, &pa), 1);            /* the last 8 bytes */
    CHECK_EQ(pa, 0x10b12340000ull + 0x10000 - 8);
    CHECK_EQ(agx_compl_locate(&m, cva + 0x10000 - 4, &pa), 0);            /* would cross the end */
    agx_vmap_fini(&m);
}

/* ---- D3D11-PATH D.15: the completion word per context ---- */
/* what map_run (core/agx_ptxlat.c) does to the extent list for one VidMm mapping: a stale extent under the new run goes, the new run is recorded */
static void m2_map(struct agx_vmap *m, uint64_t va, uint64_t pa, uint64_t bytes)
{
    (void)agx_vmap_remove(m, va, bytes);
    CHECK_EQ(agx_vmap_add(m, va, pa, bytes), AGX_OK);
}

/* one context's request finishing, as agx_wddm_compl_write does it: value + VA from agx_compl_next, the page through the extent list, the cookie of the page checked, then the word */
struct m2_page { uint64_t pa, word, cookie; };
static int m2_complete(const struct agx_vmap *vm, uint64_t ctx_va, uint64_t *ctx_n, uint64_t *proc_n, struct m2_page *pages, unsigned np, uint64_t *pa_out)
{
    uint64_t va, pa = 0;
    const uint64_t v = agx_compl_next(ctx_va, ctx_n, proc_n, &va);

    *pa_out = 0;
    if (!agx_compl_locate(vm, va, &pa))
        return -1; /* compl miss */
    *pa_out = pa;
    for (unsigned i = 0; i < np; i++)
        if (pages[i].pa == pa) {
            if (!agx_compl_cookie_ok(ctx_va, pages[i].cookie))
                return -2; /* not the UMD's page: nothing written */
            pages[i].word = v;
            return 0;
        }
    return -3;
}

/* 095d: DWM had two devices of one process (and recreated them every 40 ms). With the one fixed VA, the second device's buffer silently replaced the first one's mapping (VidMm does not refuse a fixed
 * BaseAddress over a live mapping, D.9 / 079d): the KMD then wrote device A's completion into device B's page, and A read 0 for 10 s. With a VA per context buffer, each word lands in its own page. */
TEST(compl_two_devices_of_one_process_each_get_their_own_word) {
    struct agx_vmap m;
    uint64_t pn = 0, na = 0, nb = 0, pa = 0;
    const uint64_t fixed = AGX_COMPL_VA, va_a = 0x6280030000ull, va_b = 0x6280040000ull, pa_a = 0x10b12340000ull, pa_b = 0x10b12350000ull;
    struct m2_page pg[2];

    /* before 097: both devices at AGX_COMPL_VA, the process counter */
    agx_vmap_init(&m);
    pg[0] = (struct m2_page){pa_a, 0, 0};
    pg[1] = (struct m2_page){pa_b, 0, 0};
    m2_map(&m, fixed, pa_a, AGX_COMPL_BYTES);             /* device A's buffer */
    m2_map(&m, fixed, pa_b, AGX_COMPL_BYTES);             /* device B's buffer at the same VA: A's mapping is gone */
    CHECK_EQ(m.n, 1);
    CHECK_EQ(m2_complete(&m, 0, &na, &pn, pg, 2, &pa), 0); /* a request of device A ... */
    CHECK_EQ(pa, pa_b);                                    /* ... is written into B's page */
    CHECK_EQ(pg[0].word, 0);                               /* A polls its own page: 0, the 10 s timeout of 095d */
    agx_vmap_fini(&m);

    /* 097: one buffer per context at a VA VidMm chose, the cookie of that VA in it, a counter per context */
    agx_vmap_init(&m);
    pn = na = nb = 0;
    pg[0] = (struct m2_page){pa_a, 0, AGX_COMPL_COOKIE(va_a)};
    pg[1] = (struct m2_page){pa_b, 0, AGX_COMPL_COOKIE(va_b)};
    m2_map(&m, va_a, pa_a, AGX_COMPL_BYTES);
    m2_map(&m, va_b, pa_b, AGX_COMPL_BYTES);
    CHECK_EQ(m2_complete(&m, va_a, &na, &pn, pg, 2, &pa), 0);
    CHECK_EQ(pa, pa_a);
    CHECK_EQ(m2_complete(&m, va_a, &na, &pn, pg, 2, &pa), 0);
    CHECK_EQ(m2_complete(&m, va_b, &nb, &pn, pg, 2, &pa), 0);
    CHECK_EQ(pa, pa_b);
    CHECK_EQ(pg[0].word, 2);                               /* A's two requests */
    CHECK_EQ(pg[1].word, 1);                               /* B's first: B's UMD waits for 1, not for the process's 3 */
    CHECK_EQ(pn, 0);                                       /* the process counter is the old UMD's only */
    CHECK_EQ(agx_compl_cookie_ok(va_a, AGX_COMPL_COOKIE(va_b)), 0);
    CHECK_EQ(agx_compl_cookie_ok(0, 12345), 1);            /* the legacy word has no cookie */
    agx_vmap_fini(&m);
}

/* DWM destroys and recreates its device every ~40 ms. A new device's buffer may come back at the same VA (new pages) or elsewhere; the old context is gone with its device. A request of a context whose
 * buffer is no longer mapped is a miss (logged), and a VA that now holds some other allocation fails the cookie: in neither case is a page written that the UMD does not own. */
TEST(compl_device_recreate_never_writes_a_stale_page) {
    struct agx_vmap m;
    uint64_t pn = 0, n1 = 0, n2 = 0, n3 = 0, pa = 0;
    const uint64_t va1 = 0x6280030000ull, pa1 = 0x10b12340000ull, pa2 = 0x10b12360000ull, pa3 = 0x10b12370000ull, va3 = 0x62800e0000ull;
    struct m2_page pg[3];

    agx_vmap_init(&m);
    pg[0] = (struct m2_page){pa1, 0, AGX_COMPL_COOKIE(va1)};
    m2_map(&m, va1, pa1, AGX_COMPL_BYTES);
    CHECK_EQ(m2_complete(&m, va1, &n1, &pn, pg, 1, &pa), 0);
    CHECK_EQ(pg[0].word, 1);
    CHECK_EQ(agx_vmap_remove(&m, va1, AGX_COMPL_BYTES), AGX_OK);   /* device 1 destroyed: its buffer unmapped */
    CHECK_EQ(m2_complete(&m, va1, &n1, &pn, pg, 1, &pa), -1);      /* a late request of its context: a miss, nothing written */
    /* device 2: VidMm hands out the same VA with new pages; its own context starts at 1 */
    pg[1] = (struct m2_page){pa2, 0, AGX_COMPL_COOKIE(va1)};
    m2_map(&m, va1, pa2, AGX_COMPL_BYTES);
    CHECK_EQ(m2_complete(&m, va1, &n2, &pn, pg, 2, &pa), 0);
    CHECK_EQ(pa, pa2);
    CHECK_EQ(pg[1].word, 1);
    CHECK_EQ(pg[0].word, 1);                                       /* device 1's freed page untouched */
    /* device 3's buffer elsewhere; then some other allocation (a texture, no cookie) is mapped over device 3's VA while a request of its context is still in flight */
    pg[2] = (struct m2_page){pa3, 0, AGX_COMPL_COOKIE(va3)};
    m2_map(&m, va3, pa3, AGX_COMPL_BYTES);
    CHECK_EQ(m2_complete(&m, va3, &n3, &pn, pg, 3, &pa), 0);
    CHECK_EQ(pg[2].word, 1);
    pg[0] = (struct m2_page){pa1, 0, 0};                           /* pa1 reused by the texture: no cookie */
    m2_map(&m, va3, pa1, AGX_COMPL_BYTES);
    CHECK_EQ(m2_complete(&m, va3, &n3, &pn, pg, 3, &pa), -2);      /* refused by the cookie: the texture is not written */
    CHECK_EQ(pg[0].word, 0);
    agx_vmap_fini(&m);
}

/* the submission / completion events keep their own ring (GPUDIAG), newest first, overwritten records are not returned */
TEST(evring_returns_the_newest_records_and_drops_overwritten_ones) {
    static struct agx_evring r;
    struct agx_evrec e;

    memset(&r, 0, sizeof r);
    CHECK(agx_evring_newest(&r, 0, 0) == NULL);
    for (uint32_t s = 1; s <= AGX_EVRING_N + 5; s++) {
        memset(&e, 0, sizeof e);
        e.kind = s == 3 ? AGX_EV_COMPL_COOKIE : AGX_EV_COMPL;
        e.fence = s;
        agx_evring_put(&r, s, &e);
        if (s == 3) {
            CHECK_EQ(agx_evring_newest(&r, 3, 0)->kind, AGX_EV_COMPL_COOKIE);
            CHECK_EQ(agx_evring_newest(&r, 3, 2)->fence, 1);
            CHECK(agx_evring_newest(&r, 3, 3) == NULL);
        }
    }
    CHECK_EQ(agx_evring_newest(&r, AGX_EVRING_N + 5, 0)->fence, AGX_EVRING_N + 5);
    CHECK_EQ(agx_evring_newest(&r, AGX_EVRING_N + 5, AGX_EVRING_N - 1)->fence, 6);
    CHECK(agx_evring_newest(&r, AGX_EVRING_N + 5, AGX_EVRING_N) == NULL);
    for (uint32_t k = AGX_EV_NONE + 1; k <= AGX_EV_FENCE; k++)
        CHECK(agx_ev_kind_str(k)[0] != '?');
}

/* ---- PREEMPT-0x119.md: DMA_PREEMPTED against a model of dxgmms2 28000's node ring checks ------------------------------------------------------------------------ */
/* The model keeps what VidSchDdiNotifyInterruptWorker (rva 17828) checks on one node: the ring of packets sent to the driver (DMA packets and preemption packets),
 * the last completed fence (node +0x40) and the last submitted one (node +0x98). VidSchiVerifyDriverReportedFenceId (rva 15b98): a DMA fence outside
 * [last completed, last submitted] = 0x119 P1 1 (P3 last completed). VidSchiProcessIsrCompletedPacket (rva 21d60): pops packets up to the fence, stops at a
 * preemption packet, an empty ring before the fence = 0x119 P1 1 (P3 last submitted). VidSchiProcessIsrPreemptedPacket (rva 22060): pops every packet up to the
 * preemption packet as preempted (resubmitted later with new fence ids). */
enum { VS_DMA = 1, VS_PRE = 3 };
#define VS_RING 64u
#define VS_FENCES 4096u
struct vs_node {
    uint32_t fence[VS_RING];
    int type[VS_RING];
    unsigned n;
    uint32_t done, sent, next_fence, next_pre, pre_done;
    unsigned requeue;                 /* preempted DMA packets waiting for their resubmission */
    unsigned char st[VS_FENCES];      /* per DMA fence: 1 completed, 2 preempted */
    int bug;
    uint64_t p1, p2, p3;
    unsigned n_completed, n_preempted, n_preemptions;
};
static void vs_bug(struct vs_node *v, uint64_t p1, uint64_t p2, uint64_t p3)
{
    if (v->bug)
        return;
    v->bug = 1;
    v->p1 = p1;
    v->p2 = p2;
    v->p3 = p3;
}
static void vs_push(struct vs_node *v, uint32_t f, int type)
{
    CHECK(v->n < VS_RING);
    v->fence[v->n] = f;
    v->type[v->n] = type;
    v->n++;
}
static void vs_pop(struct vs_node *v)
{
    memmove(v->fence, v->fence + 1, (v->n - 1) * sizeof v->fence[0]);
    memmove(v->type, v->type + 1, (v->n - 1) * sizeof v->type[0]);
    v->n--;
}
static void vs_mark(struct vs_node *v, uint32_t f, unsigned char how)
{
    if (f >= VS_FENCES || v->st[f] != 0)
        vs_bug(v, 0x200, f, v->st[f < VS_FENCES ? f : 0]); /* model: a fence completed or preempted twice */
    else
        v->st[f] = how;
}
static uint32_t vs_send(struct vs_node *v)
{
    uint32_t f = ++v->next_fence;

    vs_push(v, f, VS_DMA);
    v->sent = f;
    return f;
}
static uint32_t vs_send_preempt(struct vs_node *v)
{
    uint32_t f = ++v->next_pre;

    vs_push(v, f, VS_PRE);
    return f;
}
static int vs_verify(struct vs_node *v, uint32_t f)
{
    if (f == v->done)
        return 1;
    if (f < v->done || f > v->sent) {
        vs_bug(v, 1, f, v->done);
        return 0;
    }
    return 1;
}
/* 1 = stopped at a preemption packet */
static int vs_complete_to(struct vs_node *v, uint32_t f)
{
    while (v->done != f) {
        if (v->n == 0) {
            vs_bug(v, 1, f, v->sent);
            return 0;
        }
        if (v->type[0] == VS_PRE)
            return 1;
        v->done = v->fence[0];
        vs_mark(v, v->done, 1);
        v->n_completed++;
        vs_pop(v);
    }
    return 0;
}
static void vs_dma_completed(struct vs_node *v, uint32_t f)
{
    if (!v->bug && vs_verify(v, f))
        (void)vs_complete_to(v, f);
}
static void vs_preempted_packets(struct vs_node *v, uint32_t pf)
{
    while (v->pre_done != pf) {
        if (v->n == 0) {
            vs_bug(v, 0x100, pf, v->pre_done); /* model: the preemption packet is not in the ring */
            return;
        }
        if (v->type[0] == VS_PRE) {
            v->pre_done = v->fence[0];
        } else {
            vs_mark(v, v->fence[0], 2);
            v->n_preempted++;
            v->requeue++;
        }
        vs_pop(v);
    }
}
static void vs_dma_preempted(struct vs_node *v, uint32_t pf, uint32_t last)
{
    int more;

    if (v->bug || !vs_verify(v, last))
        return;
    v->n_preemptions++;
    do {
        more = vs_complete_to(v, last);
        if (!v->bug)
            vs_preempted_packets(v, pf);
    } while (more && !v->bug);
}

/* The driver: the real agx_subq plus the glue's order of the submission thread (agx_wddm_sq_thread) and agx_wddm_preempt_try. old_rule = run 152's glue: the
 * slot released before the report and the preemption gated by agx_subq_running only. */
struct pm_drv {
    struct agx_subq q;
    struct vs_node *v;
    int old_rule;
    uint32_t dmafence;          /* agx_dmafence_current */
    int pending;
    uint32_t pfence;
    int stage, idx;             /* the thread: 0 idle, 1 in the core, 2 finished, report not given yet */
    uint32_t fence;
};
static void pm_preempt_try(struct pm_drv *d)
{
    int out[AGX_SUBQ_MAX];
    int blocked = d->old_rule ? agx_subq_running(&d->q) : agx_subq_preempt_blocked(&d->q);

    if (!d->pending || blocked)
        return;
    d->pending = 0;
    unsigned n = agx_subq_flush(&d->q, out);
    for (unsigned i = 0; i < n; i++)
        agx_subq_release(&d->q, out[i]);
    vs_dma_preempted(d->v, d->pfence, d->dmafence);
}
static int pm_submit(struct pm_drv *d)
{
    if (d->q.n >= AGX_SUBQ_DXGK_NODE_DEPTH - 1 || d->v->n >= AGX_SUBQ_DXGK_NODE_DEPTH - 1)
        return 0;
    uint32_t f = vs_send(d->v);

    CHECK(agx_subq_push(&d->q, f, 0, 0, NULL, NULL, 0) >= 0);
    return 1;
}
static void pm_preempt(struct pm_drv *d)
{
    d->pfence = vs_send_preempt(d->v);
    d->pending = 1;
    pm_preempt_try(d);
}
static void pm_take(struct pm_drv *d)
{
    if (d->stage != 0)
        return;
    d->idx = agx_subq_take(&d->q, 0);
    if (d->idx >= 0) {
        d->fence = d->q.r[d->idx].fence;
        d->stage = 1;
    }
}
static void pm_finish(struct pm_drv *d)
{
    if (d->stage != 1)
        return;
    CHECK_EQ(agx_subq_finish(&d->q, d->idx, AGX_OK), AGX_SQR_COMPLETED);
    if (d->old_rule)
        agx_subq_release(&d->q, d->idx);
    d->stage = 2;
}
static void pm_report(struct pm_drv *d)
{
    if (d->stage != 2)
        return;
    d->dmafence = d->fence;
    vs_dma_completed(d->v, d->fence);
    if (!d->old_rule)
        agx_subq_release(&d->q, d->idx);
    d->stage = 0;
    pm_preempt_try(d);
}

TEST(subq_preempt_blocked_by_a_running_or_unreported_slot) {
    struct agx_subq q;
    int a, b;

    agx_subq_init(&q);
    CHECK_EQ(agx_subq_preempt_blocked(&q), 0);
    a = agx_subq_push(&q, 1, 0, 0, NULL, NULL, 0);
    b = agx_subq_push(&q, 2, 0, 0, NULL, NULL, 0);
    CHECK_EQ(agx_subq_preempt_blocked(&q), 0); /* only queued: they are dropped, dxgkrnl resubmits them */
    CHECK_EQ(agx_subq_take(&q, 0), a);
    CHECK_EQ(agx_subq_preempt_blocked(&q), 1);
    CHECK_EQ(agx_subq_finish(&q, a, AGX_OK), AGX_SQR_COMPLETED);
    CHECK_EQ(agx_subq_running(&q), 0);
    CHECK_EQ(agx_subq_preempt_blocked(&q), 1); /* finished, its DMA_COMPLETED not given yet */
    agx_subq_release(&q, a);
    CHECK_EQ(agx_subq_preempt_blocked(&q), 0);
    (void)b;
}

/* run 152 boot 1: the PreemptCommand lands between the thread's finish and its DMA_COMPLETED of the last submitted fence */
TEST(preempt_between_finish_and_report_bugchecks_0x119_p1_1_with_the_old_rule_only) {
    static struct vs_node v;
    static struct pm_drv d;

    for (int rule = 1; rule >= 0; rule--) {
        memset(&v, 0, sizeof v);
        memset(&d, 0, sizeof d);
        agx_subq_init(&d.q);
        d.v = &v;
        d.old_rule = rule;
        CHECK(pm_submit(&d));
        pm_take(&d);
        pm_finish(&d);
        pm_report(&d);
        CHECK(pm_submit(&d));
        pm_take(&d);
        pm_finish(&d);
        pm_preempt(&d); /* the 10-preemption burst of the dwm respawn loop: one of them falls here */
        pm_report(&d);
        if (rule) {
            CHECK_EQ(v.bug, 1);
            CHECK_EQ(v.p1, 1);
            CHECK_EQ(v.p2, 2);
            CHECK_EQ(v.p3, 2); /* P2 = P3 = the last submitted fence: 0x4d8 on hardware */
        } else {
            CHECK_EQ(v.bug, 0);
            CHECK_EQ(v.done, 2);
            CHECK_EQ(v.n_preemptions, 1);
            CHECK_EQ(v.pre_done, 1);
            CHECK_EQ(v.n, 0);
            CHECK_EQ(v.n_preempted, 0); /* fence 2 ran: it is completed, not preempted */
        }
    }
}

TEST(preempt_of_an_idle_or_queued_only_node_reports_at_once) {
    static struct vs_node v;
    static struct pm_drv d;

    memset(&v, 0, sizeof v);
    memset(&d, 0, sizeof d);
    agx_subq_init(&d.q);
    d.v = &v;
    pm_preempt(&d); /* empty queue */
    CHECK_EQ(v.bug, 0);
    CHECK_EQ(v.pre_done, 1);
    CHECK_EQ(d.pending, 0);
    CHECK(pm_submit(&d));
    CHECK(pm_submit(&d));
    pm_preempt(&d); /* two queued, none started: both preempted */
    CHECK_EQ(v.bug, 0);
    CHECK_EQ(v.n_preempted, 2);
    CHECK_EQ(d.q.n, 0);
    CHECK_EQ(v.n, 0);
}

/* bursts of preemptions (one outstanding at a time, as VidSch waits for each), submissions, resubmissions of the preempted packets with new ids and every
 * interleaving of the thread's steps: no 0x119 and every fence completed or preempted exactly once; the old rule trips the model on the same schedule */
TEST(preempt_burst_model_never_trips_vidsch_checks) {
    static struct vs_node v;
    static struct pm_drv d;
    int old_bugs = 0;

    for (int rule = 1; rule >= 0; rule--) {
        for (uint32_t seed = 1; seed <= 40; seed++) {
            uint32_t x = seed * 2654435761u;

            memset(&v, 0, sizeof v);
            memset(&d, 0, sizeof d);
            agx_subq_init(&d.q);
            d.v = &v;
            d.old_rule = rule;
            for (unsigned step = 0; step < 3000 && !v.bug && v.next_fence < VS_FENCES - 64; step++) {
                x = x * 1103515245u + 12345u;
                switch ((x >> 16) % 8) {
                case 0:
                case 1:
                    (void)pm_submit(&d);
                    break;
                case 2:
                    if (v.requeue != 0 && pm_submit(&d))
                        v.requeue--; /* a preempted packet resubmitted (new fence id) */
                    break;
                case 3:
                    pm_take(&d);
                    break;
                case 4:
                    pm_finish(&d);
                    break;
                case 5:
                    pm_report(&d);
                    break;
                default:
                    if (!d.pending && ((x >> 8) & 3) == 0)
                        pm_preempt(&d);
                    break;
                }
            }
            if (rule) {
                old_bugs += v.bug;
                continue;
            }
            CHECK_EQ(v.bug, 0);
            /* drain: the thread runs to idle, a last preemption completes */
            for (int k = 0; k < 64; k++) {
                pm_take(&d);
                pm_finish(&d);
                pm_report(&d);
            }
            if (!d.pending)
                pm_preempt(&d);
            CHECK_EQ(v.bug, 0);
            CHECK_EQ(d.pending, 0);
            CHECK(v.n_preemptions >= 10);
            for (uint32_t f = 1; f <= v.next_fence; f++)
                CHECK(v.st[f] == 1 || v.st[f] == 2);
            CHECK_EQ(v.n_completed + v.n_preempted, v.next_fence);
        }
    }
    CHECK(old_bugs > 0);
}

/* ---- TDR-0x116.md: the adapter-reset budget ---- */
TEST(tdrb_defaults_and_clamps) {
    struct agx_tdrb b;

    agx_tdrb_init(&b, 0, 0);
    CHECK_EQ(b.limit_count, 5);
    CHECK_EQ(b.window_ms, 60000 + AGX_TDRB_MARGIN_MS);
    CHECK_EQ(agx_tdrb_allowed(&b), 4);
    agx_tdrb_init(&b, 1, 10);
    CHECK_EQ(agx_tdrb_allowed(&b), 1);
    agx_tdrb_init(&b, 1000, 100000);
    CHECK_EQ(b.limit_count, AGX_TDRB_MAX - 1);
    CHECK_EQ(b.window_ms, 3600000ull + AGX_TDRB_MARGIN_MS);
}

TEST(tdrb_holds_after_limit_minus_one_resets_until_the_oldest_leaves_the_window) {
    struct agx_tdrb b;
    const uint64_t w = 60000 + AGX_TDRB_MARGIN_MS;

    agx_tdrb_init(&b, 5, 60);
    CHECK_EQ(agx_tdrb_hold_ms(&b, 1000), 0);
    agx_tdrb_note(&b, 1000);
    agx_tdrb_note(&b, 11000);
    agx_tdrb_note(&b, 21000);
    CHECK_EQ(agx_tdrb_recent(&b, 21000), 3);
    CHECK_EQ(agx_tdrb_hold_ms(&b, 21000), 0);   /* a 4th TDR is survivable and keeps a spare */
    agx_tdrb_note(&b, 31000);
    CHECK_EQ(agx_tdrb_hold_ms(&b, 31000), 1000 + w - 31000); /* until the first leaves */
    CHECK_EQ(agx_tdrb_hold_ms(&b, 1000 + w - 1), 1);
    CHECK_EQ(agx_tdrb_hold_ms(&b, 1000 + w), 0);
    CHECK_EQ(agx_tdrb_recent(&b, 1000 + w), 3);
    /* the ring keeps only the window: a long run of resets far apart never fills it */
    for (uint64_t t = 200000; t < 200000 + 100 * w; t += w)
        agx_tdrb_note(&b, t);
    CHECK_EQ(agx_tdrb_recent(&b, 200000 + 99 * w), 1);
    CHECK(b.n <= 2);
}

/* the run-153b loop: a client whose every request hangs (DWM's pass 9 with each respawn). dxgkrnl's side as analysed: a hang becomes a TDR TdrDelay after the request started;
 * TdrIsRecoveryRequired bugchecks (0x116 p4 0xd) when its history already holds TdrLimitCount TDRs younger than TdrLimitTime; else the TDR is recorded and ResetFromTimeout runs (noted 1 s later). */
static int tdrb_loop(int guard, uint32_t limit, uint32_t time_s, uint64_t delay_ms, unsigned *tdrs, unsigned *held)
{
    struct agx_tdrb b;
    uint64_t hist[4096];
    unsigned nh = 0;
    uint64_t t = 0;

    agx_tdrb_init(&b, limit, time_s);
    *tdrs = *held = 0;
    while (t < 600000) {
        if (guard && agx_tdrb_hold_ms(&b, t) != 0) { /* completed without running */
            (*held)++;
            t += 16;
            continue;
        }
        t += delay_ms; /* it runs and hangs: dxgkrnl's TDR */
        unsigned live = 0;
        for (unsigned i = 0; i < nh; i++)
            if (t - hist[i] <= (uint64_t)time_s * 1000)
                live++;
        if (live >= limit)
            return 1; /* BUGCHECK 0x116 p4 0xd */
        hist[nh++] = t;
        (*tdrs)++;
        t += 1000; /* the recovery (ResetEngine + ResetFromTimeout) */
        agx_tdrb_note(&b, t);
        t += 3000; /* the client respawns */
    }
    return 0;
}

TEST(tdrb_a_hang_loop_never_exhausts_dxgkrnls_tdr_history_and_still_recovers) {
    unsigned tdrs, held;

    CHECK_EQ(tdrb_loop(0, 5, 60, 2000, &tdrs, &held), 1); /* without the budget: run 153b */
    CHECK(tdrs == 5);
    for (uint64_t d = 500; d <= 10000; d += 500) { /* any TdrDelay (2 s default, 10 s of the test-box policy) */
        CHECK_EQ(tdrb_loop(1, 5, 60, d, &tdrs, &held), 0);
        CHECK(tdrs >= 4 * 8); /* four recoveries per 65 s window over 600 s: the GPU is held only for the rest of each window */
        CHECK(held > 0);
    }
    CHECK_EQ(tdrb_loop(1, 2, 30, 2000, &tdrs, &held), 0);
    CHECK_EQ(tdrb_loop(1, 1, 60, 2000, &tdrs, &held), 0);
    CHECK(tdrs >= 1);
}
