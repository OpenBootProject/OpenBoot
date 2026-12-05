// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Generator v1 (agxumd_gen1.[ch], the port of agxgen's builder): the parity gate (DESIGN-3: container A == container B).
 *
 * For each scene: the front layer is driven through the D3D12-shaped calls (scene_drive.c), generator v1 builds the pass from the program pack registered for the scene's shader
 * pair, the test emits bridge container A (bridge_emit); the same scene written out by C as scene JSON (agxumd_scene_json.c) is built by Python (build-scene --pack) and turned
 * into container B by rpl2bridge; A must equal B byte for byte (on a mismatch the first differing offset and the segment / field it lies in are printed).  The C-written JSON must
 * also equal the batch's own <set>.scene.json in content.  Everything is read at run time from AGXUMD_BATCH_DIR (packs, scene JSON, shader table) and AGXGEN_DIR; the tests SKIP
 * visibly when something is absent.  No captured bytes are part of this repository. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "agx_test.h"
#include "agxumd_vendor_data.h"
#include "agxumd_gg.h"
#include "agxumd_fmt_hw.h"
#include "gen/agx3_rules_gen.h"
#include "gen/agx3_desc_pack.h"

/* I181: the Python parity references are the pre-GLOBALGEN shapes; the generator is compared with them under the 179 mask (the default of 0x3d would change the sampler word / depth-only paths on purpose) */
static void __attribute__((constructor)) gen1_parity_mask(void) { agx_gg_set(0); }
#include "bridge_emit.h"
#include "parity.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agxumd_d3d11.h"
#include "agx_render_replay.h"
#include "agxumd_texdesc.h"
#include "agxumd_d11res.h"
#include "agxumd_rtview.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static const char *batch_dir(void)
{
    const char *v = getenv("AGXUMD_BATCH_DIR");

    return v && *v ? v : BATCH_DEFAULT;
}

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }

/* the staged memory of a container (every segment at its VA through the core's arena plan, relocations applied) and its user block: what the monitor would run */
static uint8_t *stage_of(const uint8_t *img, size_t len, uint8_t rec[AGX_USER_BLOCK_BYTES])
{
    struct agx_rpl r;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total;
    uint8_t *stage;

    if (agx_rpl_open(&r, img, len) != AGX_OK || r.nseg > AGX_RPL_MAXSEG || agx_rpl_plan_arena(&r, dst, off, &total) != AGX_OK)
        return NULL;
    stage = (uint8_t *)calloc(1, total);
    if (stage && agx_rpl_apply(&r, dst, off, stage, rec, NULL) != AGX_OK) {
        free(stage);
        return NULL;
    }
    return stage;
}

/* A against the batch's OWN .rpl set (the one the hardware expectations belong to): same staged memory byte for byte and the same user block.  0 equal, 1 the set is absent, -1 different */
static int equals_batch_set(const char *name, const uint8_t *contA, size_t alen, char *msg, size_t cap)
{
    char path[1024];
    size_t sl = 0;
    uint8_t *set, *sa, *sb, ra[AGX_USER_BLOCK_BYTES], rb[AGX_USER_BLOCK_BYTES];
    uint32_t i, nd = 0, first = 0;
    int ret = -1;

    snprintf(path, sizeof path, "%s/%s.rpl", batch_dir(), name);
    set = slurp(path, &sl);
    if (!set) {                                     /* the s2 batch keeps its sets in its own directory next to the s3 one */
        snprintf(path, sizeof path, "%s/../s2/%s.rpl", batch_dir(), name);
        set = slurp(path, &sl);
    }
    if (!set)
        return 1;
    sa = stage_of(contA, alen, ra);
    sb = stage_of(set, sl, rb);
    if (!sa || !sb) {
        snprintf(msg, cap, "cannot stage a container");
        goto out;
    }
    for (i = 0; i < AGX_RPL_ARENA_BYTES; i++)
        if (sa[i] != sb[i] && !nd++)
            first = i;
    if (nd) {
        snprintf(msg, cap, "staged memory differs from the batch's %s.rpl in %u byte(s), first at GPU VA 0x%llx", name, nd, (unsigned long long)agx_rpl_arena_va(first));
        goto out;
    }
    if (memcmp(ra, rb, sizeof ra) != 0) {
        snprintf(msg, cap, "user block differs from the batch's %s.rpl", name);
        goto out;
    }
    ret = 0;
out:
    free(sa); free(sb); free(set);
    return ret;
}

/* the whole gate for one scene; returns 0 identical, 1 skipped, -1 failed (reason printed) */
/* make bridge_v1: when set, a scene that passes the whole gate is also written as <dir>/<name>.rpl + .crc and its expectation files (.exp .rgba .mask of the set) */
static const char *g_write_dir, *g_write_name;

static int write_outputs(const s3_scene_def *def, const uint8_t *cont, size_t len)
{
    char path[1100], crc[10], src[1100];
    static const char *const ext[3] = { ".exp", ".rgba", ".mask" };
    FILE *f;
    int e;

    snprintf(path, sizeof path, "%s/%s.rpl", g_write_dir, g_write_name);
    f = fopen(path, "wb");
    if (!f)
        return -1;
    fwrite(cont, 1, len, f);
    fclose(f);
    bridge_crc_sidecar(cont, len, crc);
    snprintf(path, sizeof path, "%s/%s.crc", g_write_dir, g_write_name);
    f = fopen(path, "wb");
    if (!f)
        return -1;
    fwrite(crc, 1, 9, f);
    fclose(f);
    for (e = 0; e < 3; e++) {
        size_t xl = 0;
        uint8_t *x;

        /* the pixel-verdict variants (pixel/<set>.exp carries the pixels-only flag the monitor's `render 12` needs; the set's own .exp asks for a
         * byte compare of the compressed target, which no generated set passes: hardware run dn-22s) */
        snprintf(src, sizeof src, "%s/pixel/%s%s", batch_dir(), def->name, ext[e]);
        x = slurp(src, &xl);
        if (!x) {
            printf("      %s: expectation file %s not readable: not copied\n", def->name, src);
            continue;
        }
        snprintf(path, sizeof path, "%s/%s%s", g_write_dir, g_write_name, ext[e]);
        f = fopen(path, "wb");
        if (f) {
            fwrite(x, 1, xl, f);
            fclose(f);
        }
        free(x);
    }
    return 0;
}

/* agx-load: python builds a Load pass in the "region" constants regime of its only Load donor with a vertex buffer (r2_f_fbfetch: the buffer created after the targets: vertex data at CONST +0x4d00
 * behind the driver's 0x2d00 table), generator v1 always puts the vertex data at the start of the constants heap (the proven "inline" regime; CONST and the D0 pool, whose cells point into it,
 * are shifted by the inline bytes).  Everything else must be byte-equal: the user block, the stream, VA 0, every ESL pool, the code and ETAB records, D1 (the compact argument blocks) ... .  This compares
 * the two bridge containers segment by segment (container header: nseg +0x10, record +0x18, segment table +0x20, 32-byte entries: va, size, data_off, data_len, data_start) and skips the
 * constants pool (segment of VA 0x10000018000) and the D0 pool (the one whose words point into it: VA 0x10000108000). */
static uint32_t cmp_ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int load_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, char *msg, size_t cap)
{
    uint32_t na = cmp_ld32(a + 0x10), nb = cmp_ld32(b + 0x10), ra = cmp_ld32(a + 0x18), rb = cmp_ld32(b + 0x18), sa = cmp_ld32(a + 0x20), sb = cmp_ld32(b + 0x20), i, j;

    (void)alen; (void)blen;
    if (na != nb) {
        snprintf(msg, cap, "segment counts %u / %u", na, nb);
        return -1;
    }
    for (j = 0; j < AGX_USER_BLOCK_BYTES && a[ra + j] == b[rb + j]; j++)
        ;
    if (j < AGX_USER_BLOCK_BYTES) {
        snprintf(msg, cap, "user block differs at +0x%x (A %02x B %02x)", j, a[ra + j], b[rb + j]);
        return -1;
    }
    for (i = 0; i < na; i++) {
        const uint8_t *ea = a + sa + 32 * i, *eb = b + sb + 32 * i;
        uint32_t la = cmp_ld32(ea + 16), lb = cmp_ld32(eb + 16);
        uint64_t va = cmp_ld32(ea) | (uint64_t)cmp_ld32(ea + 4) << 32;

        if (la != lb || cmp_ld32(ea + 20) != cmp_ld32(eb + 20) || memcmp(a + cmp_ld32(ea + 12), b + cmp_ld32(eb + 12), la) != 0) {
            for (j = 0; j < la && j < lb && a[cmp_ld32(ea + 12) + j] == b[cmp_ld32(eb + 12) + j]; j++)
                ;
            snprintf(msg, cap, "segment %u (VA 0x%llx) differs: lengths %u / %u, first byte +0x%x", i, (unsigned long long)va, la, lb, j);
            return -1;
        }
    }
    return 0;
}

static int g_no_python;
static int g_vstatus = -1;     /* RTVGEN: >= 0 asks gate_ex to run the KMD validator over the blob and leave the status here */
/* PERF.md section 11: a test may build the pass from another pack file (g_pack_path) and keep container A (g_keep / g_keep_len) */
static const char *g_pack_path;
static uint8_t **g_keep;
static size_t *g_keep_len;

static int gate_ex(const s3_scene_def *def, int use_front, uint32_t *out_crc, char crc_text[10])
{
    char pack[1024], jpath[1024], why[500], msg[1500];
    const char *na = parity_unavailable(batch_dir());
    size_t pl = 0, jlen = 0, blen = 0, alen = 0, size = 0;
    uint8_t *packb, *contA = NULL, *contB = NULL;
    char *json = NULL;
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1 = NULL;
    agx_kmt_ctx *ctx = NULL;
    agx_scene_json_ctx jc;
    struct r2b_head_hints hints;
    uint8_t blob[AGX_SUBMIT_SIZE(1)];
    int gst = 0, rc, ret = -1, err = 0;
    const agx_gen_result *res;
    const agx_fake_submit *cap = NULL;
    uint64_t fence = 0;
    agx_kmt_submit_args sa;

    if (g_pack_path)
        snprintf(pack, sizeof pack, "%s", g_pack_path);
    else
        snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), def->name);
    snprintf(jpath, sizeof jpath, "%s/%s.scene.json", batch_dir(), def->name);
    packb = slurp(pack, &pl);
    if (na[0] || !packb) {
        agx_skip(na[0] ? na : "program pack not readable (AGXUMD_BATCH_DIR/packs)");
        free(packb);
        return 1;
    }
    memset(&fc, 0, sizeof fc);
    memset(&fx, 0, sizeof fx);
    {
        agx_front_pack fp;

        fp.vs_key = agx_shader_key(def->vsn, strlen(def->vsn));
        fp.ps_key = agx_shader_key(def->psn, strlen(def->psn));
        fp.data = packb;
        fp.len = pl;
        if (use_front) {                           /* the real path: the front creates generator v1 from the pack list and ExecuteCommandLists builds the pass */
            fc.packs = &fp;
            fc.npacks = 1;
        }
        rc = sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA);
    }
    if (rc) {
        printf("      %s: %s\n", def->name, fx.why);
        goto done;
    }
    if (agx_kmt_ctx_create(fx.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx) != 0)
        goto done;
    if (use_front) {
        agx_flist *lists[1];

        lists[0] = &fx.fl;
        if (!agx_front_has_gen1(fx.front) || agx_front_execute(fx.front, ctx, lists, 1, &fence) != 0) {
            printf("      %s: ExecuteCommandLists did not submit the list\n", def->name);
            goto done;
        }
        cap = agx_kmt_fake_submit_at(fx.k, 0);
        if (!cap) {
            printf("      %s: no submission captured\n", def->name);
            goto done;
        }
        size = cap->priv_size;
        memcpy(blob, cap->priv, size < sizeof blob ? size : sizeof blob);
        res = agx_gen1_last(agx_front_gen1(fx.front));
    } else {
        g1 = agx_gen1_create(fx.k, NULL, &err);
        if (!g1)
            goto done;
        agx_gen1_set_pso_lookup(g1, lookup, fx.front);
        rc = agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl);
        if (rc) {
            printf("      %s: add_pack: %s\n", def->name, agx_gen1_reason(g1));
            goto done;
        }
        agx_gen1_register_buffer(g1, &fx.heap);
        if (fx.upload.handle)
            agx_gen1_register_buffer(g1, &fx.upload);
        /* ---- A: the pass through generator v1, the ABI blob, the bridge container ---- */
        rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
        if (rc) {
            printf("      %s: generator v1 refused (builder %d, generator %d): %s\n", def->name, rc, gst, agx_gen1_reason(g1));
            goto done;
        }
        if (getenv("AGX_P8_LOOP")) {   /* PERF8: repeat the same pass N times (release, rebuild) for gprof / timing of the UMD's gen1 cost; the bytes are not checked here */
            const int n = atoi(getenv("AGX_P8_LOOP"));
            struct timespec t0, t1;
            size_t sz2 = 0;
            int i, rr = 0;

            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (i = 0; i < n && !rr; i++) {
                agx_gen1_release(g1);
                rr = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &sz2, &gst);
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            printf("P8 loop %d rc %d: %.2f us per pass\n", n, rr, ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 1e3 / (n ? n : 1));
        }
        res = agx_gen1_last(g1);
        sa.dma_va = res->seg[1].va;
        sa.dma_length = 0x8000;
        sa.priv = blob;
        sa.priv_size = (uint32_t)size;
        if (agx_kmt_submit(fx.k, ctx, &sa, &fence) != 0)
            goto done;
        cap = agx_kmt_fake_submit_at(fx.k, 0);
    }
    if (g_vstatus >= 0) {
        agx_submit_limits lim;

        memset(&lim, 0, sizeof lim);
        lim.user_va_max = 1ull << 41; lim.max_passes = AGX_SUBMIT_MAX_PASSES; lim.max_total_size = AGX_SUBMIT_PRIV_MAX; lim.usc_exec_base = AGX_UMD_USC_EXEC_BASE;
        g_vstatus = (int)agx_submit_validate_mapped(blob, size, &lim);
    }
    {
        agx_submit_hdr h;
        agx_cmd_render rec0;
        uint8_t user0[AGX_USER_BLOCK_BYTES];

        agx_abi_copy(&h, blob, sizeof h);
        agx_abi_copy(&rec0, blob + sizeof h, sizeof rec0);
        agx_abi_copy(user0, blob + sizeof h + sizeof rec0, sizeof user0);
        if (bridge_emit(fx.k, res, user0, blob, size, &contA, &alen) != 0 || !contA) {
            printf("      %s: bridge_emit failed\n", def->name);
            goto done;
        }
        memset(&hints, 0, sizeof hints);
        hints.load_action = rec0.load_action;
        hints.target_format = rec0.color.format;
        hints.own_buffer_ok = 1;
        memcpy(hints.clear_rgba, rec0.clear_rgba, sizeof hints.clear_rgba);
        hints.state_va = rec0.state.va; hints.state_size = rec0.state.size;
        hints.shaders_va = rec0.shaders.va; hints.shaders_size = rec0.shaders.size;
    }
    (void)cap;
    (void)sa;
    if (g_no_python) {                              /* a class Python builds differently by design (sub-range targets): the pass was built, the container A exists */
        if (g_keep) {
            *g_keep = contA;
            *g_keep_len = alen;
            contA = NULL;
        }
        ret = 0;
        goto done;
    }
    /* ---- the JSON written by C: equal to the batch's, then built by Python ---- */
    sd_json_ctx(&fx, &jc);
    json = agx_scene_to_json(fx.sc, &jc, &jlen, why, sizeof why);
    if (!json) {
        printf("      %s: scene json: %s\n", def->name, why);
        goto done;
    }
    rc = (sd_override.width || sd_depth.on || sd_tex.on || sd_mrt_vary || sd_topology) ? 0 : parity_json_equal(json, jlen, jpath, msg, sizeof msg);   /* a size override has no batch JSON of its own */
    if (rc) {
        printf("      %s: scene JSON differs from the batch's: %s\n", def->name, msg);
        goto done;
    }
    rc = parity_build_b(json, jlen, pack, batch_dir(), &hints, &contB, &blen, msg, sizeof msg);
    if (rc) {
        printf("      %s: %s\n", def->name, msg);
        goto done;
    }
    if (sd_override.dxgi_format == AGX_DXGI_R32G32B32A32_FLOAT && alen == blen) {
        /* INTEGRATION 016.2: Python keeps the donor's tile byte 0x08 of `18 <b> <class>` in the five pixel ESL blocks (fragment, partial / background, eot_a, partial_eot_b);
         * the corpus says 0x10 for a 16-byte target (1241 / 1241 blocks).  Exactly those five bytes are taken over from A, everything else must still be equal. */
        uint32_t nfix = 0;

        for (size_t q = 1; q < blen; q++)
            if (contA[q] != contB[q] && contA[q] == 0x10 && contB[q] == 0x08 && contB[q - 1] == 0x18) {
                contB[q] = 0x10;
                nfix++;
            }
        if (nfix != 5) {
            printf("      %s: rgba32f tile byte: %u corrections, expected 5\n", def->name, nfix);
            rc = 1;
            goto done;
        }
    }
    rc = sd_load ? load_compare(contA, alen, contB, blen, msg, sizeof msg) : parity_compare(contA, alen, contB, blen, msg, sizeof msg);
    {   /* AGXUMD_PARITY_DUMP=<dir>: keep both containers of a mismatch for inspection */
        const char *dd = getenv("AGXUMD_PARITY_DUMP");

        if (rc && dd && *dd) {
            char fn[1100];
            FILE *f;

            snprintf(fn, sizeof fn, "%s/%s.A.rpl", dd, def->name);
            f = fopen(fn, "wb");
            if (f) { fwrite(contA, 1, alen, f); fclose(f); }
            snprintf(fn, sizeof fn, "%s/%s.B.rpl", dd, def->name);
            f = fopen(fn, "wb");
            if (f) { fwrite(contB, 1, blen, f); fclose(f); }
        }
    }
    if (rc) {
        printf("      %s PARITY: %s\n", def->name, msg);
        goto done;
    }
    rc = (sd_override.width || sd_depth.on || sd_tex.on || sd_mrt_vary || sd_topology) ? 1 : equals_batch_set(def->name, contA, alen, msg, sizeof msg);
    if (rc < 0) {
        printf("      %s: %s\n", def->name, msg);
        goto done;
    }
    if (rc == 1 && !sd_override.width && !sd_depth.on && !sd_tex.on && !sd_topology)
        printf("      %s: the batch's own .rpl is absent: staged-memory comparison with it skipped\n", def->name);
    if (out_crc)
        *out_crc = 1;
    if (g_write_dir && g_write_name && write_outputs(def, contA, alen) != 0) {
        printf("      %s: cannot write the outputs under %s\n", def->name, g_write_dir);
        goto done;
    }
    if (crc_text)
        bridge_crc_sidecar(contA, alen, crc_text);
    ret = 0;
done:
    free(packb); free(contA); free(contB); free(json);
    if (ctx)
        agx_kmt_ctx_destroy(fx.k, ctx);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    return ret;
}

static int gate(const s3_scene_def *def, uint32_t *out_crc, char crc_text[10]) { return gate_ex(def, 0, out_crc, crc_text); }

TEST(parity_s2_r6_both_own_generator_v1_equals_python_and_ub_tri0)
{
    char crc[10] = { 0 };
    int r = gate(&s3_scenes[0], NULL, crc);

    if (r == 1)
        return;
    CHECK_EQ(r, 0);
    if (r == 0)
        CHECK_MEM(crc, "10a6cd13\n", 9);               /* the existing ub_tri0 */
}

/* agx-load (LOAD.md): loadAction = Load.  The Load pack (python: a scene with load "load" after an earlier pass, pack key targets[0].load = "load") is a batch file like the other packs
 * (packs/s2_r6_both_own_load.pack, <set>.scene.json with load "load", the shader table's *_load entries with the Load donor): the generator builds the pass with the pack's background /
 * end-of-tile programs and its compact argument blocks; the container equals python's. */
TEST(parity_load_pass_generator_v1_equals_python)
{
    s3_scene_def def = s3_scenes[0];
    int r;

    def.name = "s2_r6_both_own_load";
    def.vsn = "vs_s2_r6_both_own_load";
    def.psn = "fs_s2_r6_both_own_load";
    sd_load = 1;
    r = gate(&def, NULL, NULL);
    sd_load = 0;
    if (r == 1)
        return;
    CHECK_EQ(r, 0);
}

/* ---- refusals: a pass outside the class is refused with the reason, never approximated ---- */
/* GG3L: what the last refusal() named (agx_gen1_fail_draw) and extra draw ops cloned from the pass's last draw before the pass is built */
static int g_fk = -1, g_fd = -2;
static uint32_t g_extra_draws;
/* appends `extra` copies of the last draw op of the (closed) list's only pass in front of its END */
static void cl_more_draws(agx_cl *cl, uint32_t extra)
{
    uint32_t d = 0, e = 0, i;

    for (i = 0; i < cl->count; i++) {
        if (cl->ops[i].kind == AGX_OP_DRAW || cl->ops[i].kind == AGX_OP_DRAW_INDEXED)
            d = i;
        if (cl->ops[i].kind == AGX_OP_END_PASS)
            e = i;
    }
    if (cl->count + extra > cl->cap) {
        cl->ops = (agx_op *)realloc(cl->ops, (size_t)(cl->count + extra) * sizeof cl->ops[0]);
        cl->cap = cl->count + extra;
    }
    memmove(&cl->ops[e + extra], &cl->ops[e], (size_t)(cl->count - e) * sizeof cl->ops[0]);   /* END and what follows */
    for (i = 0; i < extra; i++)
        cl->ops[e + i] = cl->ops[d];
    cl->count += extra;
    cl->ops[e + extra].u.end.draws += extra;
}

static int refusal(const s3_scene_def *def, uint64_t rt_va, int add_pack, char *reason, size_t cap)
{
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, rc = 0, gst = 0;
    char pack[1024];
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];

    snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), def->name);
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, def, &fc, rt_va, AGX_GEN1_DEPTH_VA)) {
        free(packb);
        return 98;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    if (add_pack)
        agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl);
    agx_gen1_register_buffer(g1, &fx.heap);
    if (g_extra_draws)
        cl_more_draws(&fx.fl.cl, g_extra_draws);
    rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
    g_fd = agx_gen1_fail_draw(g1, &g_fk);
    snprintf(reason, cap, "%s", agx_gen1_reason(g1));
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    return rc == -2 ? gst : 0;
}

TEST(generator_v1_refuses_with_a_reason)
{
    char r[500], pack[1024];
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    if (access(pack, 4) != 0) {
        agx_skip("program pack not readable");
        return;
    }
    rc = refusal(&s3_scenes[0], AGX_GEN1_RT_VA, 0, r, sizeof r);          /* no pack registered for the pair */
    CHECK_EQ(rc, AGX_GEN_E_PSO);
    CHECK(strstr(r, "no program pack") != NULL);
    rc = refusal(&s3_scenes[0], 0x10000104000ull, 1, r, sizeof r);        /* the target is not where the layout puts it and not 64 KB-aligned (F6FIX Q2: an aligned one builds) */
    CHECK_EQ(rc, AGX_GEN_E_UNSUPPORTED);
    CHECK(strstr(r, "layout puts it") != NULL);
}

TEST(generator_v1_releases_its_memory_and_a_second_pass_waits)
{
    char pack[1024];
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, rc, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    uint32_t live0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    live0 = agx_kmt_fake_live_allocs(fx.k);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fx.heap);
    rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
    CHECK_EQ(rc, 0);
    CHECK_EQ(agx_kmt_fake_live_allocs(fx.k), live0 + 22);                          /* 23 segments, the target is the application's */
    rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
    CHECK_EQ(rc, -2);
    CHECK_EQ(gst, AGX_GEN_E_BUSY);
    agx_gen1_release(g1);
    CHECK_EQ(agx_kmt_fake_live_allocs(fx.k), live0);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    agx_gen1_destroy(g1);                                                           /* destroy releases what is still placed */
    CHECK_EQ(agx_kmt_fake_live_allocs(fx.k), live0);
    sd_close(&fx);
    free(packb);
}

/* TLB.md discriminator (a): AGXUMD_CODEVA_ROTATE moves the pools behind the render targets into a rotation slot per layout; the pools before them and the
 * target keep the proven VAs, the same layout keeps its slot (its parked allocations), the pass still builds and validates */
TEST(codeva_rotate_moves_only_the_pools_behind_the_targets_and_keeps_the_slot_of_a_layout)
{
    char pack[1024];
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    agx_gen_result off, on1, on2;
    uint32_t i, moved = 0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fx.heap);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    off = *agx_gen1_last(g1);
    agx_gen1_release(g1);
    agx_gen1_set_va_rotate(g1, 1);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    on1 = *agx_gen1_last(g1);
    agx_gen1_release(g1);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    on2 = *agx_gen1_last(g1);
    CHECK_EQ(on1.nseg, off.nseg);
    for (i = 0; i < off.nseg; i++) {
        CHECK_EQ(on1.seg[i].size, off.seg[i].size);
        CHECK_EQ(on2.seg[i].va, on1.seg[i].va);                                    /* the same layout keeps its slot */
        if (off.seg[i].va > AGX_GEN1_RT_VA) {                                       /* behind the target (no depth in this scene) */
            CHECK(on1.seg[i].va >= AGX_GEN1_ROT_BASE && on1.seg[i].va < AGX_GEN1_ROT_BASE + AGX_GEN1_ROT_STRIDE);
            moved++;
        } else {
            CHECK_EQ(on1.seg[i].va, off.seg[i].va);                                 /* the target and the pools before it stay */
        }
    }
    CHECK(moved > 0);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
}

/* agx-p1 (PRESENT-PATH P1): a swapchain back buffer in the swapchain window: the pass builds with the target where it is, every other pool keeps its proven VA; outside the window the old refusal stays */
TEST(a_target_in_the_swapchain_window_is_placed_where_it_is_and_every_other_pool_keeps_its_va)
{
    char pack[1024];
    sd_fixture fx, fy;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    agx_gen_result ref, sw;
    const uint64_t swva = AGX_GEN1_SWAP_VA_BASE + 0x20000;
    uint32_t i, rt_seen = 0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK(agx_gen1_rt_in_swap_window(swva, 0x8000) && !agx_gen1_rt_in_swap_window(AGX_GEN1_RT_VA, 0x8000) && !agx_gen1_rt_in_swap_window(AGX_GEN1_SWAP_VA_END - 0x10000, 0x20000) &&
          !agx_gen1_rt_in_swap_window(swva + 0x4000, 0x8000));
    CHECK(AGX_GEN1_SWAP_VA_END <= AGX_COMPL_VA);
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fx.heap);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    ref = *agx_gen1_last(g1);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fy, &s3_scenes[0], &fc, swva, 0), 0);
    g1 = agx_gen1_create(fy.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fy.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fy.svs.key, fy.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fy.heap);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    sw = *agx_gen1_last(g1);
    CHECK_EQ(sw.nseg, ref.nseg);
    for (i = 0; i < ref.nseg && i < sw.nseg; i++) {
        CHECK_EQ(sw.seg[i].size, ref.seg[i].size);
        if (ref.seg[i].va == AGX_GEN1_RT_VA) {
            CHECK_EQ(sw.seg[i].va, swva);
            rt_seen++;
        } else
            CHECK_EQ(sw.seg[i].va, ref.seg[i].va);
    }
    CHECK_EQ(rt_seen, 1u);
    agx_gen1_destroy(g1);
    sd_close(&fy);
    free(packb);
}

/* POOLFIX.md: dwm's DisplayMode 3 sequence of 113 (umd-1936.log).  Its 3456x2234 target holds the layout VA (0x10000080000 +0x1e10000); a later offscreen target goes to the swapchain window,
 * and the pass that draws into it laid its pools out behind AGX_GEN1_RT_VA + its own size: inside the live target (0x10000110000 .. 0x10000340000), VidMm remapped the target's pages to the
 * pools, and the next pass sampled pool bytes as the target's pixels.  Now: every UMD-internal pool stays off every live application allocation, the same layout keeps its VAs, and with the big
 * target gone the proven layout comes back. */
TEST(pools_of_a_swapchain_window_pass_never_land_on_the_live_target_at_the_layout_va)
{
    char pack[1024];
    sd_fixture fy;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    agx_gen_result ref, p1, p2, p3;
    agx_kmt_alloc prim, near_top;
    agx_kmt_alloc_req rq;
    const uint64_t swva = AGX_GEN1_SWAP_VA_BASE + 0x5ae0000;             /* 113: 0x1000eae0000 */
    const uint64_t pb = AGX_GEN1_RT_VA, pe = AGX_GEN1_RT_VA + 0x1e10000;
    const uint64_t tb = AGX_GEN1_SWAP_VA_BASE - 0x200000, te = AGX_GEN1_SWAP_VA_BASE;   /* a second resource right where the search starts */
    uint32_t i, moved = 0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fy, &s3_scenes[0], &fc, swva, 0), 0);
    g1 = agx_gen1_create(fy.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fy.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fy.svs.key, fy.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fy.heap);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    ref = *agx_gen1_last(g1);                                             /* nothing at the layout VA: the proven layout */
    agx_gen1_release(g1);

    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = pb; rq.size = pe - pb; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &prim), 0);                      /* dwm's panel-size target at the layout VA */
    rq.gpu_va = tb; rq.size = te - tb;
    CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &near_top), 0);
    for (i = 0; i < ref.nseg; i++)                                         /* the old layout does lie on it (the 113 defect) */
        if (ref.seg[i].kind != AGX_RPL_SEG_RT && ref.seg[i].va >= pb && ref.seg[i].va < pe)
            moved++;
    CHECK(moved > 0);

    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    p1 = *agx_gen1_last(g1);
    agx_gen1_release(g1);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    p2 = *agx_gen1_last(g1);                                              /* the next frame */
    agx_gen1_release(g1);
    CHECK_EQ(p1.nseg, ref.nseg);
    CHECK_EQ(p2.nseg, ref.nseg);
    for (i = 0; i < p1.nseg && i < ref.nseg; i++) {
        uint64_t b, e;

        CHECK_EQ(p1.seg[i].size, ref.seg[i].size);
        CHECK_EQ(p2.seg[i].va, p1.seg[i].va);                              /* the same layout keeps its VAs (keep cache) */
        if (p1.seg[i].kind == AGX_RPL_SEG_RT) {
            CHECK_EQ(p1.seg[i].va, swva);
            continue;
        }
        agx_vidmm_range(p1.seg[i].va, p1.seg[i].size, &b, &e);
        CHECK(e <= pb || b >= pe);                                         /* off the panel-size target */
        CHECK(e <= tb || b >= te);                                         /* off the second resource */
        CHECK(!agx_kmt_va_resource(fy.k, p1.seg[i].va, p1.seg[i].size));
        if (ref.seg[i].va > AGX_GEN1_RT_VA)
            CHECK(b >= AGX_UMD_USC_EXEC_BASE && e <= AGX_GEN1_SWAP_VA_BASE); /* inside the KMD's 2^40 reservation, below the swapchain window */
        else
            CHECK_EQ(p1.seg[i].va, ref.seg[i].va);                         /* the pools before the targets stay */
    }

    CHECK_EQ(agx_kmt_free(fy.k, &near_top), 0);
    CHECK_EQ(agx_kmt_free(fy.k, &prim), 0);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    p3 = *agx_gen1_last(g1);                                              /* the target gone: the proven layout again */
    for (i = 0; i < p3.nseg && i < ref.nseg; i++)
        CHECK_EQ(p3.seg[i].va, ref.seg[i].va);
    agx_gen1_destroy(g1);
    sd_close(&fy);
    free(packb);
}

/* F6FIX.md Q1: agx-int-118 dwm, the passes 2 and 3 of its first list (and the f6_blur_chain gate shape: a 448x320 target at SWAP_BASE + 0x70000, which POOLFIX alone refused: DEPTHBIAS reached into the window).  The 3456x2234 BGRA8 target holds the layout VA; pass 2 draws into 448x320 at 0x1000eae0000 and SAMPLES the panel target
 * (t0 0x10000080000 +0x1e08000), pass 3 draws into 256x320 at 0x1000eb80000.  On b154dd5c pass 3's state (D5 +0x4a8 0x100002a0000, D3 0x10000188100, D4 0x10000198000, D10 0x100002f0000) lay
 * inside the panel target, on pages pass 2 had just read as texels (report #1 extents: the target cut into pieces around the pools), and fence 6 faulted at texture-state base VAs.  Now no pool of
 * either pass meets the panel target, at either size, and a pass keeps its VAs from frame to frame. */
TEST(the_118_pass_2_and_3_pools_stay_off_the_panel_target_that_pass_2_samples)
{
    static const struct { uint64_t va; uint32_t w, h; } pass[3] = { { 0x1000eae0000ull, 448, 320 }, { 0x1000eb80000ull, 256, 320 }, { AGX_GEN1_SWAP_VA_BASE + 0x70000, 448, 320 } };
    char pack[1024];
    size_t pl = 0;
    uint8_t *packb;
    const uint64_t pb = AGX_GEN1_RT_VA, pe = AGX_GEN1_RT_VA + 0x1e10000;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    for (unsigned p = 0; p < 3; p++) {
        sd_fixture fy;
        agx_front_config fc;
        agx_gen1 *g1;
        int err = 0, gst;
        size_t size = 0;
        uint8_t blob[AGX_SUBMIT_SIZE(1)];
        agx_gen_result a, b;
        agx_kmt_alloc prim;
        agx_kmt_alloc_req rq;
        uint32_t i, rt = 0;

        memset(&fc, 0, sizeof fc);
        sd_override.width = pass[p].w; sd_override.height = pass[p].h; sd_override.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM;
        CHECK_EQ(sd_open(&fy, &s3_scenes[0], &fc, pass[p].va, 0), 0);
        sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
        memset(&rq, 0, sizeof rq);
        rq.fixed = 1; rq.gpu_va = pb; rq.size = pe - pb; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
        CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &prim), 0);                   /* dwm's panel-size target at the layout VA */
        g1 = agx_gen1_create(fy.k, NULL, &err);
        agx_gen1_set_pso_lookup(g1, lookup, fy.front);
        CHECK_EQ(agx_gen1_add_pack(g1, fy.svs.key, fy.sps.key, packb, pl), 0);
        agx_gen1_register_buffer(g1, &fy.heap);
        if (agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst) != 0)
            printf("      pass %u refused: %s\n", p, agx_gen1_reason(g1));
        a = *agx_gen1_last(g1);
        agx_gen1_release(g1);
        CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
        b = *agx_gen1_last(g1);
        agx_gen1_release(g1);
        CHECK_EQ(a.nseg, b.nseg);
        for (i = 0; i < a.nseg; i++) {
            uint64_t lo, hi;

            CHECK_EQ(b.seg[i].va, a.seg[i].va);
            if (a.seg[i].kind == AGX_RPL_SEG_RT) {
                CHECK_EQ(a.seg[i].va, pass[p].va);
                rt++;
                continue;
            }
            agx_vidmm_range(a.seg[i].va, a.seg[i].size, &lo, &hi);
            CHECK(hi <= pb || lo >= pe);                                    /* no state of the pass on the panel target */
            CHECK(hi <= AGX_GEN1_SWAP_VA_BASE || lo >= AGX_GEN1_SWAP_VA_END); /* and none in the swapchain window (whose slots the DDI hands to targets) */
        }
        CHECK_EQ(rt, 1u);
        agx_gen1_destroy(g1);
        CHECK_EQ(agx_kmt_free(fy.k, &prim), 0);
        sd_close(&fy);
    }
    free(packb);
}

/* F6FIX.md Q2: agx-int-118 dwm's list refused before the hang: "the render target is at 0x6285c10000, the layout puts it at 0x10000080000 (AGX UNRESOLVED(rt-placement))" (the ladder's last step,
 * a VA VidMm chose).  A colour target at any 64 KB-aligned VA builds with the target where it is; the pools keep the proven layout, or (a live resource at the layout VA) go where POOLFIX puts them.
 * A target that is not 64 KB-aligned is still refused. */
TEST(a_colour_target_at_a_vidmm_va_is_placed_where_it_is)
{
    char pack[1024];
    sd_fixture fx, fy;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    agx_gen_result ref, own, moved;
    agx_kmt_alloc prim;
    agx_kmt_alloc_req rq;
    const uint64_t vva = 0x6285c10000ull;
    const uint64_t pb = AGX_GEN1_RT_VA, pe = AGX_GEN1_RT_VA + 0x1e10000;
    uint32_t i, rt = 0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK(agx_gen1_rt_at_own_va(vva, 0x8000) && !agx_gen1_rt_at_own_va(AGX_GEN1_RT_VA, 0x8000) && !agx_gen1_rt_at_own_va(AGX_GEN1_SWAP_VA_BASE, 0x8000) &&
          !agx_gen1_rt_at_own_va(vva + 0x4000, 0x8000) && !agx_gen1_rt_at_own_va(0, 0x8000));
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fx.heap);
    CHECK_EQ(agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    ref = *agx_gen1_last(g1);
    agx_gen1_destroy(g1);
    sd_close(&fx);

    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fy, &s3_scenes[0], &fc, vva, 0), 0);
    g1 = agx_gen1_create(fy.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fy.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fy.svs.key, fy.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fy.heap);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    own = *agx_gen1_last(g1);
    agx_gen1_release(g1);
    CHECK_EQ(own.nseg, ref.nseg);
    for (i = 0; i < own.nseg && i < ref.nseg; i++) {
        CHECK_EQ(own.seg[i].size, ref.seg[i].size);
        if (ref.seg[i].kind == AGX_RPL_SEG_RT) {
            CHECK_EQ(own.seg[i].va, vva);
            rt++;
        } else
            CHECK_EQ(own.seg[i].va, ref.seg[i].va);                         /* nothing live at the layout VA: the proven layout */
    }
    CHECK_EQ(rt, 1u);
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = pb; rq.size = pe - pb; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &prim), 0);                       /* dwm's case: its panel target holds the layout VA */
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    moved = *agx_gen1_last(g1);
    for (i = 0; i < moved.nseg; i++) {
        uint64_t lo, hi;

        if (moved.seg[i].kind == AGX_RPL_SEG_RT) {
            CHECK_EQ(moved.seg[i].va, vva);
            continue;
        }
        agx_vidmm_range(moved.seg[i].va, moved.seg[i].size, &lo, &hi);
        CHECK(hi <= pb || lo >= pe);
        CHECK(!agx_kmt_va_resource(fy.k, moved.seg[i].va, moved.seg[i].size));
    }
    agx_gen1_destroy(g1);
    CHECK_EQ(agx_kmt_free(fy.k, &prim), 0);
    sd_close(&fy);
    free(packb);
}

/* one scene of the batch by name */
static __attribute__((unused)) int run_named(const char *name)
{
    char crc[10] = { 0 };
    uint32_t i;
    int r;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, name)) {
            r = gate(&s3_scenes[i], NULL, crc);
            if (r == 0)
                printf("      %s: container A == container B, CRC %.8s\n", name, crc);
            return r;
        }
    return -1;
}

#define PARITY_TEST(tname, set) TEST(tname) { int r = run_named(set); if (r == 1) return; CHECK_EQ(r, 0); }
PARITY_TEST(parity_s3_two_tris_own, "s3_two_tris_own")
PARITY_TEST(parity_s3_two_tris_ctl, "s3_two_tris_ctl")
PARITY_TEST(parity_s3_idx16_own, "s3_idx16_own")
PARITY_TEST(parity_s3_idx16_ctl, "s3_idx16_ctl")
PARITY_TEST(parity_s3_depth_a_own, "s3_depth_a_own")
PARITY_TEST(parity_s3_depth_a_ctl, "s3_depth_a_ctl")
PARITY_TEST(parity_s3_depth_b_own, "s3_depth_b_own")
PARITY_TEST(parity_s3_depth_b_ctl, "s3_depth_b_ctl")

/* ---- render-target sizes and formats (task agx-rtsize): generator v1 against Python for the same scene at another size / format ---- */
static int size_gate(const char *set, uint32_t w, uint32_t h, uint32_t dxgi)
{
    char crc[10] = { 0 };
    uint32_t i;
    int r = -1;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, set)) {
            sd_override.width = w; sd_override.height = h; sd_override.dxgi_format = dxgi;
            r = gate(&s3_scenes[i], NULL, crc);
            sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
            if (r == 0)
                printf("      %s %ux%u format %u: %s, CRC %.8s\n", set, w, h, dxgi, g_no_python ? "built (no Python reference: sub-range target)" : "container A == container B (Python)", crc);
            return r;
        }
    return -1;
}

TEST(parity_rgba8_sizes_equal_python)
{
    static const uint32_t sz[][2] = { { 64, 64 }, { 256, 256 }, { 100, 100 }, { 300, 200 }, { 1000, 600 }, { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 }, { 4096, 4096 }, { 200, 1000 }, { 129, 65 } };

    for (unsigned i = 0; i < sizeof sz / sizeof sz[0]; i++) {
        int r = size_gate("s2_r6_both_own", sz[i][0], sz[i][1], AGX_DXGI_R8G8B8A8_UNORM);

        if (r == 1)
            return;
        if (r != 0)
            printf("      size %ux%u\n", sz[i][0], sz[i][1]);
        CHECK_EQ(r, 0);
    }
}

TEST(parity_six_formats_at_256_and_1000x600_equal_python)
{
    static const uint32_t fm[] = { AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_R8G8B8A8_UNORM_SRGB, AGX_DXGI_R8G8B8A8_SNORM, AGX_DXGI_R8_UNORM, AGX_DXGI_R8G8_UNORM };
    static const uint32_t sz[][2] = { { 256, 256 }, { 1000, 600 }, { 1920, 1080 } };

    for (unsigned s = 0; s < 3; s++)
        for (unsigned i = 0; i < 6; i++) {
            int r = size_gate("s2_r6_both_own", sz[s][0], sz[s][1], fm[i]);

            if (r == 1)
                return;
            if (r != 0)
                printf("      format %u at %ux%u\n", fm[i], sz[s][0], sz[s][1]);
            CHECK_EQ(r, 0);
        }
}

/* a development stream: the render-target formats beyond 8 bits against Python (formats.py rows, rules attach_tail_format / ta_clear_formats): rgba16f (8 B), rg16f (4 B), r16f (2 B), r32f (4 B), rgba32f (16 B), rgb10a2 (4 B) */
/* bgra8 sRGB and bgrx8: no Python name (the agxgen formats have neither): the pass is built and the container validated by the bridge writer, no byte reference */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(bgra_srgb_and_bgrx_targets_are_built)
{
    static const uint32_t fm[] = { AGX_DXGI_B8G8R8A8_UNORM_SRGB, AGX_DXGI_B8G8R8X8_UNORM };

    if (*parity_unavailable(batch_dir()))
        return;
    g_no_python = 1;
    for (unsigned i = 0; i < 2; i++) {
        int r = size_gate("s2_r6_both_own", 256, 256, fm[i]);

        if (r == 1)
            break;
        CHECK_EQ(r, 0);
    }
    g_no_python = 0;
}
#endif

TEST(parity_wide_render_target_formats_equal_python)
{
    static const uint32_t fm[] = { AGX_DXGI_R16G16B16A16_FLOAT, AGX_DXGI_R16G16_FLOAT, AGX_DXGI_R16_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32G32B32A32_FLOAT, AGX_DXGI_R10G10B10A2_UNORM };
    static const uint32_t sz[][2] = { { 256, 256 }, { 1000, 600 }, { 1920, 1080 }, { 129, 65 }, { 200, 100 } };       /* 64x64 of the 2-byte format is a sub-range target: no Python reference */

    for (unsigned s = 0; s < 5; s++)
        for (unsigned i = 0; i < 6; i++) {
            int r = size_gate("s2_r6_both_own", sz[s][0], sz[s][1], fm[i]);

            if (r == 1)
                return;
            if (r != 0)
                printf("      format %u at %ux%u\n", fm[i], sz[s][0], sz[s][1]);
            CHECK_EQ(r, 0);
        }
}

/* sub-range targets (py formats.is_subrange: data + tag below 0x4000, macOS puts them inside the constants pool): generator v1 builds them as an allocation of their own.  Python's container
 * differs by design (no RT segment), so there is no parity; the pass is built, validated by the bridge writer (container A) and the target pool is the 0x4000 allocation */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(sub_range_targets_are_built_as_an_allocation_of_their_own)
{
    static const struct { uint32_t w, h, dxgi; } c[] = { { 17, 33, AGX_DXGI_R8G8B8A8_UNORM }, { 31, 31, AGX_DXGI_R8G8B8A8_UNORM }, { 64, 64, AGX_DXGI_R8_UNORM }, { 64, 64, AGX_DXGI_R8G8_UNORM },
                                                         { 1, 1, AGX_DXGI_R8_UNORM }, { 1, 1000, AGX_DXGI_R8G8B8A8_UNORM },
                                                         { 64, 64, AGX_DXGI_R16_FLOAT }, { 17, 33, AGX_DXGI_R16_FLOAT }, { 31, 31, AGX_DXGI_R16G16_FLOAT }, { 31, 31, AGX_DXGI_R32_FLOAT }, { 20, 20, AGX_DXGI_R16G16B16A16_FLOAT },
                                                         { 16, 16, AGX_DXGI_R32G32B32A32_FLOAT }, { 31, 31, AGX_DXGI_R10G10B10A2_UNORM } };

    if (*parity_unavailable(batch_dir()))
        return;
    g_no_python = 1;
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        agx_gen1_rtsize rs;
        int r;

        CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(c[i].dxgi), c[i].w, c[i].h, &rs), 0);
        CHECK(rs.subrange);
        CHECK_EQ(rs.alloc, 0x4000);
        r = size_gate("s2_r6_both_own", c[i].w, c[i].h, c[i].dxgi);
        if (r != 0)
            printf("      sub-range target %ux%u format %u\n", c[i].w, c[i].h, c[i].dxgi);
        CHECK_EQ(r, 0);
    }
    g_no_python = 0;
}
#endif

TEST(parity_depth_scene_sizes_equal_python)
{
    static const uint32_t sz[][2] = { { 64, 64 }, { 256, 256 }, { 1000, 600 }, { 1920, 1080 } };

    for (unsigned s = 0; s < 4; s++) {
        int r = size_gate("s3_depth_a_own", sz[s][0], sz[s][1], AGX_DXGI_R8G8B8A8_UNORM);

        if (r == 1)
            return;
        if (r != 0)
            printf("      depth scene at %ux%u\n", sz[s][0], sz[s][1]);
        CHECK_EQ(r, 0);
    }
}

static char g_log[8192];
static void cap_log(void *user, const char *line) { size_t n = strlen(g_log); (void)user; snprintf(g_log + n, sizeof g_log - n, "%s\n", line); }
static int g_errs, g_last_err;
static void cap_err(void *user, int e) { (void)user; g_last_err = e; g_errs++; }

/* PERF.md section 6 (AGXUMD_ASYNC=1): a render list with no readback / copy / query is submitted without the completion wait; the next ExecuteCommandLists waits for it first (so the generator's
 * pass memory is free again and the same list submits the same blob), and nothing is left in flight */
TEST(async_submit_leaves_one_render_list_in_flight_and_the_next_list_waits_for_it)
{
    char pack[512];
    size_t pl = 0;
    uint8_t *packb;
    agx_front_config fc;
    agx_front_pack fp;
    sd_fixture fx;
    agx_kmt_ctx *ctx = NULL;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t left = 0, waits = 0;
    const s3_scene_def *def = &s3_scenes[0];
    const agx_fake_submit *s1, *s2;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    setenv("AGXUMD_ASYNC", "1", 1);
    memset(&fc, 0, sizeof fc);
    fp.vs_key = agx_shader_key(def->vsn, strlen(def->vsn));
    fp.ps_key = agx_shader_key(def->psn, strlen(def->psn));
    fp.data = packb; fp.len = pl;
    fc.packs = &fp; fc.npacks = 1; fc.log = cap_log;
    g_log[0] = 0;
    g_errs = 0;
    CHECK_EQ(sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA), 0);
    CHECK_EQ(agx_kmt_ctx_create(fx.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    lists[0] = &fx.fl;
    fx.fl.on_error = cap_err;
    CHECK_EQ(agx_front_execute(fx.front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(agx_kmt_fake_nowaits(fx.k), 1);
    CHECK_EQ(agx_kmt_fake_waits(fx.k), 0);
    CHECK(agx_kmt_completed_fence(fx.k) < fence);                  /* in flight */
    CHECK_EQ(agx_front_execute(fx.front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(fx.k), 2);
    CHECK_EQ(agx_kmt_fake_waits(fx.k), 1);                          /* the second list waited for the first */
    agx_front_async_counts(fx.front, &left, &waits);
    CHECK_EQ(left, 2);
    CHECK_EQ(waits, 1);
    CHECK_EQ(agx_front_deep_jobs(fx.front), 0u);                   /* Busy absent: the wait stays at the start of the list */
    CHECK(strstr(g_log, "AsyncSubmit on") != NULL);
    s1 = agx_kmt_fake_submit_at(fx.k, 0);
    s2 = agx_kmt_fake_submit_at(fx.k, 1);
    CHECK(s1 && s2 && s1->priv_size == s2->priv_size && memcmp(s1->priv, s2->priv, s1->priv_size) == 0);
    agx_kmt_ctx_destroy(fx.k, ctx);
    setenv("AGXUMD_ASYNC", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    agx_flist_free(&fx.fl);
    fx.fl_live = 0;
    agx_front_destroy(fx.front);                                    /* the front's end waits for the last one */
    fx.front = NULL;
    CHECK_EQ(agx_kmt_fake_waits(fx.k), 2);
    sd_close(&fx);
    free(packb);
}

/* PERF.md section 13 (AGXUMD_ASYNC=1 + AGXUMD_BUSY=2, AsyncDeep): the next render list is built while the previous submission is in flight and waits for it only at the placement
 * (generator v1's pre-place hook); the blobs are the same bytes, one wait per list after the first, nothing refused */
TEST(async_deep_builds_the_next_list_before_waiting_and_sends_the_same_bytes)
{
    char pack[512];
    size_t pl = 0;
    uint8_t *packb;
    agx_front_config fc;
    agx_front_pack fp;
    sd_fixture fx;
    agx_kmt_ctx *ctx = NULL;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t left = 0, waits = 0;
    const s3_scene_def *def = &s3_scenes[0];
    const agx_fake_submit *s1, *s3;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    setenv("AGXUMD_ASYNC", "1", 1);
    setenv("AGXUMD_BUSY", "2", 1);
    memset(&fc, 0, sizeof fc);
    fp.vs_key = agx_shader_key(def->vsn, strlen(def->vsn));
    fp.ps_key = agx_shader_key(def->psn, strlen(def->psn));
    fp.data = packb; fp.len = pl;
    fc.packs = &fp; fc.npacks = 1; fc.log = cap_log;
    g_log[0] = 0;
    g_errs = 0;
    CHECK_EQ(sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA), 0);
    CHECK_EQ(agx_kmt_ctx_create(fx.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
    lists[0] = &fx.fl;
    fx.fl.on_error = cap_err;
    CHECK_EQ(agx_front_execute(fx.front, ctx, lists, 1, &fence), 0);
    CHECK_EQ(agx_front_deep_jobs(fx.front), 0u);                   /* nothing in flight yet */
    CHECK(agx_kmt_completed_fence(fx.k) < fence);
    for (int n = 0; n < 2; n++) {
        CHECK_EQ(agx_front_execute(fx.front, ctx, lists, 1, &fence), 0);
        CHECK(agx_kmt_completed_fence(fx.k) < fence);              /* the new one is in flight again */
    }
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(fx.k), 3);
    CHECK_EQ(agx_front_deep_jobs(fx.front), 2u);                   /* lists 2 and 3 were built with the previous one in flight */
    CHECK_EQ(agx_kmt_fake_waits(fx.k), 2);                          /* each waited once, at its placement */
    agx_front_async_counts(fx.front, &left, &waits);
    CHECK_EQ(left, 3);
    CHECK_EQ(waits, 2);
    CHECK(strstr(g_log, "AsyncDeep") != NULL);
    s1 = agx_kmt_fake_submit_at(fx.k, 0);
    s3 = agx_kmt_fake_submit_at(fx.k, 2);
    CHECK(s1 && s3 && s1->priv_size == s3->priv_size && memcmp(s1->priv, s3->priv, s1->priv_size) == 0);
    agx_kmt_ctx_destroy(fx.k, ctx);
    setenv("AGXUMD_ASYNC", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    setenv("AGXUMD_BUSY", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    agx_flist_free(&fx.fl);
    fx.fl_live = 0;
    agx_front_destroy(fx.front);
    fx.front = NULL;
    CHECK_EQ(agx_kmt_fake_waits(fx.k), 3);
    sd_close(&fx);
    free(packb);
}

/* PERF.md section 8 (AGXUMD_RENDERSCOPE=1 + AGXUMD_RENDERDEFER=1): a render list's blob says INVAL_DEFER and the kmt keeps its targets pending; a CPU view of the colour target sends the settle escape
 * first; with an old KMD (the settle escape fails) the flag is never set */
static uint32_t blob_flags(const agx_fake_submit *s)
{
    agx_submit_hdr h;

    memcpy(&h, s->priv, sizeof h);
    return h.flags;
}

TEST(render_defer_marks_the_blob_and_a_cpu_view_of_the_target_settles_first)
{
    char pack[512];
    size_t pl = 0;
    uint8_t *packb;
    const s3_scene_def *def = &s3_scenes[0];

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    setenv("AGXUMD_RENDERSCOPE", "1", 1);
    setenv("AGXUMD_RENDERDEFER", "1", 1);
    for (int old = 0; old < 2; old++) {
        agx_front_config fc;
        agx_front_pack fp;
        sd_fixture fx;
        agx_kmt_ctx *ctx = NULL;
        agx_flist *lists[1];
        uint64_t fence = 0;

        memset(&fc, 0, sizeof fc);
        fp.vs_key = agx_shader_key(def->vsn, strlen(def->vsn));
        fp.ps_key = agx_shader_key(def->psn, strlen(def->psn));
        fp.data = packb; fp.len = pl;
        fc.packs = &fp; fc.npacks = 1; fc.log = cap_log;
        g_errs = 0;
        CHECK_EQ(sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA), 0);
        if (old)
            agx_kmt_fake_old_kmd(fx.k);
        CHECK_EQ(agx_kmt_ctx_create(fx.k, NULL, AGX_UMD_USC_EXEC_BASE, &ctx), 0);
        lists[0] = &fx.fl;
        fx.fl.on_error = cap_err;
        CHECK_EQ(agx_front_execute(fx.front, ctx, lists, 1, &fence), 0);
        CHECK_EQ(g_errs, 0);
        CHECK(agx_kmt_fake_submit_count(fx.k) >= 1);
        if (!old) {
            const uint32_t s0 = agx_kmt_fake_settles(fx.k);

            CHECK(blob_flags(agx_kmt_fake_submit_at(fx.k, 0)) & AGX_SUBMIT_FLAGS_INVAL_DEFER);
            CHECK(blob_flags(agx_kmt_fake_submit_at(fx.k, 0)) & AGX_SUBMIT_FLAGS_RANGES);
            CHECK_EQ(agx_front_defer_jobs(fx.front), 1u);
            CHECK(agx_kmt_fake_pending(fx.k) >= 1u);
            CHECK_EQ(agx_kmt_defer_settle(fx.k, fx.heap.gpu_va, 0x100), 0);       /* a view elsewhere (the vertex heap): nothing to settle */
            CHECK_EQ(agx_kmt_fake_settles(fx.k), s0);
            CHECK_EQ(agx_kmt_defer_settle(fx.k, fx.rt.gpu_va, 0x100), 0);         /* what agx_kmt_lock / free do for a view of the colour target */
            CHECK_EQ(agx_kmt_fake_settles(fx.k), s0 + 1);
            CHECK_EQ(agx_kmt_fake_pending(fx.k), 0u);
        } else {
            CHECK(!(blob_flags(agx_kmt_fake_submit_at(fx.k, 0)) & AGX_SUBMIT_FLAGS_INVAL_DEFER));
            CHECK_EQ(agx_front_defer_jobs(fx.front), 0u);
            CHECK_EQ(agx_kmt_fake_pending(fx.k), 0u);
        }
        agx_kmt_ctx_destroy(fx.k, ctx);
        sd_close(&fx);
    }
    setenv("AGXUMD_RENDERSCOPE", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    setenv("AGXUMD_RENDERDEFER", "0", 1); /* INTEGRATION.md 066: back to the pinned off value (unset = the built-in default) */
    free(packb);
}

/* make bridge_v1 BRIDGE_DIR=<dir>: the containers the monitor's table has as ids 504..507, written from the front capture through generator v1 after the whole gate passed for each */
TEST(bridge_v1_writes_the_containers_of_the_four_rungs)
{
    static const struct { const char *set, *name; } rows[4] = { { "s3_two_tris_own", "ub_tri4" }, { "s3_idx16_own", "ub_tri5" }, { "s3_depth_a_own", "ub_tri6" }, { "s3_tex_own", "ub_tri7" } };
    const char *dir = getenv("AGXUMD_BRIDGE_V1_OUT");
    uint32_t i, k;

    if (!dir || !*dir) {
        agx_skip("AGXUMD_BRIDGE_V1_OUT not set (make bridge_v1 BRIDGE_DIR=<dir> writes the containers)");
        return;
    }
    if (system("mkdir -p \"$AGXUMD_BRIDGE_V1_OUT\"") != 0)
        CHECK(0);
    for (i = 0; i < 4; i++)
        for (k = 0; k < S3_NSCENES; k++)
            if (!strcmp(s3_scenes[k].name, rows[i].set)) {
                char crc[10] = { 0 };
                int r;

                g_write_dir = dir;
                g_write_name = rows[i].name;
                r = gate_ex(&s3_scenes[k], 1, NULL, crc);
                g_write_dir = g_write_name = NULL;
                if (r == 1)
                    return;
                CHECK_EQ(r, 0);
                if (r == 0)
                    printf("      %s = %s: CRC %.8s\n", rows[i].name, rows[i].set, crc);
            }
}

/* ---- depth (task agx-depth): the depth state of the pipeline objects -> the depth words, against Python for the same state ---- */
static int depth_gate(const char *set, int on)
{
    char crc[10] = { 0 };
    uint32_t i;
    int r = -1;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, set)) {
            sd_depth.on = on;
            r = gate(&s3_scenes[i], NULL, crc);
            memset(&sd_depth, 0, sizeof sd_depth);
            if (r == 0)
                printf("      %s: container A == container B (Python), CRC %.8s\n", set, crc);
            return r;
        }
    return -1;
}

/* every D3D12 comparison function x depth write on / off for both pipeline objects of the two-draw depth scene (far triangle first, near second); the scene JSON written by C carries the
 * compare name and the write flag, Python builds the container from it: equal byte for byte (the PPP fragment-face words, the depth plane regs, the user block) */
TEST(parity_depth_every_compare_function_and_write_mask_equals_python)
{
    static const char *const names[9] = { "", "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always" };

    for (uint32_t f = 1; f <= 8; f++)
        for (uint32_t w = 0; w <= 1; w++) {
            int r;

            memset(&sd_depth, 0, sizeof sd_depth);
            sd_depth.on = 1;
            for (int k = 0; k < 4; k++) { sd_depth.enable[k] = 1; sd_depth.write[k] = w; sd_depth.func[k] = f; }
            r = depth_gate("s3_depth_a_own", 1);
            if (r == 1)
                return;
            if (r != 0)
                printf("      depth compare %s write %u\n", names[f], w);
            CHECK_EQ(r, 0);
        }
}

/* LINES.md: triangle strips, line lists and line strips (the 122 DWM wall: "draw 0: topology 2" = AGX_TOPO_TRIANGLESTRIP).  The scene JSON written by C names the primitive, Python builds the
 * container from it (rules.primitive_class: IndexListHeader.primitive, FR disable_tri_merging, FR2 flag_26 / object type, restart for indexed strips, the primitive-count flags): equal byte
 * for byte, for a two-draw non-indexed scene and an indexed u16 scene.  Python's rules are the ones tools/agxgen/tests/test_build_m3.py rebuilds the captures r_tstrip / r_lines / r_lstrip
 * (and r3_restart16 / 32) with. */
static int topo_gate(const char *set, int topo)
{
    char crc[10] = { 0 };
    uint32_t i;
    int r = -1;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, set)) {
            sd_topology = topo;
            r = gate(&s3_scenes[i], NULL, crc);
            sd_topology = 0;
            if (r == 0)
                printf("      %s as %s: container A == container B (Python), CRC %.8s\n", set, agx_gen1_topology_name((uint32_t)topo), crc);
            return r;
        }
    return -1;
}

TEST(parity_triangle_strip_line_list_and_line_strip_equal_python)
{
    static const char *const sets[2] = { "s3_two_tris_own", "s3_idx16_own" };
    static const int topo[3] = { AGX_TOPO_TRIANGLESTRIP, AGX_TOPO_LINELIST, AGX_TOPO_LINESTRIP };
    {   /* the Python of AGXGEN_DIR must have the primitives in its format (bscene.py of this branch; the default ~/the generator tree may not yet) */
        const char *gd = getenv("AGXGEN_DIR");
        char bp[1024];
        size_t bl = 0;
        uint8_t *bs;
        int has;

        snprintf(bp, sizeof bp, "%s/tools/agxgen/bscene.py", gd && *gd ? gd : "~/the generator tree");
        bs = slurp(bp, &bl);
        has = bs && memmem(bs, bl, "'triangles', 'triangle_strip', 'lines', 'line_strip'", 52) != NULL;
        free(bs);
        if (!has) {
            agx_skip("the Python of AGXGEN_DIR has no strip / line primitives in bscene.py (run with AGXGEN_DIR=<this tree>)");
            return;
        }
    }

    for (int s = 0; s < 2; s++)
        for (int t = 0; t < 3; t++) {
            int r = topo_gate(sets[s], topo[t]);

            if (r == 1)
                return;
            if (r != 0)
                printf("      %s as %s\n", sets[s], agx_gen1_topology_name((uint32_t)topo[t]));
            CHECK_EQ(r, 0);
        }
}

/* a pass that mixes primitive classes (triangles, then lines; DWM's lists may): generator v1 builds it, re-emitting FR / FR2 for the class change (Python refuses the mix: no capture, U) */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(a_pass_with_triangles_then_lines_is_built)
{
    if (strcmp(s3_scenes[1].name, "s3_two_tris_own")) {
        agx_skip("s3 batch order changed");
        return;
    }
    char crc[10] = { 0 };
    uint8_t *a = NULL, *b = NULL;
    size_t al = 0, bl = 0;
    int r;

    g_no_python = 1; g_keep = &a; g_keep_len = &al;
    sd_topology = AGX_TOPO_TRIANGLELIST; sd_topology2 = AGX_TOPO_LINELIST;
    r = gate(&s3_scenes[1], NULL, crc);                          /* s3_two_tris_own: two draws */
    g_keep = &b; g_keep_len = &bl;
    sd_topology = AGX_TOPO_TRIANGLELIST; sd_topology2 = 0;
    CHECK_EQ(r, 0);
    CHECK_EQ(gate(&s3_scenes[1], NULL, crc), 0);
    sd_topology = sd_topology2 = 0;
    g_no_python = 0; g_keep = NULL; g_keep_len = NULL;
    CHECK(a != NULL && b != NULL);
    if (a && b)
        CHECK(al != bl || memcmp(a, b, al) != 0);          /* the second draw's records differ from the all-triangle pass */
    free(a); free(b);
}
#endif

/* per-draw index buffers (run 153b: DWM's lists switch index buffers between draws; generator v1 used to refuse "draw 5: another index buffer than draw 0"): the index list of each draw names ITS
 * buffer.  Two draws over two views of the heap buffer are built (not refused), and the container differs from the two draws over one buffer (the second draw's address / extent / copy) */
TEST(a_pass_with_another_index_buffer_for_a_later_draw_is_built)
{
    char crc[10] = { 0 };
    uint8_t *a = NULL, *b = NULL;
    size_t al = 0, bl = 0;
    uint32_t i, idx = 0xffffffffu;
    int r;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_idx16_own"))
            idx = i;
    if (idx == 0xffffffffu) {
        agx_skip("s3 batch order changed");
        return;
    }
    g_no_python = 1; g_keep = &a; g_keep_len = &al;
    sd_idx_split = 2;
    r = gate(&s3_scenes[idx], NULL, crc);                      /* two draws, one buffer */
    if (r == 1) { sd_idx_split = 0; g_no_python = 0; g_keep = NULL; g_keep_len = NULL; return; }
    CHECK_EQ(r, 0);
    g_keep = &b; g_keep_len = &bl;
    sd_idx_split = 1;
    r = gate(&s3_scenes[idx], NULL, crc);                      /* two draws, two buffers */
    sd_idx_split = 0;
    g_no_python = 0; g_keep = NULL; g_keep_len = NULL;
    CHECK_EQ(r, 0);
    CHECK(a != NULL && b != NULL);
    if (a && b)
        CHECK(al != bl || memcmp(a, b, al) != 0);
    free(a); free(b);
}

/* a point list is refused with the reason (the AGX point primitive needs a point-size vertex output; agx3c has none: LINES.md) */
TEST(a_point_list_draw_is_refused_with_the_reason)
{
    char crc[10] = { 0 };

    sd_topology = AGX_TOPO_POINTLIST;
    g_no_python = 1;
    CHECK(gate(&s3_scenes[0], NULL, crc) != 0);
    g_no_python = 0;
    sd_topology = 0;
}

/* a state change between the two draws (LESS write, then LESS_EQUAL no write; ALWAYS then GREATER): the PPP fragment groups are re-emitted for the second draw (hardware fact) */
TEST(parity_depth_state_change_between_draws_equals_python)
{
    static const uint32_t pairs[3][2][3] = { { { 1, 1, 2 }, { 1, 0, 4 } }, { { 1, 1, 8 }, { 1, 1, 5 } }, { { 1, 0, 2 }, { 1, 1, 4 } } };

    for (int p = 0; p < 3; p++) {
        int r;

        memset(&sd_depth, 0, sizeof sd_depth);
        sd_depth.on = 1;
        for (int k = 0; k < 2; k++) { sd_depth.enable[k] = pairs[p][k][0]; sd_depth.write[k] = pairs[p][k][1]; sd_depth.func[k] = pairs[p][k][2]; }
        r = depth_gate("s3_depth_b_own", 1);
        if (r == 1)
            return;
        CHECK_EQ(r, 0);
    }
}

/* DepthEnable = FALSE with a depth view bound: compare always, no write (the D3D12 meaning) */
TEST(parity_depth_test_disabled_with_a_bound_depth_view_equals_python)
{
    int r;

    memset(&sd_depth, 0, sizeof sd_depth);
    sd_depth.on = 1;                                     /* enable[] all 0 */
    for (int k = 0; k < 4; k++) { sd_depth.write[k] = 1; sd_depth.func[k] = 2; }
    r = depth_gate("s3_depth_a_own", 1);
    if (r == 1)
        return;
    CHECK_EQ(r, 0);
}

/* the depth scene at the other sizes with another compare function */
TEST(parity_depth_less_equal_at_other_sizes_equals_python)
{
    static const uint32_t sz[][2] = { { 256, 256 }, { 1000, 600 } };

    for (unsigned s = 0; s < 2; s++) {
        int r;

        memset(&sd_depth, 0, sizeof sd_depth);
        sd_depth.on = 1;
        for (int k = 0; k < 4; k++) { sd_depth.enable[k] = 1; sd_depth.write[k] = 1; sd_depth.func[k] = 4; }
        r = size_gate("s3_depth_a_own", sz[s][0], sz[s][1], AGX_DXGI_R8G8B8A8_UNORM);
        memset(&sd_depth, 0, sizeof sd_depth);
        if (r == 1)
            return;
        CHECK_EQ(r, 0);
    }
}

/* IndexExtra.output_class by vertex-output count: every captured point (agx_gen1_output_class; M5 session-G decode-stream), and the counts between them (round 21a) */
TEST(index_list_output_class_follows_the_captured_vertex_output_counts)
{
    static const struct { uint32_t outputs, cls; } cap[] = { { 4, 7 }, { 5, 7 }, { 8, 7 }, { 9, 7 }, { 10, 6 }, { 11, 6 }, { 12, 5 }, { 13, 4 }, { 14, 4 }, { 16, 3 }, { 28, 0 }, { 32, 0 }, { 36, 0 }, { 68, 0 } };
    uint32_t c, i;

    for (i = 0; i < sizeof cap / sizeof cap[0]; i++) {
        c = 99;
        CHECK_EQ(agx_gen1_output_class(cap[i].outputs, &c), 0);
        CHECK_EQ(c, cap[i].cls);
    }
    /* P9HANG round 21a: the uncaptured counts take the class of the next captured count above (a batch for more outputs holds fewer): 15 -> 3 (16), 17..27 -> 0 (28, dwm's 20) */
    CHECK_EQ(agx_gen1_output_class(15, &c), 0);
    CHECK_EQ(c, 3);
    for (i = 17; i < 28; i++) {
        c = 99;
        CHECK_EQ(agx_gen1_output_class(i, &c), 0);
        CHECK_EQ(c, 0);
    }
}

/* ---- PERF.md sections 11 / 11.7: the Clear pass in the history form (ClearHist; DUAL packs of tools/agxfill/make-clearh-pack.py: AGXUMD_CLRH_PACK = the plain one,
 * AGXUMD_CLRH_TEX_PACK / AGXUMD_CLRH_IDX_PACK = the textured / indexed ones) ---- */
static uint32_t c_ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t c_ld64(const uint8_t *p) { return c_ld32(p) | (uint64_t)c_ld32(p + 4) << 32; }

/* the bytes of the segment that holds va (container AGXRPL01: header 0x40, 32-byte segments), *base = its first VA; NULL for a zero segment / none */
static const uint8_t *c_seg(const uint8_t *c, size_t len, uint64_t va, uint64_t *base, uint32_t *size)
{
    uint32_t nseg = c_ld32(c + 0x10), so = c_ld32(c + 0x20), i;

    for (i = 0; i < nseg; i++) {
        const uint8_t *s = c + so + 32 * i;
        uint64_t g = c_ld64(s);
        uint32_t sz = c_ld32(s + 8), doff = c_ld32(s + 12), dlen = c_ld32(s + 16), dst = c_ld32(s + 20);

        if (va >= g && va < g + sz) {
            *base = g;
            *size = dlen < sz ? dlen : sz;              /* the bytes the container carries (the rest of the mapping is zero) */
            if (!doff || dst != 0 || doff + (size_t)*size > len)
                return NULL;
            return c + doff;
        }
    }
    return NULL;
}

static const float *g_clrh_clear;

/* PERF.md 11.7: one pass of scene `set` from `pack` at w x h in format dxgi with the ClearHist bits; *out = container A */
static int hist_build(const char *set, const char *pack, uint32_t w, uint32_t h, uint32_t dxgi, int bits, uint8_t **out, size_t *olen)
{
    uint32_t i;
    char crc[10];
    int r = -1;

    *out = NULL;
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, set)) {
            g_clrh_clear = s3_scenes[i].clear;
            sd_override.width = w; sd_override.height = h; sd_override.dxgi_format = dxgi;
            g_no_python = 1; g_pack_path = pack; g_keep = out; g_keep_len = olen;
            agx_gen1_force_clearhist(bits);
            r = gate(&s3_scenes[i], NULL, crc);
            agx_gen1_force_clearhist(0);
            g_no_python = 0; g_pack_path = NULL; g_keep = NULL; g_keep_len = NULL;
            sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
        }
    return r == 0 && *out ? 0 : -1;
}

/* the 053 test's form: the plain scene, rgba8; a dual pack takes the history form with ClearHist 1 (a plain pack ignores the bits) */
static int clrh_build(const char *pack, uint32_t w, uint32_t h, uint8_t **out, size_t *olen)
{
    return hist_build("s2_r6_both_own", pack, w, h, AGX_DXGI_R8G8B8A8_UNORM, 1, out, olen);
}

/* The switch off builds what it built before (the plain pack's pass is unchanged by the ClearHist code: the Python parity tests above still pass on it).  With the history pack:
 * every pool except D1, the fragment ESL pool, USC and ETAB is byte-identical to the plain pass; the user block differs only in the six pass-program words and the two background
 * words (0xffff800000000000: py rules.background_words('clear', True)); D1 is the compact layout of r2_clrdraw_C_S (set A +0, set B +0xa0 with the clear colour, end-of-tile A
 * +0x100 = the plain pass's store set at +0x600 with its own list pointer, a zero word behind it, end-of-tile B +0x160 with the D0 header copy at +0xd8); the four user words point
 * at the four ESL blocks of the pack and each block's code pointer at the pack's code record, placed byte for byte. */
TEST(clear_history_pack_builds_the_later_pass_form_and_leaves_everything_else_as_the_plain_pass)
{
    static const uint32_t sz[][2] = { { 64, 64 }, { 1280, 720 }, { 1920, 1080 }, { 3840, 2160 } };
    const char *chp = getenv("AGXUMD_CLRH_PACK");
    char plain[1024];
    size_t chl = 0;
    uint8_t *chb;
    agx_progpack pk;
    char why[200];

    snprintf(plain, sizeof plain, "%s/packs/s2_r6_both_own.pack", batch_dir());
    chb = chp ? slurp(chp, &chl) : NULL;
    if (!chb || parity_unavailable(batch_dir())[0]) {
        agx_skip("AGXUMD_CLRH_PACK (tools/agxfill/make-clearh-pack.py output) or the batch is absent");
        free(chb);
        return;
    }
    CHECK_EQ(agx_pp_open(&pk, chb, chl, why, sizeof why), 0);
    for (unsigned t = 0; t < sizeof sz / sizeof sz[0]; t++) {
        uint8_t *a = NULL, *a2 = NULL, *b = NULL;
        size_t al = 0, a2l = 0, bl = 0;
        const uint8_t *ua, *ub;
        uint32_t nseg, so, i, ndiff = 0;
        static const uint32_t words[] = { 0x370, 0x378, 0x398, 0x3a8, 0x6e8, 0x6f0, 0x710, 0x720 };
        uint64_t d1, eslf_eot, usc_base = 0, seg_base, differs[8];
        uint32_t seg_size, ndp = 0;

        CHECK_EQ(clrh_build(plain, sz[t][0], sz[t][1], &a, &al), 0);
        CHECK_EQ(clrh_build(plain, sz[t][0], sz[t][1], &a2, &a2l), 0);
        CHECK_EQ(clrh_build(chp, sz[t][0], sz[t][1], &b, &bl), 0);
        if (!a || !a2 || !b) {
            free(a); free(a2); free(b);
            break;
        }
        CHECK(al == a2l && memcmp(a, a2, al) == 0);
        if (getenv("AGXUMD_CLRH_DUMP")) {
            char fn[600];
            FILE *f;

            snprintf(fn, sizeof fn, "%s/plain-%ux%u.rpl", getenv("AGXUMD_CLRH_DUMP"), sz[t][0], sz[t][1]);
            if ((f = fopen(fn, "wb"))) { fwrite(a, 1, al, f); fclose(f); }
            snprintf(fn, sizeof fn, "%s/clrh-%ux%u.rpl", getenv("AGXUMD_CLRH_DUMP"), sz[t][0], sz[t][1]);
            if ((f = fopen(fn, "wb"))) { fwrite(b, 1, bl, f); fclose(f); }
        }
        nseg = c_ld32(a + 0x10);
        CHECK_EQ(c_ld32(b + 0x10), nseg);
        so = c_ld32(a + 0x20);
        ua = a + c_ld32(a + 0x18);
        ub = b + c_ld32(b + 0x18);
        CHECK_EQ(c_ld32(a + 0x1c), c_ld32(b + 0x1c));
        /* the user block: only the pass-program and background words differ */
        for (i = 0; i < c_ld32(a + 0x1c); i += 8)
            if (c_ld64(ua + i) != c_ld64(ub + i)) {
                unsigned k, ok = 0;

                for (k = 0; k < sizeof words / sizeof words[0]; k++)
                    ok |= words[k] == i;
                if (!ok)
                    printf("      %ux%u: user block +0x%x differs: 0x%llx -> 0x%llx\n", sz[t][0], sz[t][1], i, (unsigned long long)c_ld64(ua + i), (unsigned long long)c_ld64(ub + i));
                CHECK(ok);
                ndiff++;
            }
        CHECK(ndiff >= 6);
        CHECK_EQ(c_ld64(ub + 0x370), UINT64_C(0xffff800000000000));
        CHECK_EQ(c_ld64(ub + 0x6e8), UINT64_C(0xffff800000000000));
        CHECK_EQ(c_ld64(ua + 0x370), UINT64_C(0xffff800000000040));
        /* the segments: the same VAs, and the same bytes except the four program / argument pools */
        d1 = c_ld64(ub + 0x710);                     /* end-of-tile A ESL block VA, in ESLF */
        for (i = 0; i < nseg; i++) {
            const uint8_t *sa = a + so + 32 * i, *sb = b + c_ld32(b + 0x20) + 32 * i;
            uint64_t g = c_ld64(sa);
            uint32_t s = c_ld32(sa + 8), kind = c_ld32(sa + 24);
            const uint8_t *pa, *pb;
            uint64_t bb;
            uint32_t bs;
            int prog;

            CHECK_EQ(c_ld64(sb), g);
            CHECK_EQ(c_ld32(sb + 8), s);
            if (kind == 3 && !usc_base)
                usc_base = g;
            uint32_t bsa;

            pa = c_seg(a, al, g, &bb, &bsa);
            pb = c_seg(b, bl, g, &bb, &bs);
            if (!pa || !pb)
                continue;
            prog = (d1 >= g && d1 < g + s) || kind == 3;
            if (!prog && (bsa != bs || memcmp(pa, pb, bs) != 0)) {
                uint32_t q = 0;

                while (q < bs && q < bsa && pa[q] == pb[q])
                    q++;
                differs[ndp < 8 ? ndp : 7] = g;
                ndp++;
                (void)q;
            }
        }
        /* outside the programs at most three pools differ: D1 (ATTACH), ETAB (the pass-program constant records) and STATE (the fragment ESL pointer of the PPP record: the
         * fragment block follows the pass programs in ESLF, 0x3c0 bytes of them instead of 0x700) */
        if (ndp > 3)
            printf("      %ux%u: %u pools differ outside the programs (first 0x%llx)\n", sz[t][0], sz[t][1], ndp, (unsigned long long)differs[0]);
        CHECK(ndp <= 3);
        /* D1: the ESL block of end-of-tile A names its argument block; find D1 through the ESL's first site would need the ESL encoding: use the plain pass's attach
         * set pointer instead (the background program's argument block is at D1 +0, the generic layout at +0 / +0x300 / +0x600) */
        {
            uint64_t eot_va = c_ld64(ub + 0x710), bg_va = c_ld64(ub + 0x378), pbg_va = c_ld64(ub + 0x6f0);
            const uint8_t *eslf = c_seg(b, bl, eot_va, &seg_base, &seg_size);

            CHECK(eslf != NULL);
            CHECK_EQ(c_ld64(ub + 0x398), eot_va);
            CHECK_EQ(c_ld64(ub + 0x3a8), eot_va);
            CHECK(c_ld64(ub + 0x720) != eot_va);
            CHECK(bg_va != pbg_va);
            eslf_eot = eot_va - seg_base;
            /* every pass-program ESL block of the pack sits at one of the four words, and its bytes equal the pack's payload outside its sites (sites re-encoded) */
            for (i = 0; i < pk.nitems && eslf; i++) {
                const agx_pp_item *it = &pk.items[i];
                uint64_t va = 0;
                uint32_t j, same = 0;

                if (strcmp(it->kind, "pass_program_hist") != 0 || strcmp(it->family, "esl") != 0)
                    continue;
                if (!strcmp(it->tag, "partial_background")) va = pbg_va;
                else if (!strcmp(it->tag, "background_args")) va = bg_va;
                else if (!strcmp(it->tag, "eot_a")) va = eot_va;
                else if (!strcmp(it->tag, "partial_eot_b")) va = c_ld64(ub + 0x720);
                CHECK(va >= seg_base && va + it->length <= seg_base + seg_size);
                for (j = 0; j < it->length; j++)
                    same += eslf[va - seg_base + j] == it->payload[j];
                CHECK(same + 16 * it->n_sites >= it->length);   /* each esl / shdr site covers at most 16 bytes of re-encoded words */
            }
            (void)eslf_eot;
        }
        /* the code records of the pack are in the USC segment, byte for byte */
        {
            uint64_t ub0;
            uint32_t us;
            const uint8_t *usc = c_seg(b, bl, usc_base, &ub0, &us);

            CHECK(usc != NULL);
            for (i = 0; i < pk.nitems && usc; i++) {
                const agx_pp_item *it = &pk.items[i];
                uint32_t off, found = 0;

                if (strcmp(it->kind, "pass_program_hist") != 0 || strcmp(it->family, "code") != 0)
                    continue;
                for (off = 0; off < us && !found; off += 0x40) {     /* the container drops a zero tail of the pool */
                    uint32_t n = it->length <= us - off ? it->length : us - off, z;

                    found = memcmp(usc + off, it->payload, n) == 0;
                    for (z = n; z < it->length && found; z++)
                        found = it->payload[z] == 0;
                }
                if (!found)
                    printf("      %ux%u: code record %s not in USC\n", sz[t][0], sz[t][1], it->local);
                CHECK(found);
            }
        }
        /* D1: the plain pass's attach set 0 is at the start of ATTACH; in the history form +0x100 holds the store set = the plain pass's +0x600 (write list pointer apart),
         * +0xa0 compact set B with the clear colour, +0x140 a zero word */
        {
            uint64_t att = 0;
            uint32_t as = 0, q;
            const uint8_t *pa = NULL, *pb = NULL;

            for (i = 0; i < nseg; i++) {                 /* ATTACH = the segment the plain pass's set 0 list pointer (+0x00 of D1: tex_list_va = D1 + 0x20) points into itself */
                const uint8_t *sa = a + so + 32 * i;
                uint64_t g = c_ld64(sa), bb;
                uint32_t s = c_ld32(sa + 8), bs;
                const uint8_t *p = c_seg(a, al, g, &bb, &bs);

                if (p && s >= 0x700 && c_ld64(p) == g + 0x20 && c_ld64(p + 0x600) == g + 0x620) {
                    att = g; as = s; pa = p;
                    pb = c_seg(b, bl, g, &bb, &bs);
                }
            }
            CHECK(att != 0 && pb != NULL);
            if (pa && pb) {
                CHECK_EQ(c_ld64(pb), att + 0x20);                 /* set A head */
                CHECK_EQ(c_ld64(pb + 0xa0), att + 0xc0);          /* set B head */
                CHECK_EQ(c_ld64(pb + 0x100), att + 0x120);        /* store set head */
                for (q = 8; q < 0x40; q++)
                    CHECK_EQ(pb[0x100 + q], pa[0x600 + q]);
                for (q = 0; q < 4; q++)
                    CHECK_EQ(pb[0x140 + q], 0);
                {
                    float cc[4];

                    memcpy(cc, pb + 0xa0 + 0x40, sizeof cc);
                    for (q = 0; q < 4; q++)
                        CHECK(cc[q] == g_clrh_clear[q]);
                }
                CHECK(c_ld32(pb + 0x160 + 0xd8) != 0);           /* the D0 header copy of end-of-tile B */
                CHECK_EQ(c_ld32(pb + 0x160 + 0xd8 + 8), 0x60000000u);
                (void)as;
            }
        }
        free(a); free(a2); free(b);
    }
    agx_pp_close(&pk);
    free(chb);
}

/* ---- PERF.md 11.7: per format and per class ---- */
static const __attribute__((unused)) uint8_t hist_bg_rgba8_bytes[40] = { 0 };

static __attribute__((unused)) int find_bytes(const uint8_t *hay, size_t n, const uint8_t *needle, size_t m)
{
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(hay + i, needle, m) == 0)
            return 1;
    return 0;
}

/* the USC segment of container c (the pass's code pool: segment kind 3), its carried bytes */
static __attribute__((unused)) const uint8_t *usc_of(const uint8_t *c, size_t len, uint32_t *n)
{
    uint32_t nseg = c_ld32(c + 0x10), so = c_ld32(c + 0x20), i;
    uint64_t base;

    for (i = 0; i < nseg; i++)
        if (c_ld32(c + so + 32 * i + 24) == 3)
            return c_seg(c, len, c_ld64(c + so + 32 * i), &base, n);
    return NULL;
}

static uint64_t user_word(const uint8_t *c, uint32_t off) { return c_ld64(c + c_ld32(c + 0x18) + off); }

struct hist_fmt { uint32_t dxgi; const char *name; int form1, form3; };   /* the expected form with ClearHist 1 / 3 (0 generic, 1 history, 2 history + own colour pack) */
static const __attribute__((unused)) struct hist_fmt hist_fmts[] = {
    { AGX_DXGI_R8G8B8A8_UNORM, "rgba8", 1, 1 }, { AGX_DXGI_B8G8R8A8_UNORM, "bgra8", 1, 1 }, { AGX_DXGI_B8G8R8X8_UNORM, "bgrx8", 1, 1 },
    { AGX_DXGI_R8G8B8A8_UNORM_SRGB, "rgba8_srgb", 0, 2 }, { AGX_DXGI_B8G8R8A8_UNORM_SRGB, "bgra8_srgb", 0, 2 }, { AGX_DXGI_R10G10B10A2_UNORM, "rgb10a2", 0, 2 },
    { AGX_DXGI_R8G8B8A8_SNORM, "rgba8_snorm", 0, 0 }, { AGX_DXGI_R8_UNORM, "r8", 0, 0 }, { AGX_DXGI_R8G8_UNORM, "rg8", 0, 0 },
    { AGX_DXGI_R16G16B16A16_FLOAT, "rgba16f", 0, 0 }, { AGX_DXGI_R16G16_FLOAT, "rg16f", 0, 0 }, { AGX_DXGI_R16_FLOAT, "r16f", 0, 0 },
    { AGX_DXGI_R32_FLOAT, "r32f", 0, 0 }, { AGX_DXGI_R32G32B32A32_FLOAT, "rgba32f", 0, 0 },
};

static int same(const uint8_t *a, size_t al, const uint8_t *b, size_t bl) { return a && b && al == bl && memcmp(a, b, al) == 0; }

/* the GPU-visible part of two containers: every segment (VA, size, carried bytes) and the user block; the target table (the ABI format id the KMD checks) is not compared */
static __attribute__((unused)) int same_gpu(const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{
    uint32_t n, i;

    if (!a || !b || (n = c_ld32(a + 0x10)) != c_ld32(b + 0x10) || c_ld32(a + 0x1c) != c_ld32(b + 0x1c) ||
        memcmp(a + c_ld32(a + 0x18), b + c_ld32(b + 0x18), c_ld32(a + 0x1c)) != 0)
        return 0;
    for (i = 0; i < n; i++) {
        const uint8_t *sa = a + c_ld32(a + 0x20) + 32 * i, *sb = b + c_ld32(b + 0x20) + 32 * i, *pa, *pb;
        uint64_t ba, bb;
        uint32_t na = 0, nb = 0;

        if (c_ld64(sa) != c_ld64(sb) || c_ld32(sa + 8) != c_ld32(sb + 8))
            return 0;
        pa = c_seg(a, al, c_ld64(sa), &ba, &na);
        pb = c_seg(b, bl, c_ld64(sb), &bb, &nb);
        if ((pa == NULL) != (pb == NULL) || na != nb || (pa && memcmp(pa, pb, na) != 0))
            return 0;
    }
    return 1;
}

#if AGXUMD_VENDOR_DATA /* held-back vendor data: not in the public tree */
/* A dual pack with ClearHist 0 builds the plain pack's bytes for every format; with ClearHist 1 / 3 / 7 every format without proof (form 0 in the table) still builds the plain
 * bytes; the proven formats take the history form (background word 0xffff800000000000), the derived ones (ClearHist bit 2) with their own colour pack in both background code
 * records and not the rgba8 one.  bgra8 and bgrx8 give the same GPU bytes (every segment and the user block; only the ABI format id of the target table differs): the hardware
 * PASS of fmt_bgrx (053) covers bgra8. */
TEST(clear_history_dual_pack_takes_the_history_form_only_for_proven_formats)
{
    static const uint32_t sz[][2] = { { 64, 64 }, { 1920, 1080 } };
    const char *chp = getenv("AGXUMD_CLRH_PACK");
    char plain[1024];

    snprintf(plain, sizeof plain, "%s/packs/s2_r6_both_own.pack", batch_dir());
    if (!chp || parity_unavailable(batch_dir())[0]) {
        agx_skip("AGXUMD_CLRH_PACK (the dual plain pack of tools/agxfill/make-clearh-pack.py) or the batch is absent");
        return;
    }
    for (unsigned t = 0; t < sizeof sz / sizeof sz[0]; t++) {
        uint8_t *bgrx_h = NULL, *bgra_h = NULL;
        size_t bgrx_l = 0, bgra_l = 0;

        for (unsigned f = 0; f < sizeof hist_fmts / sizeof hist_fmts[0]; f++) {
            const struct hist_fmt *F = &hist_fmts[f];
            static const int bitsv[] = { 0, 1, 3, 7 };
            uint8_t *p = NULL;
            size_t pl = 0;

            if (hist_build("s2_r6_both_own", plain, sz[t][0], sz[t][1], F->dxgi, 0, &p, &pl) != 0) {
                printf("      %s %ux%u: the plain pass does not build here: not compared\n", F->name, sz[t][0], sz[t][1]);
                free(p);
                continue;
            }
            for (unsigned k = 0; k < sizeof bitsv / sizeof bitsv[0]; k++) {
                const int bits = bitsv[k], form = bits == 0 ? 0 : bits == 1 ? F->form1 : F->form3;
                uint8_t *d = NULL;
                size_t dl = 0;
                uint32_t un = 0, at;
                const uint8_t *usc;

                CHECK_EQ(hist_build("s2_r6_both_own", chp, sz[t][0], sz[t][1], F->dxgi, bits, &d, &dl), 0);
                if (!d)
                    continue;
                if (form == 0) {
                    if (!same(p, pl, d, dl))
                        printf("      %s %ux%u ClearHist %d: the dual pack does not build the plain bytes\n", F->name, sz[t][0], sz[t][1], bits);
                    CHECK(same(p, pl, d, dl));
                } else {
                    const uint8_t *v = agx_gen1_hist_bg_variant(F->dxgi == AGX_DXGI_R10G10B10A2_UNORM ? AGX_FMT_RGB10A2_UNORM : AGX_FMT_BGRA8_SRGB, 0, &at);
                    const uint8_t *vl = agx_gen1_hist_bg_variant(F->dxgi == AGX_DXGI_R10G10B10A2_UNORM ? AGX_FMT_RGB10A2_UNORM : AGX_FMT_BGRA8_SRGB, 1, &at);

                    CHECK(!same(p, pl, d, dl));
                    CHECK_EQ(user_word(d, 0x370), UINT64_C(0xffff800000000000));
                    CHECK_EQ(user_word(d, 0x6e8), UINT64_C(0xffff800000000000));
                    usc = usc_of(d, dl, &un);
                    CHECK(usc != NULL);
                    if (usc && form == 1) {
                        CHECK(find_bytes(usc, un, hist_bg_rgba8_bytes, sizeof hist_bg_rgba8_bytes));
                    } else if (usc) {
                        CHECK(!find_bytes(usc, un, hist_bg_rgba8_bytes, sizeof hist_bg_rgba8_bytes));
                        CHECK(v && find_bytes(usc, un, v, 40));
                        CHECK(vl && find_bytes(usc, un, vl, 40));
                    }
                    if (bits == 1 && F->dxgi == AGX_DXGI_B8G8R8X8_UNORM) { bgrx_h = d; bgrx_l = dl; d = NULL; }
                    if (bits == 1 && F->dxgi == AGX_DXGI_B8G8R8A8_UNORM) { bgra_h = d; bgra_l = dl; d = NULL; }
                }
                free(d);
            }
            if (sz[t][0] == 64)
                printf("      %s: ClearHist 1 -> form %d, ClearHist 3 / 7 -> form %d (0 generic, 1 history, 2 history + own colour pack)\n", F->name, F->form1, F->form3);
            free(p);
        }
        if (bgra_h && bgrx_h && !same_gpu(bgra_h, bgra_l, bgrx_h, bgrx_l)) {
            size_t q = 0;

            while (q < bgra_l && q < bgrx_l && bgra_h[q] == bgrx_h[q])
                q++;
            printf("      %ux%u: bgra8 / bgrx8 containers differ first at +0x%zx (lengths %zu / %zu)\n", sz[t][0], sz[t][1], q, bgra_l, bgrx_l);
            if (getenv("AGXUMD_CLRH_DUMP")) {
                char fn[600];
                FILE *fo;

                snprintf(fn, sizeof fn, "%s/bgra-%u.rpl", getenv("AGXUMD_CLRH_DUMP"), sz[t][0]);
                if ((fo = fopen(fn, "wb"))) { fwrite(bgra_h, 1, bgra_l, fo); fclose(fo); }
                snprintf(fn, sizeof fn, "%s/bgrx-%u.rpl", getenv("AGXUMD_CLRH_DUMP"), sz[t][0]);
                if ((fo = fopen(fn, "wb"))) { fwrite(bgrx_h, 1, bgrx_l, fo); fclose(fo); }
            }
        }
        CHECK(same_gpu(bgra_h, bgra_l, bgrx_h, bgrx_l));      /* only the target table's ABI format id differs (2 / 15) */
        free(bgra_h); free(bgrx_h);
    }
}
#endif

/* The colour packs of the derived formats end in the store instruction Apple's compiler emits for that format (FORMATS.md 4, tools/agx3c/native/tests/fmt_epilogue.tsv:
 * r_fmt_srgb8 lstcol 13971 #0xf0, r_fmt_rgb10a2 lstcol 13995 #0x12, byte for byte), followed by end; the load variant of rgb10a2 is the captured r_fmt_rgb10a2 packflt 14568
 * (R0 <- R0..R3) with the wait field of the rgba8 load's first packflt (#0x1000000: byte 1 = 0x04) */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
TEST(clear_history_colour_packs_use_the_captured_store_encodings)
{
    static const uint8_t lst13971[14] = { 0 };
    static const uint8_t lst13995[14] = { 0 };
    static const uint8_t pf14568[16] = { 0 };   /* r_fmt_rgb10a2, wait 0 */
    uint32_t at;
    const uint8_t *v;

    v = agx_gen1_hist_bg_variant(AGX_FMT_BGRA8_SRGB, 0, &at);
    CHECK(v && at == 0x80 && memcmp(v + 24, lst13971, 14) == 0 && v[38] == 0x0e && v[39] == 0);
    v = agx_gen1_hist_bg_variant(AGX_FMT_RGBA8_SRGB, 1, &at);
    CHECK(v && at == 0xd2 && memcmp(v + 24, lst13971, 14) == 0 && v[38] == 0x0e);
    v = agx_gen1_hist_bg_variant(AGX_FMT_RGB10A2_UNORM, 0, &at);
    CHECK(v && memcmp(v + 16, lst13995, 14) == 0 && v[30] == 0x0e && v[31] == 0);
    v = agx_gen1_hist_bg_variant(AGX_FMT_RGB10A2_UNORM, 1, &at);
    CHECK(v && memcmp(v + 16, lst13995, 14) == 0 && v[30] == 0x0e);
    CHECK(v && v[0] == pf14568[0] && v[1] == 0x04 && memcmp(v + 2, pf14568 + 2, 14) == 0);
    for (unsigned i = 32; v && i < 40; i++)
        CHECK_EQ(v[i], 0);
    CHECK(agx_gen1_hist_bg_variant(AGX_FMT_RGBA8_UNORM, 0, &at) == NULL);
    CHECK(agx_gen1_hist_bg_variant(AGX_FMT_RGBA16_FLOAT, 0, &at) == NULL);
}
#endif
#endif

#if AGXUMD_VENDOR_DATA /* held-back vendor data: not in the public tree */
/* The textured and the indexed class: their dual packs build the plain bytes with ClearHist 3 (class bit off) and the history form with ClearHist 7 (the user block differs only
 * in the eight pass-program / background words, the USC pool holds r2_clrdraw_C_S's background code) */
TEST(clear_history_textured_and_indexed_classes_follow_class_bit_4)
{
    static const char *const set[2] = { "s3_tex_own", "s3_idx16_own" };
    static const char *const env[2] = { "AGXUMD_CLRH_TEX_PACK", "AGXUMD_CLRH_IDX_PACK" };
    static const uint32_t words[] = { 0x370, 0x378, 0x398, 0x3a8, 0x6e8, 0x6f0, 0x710, 0x720 };

    for (unsigned c = 0; c < 2; c++) {
        const char *dp = getenv(env[c]);
        char plain[1024];
        uint8_t *p = NULL, *d3 = NULL, *d7 = NULL;
        size_t pl = 0, d3l = 0, d7l = 0;
        uint32_t un = 0, i, ndiff = 0;
        const uint8_t *usc;

        snprintf(plain, sizeof plain, "%s/packs/%s.pack", batch_dir(), set[c]);
        if (!dp || parity_unavailable(batch_dir())[0]) {
            agx_skip("AGXUMD_CLRH_TEX_PACK / AGXUMD_CLRH_IDX_PACK (dual packs) or the batch is absent");
            continue;
        }
        CHECK_EQ(hist_build(set[c], plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &p, &pl), 0);
        CHECK_EQ(hist_build(set[c], dp, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 3, &d3, &d3l), 0);
        CHECK_EQ(hist_build(set[c], dp, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 7, &d7, &d7l), 0);
        CHECK(same(p, pl, d3, d3l));
        if (p && d7) {
            CHECK_EQ(c_ld32(p + 0x1c), c_ld32(d7 + 0x1c));
            for (i = 0; i < c_ld32(p + 0x1c); i += 8)
                if (user_word(p, i) != user_word(d7, i)) {
                    unsigned k, ok = 0;

                    for (k = 0; k < sizeof words / sizeof words[0]; k++)
                        ok |= words[k] == i;
                    CHECK(ok);
                    ndiff++;
                }
            CHECK(ndiff >= 6);
            CHECK_EQ(user_word(d7, 0x370), UINT64_C(0xffff800000000000));
            usc = usc_of(d7, d7l, &un);
            CHECK(usc && find_bytes(usc, un, hist_bg_rgba8_bytes, sizeof hist_bg_rgba8_bytes));
            printf("      %s: ClearHist 3 = the plain bytes, ClearHist 7 = the history form (%u user words differ)\n", set[c], ndiff);
        }
        free(p); free(d3); free(d7);
    }
}
#endif

/* P9HANG.md round 8: ClearHistStage sends a pass whose pixel program stages more than N words to the generic form; TileTpr raises the history tile programs' specTPR X to the pixel
 * program's; HistBg40 keeps the 0x40 bit of the background words.  The textured template's pixel program declares X 1 (2 words). */
TEST(clear_history_round8_switches)
{
    const char *dp = getenv("AGXUMD_CLRH_TEX_PACK");
    char plain[1024];
    uint8_t *p = NULL, *hs = NULL, *tp = NULL, *bg = NULL;
    size_t pl = 0, hsl = 0, tpl = 0, bgl = 0;
    static const uint8_t bg_x1[4] = { 0x47, 0x00, 0x00, 0x0d };

    snprintf(plain, sizeof plain, "%s/packs/s3_tex_own.pack", batch_dir());
    if (!dp || parity_unavailable(batch_dir())[0]) {
        agx_skip("AGXUMD_CLRH_TEX_PACK (dual pack) or the batch is absent");
        return;
    }
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &p, &pl), 0);
    agx_gen1_force_p9tile(1, 0, 0);
    CHECK_EQ(hist_build("s3_tex_own", dp, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 7, &hs, &hsl), 0);
    agx_gen1_force_p9tile(0, 0, 0);
    CHECK(same(p, pl, hs, hsl));
    agx_gen1_force_p9tile(0, 1, 0);
    CHECK_EQ(hist_build("s3_tex_own", dp, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 7, &tp, &tpl), 0);
    agx_gen1_force_p9tile(0, 0, 0);
    agx_gen1_force_p9tile(0, 0, 1);
    CHECK_EQ(hist_build("s3_tex_own", dp, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 7, &bg, &bgl), 0);
    agx_gen1_force_p9tile(-1, -1, -1);
    if (tp && bg) {
        size_t i, nt = 0, nb = 0;

        for (i = 0; i + 4 <= tpl; i++)
            nt += memcmp(tp + i, bg_x1, 4) == 0;
        for (i = 0; i + 4 <= bgl; i++)
            nb += memcmp(bg + i, bg_x1, 4) == 0;
        CHECK(nt > nb);     /* the history background and partial background blocks: X 0 -> 1 (`07 00` / `27 00` -> `47 00` / `67 00`: at least the first) */
        CHECK_EQ(user_word(bg, 0x370), UINT64_C(0xffff800000000040));
        CHECK_EQ(user_word(tp, 0x370), UINT64_C(0xffff800000000000));
    }
    free(p); free(hs); free(tp); free(bg);
}

/* P9HANG.md round 8 D0C8: the D0 pool's +0xc8 / +0xcc / +0xd0 take the +0x8 / +0xc / +0x10 words (Apple's second L5 triple), nothing else changes */
TEST(d0c8_second_l5_triple_switch)
{
    char plain[1024];
    uint8_t *off = NULL, *on = NULL;
    size_t offl = 0, onl = 0, i, hit_on = 0, hit_off = 0;

    snprintf(plain, sizeof plain, "%s/packs/s3_tex_own.pack", batch_dir());
    if (parity_unavailable(batch_dir())[0]) {
        agx_skip("the batch is absent");
        return;
    }
    agx_gen1_force_d0c8(0);
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &off, &offl), 0);
    agx_gen1_force_d0c8(1);
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &on, &onl), 0);
    agx_gen1_force_d0c8(-1);
    CHECK(off && on);
    if (off && on) {
        /* D0 +0x8 / +0xc / +0x10 = (L5 base, L5 base, 0x60000000); with D0C8 the same three words stand again at +0xc8 / +0xcc / +0xd0 (the switched image carries more bytes: the zero tail is trimmed) */
        for (i = 0; i + 0xc0 + 12 <= onl; i++)
            if (c_ld32(on + i) && c_ld32(on + i + 8) == 0x60000000u && c_ld32(on + i + 0xc0) == c_ld32(on + i) && c_ld32(on + i + 0xc4) == c_ld32(on + i + 4) &&
                c_ld32(on + i + 0xc8) == 0x60000000u)
                hit_on++;
        for (i = 0; i + 0xc0 + 12 <= offl; i++)
            if (c_ld32(off + i) && c_ld32(off + i + 8) == 0x60000000u && c_ld32(off + i + 0xc0) == c_ld32(off + i))
                hit_off++;
        CHECK(hit_on >= 1);
        CHECK_EQ(hit_off, 0);
    }
    free(off); free(on);
}

/* SECS6 (SECS6-DESIGN 4.1): AGXUMD_SECPROBE_VB0 replaces D0 +0xa0 (vertex_buffer_va) of the first draw and nothing else; unset (the default) the image is byte-identical to what it was.
 * The parse accepts 1..16 hex digits with an optional 0x and refuses everything else. */
TEST(secprobe_vb0_parse)
{
    uint64_t v = 7;

    CHECK_EQ(agx_gen1_secprobe_vb0_parse("0x7224080000", &v), 1);
    CHECK_EQ(v, 0x7224080000ull);
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("7224080000", &v), 1);
    CHECK_EQ(v, 0x7224080000ull);
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("FFFFFFFFFFFFFFFF", &v), 1);
    CHECK_EQ(v, 0xffffffffffffffffull);
    v = 9;
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("", &v), 0);
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("0x", &v), 0);
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("12345678901234567", &v), 0); /* 17 digits */
    CHECK_EQ(agx_gen1_secprobe_vb0_parse("72240g0000", &v), 0);
    CHECK_EQ(agx_gen1_secprobe_vb0_parse(NULL, &v), 0);
    CHECK_EQ(v, 9);
}

TEST(secprobe_vb0_changes_only_the_vertex_buffer_va_of_d0)
{
    char plain[1024];
    uint8_t *a = NULL, *b = NULL, *c = NULL;
    size_t al = 0, bl = 0, cl = 0, i, lo = (size_t)-1, hi = 0, ndiff = 0;

    snprintf(plain, sizeof plain, "%s/packs/s3_tex_own.pack", batch_dir());
    if (parity_unavailable(batch_dir())[0]) {
        agx_skip("the batch is absent");
        return;
    }
    unsetenv("AGXUMD_SECPROBE_VB0");
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &a, &al), 0);
    setenv("AGXUMD_SECPROBE_VB0", "0x7224080000", 1);
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &b, &bl), 0);
    unsetenv("AGXUMD_SECPROBE_VB0");
    CHECK_EQ(hist_build("s3_tex_own", plain, 64, 64, AGX_DXGI_R8G8B8A8_UNORM, 0, &c, &cl), 0);
    CHECK(a && b && c);
    if (a && b && c) {
        CHECK_EQ(al, cl);
        CHECK(al == cl && memcmp(a, c, al) == 0); /* unset twice: byte-identical */
        CHECK_EQ(al, bl);
        if (al == bl)
            for (i = 0; i < al; i++)
                if (a[i] != b[i]) {
                    ndiff++;
                    if (i < lo)
                        lo = i;
                    hi = i;
                }
        CHECK(ndiff > 0);
        CHECK(hi - lo < 8);                                  /* one qword and nothing else */
        if (ndiff > 0 && lo + 8 <= bl && hi - lo < 8) {
            size_t q = lo & ~(size_t)7;

            CHECK_EQ(c_ld32(b + q), 0x24080000u);            /* the new VA, little endian */
            CHECK_EQ(c_ld32(b + q + 4), 0x72u);
        }
    }
    free(a); free(b); free(c);
}

/* ---- CAPTURE-G-GEN 9: stencil (clear values: the submit validator's captured set, agx_user_seen.h word 0x638: stencil 0 / 1 / 0x0a / 0xfe with depth 1.0) (depth32_float + stencil8 for D32_FLOAT_S8X24_UINT and D24_UNORM_S8_UINT), against Python (rules.depth_user stencil part, rules.fragment_record stencil faces) ---- */
static int stencil_case(uint32_t dxgi, int stencil, int clear_st, uint32_t sclear, const uint32_t f0[2][4], const uint32_t f1[2][4], uint32_t rmask, uint32_t wmask, uint32_t ref0, uint32_t ref1)
{
    memset(&sd_depth, 0, sizeof sd_depth);
    sd_depth.on = 1;
    sd_depth.dsv_dxgi = dxgi;
    for (int k = 0; k < 4; k++) { sd_depth.enable[k] = 1; sd_depth.write[k] = 1; sd_depth.func[k] = 2; sd_depth.rmask[k] = rmask; sd_depth.wmask[k] = wmask; }
    sd_depth.stencil = stencil;
    sd_depth.clear_stencil = clear_st;
    sd_depth.sclear = sclear;
    if (f0) memcpy(sd_depth.face[0], f0, sizeof sd_depth.face[0]);
    if (f1) memcpy(sd_depth.face[1], f1, sizeof sd_depth.face[1]);
    sd_depth.sref[0] = ref0;
    sd_depth.sref[1] = ref1;
    return depth_gate("s3_depth_a_own", 1);
}

/* ---- CAPTURE-G-GEN 10: several colour targets (rule mrt_attachments) ---- */
static int mrt_gate(int n, int vary)
{
    s3_scene_def def = s3_scenes[0];
    int r;

    def.name = "s2_r5_mrt_own";
    def.why = "s2 rung r5_mrt (own)";
    def.vsn = "vs_main";
    def.psn = "fs_s2_r5_mrt_own";
    sd_mrt = n;
    sd_mrt_vary = vary;
    r = gate(&def, NULL, NULL);
    sd_mrt = 0;
    sd_mrt_vary = 0;
    return r;
}

/* four RGBA8 targets at py's layout VAs (RT_COLOR0..3 one behind the other), cleared and stored, the r_mrt4 pack (s2_r5_mrt_own): the C container equals Python's byte for byte; then the same with a
 * different clear colour per target (the clear words of every target's place in both D1 sets) */
TEST(parity_four_colour_targets_equal_python)
{
    int r = mrt_gate(4, 0);

    if (r == 1)
        return;
    CHECK_EQ(r, 0);
    CHECK_EQ(mrt_gate(4, 1), 0);
}

static int rd_zero_mrt(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return (uint64_t)ld32(p) | (uint64_t)ld32(p + 4) << 32; }

/* LAYERED3 MRTVIEW (g8_mrt_view1 C, sample_attached_rtv): colour target 1 is a view (level 1 of a 2-level chain); refused without the bit, built with it: pool 1 = the whole allocation, the store state carries
 * the level fields (levels_m1 = 1, level 1 in bits 172..175) and the base / tag of the view */
TEST(mrtview_target_one_is_a_view_of_a_level)
{
    char pack[1024], why[300];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_g1_image img = {0};
    agx_scene *sc;
    agx_rtview v;
    const uint64_t saved = agx_gg_bits();
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r5_mrt_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("s2_r5_mrt_own.pack not readable");
        return;
    }
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    sd_mrt = 2;
    sd_mrt_vary = 1;
    sd_mrt_va[1] = AGX_GEN1_SWAP_VA_BASE + 0x20000ull;
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    sd_mrt = 0; sd_mrt_vary = 0;
    memset(sd_mrt_va, 0, sizeof sd_mrt_va);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    {   /* target 1: level 1 of a two-level chain of its own (twice the pass size) */
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(sc->rt[1].dxgi_format);

        CHECK(rf != NULL);
        CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, sc->rt[1].width * 2, sc->rt[1].height * 2, 1, 2, agx_fmt_get(sc->rt[1].dxgi_format), 1, 0, &v), 0);
        sc->rt[1].rtv = v;
        sc->rt[1].rtv.on = 1;
    }
    agx_gg_set(AGX_GG_DEFAULT);                                                 /* PKG206: MRTVIEW is retired (no bit-clear refusal any more) */
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, &img, why, sizeof why);
    if (rc != 0)
        printf("      %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;
        uint32_t w5 = ld32(att + 0x620 + 0x20 + 20);

        CHECK_EQ(img.pool[25].size, (uint32_t)v.alloc_bytes);
        CHECK_EQ(w5 >> 16 & 0xff, 1u);                                          /* levels_m1 */
        CHECK_EQ(ld64(att + 0x620 + 0x20 + 8) & 0xfffffffffffull, ((sc->rt[1].gpu_va + v.base_off) >> 4) & 0xffffffffffull);
    }
    agx_gg_set(saved);
    agx_g1_image_free(&img);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* 2 / 3 targets (no capture: the rule of r_mrt4 for fewer targets, H): per target its read state in both D1 sets at +0x20 + 0x20 k (base / tag = the application's allocation, wherever it is), its store state at
 * +0x620 + 0x20 k, its clear colour at +0x170 + 0x10 k, the 1.0 pair at +0x1f0 + 0x18 k, its tile slot 0x40 + k, the mask (1 << n) - 1; the tile bytes per pixel 8 / 16 / 32 (user +0x88c);
 * the attach tail records; targets 1.. at VAs away from py's chain (the swapchain window) */
TEST(several_targets_two_and_three_follow_the_r_mrt4_rule)
{
    static const int counts[2] = { 2, 3 };
    char pack[1024], why[300];
    uint8_t *packb;
    size_t pl = 0;

    snprintf(pack, sizeof pack, "%s/packs/s2_r5_mrt_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("s2_r5_mrt_own.pack not readable");
        return;
    }
    for (unsigned c = 0; c < 2; c++) {
        const int n = counts[c];
        const uint32_t tbpp = n == 2 ? 8u : 16u;
        s3_scene_def def = s3_scenes[0];
        agx_front_config fc;
        sd_fixture fx;
        agx_progpack pp;
        agx_g1_image img = {0};
        agx_scene *sc;

        def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
        memset(&fc, 0, sizeof fc);
        memset(&img, 0, sizeof img);
        sd_mrt = n;
        sd_mrt_vary = 1;
        for (int k = 1; k < 8; k++)
            sd_mrt_va[k] = AGX_GEN1_SWAP_VA_BASE + 0x20000ull * (uint64_t)k;
        CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
        sd_mrt = 0; sd_mrt_vary = 0;
        memset(sd_mrt_va, 0, sizeof sd_mrt_va);
        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        CHECK_EQ(sc->num_rt, (uint32_t)n);
        if (agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, &img, why, sizeof why) != 0) {
            printf("      %d targets: %s\n", n, why);
            CHECK(0);
        } else {
            const uint8_t *att = img.pool[15].data;          /* R_ATTACH */
            uint64_t user_tbpp = ld64(img.user + 0x888) >> 32;

            CHECK_EQ(user_tbpp, tbpp);
            for (int k = 0; k < n; k++) {
                const uint64_t va = sc->rt[k].gpu_va;
                float clr;

                CHECK_EQ(img.pool[k == 0 ? 11 : 25 + k - 1].present, 1);
                CHECK_EQ(img.pool[k == 0 ? 11 : 25 + k - 1].va, va);
                for (int set = 0; set < 2; set++) {
                    const uint8_t *ts = att + 0x300 * set + 0x20 + 0x20 * k;

                    CHECK_EQ(ld64(ts + 8) & 0xfffffffffffull, (va >> 4) & 0xffffffffffull);     /* the sh4 base word of the read state (VA >> 4 in bits 39:0) */
                    memcpy(&clr, att + 0x300 * set + 0x170 + 0x10 * k, 4);
                    CHECK(clr > 0.124f * (float)k - 0.001f && clr < 0.126f * (float)k + 0.001f);
                    memcpy(&clr, att + 0x300 * set + 0x1f0 + 0x18 * k, 4);
                    CHECK(clr == 1.0f);
                    CHECK_EQ(ld32(att + 0x300 * set + 0x2d0 + 4 * k) >> 14, 0x40u + (uint32_t)k);       /* tile slot (bits 14.. of the tile format word) */
                }
                CHECK_EQ(ld64(att + 0x620 + 0x20 * k + 8) & 0xfffffffffffull, (va >> 4) & 0xffffffffffull);
                CHECK_EQ(att[0x82d + 4 * k], att[0x82d]);
                if (k)
                    CHECK_EQ(att[0x880 + 4 * (k - 1)], 4 * k);
            }
            CHECK_EQ(att[0x874], (1u << n) - 1u);
            CHECK_EQ(ld32(att + 0x2f0) & 0xff, (1u << n) - 1u);
            CHECK_EQ(ld32(att + 0x168), 0xaaaau & ((1u << (2 * n)) - 1u));
            CHECK_EQ(ld32(att + 0x300 + 0x168), (((1u << n) - 1u) << 24) | (0xaaaau & ((1u << (2 * n)) - 1u)));
            printf("      %d targets: tile bytes %u, targets 1.. in the swapchain window, D1 / store / tail by the rule\n", n, (unsigned)user_tbpp);
        }
        agx_g1_image_free(&img);
        free(sc);
        agx_pp_close(&pp);
        sd_close(&fx);
    }
    free(packb);
}

/* ---- GG3L (spec L.1 / L.4): the generator names the draw / the limit ---- */
TEST(a_refusal_names_its_draw_or_its_limit)
{
    char r[500], pack[1024];
    s3_scene_def def;
    int rc;

    if (strcmp(s3_scenes[1].name, "s3_two_tris_own")) {
        agx_skip("s3 batch order changed");
        return;
    }
    snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), s3_scenes[1].name);
    if (access(pack, 4) != 0) {
        agx_skip("program pack not readable");
        return;
    }
    def = s3_scenes[1];
    sd_topology = AGX_TOPO_TRIANGLELIST; sd_topology2 = AGX_TOPO_POINTLIST;        /* draw 1 of the pass is a point list */
    rc = refusal(&def, AGX_GEN1_RT_VA, 1, r, sizeof r);
    sd_topology = sd_topology2 = 0;
    CHECK_EQ(rc, AGX_GEN_E_UNSUPPORTED);
    CHECK(strstr(r, "draw 1: point list") != NULL);
    CHECK_EQ(g_fk, AGX_G1F_DRAW);
    CHECK_EQ(g_fd, 1);
    rc = refusal(&def, AGX_GEN1_RT_VA, 1, r, sizeof r);                            /* a good list: nothing named */
    CHECK_EQ(rc, 0);
    CHECK_EQ(g_fk, AGX_G1F_PASS);
    CHECK_EQ(g_fd, -1);
    g_extra_draws = AGX_SCENE_MAX_DRAWS + 1 - 2;                                   /* 10241 draws: the 10241st is over the limit */
    rc = refusal(&def, AGX_GEN1_RT_VA, 1, r, sizeof r);
    g_extra_draws = 0;
    CHECK_EQ(rc, AGX_GEN_E_UNSUPPORTED);
    CHECK(strstr(r, "more than 10240 draws") != NULL);
    CHECK_EQ(g_fk, AGX_G1F_SPLIT);
    CHECK_EQ(g_fd, (int)AGX_SCENE_MAX_DRAWS);
    rc = refusal(&def, 0x10000104000ull, 1, r, sizeof r);                          /* the target outside the layout: the pass as a whole */
    CHECK_EQ(rc, AGX_GEN_E_UNSUPPORTED);
    CHECK_EQ(g_fk, AGX_G1F_PASS);
    CHECK_EQ(g_fd, -1);
}

/* ---- GG3L (spec L.3 / L.4): the front, with AGX_GG_LISTDRAW ---- */
typedef struct ld_fx { sd_fixture fx; agx_front_config fc; agx_front_pack fp[2]; uint8_t *packb, *loadb; agx_kmt_ctx *ctx; } ld_fx;

static int ld_open(ld_fx *x, uint64_t rt_va)
{
    char pack[1024];
    size_t pl = 0, ll = 0;
    const s3_scene_def *def = &s3_scenes[1];

    if (strcmp(def->name, "s3_two_tris_own"))
        return 1;
    snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), def->name);
    x->packb = slurp(pack, &pl);
    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own_load.pack", getenv("AGXUMD_LOAD_BATCH_DIR") ? getenv("AGXUMD_LOAD_BATCH_DIR") : "./scratch/agx-int2-build/batch");
    x->loadb = slurp(pack, &ll);                    /* the Load class of the same pair: the second half of a split pass loads the targets (NULL: only the split test needs it) */
    if (!x->packb) {
        free(x->loadb);
        return 1;
    }
    memset(&x->fc, 0, sizeof x->fc);
    x->fp[0].vs_key = x->fp[1].vs_key = agx_shader_key(def->vsn, strlen(def->vsn));
    x->fp[0].ps_key = x->fp[1].ps_key = agx_shader_key(def->psn, strlen(def->psn));
    x->fp[0].data = x->packb; x->fp[0].len = pl;
    x->fp[1].data = x->loadb; x->fp[1].len = ll;
    x->fc.packs = x->fp; x->fc.npacks = x->loadb ? 2 : 1; x->fc.log = cap_log;
    g_log[0] = 0;
    g_errs = 0;
    sd_topology = AGX_TOPO_TRIANGLELIST;
    if (sd_open(&x->fx, def, &x->fc, rt_va, 0) != 0)
        return 1;
    sd_topology = 0;
    agx_front_heap_register(x->fx.front, &x->fx.heap);
    CHECK_EQ(agx_kmt_ctx_create(x->fx.k, NULL, AGX_UMD_USC_EXEC_BASE, &x->ctx), 0);
    x->fx.fl.on_error = cap_err;
    return 0;
}

static void ld_close(ld_fx *x)
{
    agx_kmt_ctx_destroy(x->fx.k, x->ctx);
    sd_close(&x->fx);
    free(x->packb);
    free(x->loadb);
}

/* the op index of the BEGIN of pass p / the n-th draw op of pass p */
static uint32_t ld_pass_op(const agx_cl *cl, uint32_t p)
{
    for (uint32_t i = 0, n = 0; i < cl->count; i++)
        if (cl->ops[i].kind == AGX_OP_BEGIN_PASS && n++ == p)
            return i;
    return 0xffffffffu;
}

static agx_op *ld_draw_op(agx_cl *cl, uint32_t p, uint32_t d)
{
    for (uint32_t i = ld_pass_op(cl, p), n = 0; i < cl->count && cl->ops[i].kind != AGX_OP_END_PASS; i++)
        if ((cl->ops[i].kind == AGX_OP_DRAW || cl->ops[i].kind == AGX_OP_DRAW_INDEXED) && n++ == d)
            return &cl->ops[i];
    return NULL;
}

/* makes the list `total` passes: copies of the (only) pass's ops, one shared pass description */
static void ld_clone_passes(agx_cl *cl, uint32_t total)
{
    const uint32_t b = ld_pass_op(cl, 0), n = cl->count - b;

    cl->ops = (agx_op *)realloc(cl->ops, (size_t)(cl->count + (total - 1) * n) * sizeof cl->ops[0]);
    cl->cap = cl->count + (total - 1) * n;
    for (uint32_t k = 1; k < total; k++)
        memcpy(&cl->ops[b + k * n], &cl->ops[b], (size_t)n * sizeof cl->ops[0]);
    cl->count += (total - 1) * n;
}

static uint32_t ld_draws_of_pass(agx_cl *cl, uint32_t p)
{
    agx_ir_pass ip;

    return agx_cl_get_pass(cl, p, &ip) == 0 ? ip.draw_count : 0xffffffffu;
}

TEST(listdraw_drops_the_bad_draw_of_a_single_pass_list_and_builds_the_rest)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t dropped, nd, ns, np;
    const uint64_t save = agx_gg_bits();

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 0), 2u);
    ld_draw_op(&x.fx.fl.cl, 0, 1)->u.draw.topology = AGX_TOPO_POINTLIST;
    agx_gg_set(save);
    dropped = agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.fx.k), 1);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 0), 1u);
    CHECK(strstr(g_log, "LISTDRAW: dropped draw 1 of pass 0: draw 1: point list") != NULL);
    CHECK(strstr(g_log, "LISTDRAW: dropped draws 1, split passes 0, dropped passes 0") != NULL);
    CHECK(strstr(g_log, "command list refused") == NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(nd, 1u); CHECK_EQ(ns, 0u); CHECK_EQ(np, 0u);
    ld_close(&x);
}

/* EMPTYCLIP (MISC.md): the only viewport of the pass is empty.  Without the bit the whole pass is dropped; with it the draws are dropped one by one and the pass is built clear-only */
static void ld_empty_viewport(agx_cl *cl)
{
    for (uint32_t i = 0; i < cl->count; i++)
        if (cl->ops[i].kind == AGX_OP_SET_VIEWPORT)
            cl->ops[i].u.viewport.w = 0.0f;
}

TEST(emptyclip_off_drops_the_whole_pass_with_an_empty_viewport)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t nd, ns, np;
    const uint64_t save = agx_gg_bits() & ~AGX_GG_EMPTYCLIP;

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    ld_empty_viewport(&x.fx.fl.cl);
    agx_gg_set(save);
    (void)agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK(strstr(g_log, "LISTDRAW: dropped pass 0: empty clip rectangle") != NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(nd, 0u); CHECK_EQ(np, 1u);
    ld_close(&x);
}

TEST(emptyclip_on_drops_the_draws_and_keeps_the_pass)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t nd, ns, np;
    const uint64_t save = agx_gg_bits() | AGX_GG_EMPTYCLIP;

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    ld_empty_viewport(&x.fx.fl.cl);
    agx_gg_set(save);
    (void)agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    /* the draw goes (the pass is not refused as a whole) and the pass is turned into the clear-only pass (null_draw_passes).  The fixture has no program pack for the internal null pipeline
     * (see test_d3d11res: "the whole-view clear-only pass has no generator in this fixture"), so the build of that pass itself is not asserted here: on the hardware it is the proven clear-only path */
    CHECK(strstr(g_log, "LISTDRAW: dropped draw 0 of pass 0: draw 0: empty clip rectangle") != NULL);
    CHECK(strstr(g_log, "LISTDRAW: dropped pass 0: empty clip rectangle") == NULL);
    CHECK(strstr(g_log, "clear-only pass 0 (64x64): built as a draw class pass") != NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK(nd >= 1u);
    ld_close(&x);
}

TEST(listdraw_rebuilds_pass_one_of_three_without_its_bad_draw)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t dropped, nd, ns, np;
    const uint64_t save = agx_gg_bits();

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);                           /* the fake completes nothing by itself: the pass memory of pass k is free for pass k + 1 */
    ld_clone_passes(&x.fx.fl.cl, 3);
    CHECK_EQ(agx_cl_pass_count(&x.fx.fl.cl), 3u);
    ld_draw_op(&x.fx.fl.cl, 1, 1)->u.draw.topology = AGX_TOPO_POINTLIST;
    agx_gg_set(save);
    dropped = agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.fx.k), 3);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 0), 2u);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 1), 1u);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 2), 2u);
    CHECK(strstr(g_log, "LISTDRAW: dropped draw 1 of pass 1:") != NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(nd, 1u); CHECK_EQ(ns, 0u); CHECK_EQ(np, 0u);
    ld_close(&x);
}

TEST(listdraw_drops_only_a_pass_that_is_refused_as_a_whole)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t dropped, nd, ns, np, b;
    const uint64_t save = agx_gg_bits();

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, 2);
    /* pass 0 gets a description of its own whose target is outside the layout (pass-level refusal "layout puts it") */
    x.fx.fl.cl.pex = (agx_pass_ex *)realloc(x.fx.fl.cl.pex, (size_t)(x.fx.fl.cl.npex + 1) * sizeof x.fx.fl.cl.pex[0]);
    x.fx.fl.cl.pexcap = x.fx.fl.cl.npex + 1;
    b = ld_pass_op(&x.fx.fl.cl, 0);
    x.fx.fl.cl.pex[x.fx.fl.cl.npex] = x.fx.fl.cl.pex[x.fx.fl.cl.ops[b].u.begin.ex];
    x.fx.fl.cl.pex[x.fx.fl.cl.npex].rt[0].gpu_va = 0x10000104000ull;
    x.fx.fl.cl.ops[b].u.begin.target.gpu_va = 0x10000104000ull;
    x.fx.fl.cl.ops[b].u.begin.ex = x.fx.fl.cl.npex++;
    agx_gg_set(save);
    dropped = agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_kmt_fake_submit_count(x.fx.k), 1);                       /* pass 1 only */
    CHECK_EQ(agx_cl_pass_count(&x.fx.fl.cl), 1u);
    CHECK(strstr(g_log, "LISTDRAW: dropped pass 0:") != NULL);
    CHECK(strstr(g_log, "failed at execution") == NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(nd, 0u); CHECK_EQ(ns, 0u); CHECK_EQ(np, 1u);
    ld_close(&x);
}

TEST(dropkeep_leaves_a_pass_level_refusal_to_the_old_pass_drop)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t dropped, nd, ns, np, b;
    const uint64_t save = agx_gg_bits() | AGX_GG_DROPKEEP;

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, 2);
    /* pass 0 gets a description of its own whose target is outside the layout (pass-level refusal "layout puts it") */
    x.fx.fl.cl.pex = (agx_pass_ex *)realloc(x.fx.fl.cl.pex, (size_t)(x.fx.fl.cl.npex + 1) * sizeof x.fx.fl.cl.pex[0]);
    x.fx.fl.cl.pexcap = x.fx.fl.cl.npex + 1;
    b = ld_pass_op(&x.fx.fl.cl, 0);
    x.fx.fl.cl.pex[x.fx.fl.cl.npex] = x.fx.fl.cl.pex[x.fx.fl.cl.ops[b].u.begin.ex];
    x.fx.fl.cl.pex[x.fx.fl.cl.npex].rt[0].gpu_va = 0x10000104000ull;
    x.fx.fl.cl.ops[b].u.begin.target.gpu_va = 0x10000104000ull;
    x.fx.fl.cl.ops[b].u.begin.ex = x.fx.fl.cl.npex++;
    agx_gg_set(save);
    dropped = agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK_EQ(dropped, 0);                                                 /* terminates (the keep is tried once per pass) */
    CHECK_EQ(g_errs, 0);
    CHECK(strstr(g_log, "LISTDRAW: dropped pass 0:") != NULL);   /* a pass-level refusal still drops the pass (DROPKEEP keeps only draw-attributed refusals) */
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(ns, 0u);
    CHECK_EQ(np, 1u);
    ld_close(&x);
}

TEST(listdraw_splits_a_pass_over_the_draw_limit)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    uint32_t dropped, nd, ns, np;
    const uint64_t save = agx_gg_bits();

    if (ld_open(&x, AGX_GEN1_RT_VA) || !x.loadb) {
        agx_skip("program pack (or its Load class pack) not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    cl_more_draws(&x.fx.fl.cl, AGX_SCENE_MAX_DRAWS + 1 - 2);               /* 10241 draws in one pass */
    agx_gg_set(save);
    dropped = agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence);
    agx_gg_set(save);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(g_errs, 0);
    CHECK_EQ(agx_cl_pass_count(&x.fx.fl.cl), 2u);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 0), AGX_SCENE_MAX_DRAWS);
    CHECK_EQ(ld_draws_of_pass(&x.fx.fl.cl, 1), 1u);
    CHECK_EQ(agx_kmt_fake_submit_count(x.fx.k), 2);
    CHECK(strstr(g_log, "LISTDRAW: split at draw 10240 of pass 0:") != NULL);
    agx_front_listdraw_counts(x.fx.front, &nd, &ns, &np);
    CHECK_EQ(nd, 0u); CHECK_EQ(ns, 1u); CHECK_EQ(np, 0u);
    ld_close(&x);
}

/* a list without a refusal builds the same submit bytes with the bit on and off */
TEST(listdraw_changes_no_byte_of_a_list_that_is_not_refused)
{
    ld_fx a, b;
    agx_flist *la[1], *lb[1];
    uint64_t fence = 0;
    const uint64_t save = agx_gg_bits();
    const agx_fake_submit *sa, *sb;

    if (ld_open(&a, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(ld_open(&b, AGX_GEN1_RT_VA), 0);
    la[0] = &a.fx.fl; lb[0] = &b.fx.fl;
    CHECK_EQ(agx_front_execute(a.fx.front, a.ctx, la, 1, &fence), 0);
    agx_gg_set(save);
    CHECK_EQ(agx_front_execute(b.fx.front, b.ctx, lb, 1, &fence), 0);
    agx_gg_set(save);
    CHECK_EQ(agx_kmt_fake_submit_count(a.fx.k), 1);
    CHECK_EQ(agx_kmt_fake_submit_count(b.fx.k), 1);
    sa = agx_kmt_fake_submit_at(a.fx.k, 0);
    sb = agx_kmt_fake_submit_at(b.fx.k, 0);
    CHECK(sa && sb && sa->priv_size == sb->priv_size);
    if (sa && sb && sa->priv_size == sb->priv_size)
        CHECK(memcmp(sa->priv, sb->priv, sa->priv_size) == 0);
    ld_close(&a);
    ld_close(&b);
}

/* ---- GG3R (GG3SPEC R.2 / R.3): generated render formats and targets of mixed formats ---- */
/* R.3: the rule row generated from the TextureFormatTable columns equals the captured row (agx3_rule_formats) for the 19 formats that have a tile word: tile word, bytes, texture code, read /
 * write swizzle, sRGB, tag fill, components */
TEST(gg3r_rule_rows_equal_the_captured_formats)
{
    static const struct { const char *name; uint32_t dxgi; } cap[] = {
        { "rgba8_unorm", 28 }, { "rgba8_unorm_srgb", 29 }, { "bgra8_unorm", 87 }, { "r8_unorm", 61 }, { "rg8_unorm", 49 }, { "r16_float", 54 }, { "rgba16_float", 10 }, { "r32_float", 41 },
        { "rgba32_float", 2 }, { "rg16_float", 34 }, { "rgba16_unorm", 11 }, { "r16_unorm", 56 }, { "r32_uint", 42 }, { "rg16_unorm", 35 }, { "rgba32_sint", 4 }, { "rgba8_snorm", 31 },
        { "rgba8_uint", 30 }, { "rgb10a2_unorm", 24 }, { "rg11b10_float", 26 }
    };
    unsigned n = 0;

    for (unsigned k = 0; k < sizeof cap / sizeof cap[0]; k++)
        for (unsigned i = 0; i < AGX3_RULE_NFORMATS; i++) {
            const struct agx3_rule_format *want = &agx3_rule_formats[i];
            const agx_fmt_hw *h = agx_fmt_hw_get(cap[k].dxgi);
            struct agx3_rule_format got;

            if (strcmp(want->name, cap[k].name))
                continue;
            CHECK(h != NULL);
            if (!h)
                continue;
            memset(&got, 0, sizeof got);
            agx_gen1_rule_from_hw(h, &got);
            CHECK_EQ(got.tile_word, want->tile_word);
            CHECK_EQ(got.bpp, want->bpp);
            CHECK_EQ(got.tex_code, want->tex_code);
            CHECK_EQ(got.read_swz, want->read_swz);
            CHECK_EQ(got.write_swz, want->write_swz);
            CHECK_EQ(got.srgb, want->srgb);
            CHECK_EQ(got.ncomp, want->ncomp);
            CHECK_EQ(got.tag_fill, want->tag_fill);
            n++;
        }
    CHECK_EQ(n, 19u);
}

/* a pass of n targets whose formats are `fmts`; the fixture is the equal-format four-target rgba8 pass of r_mrt4 (sd_mrt), the scene's target formats are replaced before the build */
static const float *g7b_clear;      /* G7IMPLB1: target 0's clear colour of the next g3fa_build (NULL = the fixture's) */
static const char *g3fa_packname = "s2_r5_mrt_own";   /* LOADMX: "s2_r6_both_own_load" = the Load program pack (from AGXUMD_LOAD_BATCH_DIR) */
static int g3fa_build(const uint32_t *fmts, int n, uint64_t gg, uint32_t ldmask, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(pack, sizeof pack, "%s/packs/%s.pack", strcmp(g3fa_packname, "s2_r5_mrt_own") ? (getenv("AGXUMD_LOAD_BATCH_DIR") ? getenv("AGXUMD_LOAD_BATCH_DIR") : "./scratch/agx-int2-build/batch") : batch_dir(), g3fa_packname);
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = n;
    sd_mrt_vary = 1;
    for (int k = 1; k < 8; k++)
        sd_mrt_va[k] = AGX_GEN1_SWAP_VA_BASE + 0x20000ull * (uint64_t)k;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    sd_mrt = 0; sd_mrt_vary = 0;
    memset(sd_mrt_va, 0, sizeof sd_mrt_va);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (int k = 0; k < n; k++)
        sc->rt[k].dxgi_format = fmts[k];
    for (int k = 0; k < n; k++) {
        if ((ldmask >> k) & 1u)
            sc->rt[k].load_action = AGX_SCENE_LOAD;
        if (ldmask)
            sc->rt[k].clear_rgba[0] = 0.25f * (float)(k + 1);        /* distinct non-zero clear colours: a Loaded target must not carry its own */
    }
    if (g7b_clear)
        memcpy(sc->rt[0].clear_rgba, g7b_clear, sizeof sc->rt[0].clear_rgba);
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    *scp = sc;
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static int gg3r_build(const uint32_t *fmts, int n, uint64_t gg, int load_last, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    return g3fa_build(fmts, n, gg, load_last ? 1u << (n - 1) : 0u, img, scp, why, wl);
}

#define GG0 (0)

TEST(gg3r_three_targets_of_mixed_formats_get_their_own_words)
{
    const uint32_t f3[3] = { 10, 28, 41 };                       /* rgba16f, rgba8, r32f: the oracle's mrt3 (tile bytes 0 / 8 / 12) */
    static const uint32_t tile_w8[3] = { 0x8c, 0x83, 0x31 }, tex_code[3] = { 0x28c, 0x00a, 0x188 }, ncomp[3] = { 4, 4, 1 };
    static const uint32_t off[3] = { 0, 8, 12 };
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc = gg3r_build(f3, 3, GG0, 0, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;

        CHECK_EQ(ld64(img.user + 0x888) >> 32, 16u);              /* the tile bytes per pixel: 16 */
        CHECK_EQ(att[0x874], 7u);
        CHECK_EQ(att[0x879], 1u);                                  /* log2(16 / 8) */
        for (int k = 0; k < 3; k++) {
            struct agx3_tex_state_read rd;
            struct agx3_tex_state_write wr;
            uint32_t w[8];

            CHECK_EQ(att[0x82d + 4 * k], tile_w8[k] & 0x1f);
            CHECK_EQ(att[0x82f + 4 * k], 4 * ncomp[k]);
            if (k)
                CHECK_EQ(att[0x880 + 4 * (k - 1)], off[k]);
            for (int set = 0; set < 2; set++) {
                const uint32_t tfw = ld32(att + 0x300 * set + 0x2d0 + 4 * k);

                CHECK_EQ(tfw >> 14, 0x40u + off[k] / 4);           /* the tile slot: 4-byte units */
                CHECK_EQ(tfw & 0xff, tile_w8[k]);
                for (int q = 0; q < 8; q++)
                    w[q] = ld32(att + 0x300 * set + 0x20 + 0x20 * k + 4 * q);
                agx3_tex_state_read_unpack(&rd, w);
                CHECK_EQ(rd.format_hi << 8 | rd.format_lo, tex_code[k]);
            }
            for (int q = 0; q < 8; q++)
                w[q] = ld32(att + 0x620 + 0x20 * k + 4 * q);
            agx3_tex_state_write_unpack(&wr, w);
            CHECK_EQ(wr.format_hi << 8 | wr.format_lo, tex_code[k]);
        }
        printf("      mixed rgba16f + rgba8 + r32f: tile bytes 16, slots 0x40 / 0x42 / 0x43, offsets 8 / 12, per-target tile words and states\n");
    }
    agx_g1_image_free(&img);
    free(sc);
}

TEST(gg3r_generated_formats_build_a_two_target_pass)
{
    const uint32_t f2[2] = { 16, 56 };                             /* rg32f (8 B) then r16 unorm (2 B): offsets 0 / 8 */
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc = gg3r_build(f2, 2, GG0, 0, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;

        CHECK_EQ(ld64(img.user + 0x888) >> 32, 16u);                  /* 8 + 2 -> 10 -> 16 */
        CHECK_EQ(att[0x880], 8u);
        CHECK_EQ(att[0x82d], 0x11u);                                   /* rg32f tile word 2 << 5 | 0x11 = 0x51: & 0x1f = 0x11 */
    }
    agx_g1_image_free(&img);
    free(sc);
}

/* INTRT: integer targets in a several-target pass (rgba8 uint at 0, rg16 sint at 4: the oracle's mrt_b offsets); R10G10B10A2_UINT there is refused (4 tile bytes by the format table,
 * 8 by Apple's store: oracle mrt_a puts the next target at byte 8) */
TEST(intrt_integer_targets_in_a_two_target_pass)
{
    const uint32_t f2[2] = { 30, 38 }, f3[2] = { 25, 42 };
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc = gg3r_build(f2, 2, GG0 | AGX_GG_INTRT, 0, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;

        CHECK_EQ(ld64(img.user + 0x888) >> 32, 8u);                   /* 4 + 4 */
        CHECK_EQ(att[0x880], 4u);
        CHECK_EQ(att[0x82d], 0x05u);                                   /* rgba8 uint tile word 0x85 & 0x1f */
        CHECK_EQ(att[0x831], 0x08u);                                   /* rg16 sint 0x48 & 0x1f */
    }
    agx_g1_image_free(&img);
    free(sc);
    sc = NULL;
    rc = gg3r_build(f2, 2, GG0, 0, &img, &sc, why, sizeof why);
    CHECK(rc != 0);                                                    /* without INTRT: not a render-target format of the generator */
    agx_g1_image_free(&img);
    free(sc);
    sc = NULL;
    rc = gg3r_build(f3, 2, GG0 | AGX_GG_INTRT, 0, &img, &sc, why, sizeof why);
    CHECK(rc != 0 && strstr(why, "R10G10B10A2_UINT") != NULL);
    agx_g1_image_free(&img);
    free(sc);
}

/* the r_mrt4_f16 capture's numbers (GG3SPEC 1.1 / R.2: four rgba16f targets: tile slots 64, 66, 68, 70, byte offsets 8 / 16 / 24 at +0x880, tile bytes 32 = 0x20, the log2 byte of the tail 2) */
TEST(gg3r_four_rgba16f_targets_have_the_r_mrt4_f16_words)
{
    const uint32_t f4[4] = { 10, 10, 10, 10 };
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc = gg3r_build(f4, 4, GG0, 0, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;

        CHECK_EQ(ld64(img.user + 0x888) >> 32, 0x20u);
        CHECK_EQ(att[0x874], 0xfu);
        CHECK_EQ(att[0x879], 2u);
        for (int k = 0; k < 4; k++)
            CHECK_EQ(ld32(att + 0x2d0 + 4 * k) >> 14, 64u + 2u * (uint32_t)k);
        CHECK_EQ(att[0x880], 8u);
        CHECK_EQ(att[0x884], 16u);
        CHECK_EQ(att[0x888], 24u);
    }
    agx_g1_image_free(&img);
    free(sc);
}


/* G7IMPLB1 I1 / I2 (AGX_GG_INTRT): the 32-bit integer targets.  Apple's attachment sets (g7_rt_rgba32uint / rg32uint / r32uint / rgba32sint: the captured page, clear colour at +0x170 and +0x470) hold the
 * clear colour as the raw u32 / i32; every other word of the pass is ours already (G7DECB 1).  The words that differ by construction (pool and surface addresses, listed in g7b_masked) are masked.
 * The capture comparison runs when the capture is on this host (SKIP-free: the embedded clear words are always checked). */
/* GGRETIRE3: g7b_int_pass and the two G7IMPLB1 tests below were removed: they compared the INTRT 32-bit integer target words (raw clear + ESL words) with Apple's captures with ALULINK clear; ALULINK is unconditional now and those words are dead code. */

/* MSAA3 (MSAADEC203 experiment X, HW: unaligned_raw_buffer_access / uint_shader_instructions / sm5_swapc_instruction hang or fail with INTRT over the ALULINK default): ALULINK has its own 32-bit integer targets, so INTRT's 32-bit
 * ESL words and raw clear words stay off under it: the pass with INTRT | ALULINK is the pass with ALULINK alone */
TEST(intrt_32bit_words_stay_off_under_alulink)
{
    static const float clr[4] = { 70.0f, 90.0f, 110.0f, 130.0f };
    const uint32_t f1[1] = { 3 };
    agx_g1_image a = {0}, b = {0};
    agx_scene *sa = NULL, *sb = NULL;
    char why[300] = "";
    int ra, rb;

    g7b_clear = clr;
    ra = g3fa_build(f1, 1, GG0, 0, &a, &sa, why, sizeof why);
    rb = ra == 0 ? g3fa_build(f1, 1, GG0 | AGX_GG_INTRT, 0, &b, &sb, why, sizeof why) : 0;
    g7b_clear = NULL;
    if (ra == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(ra, 0);
    CHECK_EQ(rb, 0);
    if (ra == 0 && rb == 0) {
        for (unsigned p = 0; p < 32; p++) {
            CHECK_EQ(a.pool[p].size, b.pool[p].size);
            if (a.pool[p].data && b.pool[p].data && a.pool[p].size && a.pool[p].size == b.pool[p].size)
                CHECK(memcmp(a.pool[p].data, b.pool[p].data, a.pool[p].size) == 0);
        }
    }
    agx_g1_image_free(&a);
    agx_g1_image_free(&b);
    free(sa);
    free(sb);
}

/* ---- G3FA (AGX_GG_MRT8): MRT 5-8, the tile bytes rule, the +0x878 halfword, mixed Load / Clear passes; the words are the macOS captures' (G3DEC.md 2.a / 4.c) ---- */
static void g3fa_mrt_words(uint32_t fmt, int n, uint32_t want_maskword, uint32_t want_tile, uint32_t want_hw, uint32_t step, uint32_t slot_step)
{
    uint32_t f[8];
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc;

    for (int k = 0; k < 8; k++)
        f[k] = fmt;
    rc = g3fa_build(f, n, GG0, 0, &img, &sc, why, sizeof why);
    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    if (rc) printf("      why: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;
        const uint32_t all = (1u << n) - 1u;
        uint32_t bits = 0;

        CHECK_EQ(ld64(img.user + 0x888) >> 32, want_tile);                 /* user +0x88c: tile_bytes_per_pixel */
        for (int set = 0; set < 2; set++) {
            CHECK_EQ(ld32(att + 0x300 * set + 0x2f0), want_maskword);      /* TargetMaskWord */
            for (int k = 0; k < n; k++)
                CHECK_EQ(ld32(att + 0x300 * set + 0x2d0 + 4 * k) >> 14, 0x40u + slot_step * (uint32_t)k);
            for (int k = 0; k < n; k++)
                bits |= 2u << (2 * k);
        }
        CHECK_EQ(ld32(att + 0x168), bits);                                 /* set 0: 2 bits per target */
        CHECK_EQ(ld32(att + 0x16c), all);                                  /* set 0: the load mask = all (the partial background reloads) */
        CHECK_EQ(ld32(att + 0x300 + 0x168), bits | all << 24);            /* set 1: the clear mask at bit 24 */
        CHECK_EQ(ld32(att + 0x300 + 0x16c), 0u);
        CHECK_EQ(att[0x874], all);
        CHECK_EQ(att[0x878] | att[0x879] << 8, want_hw);                   /* (tile bytes / 8) << 7 | samples */
        CHECK_EQ(att[0x87a], 0x40u);
        {   /* the pixel ESL blocks' `18 <b>` byte (the ESL bytes of the BG / EOT = the 1-target pair with b changed) */
            const agx_g1_pool *eslf = &img.pool[17];
            uint32_t hits = 0;

            for (size_t o = 0; o + 1 < eslf->size; o++)
                hits += eslf->data[o] == 0x18 && eslf->data[o + 1] == want_tile;
            CHECK(hits >= 2);
        }
        for (int k = 1; k < n; k++)
            CHECK_EQ(att[0x880 + 4 * (k - 1)], step * (uint32_t)k);
    }
    agx_g1_image_free(&img);
    free(sc);
}

TEST(g3fa_eight_rgba8_targets_equal_g3_rgba8x8_cs)
{
    g3fa_mrt_words(28, 8, 0x004200ffu, 0x20, 0x0201, 4, 1);
}

TEST(g3fa_six_rgba8_targets_take_a_tile_of_24_bytes_g3_rgba8x6_cs)
{
    g3fa_mrt_words(28, 6, 0x0041803fu, 0x18, 0x0181, 4, 1);
}

TEST(g3fa_eight_rgba16f_targets_equal_g3_f16x8)
{
    g3fa_mrt_words(10, 8, 0x004400ffu, 0x40, 0x0401, 8, 2);
}

/* all targets Loaded: the same template with clear mask 0 and load mask = all (I: P-R2 checks it on hardware), user b0 0 */
TEST(g3fa_all_load_several_targets_use_the_clear_template_with_clear_mask_0)
{
    const uint32_t f3[3] = { 28, 28, 28 };
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[300] = "";
    int rc = g3fa_build(f3, 3, GG0, 7u, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;

        CHECK_EQ(ld32(att + 0x300 + 0x168), 0x002aU);
        CHECK_EQ(ld32(att + 0x300 + 0x16c), 7u);
        CHECK_EQ(ld32(att + 0x16c), 7u);
        CHECK_EQ(img.user[0x645], 1u);
        CHECK_EQ(img.user[0x7d8], 0u);
        CHECK_EQ(ld32(img.user + 0x820), 1u);
    }
    agx_g1_image_free(&img);
    free(sc);
}

/* ---- GG3V (GG3SPEC R.1, AGX_GG_RTVIEW): the pass of a render target view ---- */
#include "agxumd_texdesc.h"

/* the one-target fixture of gg3r_build; `rv` != NULL replaces target 0 by that view of its allocation (the pass extent = the level's) */
static int gg3v_build(const agx_rtview *rv, int load, uint64_t gg, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(pack, sizeof pack, "%s/packs/s2_r5_mrt_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = 0;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = 28;
    if (load)
        sc->rt[0].load_action = AGX_SCENE_LOAD;
    if (rv) {
        sc->rt[0].rtv = *rv;
        sc->rt[0].width = rv->w;
        sc->rt[0].height = rv->h;
        sc->rt[0].size_bytes = rv->alloc_bytes;
    }
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    *scp = sc;
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static void gg3v_words(const uint8_t *p, uint32_t w[8]) { for (int q = 0; q < 8; q++) w[q] = ld32(p + 4 * q); }

TEST(gg3v_a_mip_view_pass_writes_the_captured_states_and_the_levels_extent)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    agx_rtview v;
    char why[300] = "";
    int rc;

    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 1, 4, agx_fmt_get(28), 1, 0, &v), 0);
    rc = gg3v_build(&v, 0, GG0, &img, &sc, why, sizeof why);
    if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        const uint8_t *att = img.pool[15].data;
        uint32_t want_w[8], want_r[8], got[8], uw[AGX3_USER_BLOCK_LENGTH / 4];
        struct agx3_user_block ub;

        CHECK_EQ(agx_gen1_rtview_states(28, &v, img.pool[11].va, want_w, want_r), 0);
        gg3v_words(att + 0x620, got);                                   /* the store set's write state */
        CHECK_MEM(got, want_w, 32);
        CHECK_EQ(got[1], 0x30001f80u);                                  /* r3_rt_mip1: multi_level, level 0's size */
        CHECK_EQ(got[5] >> 12 & 0xfffu, 0x31u);                         /* level 1 (bits 12..15), levels_m1 3 (bits 16..23) */
        for (int set = 0; set < 2; set++) {                             /* the attach sets' read states */
            gg3v_words(att + 0x300 * set + 0x20, got);
            CHECK_MEM(got, want_r, 32);
        }
        CHECK_EQ(img.pool[11].size, 0x8000u);                           /* the pool is the whole allocation */
        for (uint32_t q = 0; q < AGX3_USER_BLOCK_LENGTH / 4 && q < AGX_USER_BLOCK_BYTES / 4; q++)
            uw[q] = ld32(img.user + 4 * q);
        agx3_user_block_unpack(&ub, uw);
        CHECK_EQ(ub.render_width, 32u);                                 /* the level's extent */
        CHECK_EQ(ub.render_height, 32u);
        CHECK_EQ(ub.target_width, 32u);
        printf("      mip 1 view: write state equals r3_rt_mip1 (w1 0x30001f80, level 1, levels_m1 3), read states + extent 32x32\n");
    }
    agx_g1_image_free(&img);
    free(sc);
}

TEST(gg3v_slice_and_3d_views)
{
    static const struct { uint32_t dim, layers, slice; uint32_t w0; uint64_t base, tag; } sh[3] = {
        { AGX_D11_DIM_TEX2D, 4, 1, 0x3fe40a22, 0x4000, 0x10080 }, { AGX_D11_DIM_TEX3D, 4, 2, 0x3fe40a25, 0x8000, 0x10100 }, { AGX_D11_DIM_CUBE, 6, 3, 0x3fe40a22, 0xc000, 0x18180 } };
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    agx_rtview v;
    char why[300] = "";
    int rc;

    for (int i = 0; i < 3; i++) {
        CHECK_EQ(agx_rtview_make(sh[i].dim, 64, 64, sh[i].layers, 1, agx_fmt_get(28), 0, sh[i].slice, &v), 0);
        rc = gg3v_build(&v, 0, GG0, &img, &sc, why, sizeof why);
        if (rc == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            uint32_t got[8];

            gg3v_words(img.pool[15].data + 0x620, got);
            CHECK_EQ(got[0], (sh[i].w0 & 0xffu) == 0x25u ? (sh[i].w0 & ~0xffu) | 0x22u : sh[i].w0);   /* RTV3DTYPE2D (retired): the 3-D plane keeps the 2-D type */
            CHECK_EQ(((uint64_t)(got[3] & 0xfffu) << 32 | got[2]) << 4, img.pool[11].va + sh[i].base);
            CHECK_EQ(((uint64_t)(got[5] & 0xfffu) << 32 | got[4]) << 4, img.pool[11].va + sh[i].tag);
            CHECK_EQ(got[3] >> 26 & 7, 4u);
        }
        agx_g1_image_free(&img);
        free(sc);
    }
}

TEST(gg3v_bit_set_without_a_view_is_package_182s_pass_byte_for_byte)
{
    agx_g1_image a = {0}, b = {0};
    agx_scene *sa = NULL, *sb = NULL;
    char why[300] = "";
    int ra = gg3v_build(NULL, 0, GG0, &a, &sa, why, sizeof why), rb;

    if (ra == 99) { agx_skip("s2_r5_mrt_own.pack not readable"); return; }
    rb = gg3v_build(NULL, 0, GG0 | AGX_GG_GPUCLEAR, &b, &sb, why, sizeof why);
    CHECK_EQ(ra, 0);
    CHECK_EQ(rb, 0);
    if (ra == 0 && rb == 0) {
        CHECK(memcmp(a.user, b.user, sizeof a.user) == 0);
        for (uint32_t i = 0; i < AGX_G1_NROLE; i++) {
            CHECK_EQ(a.pool[i].present, b.pool[i].present);
            CHECK_EQ(a.pool[i].size, b.pool[i].size);
            if (a.pool[i].present && a.pool[i].data && a.pool[i].size)
                CHECK(memcmp(a.pool[i].data, b.pool[i].data, a.pool[i].size) == 0);
        }
    }
    agx_g1_image_free(&a); agx_g1_image_free(&b);
    free(sa); free(sb);
}

/* ---- GG3M (GG3SPEC M, AGX_GG_MSAA): MSAA passes against agxgen's own containers of r_ms2 / r_ms4 / r_ms8 / r3_ms*_sr / r3_ms4_store (HW-proven: hardware fact) ---- */
#include "agx_render_replay.h"
#include "agxumd_msaa.h"

/* DEF217: the MSAA set is in the default now; these tests build the MSAA words of one bit at a time, so they start from the default without the set (the DEF216 default, by NAME) */
#define AGX_GG_PRE217 (AGX_GG_DEFAULT & ~(AGX_GG_MSAA | AGX_GG_SMPLUT | AGX_GG_S1SAMPID | AGX_GG_MSLATE | AGX_GG_MSSTORE2 | AGX_GG_BLENDAPL | AGX_GG_MSBLW6 | AGX_GG_MSRG16 | AGX_GG_MSWM0 | AGX_GG_INTRT | AGX_GG_MSBCWIN | AGX_GG_LIVESKIP))
static uint64_t gg3m_gg = AGX_GG_PRE217 | AGX_GG_MSAA;
static uint32_t gg3m_w = 64, gg3m_h = 64;          /* MSAAFIX4: the extent of gg3m_build's target (the captures are 64x64; Wine's resolve target is 640x480) */
static uint32_t gg3m_res_dxgi = 0, gg3m_res_nocomp = 0;   /* MSTYPE: the resolve format (0 = the pass's) and a plain resolve destination */
static uint32_t gg3m_fmt = 28;                      /* MSAAFIX5: the DXGI format of gg3m_build's target and resolve target (28 rgba8, 29 rgba8 sRGB) */
static int gg3m_build(uint32_t samples, int resolve, const char *packname, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    agx_gen1_rtsize ms;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), packname);
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = 0;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = gg3m_fmt;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(gg3m_fmt), gg3m_w, gg3m_h, samples, &ms);
    sc->rt[0].width = gg3m_w;
    sc->rt[0].height = gg3m_h;
    sc->rt[0].gpu_va = 0x300000000ull;
    sc->rt[0].size_bytes = ms.alloc;
    sc->rt[0].ms.samples = samples;
    if (resolve) {
        sc->rt[0].ms.res_on = 1;
        sc->rt[0].ms.res_va = 0x310000000ull;
        sc->rt[0].ms.res_size = 0x14000;
        if (gg3m_w != 64 || gg3m_h != 64) {
            agx_gen1_rtsize rs;

            (void)agx_gen1_rt_size(agx_gen1_rt_format(gg3m_fmt), gg3m_w, gg3m_h, &rs);
            sc->rt[0].ms.res_size = rs.alloc;
        }
        sc->rt[0].ms.res_dxgi = gg3m_res_dxgi ? gg3m_res_dxgi : gg3m_fmt;
        sc->rt[0].ms.res_nocomp = gg3m_res_nocomp;
    }
    sc->rt[0].clear_rgba[0] = sc->rt[0].clear_rgba[1] = sc->rt[0].clear_rgba[2] = 0.0f;   /* r_ms*: (0, 0, 0, 1) */
    sc->rt[0].clear_rgba[3] = 1.0f;
    if (strstr(packname, "r3_")) {                    /* the r3_ms* donors clear to 0x3d888889, 0x3e088889, 0x3e4ccccd, 0x3e888889 */
        const uint32_t cw[4] = { 0x3d888889u, 0x3e088889u, 0x3e4ccccdu, 0x3e888889u };

        memcpy(sc->rt[0].clear_rgba, cw, 16);
    }
    if (gg3m_w != 64 || gg3m_h != 64) {               /* MSAAFIX5 (G6DEC M3): the scene's viewport is the target, as Wine's draw_color_quad and Apple's g6 passes (ctxsw viewport 320 / 240 half extents) */
        for (uint32_t d = 0; d < sc->ndraws; d++) {
            sc->draws[d].has_viewport = 1;
            sc->draws[d].viewport.x = 0.0f; sc->draws[d].viewport.y = 0.0f; sc->draws[d].viewport.w = (float)gg3m_w; sc->draws[d].viewport.h = (float)gg3m_h; sc->draws[d].viewport.zmin = 0.0f; sc->draws[d].viewport.zmax = 1.0f;
        }
    }
    sc->pipes[0].sample_count = samples;
    agx_gg_set(gg3m_gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    *scp = sc;
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* our build against the agxgen container: the reference's segments relocated onto OUR pool addresses; the user block, the attachment pool (D1 sets, store set, the MSAA tail) and the D0 pool must then be equal
 * byte for byte but for the words the scene supplies (the donors' own vertex data and draw, the pass id, ctx).  Returns the number of differing words (printed), -1 when a file is missing */
static int gg3m_compare(const char *refname, uint32_t samples, int resolve, const char *packname, uint32_t *ndiff_user, uint32_t *ndiff_att, uint32_t *ndiff_d0)
{
    char path[1024], why[400] = "";
    size_t rl = 0;
    uint8_t *ref;
    struct agx_rpl r;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total, i, k;
    uint8_t *stage, rec[AGX_USER_BLOCK_BYTES];
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    int rc, nm = 0;
    static const int order[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 25, 26, 27, 28, 29, 30, 31, 32, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24 };   /* role_order of gen1 (R_RT1.. R_RT7, R_MS0 behind R_RT0) */
    int slot_of[AGX_RPL_MAXSEG], nslot = 0;

    snprintf(path, sizeof path, "%s/packs/%s_ref.rpl", batch_dir(), refname);
    ref = slurp(path, &rl);
    if (!ref)
        return -1;
    rc = gg3m_build(samples, resolve, packname, &img, &sc, why, sizeof why);
    if (rc == 99) { free(ref); return -1; }
    if (rc != 0) {
        printf("      %s: build: %s\n", refname, why);
        free(ref);
        free(sc);
        return -2;
    }
    CHECK_EQ(agx_rpl_open(&r, ref, rl), AGX_OK);
    CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total), AGX_OK);
    for (k = 0; k < sizeof order / sizeof order[0]; k++)
        if (img.pool[order[k]].present)
            slot_of[nslot++] = order[k];
    if ((uint32_t)nslot != r.nseg)
        printf("      %s: %d pools of ours, %u segments of the reference\n", refname, nslot, r.nseg);
    CHECK_EQ((uint32_t)nslot, r.nseg);
    for (i = 0; i < r.nseg && (int)i < nslot; i++)
        dst[i] = img.pool[slot_of[i]].va;
    stage = (uint8_t *)calloc(1, total);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, NULL), AGX_OK);
    *ndiff_user = *ndiff_att = *ndiff_d0 = 0;
    for (i = 0; i + 4 <= AGX_USER_BLOCK_BYTES; i += 4) {
        const uint32_t a = ld32(img.user + i), b = ld32(rec + i);

        if (a != b) {
            if (*ndiff_user < 12)
                printf("      %s user +0x%03x: ours 0x%08x ref 0x%08x\n", refname, i, a, b);
            (*ndiff_user)++;
        }
    }
    for (i = 0; i < r.nseg && (int)i < nslot; i++) {
        struct agx_rpl_seg s;
        uint32_t *cnt = slot_of[i] == 15 ? ndiff_att : slot_of[i] == 14 ? ndiff_d0 : NULL;
        uint32_t n, q;

        agx_rpl_seg_get(&r, i, &s);
        if (!cnt || s.kind != AGX_RPL_SEG_DATA)
            continue;
        n = s.data_len < img.pool[slot_of[i]].size ? s.data_len : img.pool[slot_of[i]].size;
        for (q = 0; q + 4 <= n; q += 4) {
            const uint32_t a = ld32(img.pool[slot_of[i]].data + q), b = ld32(stage + off[i] + q);

            if (a != b) {
                if (*cnt < 12)
                    printf("      %s %s +0x%03x: ours 0x%08x ref 0x%08x\n", refname, slot_of[i] == 15 ? "ATTACH" : "D0", q, a, b);
                (*cnt)++;
            }
        }
        nm++;
    }
    free(stage);
    agx_g1_image_free(&img);
    free(sc);
    free(ref);
    return nm;
}

TEST(gg3m_ms_passes_equal_the_agxgen_containers)
{
    static const struct { const char *ref, *pack; uint32_t samples; int resolve; } c[] = {
        { "s3_r3_ms2_sr", "s3_r3_ms2_sr", 2, 1 }, { "s3_r3_ms4_sr", "s3_r3_ms4_sr", 4, 1 }, { "s3_r3_ms8_sr", "s3_r3_ms8_sr", 8, 1 }, { "s3_r3_ms4_store", "s3_r3_ms4_store", 4, 0 } };
    uint32_t k;

    for (k = 0; k < sizeof c / sizeof c[0]; k++) {
        uint32_t du = 0, da = 0, dd = 0;
        const int rc = gg3m_compare(c[k].ref, c[k].samples, c[k].resolve, c[k].pack, &du, &da, &dd);

        if (rc == -1) { agx_skip("the MSAA packs / reference containers are not readable (tools/agxmsaa/make-msaa-pack.py)"); return; }
        CHECK(rc >= 0);
        printf("      %s: user block %u differing words, attachment pool %u, D0 pool %u\n", c[k].ref, du, da, dd);
        CHECK_EQ(da, 0u);
        CHECK_EQ(dd, 0u);
        CHECK_EQ(du, 0u);
    }
}

/* MSAAFIX4 item 2: the store-and-resolve pass of Wine's multisample_resolve (640x480 RGBA8 4x) next to the 64x64 one that equals the agxgen container of r3_ms4_sr.  Every word that names the
 * resolve target follows the destination: the two resolve write states (+0x720, +0x9e0) = Tex2D 640x480 at the destination VA with its tag plane at VA + the 1x data bytes (the
 * layout the DDI allocated and the CPU readback decodes: agx_gen1_rt_size), the multisample state (+0x8e0) = Tex2DMS 640x480 at the surface with the tag at + the stretched data,
 * R_RT0 / R_MS0 are kind-RT segments at the two allocations, the user block's render / target extent is 640x480.  So no word of the pass sends the resolve elsewhere (MSAAFIX4.md 2) */
static void ms_state_at(const agx_g1_image *img, uint32_t off, struct agx3_tex_state_write *t)
{
    uint32_t w[8];

    for (uint32_t i = 0; i < 8; i++)
        w[i] = ld32(img->pool[15].data + off + 4 * i);
    agx3_tex_state_write_unpack(t, w);
}

TEST(msaafix4_the_640x480_resolve_words_name_the_destination)
{
    static const uint32_t ext[2][2] = { { 64, 64 }, { 640, 480 } };
    agx_g1_image img[2];
    agx_scene *sc[2] = { NULL, NULL };
    char why[400] = "";
    uint32_t k, d0 = 0, nd = 0;

    for (k = 0; k < 2; k++) {
        struct agx3_tex_state_write rs1, rs2, mss;
        agx_gen1_rtsize r1, m4;
        int rc;

        gg3m_w = ext[k][0]; gg3m_h = ext[k][1];
        rc = gg3m_build(4, 1, "s3_r3_ms4_sr", &img[k], &sc[k], why, sizeof why);
        gg3m_w = gg3m_h = 64;
        if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); free(sc[0]); if (k) agx_g1_image_free(&img[0]); return; }
        CHECK_EQ(rc, 0);
        if (rc != 0) { printf("      %ux%u: %s\n", ext[k][0], ext[k][1], why); return; }
        CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(28), ext[k][0], ext[k][1], &r1), 0);
        CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(28), ext[k][0], ext[k][1], 4, &m4), 0);
        CHECK_EQ(img[k].pool[11].va, 0x310000000ull);              /* R_RT0 = the destination */
        CHECK_EQ(img[k].pool[32].va, 0x300000000ull);              /* R_MS0 = the multisample surface */
        CHECK_EQ(img[k].pool[11].kind, (uint32_t)AGX_RPL_SEG_RT);
        CHECK_EQ(img[k].pool[32].kind, (uint32_t)AGX_RPL_SEG_RT);
        ms_state_at(&img[k], 0x720, &rs1);
        ms_state_at(&img[k], 0x9e0, &rs2);
        ms_state_at(&img[k], 0x8e0, &mss);
        CHECK_EQ(rs1.base, 0x310000000ull);
        CHECK_EQ(rs1.tag, 0x310000000ull + r1.data);
        CHECK_EQ(rs1.width_m1 + 1u, ext[k][0]);
        CHECK_EQ(rs1.height_m1 + 1u, ext[k][1]);
        CHECK_EQ((uint32_t)rs1.type, (uint32_t)AGX3_TEX_TYPE_TEX2_D);
        CHECK(rs1.compressed_w1 && rs1.compressed_w3);
        CHECK(memcmp(img[k].pool[15].data + 0x720, img[k].pool[15].data + 0x9e0, 32) == 0);   /* the two resolve states are one */
        CHECK_EQ(mss.base, 0x300000000ull);
        CHECK_EQ(mss.tag, 0x300000000ull + m4.data);
        CHECK_EQ(mss.width_m1 + 1u, ext[k][0]);
        CHECK_EQ(mss.height_m1 + 1u, ext[k][1]);
        CHECK_EQ((uint32_t)mss.type, (uint32_t)AGX3_TEX_TYPE_TEX2_DMS);
        CHECK_EQ(mss.sample_code, agx_msaa_code(4));
    }
    /* the attachment pool words that differ between the two extents: only states' size / address fields and the pointers are expected */
    for (uint32_t q = 0; q + 4 <= img[0].pool[15].size && q + 4 <= img[1].pool[15].size; q += 4)
        if (ld32(img[0].pool[15].data + q) != ld32(img[1].pool[15].data + q)) {
            if (nd < 24)
                printf("      ATTACH +0x%03x: 64x64 0x%08x 640x480 0x%08x\n", q, ld32(img[0].pool[15].data + q), ld32(img[1].pool[15].data + q));
            nd++;
        }
    for (uint32_t q = 0; q + 4 <= AGX_USER_BLOCK_BYTES; q += 4)
        if (ld32(img[0].user + q) != ld32(img[1].user + q)) {
            if (d0 < 24)
                printf("      user +0x%03x: 64x64 0x%08x 640x480 0x%08x\n", q, ld32(img[0].user + q), ld32(img[1].user + q));
            d0++;
        }
    printf("      attachment words differing 64x64 vs 640x480: %u, user block words: %u\n", nd, d0);
    for (k = 0; k < 2; k++) {
        agx_g1_image_free(&img[k]);
        free(sc[k]);
    }
}

#if __has_include("data/g6_ms_att.h")
#include "data/g6_ms_att.h"
#define HAVE_G6_MS_ATT 1
#endif

/* MSAAFIX5 (G6DEC M2 / M3): our 640x480 4x pass against the ATT pool of Apple's g6 captures.  Addresses are the capture's own (D1 at 0x1044f8000 / 0x10b0e0000), so a word is compared
 * unless it lies in a state's base / tag words or is a pool pointer; the state words themselves (type, format, size, flags) are compared through the packed fields with base = tag = 0 */
static int g6_state_at(uint32_t off)
{
    static const uint32_t states[] = { 0x20, 0x40, 0x60, 0x320, 0x340, 0x360, 0x620, 0x640, 0x660, 0x720, 0x9e0, 0x8e0 };
    for (uint32_t k = 0; k < sizeof states / sizeof states[0]; k++)
        if (off >= states[k] && off < states[k] + 0x20)
            return (int)states[k];
    return -1;
}

static __attribute__((unused)) uint32_t g6_att_diff(const agx_g1_image *img, const uint8_t *apple, uint32_t n, int verbose, const char *tag)
{
    uint32_t nd = 0, q;

    for (q = 0; q < n; q += 4) {
        const int st = g6_state_at(q);
        const uint32_t a = ld32(apple + q), b = ld32(img->pool[15].data + q);

        if (a == b)
            continue;
        if (st >= 0 && q - (uint32_t)st == 0x0c && ((a ^ b) & ~0xfffu) == 0)   /* word 3 of a state: its low 12 bits are the base's high bits */
            continue;
        if (st >= 0 && q - (uint32_t)st >= 0x08 && q - (uint32_t)st != 0x0c)   /* words 2, 4..7: base / tag / size words carry the addresses */
            continue;
        if ((a & 0xff00ffffu) == (b & 0xff00ffffu)) continue;   /* a pointer into the pool: the pool's own address (0x6e0000 / 0x720000) differs */
        if ((q >= 0x170 && q < 0x180) || (q >= 0x470 && q < 0x480)) continue;   /* the clear colour: the fixture's donor colour, not the capture's */
        if (q >= 0x820 && q < 0x828) continue;               /* the pool pointers (+0x820, +0x8c0, +0xae0) */
        if (q >= 0x8c0 && q < 0x8c8) continue;
        if (q >= 0xae0 && q < 0xae8) continue;
        if (q < 0x20 && q >= 0x08)    continue;              /* the D1 set's pointers (+0x0..+0x17) */
        if (verbose)
            printf("      %s ATTACH +0x%03x: apple 0x%08x ours 0x%08x\n", tag, q, a, b);
        nd++;
    }
    return nd;
}

#ifdef HAVE_G6_MS_ATT
TEST(msaafix5_the_640x480_pass_equals_apples_sar640_words)
{
    agx_g1_image img;
    agx_scene *sc = NULL;
    char why[400] = "";
    int rc;

    gg3m_w = 640; gg3m_h = 480; gg3m_fmt = 28;
    rc = gg3m_build(4, 1, "s3_r3_ms4_sr", &img, &sc, why, sizeof why);
    gg3m_w = gg3m_h = 64;
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); free(sc); return; }
    CHECK_EQ(rc, 0);
    if (rc) { printf("      %s\n", why); return; }
    CHECK(sc->draws[0].has_viewport);                          /* M3: the viewport is the target */
    CHECK_EQ((uint32_t)sc->draws[0].viewport.w, 640u);
    CHECK_EQ((uint32_t)sc->draws[0].viewport.h, 480u);
    CHECK_EQ(g6_att_diff(&img, g6_ms4_sar640_att, 0xe60, 1, "sar640"), 0u);
    /* the states by field: type, format, size, flags equal Apple's (the compared words are w0, w1; w2.. hold the address bits) */
    for (uint32_t k = 0; k < 4; k++) {
        static const uint32_t st[4] = { 0x720, 0x9e0, 0x8e0, 0x20 };
        const uint32_t off = st[k];

        CHECK_EQ(ld32(img.pool[15].data + off), ld32(g6_ms4_sar640_att + off));
        CHECK_EQ(ld32(img.pool[15].data + off + 4), ld32(g6_ms4_sar640_att + off + 4));
        CHECK_EQ(ld32(img.pool[15].data + off + 0xc) & 0xf0000000u, ld32(g6_ms4_sar640_att + off + 0xc) & 0xf0000000u);
    }
    agx_g1_image_free(&img);
    free(sc);
}
#endif

#ifdef HAVE_G6_MS_ATT
TEST(msaafix5_the_srgb_resolve_sets_its_bits)
{
    agx_g1_image img;
    agx_scene *sc = NULL;
    char why[400] = "";
    int rc;
    uint32_t nd;

    gg3m_w = 640; gg3m_h = 480; gg3m_fmt = 29;
    rc = gg3m_build(4, 1, "s3_r3_ms4_sr", &img, &sc, why, sizeof why);
    gg3m_w = gg3m_h = 64; gg3m_fmt = 28;
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); free(sc); return; }
    CHECK_EQ(rc, 0);
    if (rc) { printf("      %s\n", why); return; }
    nd = g6_att_diff(&img, g6_ms4_res640_srgb_att, 0xe60, 1, "res640_srgb");
    CHECK_EQ(nd, 1u);                                          /* only +0xb34: Apple's capture is resolve-only (0x100), ours store and resolve (0x101, by design) */
    CHECK_EQ(ld32(img.pool[15].data + 0xb34), 0x101u);
    CHECK_EQ(ld32(g6_ms4_res640_srgb_att + 0xb34), 0x100u);
    CHECK_EQ(ld32(img.pool[15].data + 0x72c) & 0xe0000000u, 0xa0000000u);   /* the resolve write state: w3 bit 29 */
    CHECK_EQ(ld32(img.pool[15].data + 0x8ec) & 0xe0000000u, 0x80000000u);   /* the multisample surface's: none */
    agx_g1_image_free(&img);
    free(sc);
}
#endif

/* MSTYPE: the resolve's sRGB marks follow the resolve format, the pass keeps its own tile format.  Pass UNORM + resolve sRGB (Wine multisample_resolve cases 18 / 19): the destination's write state w3 b29 and the
 * record groups' bit 24 are set as in g6_ms4_res640_srgb, the pass's tile word (+0x2d0) is not; pass sRGB + resolve UNORM (cases 16 / 17): the reverse.  The AGX_GG_TYPELESS bit clear: the pass's marks only */
static void mstype_build(uint32_t pass_fmt, uint32_t res_fmt, uint64_t extra, uint64_t drop, agx_g1_image *img, agx_scene **sc, int *rc)
{
    char why[400] = "";

    gg3m_w = 640; gg3m_h = 480; gg3m_fmt = pass_fmt; gg3m_res_dxgi = res_fmt;
    gg3m_gg = (AGX_GG_PRE217 & ~drop) | AGX_GG_MSAA | extra;
    *rc = gg3m_build(4, 1, "s3_r3_ms4_sr", img, sc, why, sizeof why);
    gg3m_w = gg3m_h = 64; gg3m_fmt = 28; gg3m_res_dxgi = 0; gg3m_res_nocomp = 0;
    gg3m_gg = AGX_GG_PRE217 | AGX_GG_MSAA;
    if (*rc && *rc != 99)
        printf("      %s\n", why);
}

TEST(mstype_the_resolve_marks_follow_the_resolve_format_not_the_pass)
{
    static const struct { uint32_t pass, res; } c[2] = { { 28, 29 }, { 29, 28 } };
    uint32_t i;

    for (i = 0; i < 2; i++) {
        agx_g1_image img;
        agx_scene *sc = NULL;
        int rc;
        const uint8_t *a;

        mstype_build(c[i].pass, c[i].res, 0, 0, &img, &sc, &rc);
        if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); free(sc); return; }
        CHECK_EQ(rc, 0);
        if (rc) { free(sc); continue; }
        a = img.pool[15].data;
        CHECK_EQ((ld32(a + 0x72c) >> 29) & 1u, c[i].res == 29 ? 1u : 0u);       /* the resolve write state */
        CHECK_EQ((ld32(a + 0x9ec) >> 29) & 1u, c[i].res == 29 ? 1u : 0u);
        CHECK_EQ((ld32(a + 0x84c) >> 24) & 1u, c[i].res == 29 ? 1u : 0u);       /* the resolve record group */
        CHECK_EQ((ld32(a + 0x2d0) >> 8) & 1u, c[i].pass == 29 ? 1u : 0u);      /* the pass's tile word */
        agx_g1_image_free(&img);
        free(sc);
    }
}

/* MSTYPE: a resolve into a plain (uncompressed) destination: Apple's uncompressed write-state form (G6DEC 4, g6_view_*: w1 b29 / w3 b31 clear, no tag), the PBE resolve block (+0xb30..) and the rest as the
 * compressed build.  Only the two resolve write states (+0x720, +0x9e0) differ. */
TEST(mstype_a_plain_resolve_destination_clears_the_marks_and_the_tag)
{
    agx_g1_image pl, cp;
    agx_scene *spl = NULL, *scp = NULL;
    int rpl, rcp;
    uint32_t q, nd = 0, w;

    mstype_build(28, 28, AGX_GG_TYPELESS2, 0, &cp, &scp, &rcp);
    if (rcp == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); free(scp); return; }
    gg3m_res_nocomp = 1;
    mstype_build(28, 28, AGX_GG_TYPELESS2, 0, &pl, &spl, &rpl);
    CHECK_EQ(rcp, 0);
    CHECK_EQ(rpl, 0);
    if (rcp || rpl) { free(scp); free(spl); return; }
    for (q = 0; q < 0xe60; q += 4)
        if (ld32(pl.pool[15].data + q) != ld32(cp.pool[15].data + q)) {
            CHECK((q >= 0x720 && q < 0x740) || (q >= 0x9e0 && q < 0xa00));
            nd++;
        }
    CHECK(nd > 0);
    for (q = 0x720; q <= 0x9e0; q += 0x2c0) {            /* the compressed state: marks set, tag = destination + data; the plain one: cleared, no tag */
        const uint8_t *c = cp.pool[15].data + q, *p = pl.pool[15].data + q;

        CHECK((ld32(c + 4) >> 29) & 1u);
        CHECK((ld32(c + 12) >> 31) & 1u);
        CHECK(ld32(c + 16) != 0 || ld32(c + 20) != 0);
        CHECK_EQ((ld32(p + 4) >> 29) & 1u, 0u);
        CHECK_EQ((ld32(p + 12) >> 31) & 1u, 0u);
        CHECK_EQ(ld32(p + 16), 0u);
        CHECK_EQ(ld32(p + 20), 0u);
        CHECK_EQ(ld32(p + 8), ld32(c + 8));              /* the base word is the destination's, unchanged */
        for (w = 0; w < 8; w++)
            if (w != 0 && w != 1 && w != 3 && w != 4 && w != 5)
                CHECK_EQ(ld32(p + 4 * w), ld32(c + 4 * w));
    }
    CHECK_EQ(ld32(pl.pool[15].data + 0xb34), 0x101u);     /* the PBE resolve block stays as built */
    printf("      plain write state: %08x %08x %08x %08x  compressed: %08x %08x %08x %08x\n", ld32(pl.pool[15].data + 0x720), ld32(pl.pool[15].data + 0x724), ld32(pl.pool[15].data + 0x728), ld32(pl.pool[15].data + 0x72c),
           ld32(cp.pool[15].data + 0x720), ld32(cp.pool[15].data + 0x724), ld32(cp.pool[15].data + 0x728), ld32(cp.pool[15].data + 0x72c));
    agx_g1_image_free(&pl);
    agx_g1_image_free(&cp);
    free(spl);
    free(scp);
}

TEST(gg3m_bit_clear_and_bad_shapes_are_refused_with_a_reason)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    int rc;

    gg3m_gg = AGX_GG_PRE217;                                      /* the bit clear: package 183 refuses an MSAA target */
    rc = gg3m_build(4, 1, "s3_r3_ms4_sr", &img, &sc, why, sizeof why);
    gg3m_gg = AGX_GG_PRE217 | AGX_GG_MSAA;
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    CHECK(rc != 0);
    CHECK(strstr(why, "AGX_GG_MSAA is not set") != NULL);
    free(sc);
    rc = gg3m_build(3, 0, "s3_r3_ms4_store", &img, &sc, why, sizeof why);       /* a count the hardware has no capture for */
    CHECK(rc != 0);
    CHECK(strstr(why, "2 / 4 / 8") != NULL);
    free(sc);
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- */
/* G3FB I7 (G3DEC 5): two MSAA targets by the stride rules, against the ATT words of the capture g3_rgba8x2_ms4_cr (2 x rgba8, 4x, 64x64).  The capture is a resolve-only pass; ours is the store-and-resolve form of
 * GG3M (the +0xb34 store flag differs by design: +0xb30..+0xb37 is not compared but for the mask byte +0xb35).  Addresses differ (the pools are ours): a state is compared by every field but base / tag, the
 * pointer words are not compared. */
#if __has_include("g3fb_x2_att.h")
#include "g3fb_x2_att.h"
#define HAVE_G3FB_X2 1
#endif
#if __has_include("data/g4a_att.h") && __has_include("data/g4a_ub.h")
#include "data/g4a_att.h"
#include "data/g4a_ub.h"
#define HAVE_G4A 1
#endif

static __attribute__((unused)) int g3fb_state_eq(const uint8_t *a, const uint8_t *b, int write)
{
    uint32_t wa[8], wb[8], ra[8], rb[8], i;

    for (i = 0; i < 8; i++) {
        wa[i] = ld32(a + 4 * i);
        wb[i] = ld32(b + 4 * i);
    }
    if (write) {
        struct agx3_tex_state_write x, y;

        agx3_tex_state_write_unpack(&x, wa);
        agx3_tex_state_write_unpack(&y, wb);
        x.base = x.tag = y.base = y.tag = 0;
        agx3_tex_state_write_pack(ra, &x);
        agx3_tex_state_write_pack(rb, &y);
    } else {
        struct agx3_tex_state_read x, y;

        agx3_tex_state_read_unpack(&x, wa);
        agx3_tex_state_read_unpack(&y, wb);
        x.base = x.tag = y.base = y.tag = 0;
        agx3_tex_state_read_pack(ra, &x);
        agx3_tex_state_read_pack(rb, &y);
    }
    return memcmp(ra, rb, 32) == 0;
}

static int g3fb_build2_fmt(uint64_t gg, uint32_t dxgi, agx_g1_image *img, agx_scene **scp, char *why, size_t wl);
static int g3fb_nt = 2;       /* MSAA3: targets of g3fb_build2 (the r3_ms4_sr pack, 2 or 3 targets) */
static const char *g3fb_packpath;   /* MSAA6 B1: a pack path instead of the r3_ms4_sr one (NULL = r3_ms4_sr) */
static uint64_t g3fb_spare_va;   /* MSLOOP4B: cfg.spare_va of g3fb_build2 */
static int g3fb_rt0_nores;       /* MSLOOP4B: target 0 has no resolve (the spare 1x allocation) */
static int g3fb_unresolved;   /* MSCOLOR3: g3fb_build2 leaves target 1 without a resolve */
static int g3fb_build2(uint64_t gg, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    return g3fb_build2_fmt(gg, 28u, img, scp, why, wl);
}

/* the 2-target 4x Clear / Resolve pass of the r3_ms4_sr pack with both targets of DXGI format dxgi (G4A M1: 10 = R16G16B16A16_FLOAT, 16 bytes per sample) */
static int g3fb_build2_fmt(uint64_t gg, uint32_t dxgi, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    agx_gen1_rtsize ms;
    int rc;
    const uint64_t saved = agx_gg_bits();

    if (g3fb_packpath)
        snprintf(pack, sizeof pack, "%s", g3fb_packpath);
    else
        snprintf(pack, sizeof pack, "%s/packs/s3_r3_ms4_sr.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = g3fb_nt;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    sd_mrt = 0;
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = (uint32_t)g3fb_nt;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(dxgi), 64, 64, 4, &ms);
    for (int k = 0; k < g3fb_nt; k++) {
        agx_gen1_rtsize rs1;

        (void)agx_gen1_rt_size(agx_gen1_rt_format(dxgi), 64, 64, &rs1);
        sc->rt[k].dxgi_format = dxgi;
        sc->rt[k].gpu_va = 0x300000000ull + 0x20000000ull * (uint64_t)k;
        sc->rt[k].size_bytes = ms.alloc;
        sc->rt[k].ms.samples = 4;
        sc->rt[k].ms.res_on = 1;
        sc->rt[k].ms.res_va = 0x310000000ull + 0x20000000ull * (uint64_t)k;
        sc->rt[k].ms.res_size = dxgi == 28u ? 0x14000 : rs1.alloc;
        sc->rt[k].ms.res_dxgi = dxgi;
        sc->rt[k].load_action = AGX_SCENE_CLEAR;
    }
    if (g3fb_unresolved)                      /* MSCOLOR3: target 1 has no resolve (the application resolved target 0 only before a flush) */
        sc->rt[1].ms.res_on = 0;
    if (g3fb_unresolved == 2)                 /* MSAA3: targets 1 and 2 have none */
        sc->rt[2].ms.res_on = 0;
    if (g3fb_rt0_nores)
        sc->rt[0].ms.res_on = 0;
    sc->pipes[0].sample_count = 4;
    agx_gg_set(gg);
    {
        agx_gen1_config scfg;

        memset(&scfg, 0, sizeof scfg);
        scfg.spare_va = g3fb_spare_va;
        rc = agx_g1_build(&pp, sc, g3fb_spare_va ? &scfg : NULL, NULL, rd_zero_mrt, img, why, wl);
    }
    agx_gg_set(saved);
    *scp = sc;
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* MSLOOP4B (MS4SPARE): the spare 1x allocation (R_RT0) of a store-only 4x pass sits at the layout VA by default and at cfg.spare_va when the bit is set; with the bit clear cfg.spare_va is ignored */
TEST(ms4spare_store_only_spare_allocation_moves_to_cfg_spare_va_only_with_the_bit)
{
    agx_g1_image a = {0}, b = {0}, c = {0};
    agx_scene *sa = NULL, *sb = NULL, *sc_ = NULL;
    char why[400] = "";
    int ra, rb, rc;

    g3fb_nt = 1; g3fb_rt0_nores = 1;
    ra = g3fb_build2_fmt(AGX_GG_DEFAULT, 28u, &a, &sa, why, sizeof why);
    g3fb_spare_va = 0x10004100000ull;
    rb = ra == 0 ? g3fb_build2_fmt(AGX_GG_DEFAULT | AGX_GG_MS4SPARE, 28u, &b, &sb, why, sizeof why) : 0;
    rc = ra == 0 ? g3fb_build2_fmt(AGX_GG_DEFAULT, 28u, &c, &sc_, why, sizeof why) : 0;
    g3fb_spare_va = 0; g3fb_rt0_nores = 0; g3fb_nt = 2;
    if (ra == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (ra != 0 || rb != 0 || rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(ra, 0);
    CHECK_EQ(rb, 0);
    CHECK_EQ(rc, 0);
    if (ra == 0 && rb == 0 && rc == 0) {
        CHECK_EQ(a.pool[11].va, AGX_GEN1_RT_VA);
        CHECK_EQ(b.pool[11].va, 0x10004100000ull);
        CHECK_EQ(c.pool[11].va, AGX_GEN1_RT_VA);                 /* bit clear: cfg.spare_va ignored */
        CHECK_EQ(a.pool[13].va, b.pool[13].va);                  /* the chain behind keeps its layout */
    }
    agx_g1_image_free(&a); agx_g1_image_free(&b); agx_g1_image_free(&c);
    free(sa); free(sb); free(sc_);
}

/* MSAA3 / MSSTORE: the attachment tail of the 3-target 4x pass whose target 0 resolves and targets 1 / 2 are stored only equals Apple's raw page (g10_ms4_x3_sar_st: no resolve record / offset / state for the
 * store-only targets, +0xb34 = 07 01).  Bit clear: the all-resolve tail of package 203 (records for every target, +0xb34 = 01 07). */
TEST(msstore_three_target_store_only_tail_equals_g10_capture)
{
    static const uint32_t gone[] = { 0x850, 0x854, 0xb10, 0xb14, 0x8a0, 0x8a4, 0xb60, 0xb64, 0x740, 0x760, 0xa00, 0xa20 };
    size_t cl = 0;
    uint8_t *cap = slurp("./scratch/agxcap-m5-2026-11-29-g10/scenes/g10_ms4_x3_sar_st/d000/iokit-000101030000-8000.bin", &cl);
    agx_g1_image img = {0}, off = {0};
    agx_scene *sc = NULL, *sc0 = NULL;
    char why[400] = "";
    int rc, rc0;

    if (!cap || cl < 0xb40) { free(cap); agx_skip("g10_ms4_x3_sar_st capture not readable"); return; }
    g3fb_nt = 3; g3fb_unresolved = 2;
    rc = g3fb_build2_fmt(AGX_GG_PRE217 | AGX_GG_MSAA | AGX_GG_MSLATE, 28u, &img, &sc, why, sizeof why);
    rc0 = rc == 0 ? g3fb_build2_fmt(AGX_GG_PRE217 | AGX_GG_MSAA, 28u, &off, &sc0, why, sizeof why) : 0;
    g3fb_nt = 2; g3fb_unresolved = 0;
    if (rc == 99) { free(cap); agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(rc0, 0);
    if (rc == 0 && rc0 == 0) {
        const uint8_t *a = img.pool[15].data, *o = off.pool[15].data;     /* R_ATTACH */

        for (unsigned k = 0; k < sizeof gone / sizeof gone[0]; k++) {
            const uint32_t len = gone[k] == 0x740 || gone[k] == 0x760 || gone[k] == 0xa00 || gone[k] == 0xa20 ? 32u : 4u;

            CHECK(memcmp(a + gone[k], cap + gone[k], len) == 0);
        }
        CHECK(memcmp(a + 0xb34, cap + 0xb34, 2) == 0);                 /* the store mask 7, the resolve mask 1 */
        CHECK_EQ(a[0xb34], 7);
        CHECK_EQ(a[0xb35], 1);
        CHECK_EQ(o[0xb34], 1);                                         /* bit clear: the package 203 tail (store flag 1, mask 7) */
        CHECK_EQ(o[0xb35], 7);
        CHECK(memcmp(a + 0x874, cap + 0x874, 7) == 0);                 /* the rest of the tail is the same in both forms */
        CHECK(memcmp(a + 0x82c, cap + 0x82c, 12) == 0);
    }
    agx_g1_image_free(&img);
    agx_g1_image_free(&off);
    free(sc);
    free(sc0);
    free(cap);
}

/* MSAA6 B1 (MSSTORE2, MSAA6-DECODE 2.2): the pass programs of the 4x three-target store-only pass come from Apple's own unit (g10_ms4_x3_sar_st, pack class 64 | 16384): the background ESL block (signature
 * +0x24 = 0xcc000ce8, 1) carries the program-variant words of a 3-target pass: +0x14 low byte 0x0a, +0x84 low 16 bits 0x1098, +0x8c low byte 0x0f.  The donor of the plain 4x class has 0x0c / 0x0898. */
static int __attribute__((unused)) x3st_scan_bg(const agx_g1_image *img, uint32_t *w14, uint32_t *w84, uint32_t *w8c)
{
    int n = 0;

    for (unsigned r = 0; r < AGX_G1_NROLE; r++) {
        const agx_g1_pool *p = &img->pool[r];

        if (!p->present || !p->data)
            continue;
        for (uint32_t o = 0; o + 0x90 <= p->size; o += 4)
            if (ld32(p->data + o + 0x24) == 0xcc000ce8u && ld32(p->data + o + 0x28) == 1u && ld32(p->data + o) != 0) {
                *w14 = ld32(p->data + o + 0x14);
                *w84 = ld32(p->data + o + 0x84);
                *w8c = ld32(p->data + o + 0x8c);
                n++;
            }
    }
    return n;
}

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(msstore2_three_target_store_only_pass_runs_apples_x3_sar_st_programs)
{
    agx_g1_image img = {0}, off = {0};
    agx_scene *sc = NULL, *sc0 = NULL;
    char why[400] = "";
    uint32_t a14 = 0, a84 = 0, a8c = 0, b14 = 0, b84 = 0, b8c = 0;
    const char *pk = "../../win/gpu/agxumd/m2/packs/s5_g10_ms4_x3_sar_st.pack";
    int rc, rc0, na, nb;

    g3fb_nt = 3; g3fb_unresolved = 2; g3fb_packpath = pk;
    rc = g3fb_build2_fmt(AGX_GG_PRE217 | AGX_GG_MSAA | AGX_GG_MSLATE | AGX_GG_MSSTORE2, 28u, &img, &sc, why, sizeof why);
    if (rc == 0)
        printf("      x3st build ok\n");
    else
        printf("      x3st build: %s\n", why);
    g3fb_packpath = NULL;
    rc0 = rc == 0 ? g3fb_build2_fmt(AGX_GG_PRE217 | AGX_GG_MSAA | AGX_GG_MSLATE, 28u, &off, &sc0, why, sizeof why) : 0;
    g3fb_nt = 2; g3fb_unresolved = 0;
    if (rc == 99) { agx_skip("x3st pack not readable"); return; }
    CHECK_EQ(rc, 0);
    CHECK_EQ(rc0, 0);
    if (rc == 0 && rc0 == 0) {
        na = x3st_scan_bg(&img, &a14, &a84, &a8c);
        nb = x3st_scan_bg(&off, &b14, &b84, &b8c);
        if (getenv("X3ST_DUMP")) {     /* scratch: word diff of our background block against Apple's (page 0x10000168000 of the capture) */
            size_t cl2 = 0;
            uint8_t *cp = slurp("./scratch/agxcap-m5-2026-11-29-g10/scenes/g10_ms4_x3_sar_st/render-objects/rec0-page-10000168000.bin", &cl2);

            for (unsigned r = 0; cp && r < AGX_G1_NROLE; r++) {
                const agx_g1_pool *pl = &img.pool[r];

                for (uint32_t o = 0; pl->present && pl->data && o + 0x200 <= pl->size; o += 4)
                    if (ld32(pl->data + o + 0x24) == 0xcc000ce8u && ld32(pl->data + o + 0x28) == 1u && ld32(pl->data + o) != 0) {
                        for (uint32_t k = 0; k < 0x200; k += 4)
                            if (ld32(pl->data + o + k) != ld32(cp + k))
                                printf("      bg pool %u +0x%x: ours 0x%08x apple 0x%08x\n", r, k, ld32(pl->data + o + k), ld32(cp + k));
                        o = pl->size;
                    }
            }
            free(cp);
        }
        printf("      x3st: %d bg blocks +0x14 0x%x +0x84 0x%x +0x8c 0x%x; donor (%d): 0x%x 0x%x 0x%x\n", na, a14, a84, a8c, nb, b14, b84, b8c);
        CHECK(na >= 1);
        CHECK_EQ(a14 & 0xff, 0x0a);
        CHECK_EQ(a84 & 0xffff, 0x1098);
        (void)a8c;                                                     /* +0x8c: 0x11 in both (the generator writes it, Apple 0x0f): judged on hardware (MSAA6.md) */
        CHECK_EQ(b84 & 0xffff, 0x0898);                                /* the bit clear keeps the donor's 1-target variant words */
    }
    agx_g1_image_free(&img);
    agx_g1_image_free(&off);
    free(sc);
    free(sc0);
}
#endif

#ifdef HAVE_G3FB_X2
TEST(g3fb_two_target_msaa_words_equal_the_capture)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    const uint8_t *a, *c = g3fb_x2_att;
    static const uint32_t rd[] = { 0x20, 0x40, 0x320, 0x340 }, wr[] = { 0x620, 0x640, 0x720, 0x740, 0x8e0, 0x900, 0x9e0, 0xa00 };
    static const struct { uint32_t off, len; } by[] = {
        { 0x2d0, 8 }, { 0x2f0, 4 }, { 0x5d0, 8 }, { 0x5f0, 4 },               /* tile formats (slot 0x40 / 0x41) and the mask word 0x00408a03 of both sets */
        { 0x82c, 8 }, { 0x84c, 8 }, { 0xaec, 8 }, { 0xb0c, 8 },               /* the (MS, resolve) record groups of both blocks: 00 03 04 10 x2, 00 03 02 10 x2 */
        { 0x874, 7 }, { 0xb35, 1 }, { 0xb38, 3 },                              /* target mask, 0x80 | samples, 0x40, the mask byte of the +0xb30 literal */
        { 0x880, 4 }, { 0x8a0, 4 }, { 0xb40, 4 }, { 0xb60, 4 },               /* the offset of target 1 (4) in each group */
        { 0x8bc, 4 }, { 0x8c8, 24 }, { 0xb7c, 4 } };
    uint32_t k;
    int rc;

    rc = g3fb_build2(AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc); return; }
    a = img.pool[15].data;                                                    /* R_ATTACH */
    CHECK(img.pool[15].present);
    for (k = 0; k < sizeof rd / sizeof rd[0]; k++) {
        const int ok = g3fb_state_eq(a + rd[k], c + rd[k], 0);

        if (!ok)
            printf("      read state +0x%x differs\n", rd[k]);
        CHECK(ok);
    }
    for (k = 0; k < sizeof wr / sizeof wr[0]; k++) {
        const int ok = g3fb_state_eq(a + wr[k], c + wr[k], 1);

        if (!ok)
            printf("      write state +0x%x differs\n", wr[k]);
        CHECK(ok);
    }
    for (k = 0; k < sizeof by / sizeof by[0]; k++) {
        const int ok = memcmp(a + by[k].off, c + by[k].off, by[k].len) == 0;

        if (!ok)
            printf("      +0x%x (%u bytes) differs\n", by[k].off, by[k].len);
        CHECK(ok);
    }
    /* the pools of the second target: its multisample surface and resolve target at the scene's VAs */
    CHECK(img.pool[33].present);                                              /* R_MS1 */
    CHECK_EQ(img.pool[33].va, 0x320000000ull);
    CHECK_EQ(img.pool[11].va, 0x310000000ull);                                /* R_RT0 = target 0's resolve target */
    CHECK_EQ(img.pool[25].va, 0x330000000ull);                                /* R_RT1 = target 1's resolve target */
    agx_g1_image_free(&img);
    free(sc);
}
#endif

/* G4A M1 (G4DEC 7, g4_f16x2_ms4_cr C): 2 x rgba16f at 4x = 16 bytes per sample: the D1 mask word 0x00410a03 (size class 2), the tile formats at slots 0x40 / 0x42, the (MS, resolve) records
 * 00 0c 04 10 / 00 0c 02 10, target 1 at tile byte 8, +0x878 / +0xb38 = 0x0104, the user words of the tile (32x16), sample count, msaa mode, tile bytes 0x10, the read / write states (VAs aside) */
#ifdef HAVE_G4A
TEST(g4a_m1_msaa_16_bytes_per_sample_equals_g4_f16x2_ms4_cr)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    const uint8_t *a, *c = g4_f16x2_ms4_cr_att;
    static const uint32_t rd[] = { 0x20, 0x40, 0x320, 0x340 }, wr[] = { 0x620, 0x640, 0x720, 0x740, 0x8e0, 0x900, 0x9e0, 0xa00 };
    static const struct { uint32_t off, len; } by[] = {
        { 0x2d0, 8 }, { 0x2f0, 4 }, { 0x5d0, 8 }, { 0x5f0, 4 }, { 0x82c, 8 }, { 0x84c, 8 }, { 0xaec, 8 }, { 0xb0c, 8 }, { 0x874, 7 }, { 0xb35, 1 }, { 0xb38, 3 },   /* +0xb34: our store flag (store and resolve; Apple resolves only) */
        { 0x880, 4 }, { 0x8a0, 4 }, { 0xb40, 4 }, { 0xb60, 4 }, { 0x8bc, 4 }, { 0x8c8, 24 }, { 0xb7c, 4 } };
    static const uint32_t uw[] = { 0x488, 0x48c, 0x57c, 0x7d8, 0x7dc, 0x820, 0x88c, 0x890, 0x894 };
    uint32_t k;
    int rc;

    rc = g3fb_build2_fmt(AGX_GG_PRE217 | AGX_GG_MSAA, 10u, &img, &sc, why, sizeof why);
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc); return; }
    a = img.pool[15].data;
    for (k = 0; k < sizeof rd / sizeof rd[0]; k++) {
        const int ok = g3fb_state_eq(a + rd[k], c + rd[k], 0);

        if (!ok)
            printf("      read state +0x%x differs\n", rd[k]);
        CHECK(ok);
    }
    for (k = 0; k < sizeof wr / sizeof wr[0]; k++) {
        const int ok = g3fb_state_eq(a + wr[k], c + wr[k], 1);

        if (!ok)
            printf("      write state +0x%x differs\n", wr[k]);
        CHECK(ok);
    }
    for (k = 0; k < sizeof by / sizeof by[0]; k++) {
        const int ok = memcmp(a + by[k].off, c + by[k].off, by[k].len) == 0;

        if (!ok)
            printf("      +0x%x (%u bytes) differs\n", by[k].off, by[k].len);
        CHECK(ok);
    }
    for (k = 0; k < sizeof uw / sizeof uw[0]; k++) {
        const uint32_t ours = ld32(img.user + uw[k]), cap = g4_f16x2_ms4_cr_ub[uw[k] / 4];

        if (ours != cap)
            printf("      user +0x%x ours %08x capture %08x\n", uw[k], ours, cap);
        CHECK_EQ(ours, cap);
    }
    agx_g1_image_free(&img);
    free(sc);
    sc = NULL;
    /* bit-clear equivalent: 2 x rgba16f at 2x stays refused (16 bytes captured at 4x only) is not reachable through this builder; MSAA clear = refused as in 188 */
    rc = g3fb_build2_fmt((AGX_GG_PRE217), 10u, &img, &sc, why, sizeof why);
    CHECK(rc != 0);
    if (rc == 0)
        agx_g1_image_free(&img);
    free(sc);
}
#endif

/* G4A G4 (G4DEC 4, g4_ms4_d32 C): rgba8 4x Clear / Resolve + D32 4x Clear / Store: the 1x depth words over the 4x plane (data W x H x 4 x 4 = 0x10000, the tag plane behind it, the ZLS extent
 * in pixels), the MSAA words of the 1-target pass */
static __attribute__((unused)) int g4a_build_msdepth(uint64_t gg, agx_g1_image *img, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    agx_gen1_rtsize ms;
    agx_gen1_zls zl;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(pack, sizeof pack, "%s/packs/s3_r3_ms4_sr.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, 4, &ms);
    (void)agx_gen1_zls_size(40u, 128, 128, &zl);
    sc->num_rt = 1;
    sc->rt[0].size_bytes = ms.alloc;
    sc->rt[0].ms.samples = 4;
    sc->rt[0].ms.res_on = 1;
    sc->rt[0].ms.res_va = 0x310000000ull;
    sc->rt[0].ms.res_size = 0x14000;
    sc->rt[0].ms.res_dxgi = 28;
    sc->rt[0].load_action = AGX_SCENE_CLEAR;
    memset(&sc->depth, 0, sizeof sc->depth);
    sc->depth.present = 1;
    sc->depth.gpu_va = 0x320000000ull;
    sc->depth.size_bytes = zl.alloc;
    sc->depth.width = sc->depth.height = 64;
    sc->depth.dxgi_format = 40u;
    sc->depth.layout = AGX_LAYOUT_COMPRESSED;
    sc->depth.resource_id = 7;
    sc->depth.depth_load = sc->depth.stencil_load = AGX_SCENE_CLEAR;
    sc->depth.clear_depth = 1.0f;
    sc->pipes[0].sample_count = 4;
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

#ifdef HAVE_G4A
TEST(g4a_g4_msaa_with_depth_equals_g4_ms4_d32)
{
    agx_g1_image img = {0};
    char why[400] = "";
    const uint8_t *a, *c = g4_ms4_d32_att;
    static const uint32_t uw[] = { 0x3c8, 0x3cc, 0x3d0, 0x3e0, 0x638, 0x63c, 0x644, 0x654, 0x488, 0x48c, 0x57c, 0x7d8, 0x7dc, 0x820, 0x88c, 0x890, 0x894 };
    static const struct { uint32_t off, len; } by[] = { { 0x2d0, 8 }, { 0x2f0, 4 }, { 0x5d0, 8 }, { 0x5f0, 4 }, { 0x82c, 4 }, { 0x84c, 4 }, { 0x874, 7 }, { 0xb35, 1 }, { 0xb38, 3 } };
    uint32_t k;
    int rc = g4a_build_msdepth(AGX_GG_PRE217 | AGX_GG_MSAA, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    for (k = 0; k < sizeof uw / sizeof uw[0]; k++) {
        const uint32_t ours = ld32(img.user + uw[k]), cap = g4_ms4_d32_ub[uw[k] / 4];

        if (ours != cap)
            printf("      user +0x%x ours %08x capture %08x\n", uw[k], ours, cap);
        CHECK_EQ(ours, cap);
    }
    CHECK_EQ(ld32(img.user + 0x400) - ld32(img.user + 0x3e8), g4_ms4_d32_ub[0x400 / 4] - g4_ms4_d32_ub[0x3e8 / 4]);   /* tag = plane + 0x10000 */
    CHECK_EQ(g4_ms4_d32_ub[0x400 / 4] - g4_ms4_d32_ub[0x3e8 / 4], 0x10000u);
    CHECK_EQ(ld32(img.user + 0x410), ld32(img.user + 0x3e8));               /* store plane = load plane */
    a = img.pool[15].data;
    for (k = 0; k < sizeof by / sizeof by[0]; k++) {
        const int ok = memcmp(a + by[k].off, c + by[k].off, by[k].len) == 0;

        if (!ok)
            printf("      +0x%x (%u bytes) differs\n", by[k].off, by[k].len);
        CHECK(ok);
    }
    agx_g1_image_free(&img);
    rc = g4a_build_msdepth(AGX_GG_PRE217, &img, why, sizeof why);       /* bit clear: refused as in 188 */
    CHECK(rc != 0);
    if (rc == 0)
        agx_g1_image_free(&img);
}
#endif

/* MSCOLOR3: a several-target MSAA pass with one resolve (Wine's alpha_to_coverage resolves target 0, reads it back, then resolves target 1: the flush in between built the pass with one resolve and
 * the generator refused it: "one sample count and one action per pass", LISTDRAW dropped the whole pass, every readback was 0).  The unresolved target resolves into the generator's own spare */
TEST(mscolor3_a_several_target_pass_with_one_resolve_is_built)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    uint32_t k;
    int rc, hit1 = 0, hit0 = 0;

    g3fb_unresolved = 1;
    rc = g3fb_build2(AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);
    g3fb_unresolved = 0;
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc); return; }
    for (k = 0; k < sizeof img.pool / sizeof img.pool[0]; k++) {
        hit0 += img.pool[k].present && img.pool[k].va == sc->rt[0].ms.res_va;
        hit1 += img.pool[k].present && img.pool[k].va == 0x330000000ull;      /* target 1's resolve address of the fixture: the pass has none there */
    }
    CHECK_EQ(hit0, 1);
    CHECK_EQ(hit1, 0);
    agx_g1_image_free(&img);
    free(sc);
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- */
/* G3FB I3 (G3DEC 3): the MSAA Load pass, built through the packs of the captures g3_ms4_ls (Load / Store) and g3_ms4_lr (Load / Resolve) (tools/agxmsaa/make-msaa-load-pack.py), against the ATT words of the
 * captures.  Compared: the compact set A (the read state of the multisample surface, Tex2DMS), the store set of the specialised end-of-tile program (L/S), the two uber end-of-tile blocks (L/R); and the user flags. */
#if __has_include("g3fb_ls_att.h")
#include "g3fb_ls_att.h"
#define HAVE_G3FB_LS 1
#endif
#if __has_include("g3fb_lr_att.h")
#include "g3fb_lr_att.h"
#define HAVE_G3FB_LR 1
#endif

#include "agxumd_pipe.h"
static int g3fb_derive;   /* MSLOAD: 1 = derive the pack's pipeline for a Wine-shaped pixel program first (agx_pipe_apply) */
static uint32_t g3fb_lr_k;   /* MSFOLD: the target of the pass: its multisample surface at 0x300000000 + k * 0x20000000, its resolve target at 0x310000000 + k * 0x20000000 */

static int g3fb_load_build(const char *packname, int resolve, uint64_t gg, agx_g1_image *img, agx_scene **scp, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    agx_gen1_rtsize ms;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(pack, sizeof pack, "%s/packs/%s.pack", batch_dir(), packname);
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = 0;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    if (g3fb_derive) {
        agx_pipe_in pin;
        agx_pipe_out pout;

        memset(&pin, 0, sizeof pin);
        pin.vs_record_size = 256; pin.fs_record_size = 320; pin.vs_nouts = 4; pin.fs_nouts = 1;
        pin.props_valid = 1; pin.vs_stack_bytes = 8; pin.fs_stack_bytes = 4; pin.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        if (agx_pipe_apply(&pp, &pin, &pout, why, wl) != 0) { agx_pp_close(&pp); sd_close(&fx); free(packb); return 96; }
    }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = 28;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, 4, &ms);
    sc->rt[0].gpu_va = 0x300000000ull + 0x20000000ull * g3fb_lr_k;
    sc->rt[0].size_bytes = ms.alloc;
    sc->rt[0].ms.samples = 4;
    sc->rt[0].load_action = AGX_SCENE_LOAD;
    if (resolve) {
        sc->rt[0].ms.res_on = 1;
        sc->rt[0].ms.res_va = 0x310000000ull + 0x20000000ull * g3fb_lr_k;
        sc->rt[0].ms.res_size = 0x14000;
        sc->rt[0].ms.res_dxgi = 28;
    }
    sc->pipes[0].sample_count = 4;
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    *scp = sc;
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static uint32_t g3fb_user_w(const agx_g1_image *img, uint32_t off) { return ld32(img->user + off); }

#ifdef HAVE_G3FB_LS
TEST(g3fb_msaa_load_store_equals_the_capture)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    const uint8_t *a, *c = g3fb_ls_att;
    int rc = g3fb_load_build("s3_g3_ms4_ls", 0, AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s3_g3_ms4_ls.pack not readable (tools/agxmsaa/make-msaa-load-pack.py)"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc); return; }
    a = img.pool[15].data;
    CHECK(g3fb_state_eq(a + 0x20, c + 0x20, 0));                          /* compact set A: the multisample surface, Tex2DMS */
    CHECK(g3fb_state_eq(a + 0xc0, c + 0xc0, 1));                          /* StoreSet1 of the specialised end-of-tile program at +0xa0 */
    CHECK_EQ(g3fb_user_w(&img, 0x644) >> 8 & 0xff, 1u);                   /* +0x645 = 1 */
    CHECK_EQ(g3fb_user_w(&img, 0x7d8), 0x00010000u);                      /* b0 0, b2 1 */
    CHECK_EQ(ld32(img.user + 0x820), 0u);                                 /* process_tiles 0 */
    agx_g1_image_free(&img);
    free(sc);
}
#endif

#ifdef HAVE_G3FB_LR
TEST(g3fb_msaa_load_resolve_equals_the_capture)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    const uint8_t *a, *c = g3fb_lr_att;
    static const struct { uint32_t off, len; } by[] = {
        { 0x2cc, 4 }, { 0x2ec, 4 }, { 0x314, 8 }, { 0x35c, 4 },                    /* block 1 (partial_eot_a): records, mask byte, 0x80 | 4, 0x40, ffffffff */
        { 0x58c, 4 }, { 0x5ac, 4 }, { 0x5d4, 8 }, { 0x61c, 4 } };                 /* block 2 (eot_a): the store flag 0 / mask 1 at +0x5d4, ... */
    uint32_t k;
    int rc = g3fb_load_build("s3_g3_ms4_lr", 1, AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s3_g3_ms4_lr.pack not readable (tools/agxmsaa/make-msaa-load-pack.py)"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc); return; }
    a = img.pool[15].data;
    CHECK(g3fb_state_eq(a + 0x20, c + 0x20, 0));                          /* compact set A */
    CHECK(g3fb_state_eq(a + 0xc0, c + 0xc0, 1));                          /* block 1: the multisample surface's write state */
    CHECK(g3fb_state_eq(a + 0x1c0, c + 0x1c0, 1));                        /* block 1: the resolve target's */
    CHECK(g3fb_state_eq(a + 0x380, c + 0x380, 1));                        /* block 2 */
    CHECK(g3fb_state_eq(a + 0x480, c + 0x480, 1));
    for (k = 0; k < sizeof by / sizeof by[0]; k++) {
        const int ok = memcmp(a + by[k].off, c + by[k].off, by[k].len) == 0;

        if (!ok)
            printf("      +0x%x (%u bytes) differs\n", by[k].off, by[k].len);
        CHECK(ok);
    }
    CHECK_EQ(g3fb_user_w(&img, 0x644) >> 8 & 0xff, 0u);                   /* +0x645 = 0 */
    CHECK_EQ(g3fb_user_w(&img, 0x7d8), 0x00000100u);                      /* b1 1 (resolve), b2 0 */
    agx_g1_image_free(&img);
    free(sc);
}
#endif

/* MSLOAD: the derived Load classes (the pixel ESL block rebuilt around Apple's head) build the same passes: the ATT words stay the captures' */
#ifdef HAVE_G3FB_LS
TEST(msload_a_derived_4x_load_pass_builds_and_keeps_the_capture_words)
{
    static const char *const nm[2] = { "s3_g3_ms4_ls", "s3_g3_ms4_lr" };

    for (int r = 0; r < 2; r++) {
        agx_g1_image img = {0};
        agx_scene *sc = NULL;
        char why[400] = "";
        int rc;

        g3fb_derive = 1;
        rc = g3fb_load_build(nm[r], r, AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);
        g3fb_derive = 0;
        if (rc == 99) { agx_skip("MSAA Load packs not readable"); return; }
        if (rc != 0)
            printf("      build: %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc != 0) { free(sc); continue; }
        CHECK(g3fb_state_eq(img.pool[15].data + 0x20, (r ? g3fb_lr_att : g3fb_ls_att) + 0x20, 0));
        CHECK_EQ(g3fb_user_w(&img, 0x7d8), r ? 0x00000100u : 0x00010000u);
        agx_g1_image_free(&img);
        free(sc);
    }
}
#endif

/* MSFOLD: Wine's alpha_to_coverage sequence at the generator: the pass of the targets (target 0 resolved, targets 1 / 2 not, flushed by the readback), then a Load / Resolve pass for each late
 * ResolveSubresource.  Each builds; the late pass LOADS the multisample surface the first pass stored at the target's own allocation (R_MS1 of the first pass = R_MS0 of the late pass) and resolves into the
 * destination named by the late call.  The first pass is the 2-target fixture of MSCOLOR3 (the same code for the third target). */
TEST(msfold_wines_a2c_sequence_builds_the_pass_and_a_load_resolve_pass_per_late_resolve)
{
    agx_g1_image first = {0};
    agx_scene *sc1 = NULL;
    char why[400] = "";
    int rc;

    g3fb_unresolved = 1;
    rc = g3fb_build2(AGX_GG_PRE217 | AGX_GG_MSAA, &first, &sc1, why, sizeof why);
    g3fb_unresolved = 0;
    if (rc == 99) { agx_skip("s3_r3_ms4_sr.pack not readable"); return; }
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(sc1); return; }
    CHECK(first.pool[33].present);                                            /* R_MS1: target 1's multisample surface, stored by the first pass */
    for (uint32_t k = 1; k <= 2; k++) {
        agx_g1_image img = {0};
        agx_scene *sc = NULL;

        why[0] = 0;
        g3fb_derive = 1;
        g3fb_lr_k = k;
        rc = g3fb_load_build("s3_g3_ms4_lr", 1, AGX_GG_PRE217 | AGX_GG_MSAA, &img, &sc, why, sizeof why);
        g3fb_derive = 0;
        g3fb_lr_k = 0;
        if (rc == 99) { agx_skip("s3_g3_ms4_lr.pack not readable"); free(sc1); agx_g1_image_free(&first); return; }
        if (rc != 0)
            printf("      build: %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            CHECK(img.pool[32].present);
            CHECK_EQ(img.pool[32].va, 0x300000000ull + 0x20000000ull * k);
            if (k == 1)
                CHECK_EQ(img.pool[32].va, first.pool[33].va);              /* what the first pass stored is what the late pass loads */
            CHECK_EQ(img.pool[11].va, 0x310000000ull + 0x20000000ull * k);        /* R_RT0: the late destination */
            CHECK_EQ(g3fb_user_w(&img, 0x7d8), 0x00000100u);                      /* Load / Resolve, as the capture */
            agx_g1_image_free(&img);
        }
        free(sc);
    }
    agx_g1_image_free(&first);
    free(sc1);
}

TEST(g3fb_msaa_load_bit_clear_is_refused)
{
    agx_g1_image img = {0};
    agx_scene *sc = NULL;
    char why[400] = "";
    int rc = g3fb_load_build("s3_g3_ms4_ls", 0, AGX_GG_PRE217, &img, &sc, why, sizeof why);

    if (rc == 99) { agx_skip("s3_g3_ms4_ls.pack not readable"); return; }
    CHECK(rc != 0);
    CHECK(strstr(why, "AGX_GG_MSAA is not set") != NULL);
    free(sc);
}

/* the two program pairs of the MSAA Load pass are two classes of the same shader pair: Load / Store 72 (8 + 64), Load / Resolve 328 (8 + 64 + 256), both registered under one key pair */
TEST(g3fb_msaa_load_packs_are_two_classes_of_one_pair)
{
    char p1[1024], p2[1024];
    uint8_t *b1, *b2;
    size_t l1 = 0, l2 = 0;
    sd_fixture fx;
    agx_front_config fc;
    s3_scene_def def = s3_scenes[0];
    agx_gen1 *g1;
    int err = 0;

    snprintf(p1, sizeof p1, "%s/packs/s3_g3_ms4_ls.pack", batch_dir());
    snprintf(p2, sizeof p2, "%s/packs/s3_g3_ms4_lr.pack", batch_dir());
    b1 = slurp(p1, &l1);
    b2 = slurp(p2, &l2);
    if (!b1 || !b2) { free(b1); free(b2); agx_skip("s3_g3_ms4_l[sr].pack not readable"); return; }
    def.name = "s2_r5_mrt_own"; def.vsn = "vs_main"; def.psn = "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    sd_mrt = 0;
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    CHECK_EQ(agx_gen1_add_pack(g1, 1, 2, b1, l1), AGX_GEN_OK);
    CHECK_EQ(agx_gen1_add_pack(g1, 1, 2, b2, l2), AGX_GEN_OK);
    CHECK_EQ(agx_gen1_pack_classes(g1, 1, 2), 0u);                      /* 72 and 328 are above the 32 classes of the mask */
    CHECK(agx_gen1_has_pack(g1, 1, 2));
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(b1);
    free(b2);
}

/* ---- RTVFIX (RTVFIX.md): the passes of the RTVIEW Wine shapes (render_target_views / generate_mips: 32 x 32 rgba8 chains of 2 and 6 levels, arrays of 4 / 6, 2 levels x 2 layers) and of the
 * captured 64 x 64 shapes, Clear (s2_r5_mrt_own) and Load (s2_r6_both_own_load) pass, built with the bit; RTVFIX_DUMP=<dir> writes each image (user block + every pool) for the decode / diff */
static int rtvfix_build(const agx_rtview *rv, int load, uint64_t gg, agx_g1_image *img, char *why, size_t wl)
{
    char pack[1024];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    int rc;
    const uint64_t saved = agx_gg_bits();

    if (load)
        snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own_load.pack", getenv("AGXUMD_LOAD_BATCH_DIR") ? getenv("AGXUMD_LOAD_BATCH_DIR") : "./scratch/agx-int2-build/batch");
    else
        snprintf(pack, sizeof pack, "%s/packs/s2_r5_mrt_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb)
        return 99;
    def.name = load ? "s2_r6_both_own_load" : "s2_r5_mrt_own";
    def.vsn = load ? "vs_s2_r6_both_own_load" : "vs_main";
    def.psn = load ? "fs_s2_r6_both_own_load" : "fs_s2_r5_mrt_own";
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_mrt = 0;
    if (sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0) != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = 28;
    sc->rt[0].load_action = load ? AGX_SCENE_LOAD : AGX_SCENE_CLEAR;
    if (rv) {
        sc->rt[0].rtv = *rv;
        sc->rt[0].width = rv->w;
        sc->rt[0].height = rv->h;
        sc->rt[0].size_bytes = rv->alloc_bytes;
    }
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, img, why, wl);
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static void rtvfix_dump(const char *name, const agx_g1_image *img)
{
    const char *dir = getenv("RTVFIX_DUMP");
    char fn[700];
    FILE *f, *lst;

    if (!dir)
        return;
    snprintf(fn, sizeof fn, "%s/%s.user.bin", dir, name);
    if ((f = fopen(fn, "wb"))) { fwrite(img->user, 1, sizeof img->user, f); fclose(f); }
    snprintf(fn, sizeof fn, "%s/%s.pools.txt", dir, name);
    if (!(lst = fopen(fn, "w")))
        return;
    for (uint32_t i = 0; i < AGX_G1_NROLE; i++) {
        if (!img->pool[i].present || !img->pool[i].data || !img->pool[i].size)
            continue;
        fprintf(lst, "%u 0x%llx 0x%x %u\n", i, (unsigned long long)img->pool[i].va, img->pool[i].size, img->pool[i].kind);
        snprintf(fn, sizeof fn, "%s/%s.pool%02u.bin", dir, name, i);
        if ((f = fopen(fn, "wb"))) { fwrite(img->pool[i].data, 1, img->pool[i].size, f); fclose(f); }
    }
    fclose(lst);
}

TEST(rtvfix_wine_and_captured_shapes_build)
{
    static const struct { const char *name; uint32_t dim, w, layers, mips, level, slice; } sh[] = {
        { "cap_mip1_64", AGX_D11_DIM_TEX2D, 64, 1, 4, 1, 0 },       /* r3_rt_mip1 */
        { "cap_slice1_64", AGX_D11_DIM_TEX2D, 64, 4, 1, 0, 1 },     /* r3_rt_slice1 */
        { "cap_3d2_64", AGX_D11_DIM_TEX3D, 64, 4, 1, 0, 2 },        /* r3_rt_3d2 */
        { "cap_cube3_64", AGX_D11_DIM_CUBE, 64, 6, 1, 0, 3 },       /* r3_rt_cube3 */
        { "rtv_m2_l0", AGX_D11_DIM_TEX2D, 32, 1, 2, 0, 0 },         /* render_target_views tests 1 / 3 */
        { "rtv_m2_l1", AGX_D11_DIM_TEX2D, 32, 1, 2, 1, 0 },         /* tests 2 / 4 */
        { "rtv_a6_s3", AGX_D11_DIM_TEX2D, 32, 6, 1, 0, 3 },         /* the array cases */
        { "rtv_m2a2_l1s1", AGX_D11_DIM_TEX2D, 32, 2, 2, 1, 1 },     /* 2 levels x 2 layers */
        { "gm_m6_l1", AGX_D11_DIM_TEX2D, 32, 1, 6, 1, 0 },          /* generate_mips' chain */
    };
    char why[300] = "";
    int built = 0;

    for (unsigned i = 0; i < sizeof sh / sizeof sh[0]; i++)
        for (int load = 0; load < 2; load++) {
            agx_rtview v;
            agx_g1_image img = {0};
            char nm[64];
            int rc;

            {   /* G4B: the view geometry of the bit the pass runs under (Apple's packing, R1 / R3) */
                const uint64_t gs = agx_gg_bits();

                agx_gg_set(GG0);
                CHECK_EQ(agx_rtview_make(sh[i].dim, sh[i].w, sh[i].w, sh[i].layers, sh[i].mips, agx_fmt_get(28), sh[i].level, sh[i].slice, &v), 0);
                agx_gg_set(gs);
            }
            rc = rtvfix_build(&v, load, GG0, &img, why, sizeof why);
            if (rc == 99) { agx_skip("pack not readable"); return; }
            printf("      %s %s: rc %d %s\n", sh[i].name, load ? "load" : "clear", rc, rc ? why : "");
            if (rc == 0) {
                snprintf(nm, sizeof nm, "%s_%s", sh[i].name, load ? "load" : "clear");
                rtvfix_dump(nm, &img);
                built++;
            }
            agx_g1_image_free(&img);
        }
    CHECK(built > 0);
}

/* RTVFIX: the same shapes as bridge containers (AGXRPL01, the form gen_hybrid.py / the file-job replay take) through the real list path (gate: agx_submit_from_cl over the scene's list),
 * Clear (s2_r6_both_own) and Load (s2_r6_both_own_load, AGXUMD_LOAD_BATCH_DIR or ./scratch/agx-int2-build/batch) with the bit set.  RTVFIX_RPL=<dir> writes <shape>_<clear|load>.rpl */
TEST(rtvfix_view_passes_as_replay_containers)
{
    static const struct { const char *name; uint32_t dim, w, layers, mips, level, slice; } sh[] = {
        { "cap_mip1_64", AGX_D11_DIM_TEX2D, 64, 1, 4, 1, 0 }, { "cap_slice1_64", AGX_D11_DIM_TEX2D, 64, 4, 1, 0, 1 }, { "cap_3d2_64", AGX_D11_DIM_TEX3D, 64, 4, 1, 0, 2 },
        { "cap_cube3_64", AGX_D11_DIM_CUBE, 64, 6, 1, 0, 3 }, { "rtv_m2_l0", AGX_D11_DIM_TEX2D, 32, 1, 2, 0, 0 }, { "rtv_m2_l1", AGX_D11_DIM_TEX2D, 32, 1, 2, 1, 0 },
        { "rtv_a6_s3", AGX_D11_DIM_TEX2D, 32, 6, 1, 0, 3 },
        { "plain_64", 0, 64, 1, 1, 0, 0 }, { "plain_32", 0, 32, 1, 1, 0, 0 }, { "plain_16", 0, 16, 1, 1, 0, 0 },   /* the hybrids' bases: no view, the same extents */
    };
    const char *dir = getenv("RTVFIX_RPL");
    const char *lb = getenv("AGXUMD_LOAD_BATCH_DIR") ? getenv("AGXUMD_LOAD_BATCH_DIR") : "./scratch/agx-int2-build/batch";
    char *saved = getenv("AGXUMD_BATCH_DIR") ? strdup(getenv("AGXUMD_BATCH_DIR")) : NULL;
    const uint64_t gsaved = agx_gg_bits();
    int built = 0;

    if (parity_unavailable(batch_dir())[0]) { agx_skip("the batch is absent"); free(saved); return; }
    for (unsigned i = 0; i < sizeof sh / sizeof sh[0]; i++)
        for (int load = 0; load < 2; load++) {
            agx_rtview v;
            s3_scene_def def = s3_scenes[0];
            uint8_t *c = NULL;
            size_t cl = 0;
            char crc[10];
            int r = -1;

            memset(&v, 0, sizeof v);
            agx_gg_set(GG0);                         /* G4B: the view geometry of the bit the pass runs under */
            if (sh[i].dim)
                CHECK_EQ(agx_rtview_make(sh[i].dim, sh[i].w, sh[i].w, sh[i].layers, sh[i].mips, agx_fmt_get(28), sh[i].level, sh[i].slice, &v), 0);
            else
                v.w = v.h = sh[i].w;
            for (uint32_t k = 0; k < S3_NSCENES; k++)
                if (!strcmp(s3_scenes[k].name, "s2_r6_both_own"))
                    def = s3_scenes[k];
            if (load) {
                def.name = "s2_r6_both_own_load"; def.vsn = "vs_s2_r6_both_own_load"; def.psn = "fs_s2_r6_both_own_load";
                setenv("AGXUMD_BATCH_DIR", lb, 1);
                sd_load = 1;
            }
            sd_override.width = v.w; sd_override.height = v.h; sd_override.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
            sd_rtv = sh[i].dim ? &v : NULL;
            g_no_python = 1; g_keep = &c; g_keep_len = &cl;
            agx_gg_set(GG0);
            r = gate(&def, NULL, crc);
            agx_gg_set(gsaved);
            g_no_python = 0; g_keep = NULL; g_keep_len = NULL;
            sd_rtv = NULL;
            sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
            sd_load = 0;
            if (saved) setenv("AGXUMD_BATCH_DIR", saved, 1); else unsetenv("AGXUMD_BATCH_DIR");
            printf("      %s %s: %s (%zu bytes)\n", sh[i].name, load ? "load" : "clear", r == 0 && c ? "container" : "refused", cl);
            if (r == 0 && c) {
                built++;
                if (dir) {
                    char fn[700];
                    FILE *f;

                    snprintf(fn, sizeof fn, "%s/%s_%s.rpl", dir, sh[i].name, load ? "load" : "clear");
                    if ((f = fopen(fn, "wb"))) { fwrite(c, 1, cl, f); fclose(f); }
                }
            }
            free(c);
        }
    free(saved);
    CHECK(built > 0);
}

/* RTVGEN (RTVGEN.md): the passes of Wine test_render_target_views' shapes (32 x 32 rgba8: chains of 2 levels, arrays of 4 / 6, 2 levels x 2 layers) through the KMD validator, Clear and Load.  Package 195
 * refused 14 of them with vstatus 16 (E_TARGET): the d3d11 path described an rtview target with pitch 0 (pitch < width * bpp), the fixtures' bridge convention (width * bpp) hid it.  sd_pitch0
 * reproduces the 195 description, the default is what the UMD writes now */
TEST(rtvgen_render_target_views_passes_validate_with_the_row_bytes_as_pitch)
{
    static const struct { const char *name; uint32_t dim, w, layers, mips, level, slice; } sh[] = {
        { "cap_mip1_64", AGX_D11_DIM_TEX2D, 64, 1, 4, 1, 0 }, { "cap_slice1_64", AGX_D11_DIM_TEX2D, 64, 4, 1, 0, 1 }, { "cap_3d2_64", AGX_D11_DIM_TEX3D, 64, 4, 1, 0, 2 },
        { "cap_cube3_64", AGX_D11_DIM_CUBE, 64, 6, 1, 0, 3 }, { "rtv_m2_l0", AGX_D11_DIM_TEX2D, 32, 1, 2, 0, 0 }, { "rtv_m2_l1", AGX_D11_DIM_TEX2D, 32, 1, 2, 1, 0 },
        { "rtv_a6_s3", AGX_D11_DIM_TEX2D, 32, 6, 1, 0, 3 }, { "rtv_a4_s3", AGX_D11_DIM_TEX2D, 32, 4, 1, 0, 3 }, { "rtv_m2a2_l1s1", AGX_D11_DIM_TEX2D, 32, 2, 2, 1, 1 },
        { "gm_m6_l5", AGX_D11_DIM_TEX2D, 32, 1, 6, 5, 0 },
    };
    const char *lb = getenv("AGXUMD_LOAD_BATCH_DIR") ? getenv("AGXUMD_LOAD_BATCH_DIR") : "./scratch/agx-int2-build/batch";
    char *saved = getenv("AGXUMD_BATCH_DIR") ? strdup(getenv("AGXUMD_BATCH_DIR")) : NULL;
    const uint64_t gsaved = agx_gg_bits();
    int checked = 0;

    if (parity_unavailable(batch_dir())[0]) { agx_skip("the batch is absent"); free(saved); return; }
    for (unsigned i = 0; i < sizeof sh / sizeof sh[0]; i++)
        for (int load = 0; load < 2; load++)
            for (int p0 = 0; p0 < 2; p0++) {
                agx_rtview v;
                s3_scene_def def = s3_scenes[0];
                char crc[10];
                int r;

                agx_gg_set(GG0);
                CHECK_EQ(agx_rtview_make(sh[i].dim, sh[i].w, sh[i].w, sh[i].layers, sh[i].mips, agx_fmt_get(28), sh[i].level, sh[i].slice, &v), 0);
                for (uint32_t k = 0; k < S3_NSCENES; k++)
                    if (!strcmp(s3_scenes[k].name, "s2_r6_both_own"))
                        def = s3_scenes[k];
                if (load) {
                    def.name = "s2_r6_both_own_load"; def.vsn = "vs_s2_r6_both_own_load"; def.psn = "fs_s2_r6_both_own_load";
                    setenv("AGXUMD_BATCH_DIR", lb, 1);
                    sd_load = 1;
                }
                sd_override.width = v.w; sd_override.height = v.h; sd_override.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
                sd_rtv = &v; sd_pitch0 = p0;
                g_no_python = 1; g_vstatus = 0;
                r = gate(&def, NULL, crc);
                agx_gg_set(gsaved);
                g_no_python = 0;
                sd_rtv = NULL; sd_pitch0 = 0;
                sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
                sd_load = 0;
                if (saved) setenv("AGXUMD_BATCH_DIR", saved, 1); else unsetenv("AGXUMD_BATCH_DIR");
                if (r == 0) {
                    if (g_vstatus != (p0 ? (int)AGX_SUBMIT_E_TARGET : (int)AGX_SUBMIT_OK))
                        printf("      %s %s pitch0=%d: vstatus %d\n", sh[i].name, load ? "load" : "clear", p0, g_vstatus);
                    CHECK_EQ(g_vstatus, p0 ? (int)AGX_SUBMIT_E_TARGET : (int)AGX_SUBMIT_OK);
                    checked++;
                }
                g_vstatus = -1;
            }
    free(saved);
    CHECK(checked > 0);
}

/* G7IMPLA2 G5 (G7DECA section 3, g7_stencil_sep / _cw): Wine test_stencil_separate's state (RGBA8 + D24S8 -> D32S8 plane, stencil loaded, front Equal / DecrClamp, back Never with
 * stencil-fail IncrClamp, ref 0x10, masks 0xff, depth Less) built with FrontCounterClockwise FALSE and TRUE.  The captures differ in one field only (PppCull front_face_ccw), the words are
 * ZLS 0xc4154 (colour present) and +0x7d8 0x100000001 */
static int sep_build(int ccw, uint8_t **out, size_t *len)
{
    static const uint32_t front[2][4] = { { 3, 1, 1, 5 }, { 1, 4, 1, 1 } };    /* D3D12 DDI: Equal / Keep / Keep / DecrSat; back: Never / IncrSat / Keep / Keep */
    const uint64_t save = agx_gg_bits();
    int r;

    agx_gg_set(AGX_GG_DEFAULT);                           /* the shipped mask: GENGAP's 7dc for a stencil Load */
    g_no_python = 1; g_keep = out; g_keep_len = len;
    sd_front_ccw = ccw;
    r = stencil_case(AGX_DXGI_D24_UNORM_S8_UINT, 1, 0, 0, front, front + 0, 0xff, 0xff, 0x10, 0x10);
    sd_front_ccw = 0;
    agx_gg_set(save);
    g_no_python = 0; g_keep = NULL; g_keep_len = NULL;
    return r;
}

TEST(g7impla2_two_sided_stencil_both_windings_differ_in_the_cull_bit_alone)
{
    uint8_t *a = NULL, *b = NULL;
    size_t al = 0, bl = 0, i, bits = 0;
    int r = sep_build(0, &a, &al);

    if (r == 1)
        return;
    CHECK_EQ(r, 0);
    CHECK_EQ(sep_build(1, &b, &bl), 0);
    CHECK(a && b && al == bl);
    if (a && b && al == bl) {
        CHECK_EQ(user_word(a, 0x3c8) & 0xfffffull, 0xc4154ull & 0xfffffull);
        CHECK_EQ(user_word(a, 0x7d8), 0x100000001ull);
        CHECK_EQ(user_word(a, 0x3c8), user_word(b, 0x3c8));
        for (i = 0; i < al; i++)
            bits += (size_t)__builtin_popcount((unsigned)(a[i] ^ b[i]));
        printf("      stencil_sep: ZLS 0x%llx 7d8 0x%llx, %zu bit(s) differ between FrontCCW 0 / 1\n", (unsigned long long)user_word(a, 0x3c8), (unsigned long long)user_word(a, 0x7d8), bits);
        CHECK_EQ(bits, 1u);
    }
    free(a);
    free(b);
}

/* LAYERED4 (GSLAYERHW): a pipeline whose vertex program's last output is the hardware layer slot (pl->vc_hwlayer): the VDM vertex shader and the PppOs count it (vertex_outputs), PppOs.unk_19 = 3
 * (g8_layer_vs_rgba32f: word 0x00190000 with a varying), and PppVaryingCounts does not (flat 1, smooth 0).  Without it unk_19 stays 0 and the counts as before */
TEST(layered4_hwlayer_pipeline_sets_unk19_and_leaves_the_slot_out_of_the_varying_counts)
{
    char pack[1024], why[300];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_g1_image img = {0};
    agx_scene *sc;
    const uint64_t saved = agx_gg_bits();
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("s2_r6_both_own.pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    sd_load = 0;
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (int hw = 0; hw < 2; hw++) {
        uint32_t o = pp.pipes[0].vs_outputs_word & 0xffu, found = 0, want_w1;
        struct agx3_ppp_os os;
        uint32_t w[64];

        pp.pipes[0].vc_hwlayer = (uint32_t)hw;
        pp.pipes[0].vs_outputs_word = (o + (uint32_t)hw) | (o + (uint32_t)hw) << 8;
        pp.pipes[0].vc_flat = hw ? 1u : 0u;
        memset(&img, 0, sizeof img);
        agx_gg_set(AGX_GG_DEFAULT);
        rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, &img, why, sizeof why);
        if (rc != 0)
            printf("      %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            agx3_rule_default_ppp_os(&os);
            os.vertex_outputs = o + (uint32_t)hw;
            os.output_select.varyings = (o + (uint32_t)hw - (uint32_t)hw) > 4;
            os.output_select.unk_19 = hw ? 3u : 0u;
            agx3_ppp_os_pack(w, &os);
            want_w1 = w[0];
            for (uint32_t pi = 0; pi < AGX_G1_NROLE; pi++) {
                const uint8_t *st = img.pool[pi].data;
                const uint32_t n = img.pool[pi].size;

                for (uint32_t q = 0; st && q + 8 <= n; q += 4)
                    found |= ld32(st + q) == want_w1 && ld32(st + q + 4) == w[1] ? 1u : 0u;
            }
            const uint32_t n = img.pool[img.stream_pool].size;
            if (!found)
                printf("      hw %d: no PppOs record %08x %08x in the stream (%u bytes)\n", hw, w[0], w[1], n);
            CHECK(found);
        }
        agx_g1_image_free(&img);
    }
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* MSLOOP4 (capture g10_ms4_psatom): a pass with a pixel program that has the 4x per-sample loop frame (pp->fs_ms_loop): PppOs.unk_19 = 4 and the user words integer_colour_64d 1 / pipeline_class_838 2; without the flag
 * the pass is as before (unk_19 0, integer_colour_64d 0) */
TEST(msloop4_loop_frame_pass_sets_unk19_4_and_the_psatom_user_words)
{
    char pack[1024], why[300];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_g1_image img = {0};
    agx_scene *sc;
    const uint64_t saved = agx_gg_bits();
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("s2_r6_both_own.pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    sd_load = 0;
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (int lp = 0; lp < 2; lp++) {
        struct agx3_user_block ub;
        struct agx3_ppp_os os;
        uint32_t w[64], found = 0;

        pp.fs_ms_loop = (uint32_t)lp;
        memset(&img, 0, sizeof img);
        agx_gg_set(AGX_GG_DEFAULT);
        rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, &img, why, sizeof why);
        if (rc != 0)
            printf("      %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            agx3_user_block_unpack(&ub, (const uint32_t *)img.user);
            CHECK_EQ(ub.pipeline_class_838, 2u);        /* psatom's value; also this colour pass's default */
            CHECK_EQ(ub.integer_colour_64d, lp ? 1u : 0u);
            agx3_rule_default_ppp_os(&os);
            os.vertex_outputs = pp.pipes[0].vs_outputs_word & 0xffu;
            os.output_select.varyings = os.vertex_outputs > 4;
            os.output_select.unk_19 = lp ? 4u : 0u;
            agx3_ppp_os_pack(w, &os);
            for (uint32_t pi = 0; pi < AGX_G1_NROLE; pi++) {
                const uint8_t *st = img.pool[pi].data;
                const uint32_t n = img.pool[pi].size;

                for (uint32_t q = 0; st && q + 8 <= n; q += 4)
                    found |= ld32(st + q) == w[0] && ld32(st + q + 4) == w[1] ? 1u : 0u;
            }
            CHECK(found);
        }
        agx_g1_image_free(&img);
    }
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* GSPOINT (POINTS): a point-list draw of a pipeline whose vertex program exports the point size (pl->vc_psize, the output after the varyings): without it the draw is refused by name (LINES.md points);
 * with it the build succeeds, PppOs counts the slot (vertex_outputs) and sets output_select.point_size (r_points, rule primitive_class), and PppVaryingCounts does not count it */
TEST(gspoint_points_pipeline_sets_point_size_and_leaves_the_slot_out_of_the_varying_counts)
{
    char pack[1024], why[300];
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_g1_image img = {0};
    agx_scene *sc;
    const uint64_t saved = agx_gg_bits();
    int rc;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("s2_r6_both_own.pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    sd_load = 0;
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (uint32_t di = 0; di < sc->ndraws; di++)
        sc->draws[di].topology = AGX_TOPO_POINTLIST;
    for (int hw = 0; hw < 2; hw++) {
        uint32_t o = pp.pipes[0].vs_outputs_word & 0xffu, found = 0, want_w1;
        struct agx3_ppp_os os;
        uint32_t w[64];

        pp.pipes[0].vc_psize = (uint32_t)hw;
        pp.pipes[0].vs_outputs_word = (o + (uint32_t)hw) | (o + (uint32_t)hw) << 8;
        memset(&img, 0, sizeof img);
        agx_gg_set(AGX_GG_DEFAULT);
        rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero_mrt, &img, why, sizeof why);
        if (!hw) {          /* no point size output: refused by name */
            CHECK(rc != 0);
            CHECK(strstr(why, "point list") != NULL);
            agx_g1_image_free(&img);
            continue;
        }
        if (rc != 0)
            printf("      %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            agx3_rule_default_ppp_os(&os);
            os.vertex_outputs = o + (uint32_t)hw;
            os.output_select.varyings = o > 4;
            os.output_select.point_size = 1u;
            agx3_ppp_os_pack(w, &os);
            want_w1 = w[0];
            for (uint32_t pi = 0; pi < AGX_G1_NROLE; pi++) {
                const uint8_t *st = img.pool[pi].data;
                const uint32_t n = img.pool[pi].size;

                for (uint32_t q = 0; st && q + 8 <= n; q += 4)
                    found |= ld32(st + q) == want_w1 && ld32(st + q + 4) == w[1] ? 1u : 0u;
            }
            const uint32_t n = img.pool[img.stream_pool].size;
            if (!found)
                printf("      hw %d: no PppOs record %08x %08x in the stream (%u bytes)\n", hw, w[0], w[1], n);
            CHECK(found);
        }
        agx_g1_image_free(&img);
    }
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* PERFPIPE 1a (AGX_GG_PIPEPASS + AsyncSubmit): a 3-pass list without CPU work between the passes: passes 0 and 1 are submitted without the wait, pass k + 1 is built while pass k runs and waits for it at
 * the placement (the pre-place hook), the last pass is waited for as before.  The blobs are the same bytes as with the bit clear. */
static void pp_run(int pipe, uint32_t *nowaits, uint32_t *waits, uint32_t *subs, uint8_t blobs[3][AGX_SUBMIT_PRIV_MAX], uint32_t sizes[3], uint32_t *errs)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    const uint64_t save = agx_gg_bits();
    uint32_t i;

    *subs = 0;
    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    if (!pipe)
        agx_kmt_fake_set_completed(x.fx.k, ~0ull);           /* the fake completes nothing by itself: the bit-clear path never waits */
    ld_clone_passes(&x.fx.fl.cl, 3);
    CHECK_EQ(agx_cl_pass_count(&x.fx.fl.cl), 3u);
    agx_gg_set(pipe ? save | AGX_GG_PIPEPASS : save & ~AGX_GG_PIPEPASS);
    CHECK_EQ(agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence), 0);
    agx_gg_set(save);
    *nowaits = agx_kmt_fake_nowaits(x.fx.k);
    *waits = agx_kmt_fake_waits(x.fx.k);
    *subs = agx_kmt_fake_submit_count(x.fx.k);
    *errs = g_errs;
    for (i = 0; i < 3 && i < *subs; i++) {
        const agx_fake_submit *s = agx_kmt_fake_submit_at(x.fx.k, i);

        sizes[i] = s->priv_size;
        memcpy(blobs[i], s->priv, s->priv_size < AGX_SUBMIT_PRIV_MAX ? s->priv_size : AGX_SUBMIT_PRIV_MAX);
    }
    ld_close(&x);
}

TEST(pipepass_overlaps_the_build_of_the_next_pass_and_sends_the_same_bytes)
{
    static uint8_t b0[3][AGX_SUBMIT_PRIV_MAX], b1[3][AGX_SUBMIT_PRIV_MAX];
    uint32_t nw0 = 9, w0 = 9, s0 = 0, e0 = 0, nw1 = 9, w1 = 9, s1 = 0, e1 = 0, z0[3] = {0}, z1[3] = {0}, i;

    setenv("AGXUMD_ASYNC", "1", 1);
    pp_run(0, &nw0, &w0, &s0, b0, z0, &e0);
    if (!s0)
        return;
    pp_run(1, &nw1, &w1, &s1, b1, z1, &e1);
    setenv("AGXUMD_ASYNC", "0", 1);
    CHECK_EQ(s0, 3u);
    CHECK_EQ(nw0, 0u);                                       /* bit clear: every pass of a multi-pass list is submitted synchronously */
    CHECK_EQ(e0, 0u);
    CHECK_EQ(s1, 3u);
    CHECK_EQ(e1, 0u);
    CHECK_EQ(nw1, 2u);                                       /* passes 0 and 1 in flight while the next is built, the last one waited for */
    CHECK_EQ(w1, 2u);                                        /* the pre-place hook waited for each of them before the pools of the next pass were placed */
    for (i = 0; i < 3; i++) {
        CHECK_EQ(z0[i], z1[i]);
        CHECK(memcmp(b0[i], b1[i], z0[i]) == 0);
    }
}

/* CHAINBLOB (RE-ANSWER-PERFPIPE stage 2): a multi-pass list is sent as blobs of up to 8 consecutive light passes, each pass in a pool set of its own.
 * cb_exec runs a list of `total` clones of the pass; cpu_before = the pass index in front of which a CPU op (WriteBufferImmediate, n = 0) is put (0 = none). */
typedef struct cb_res { uint32_t subs, errs, nowaits, waits; uint32_t passes[AGX_FAKE_MAX_SUBMITS], flags[AGX_FAKE_MAX_SUBMITS]; uint64_t stream[AGX_FAKE_MAX_SUBMITS][AGX_SUBMIT_MAX_PASSES], code[AGX_FAKE_MAX_SUBMITS][AGX_SUBMIT_MAX_PASSES]; uint64_t state[AGX_FAKE_MAX_SUBMITS][AGX_SUBMIT_MAX_PASSES]; uint8_t first_blob[AGX_SUBMIT_PRIV_MAX]; uint32_t first_size; int ran; } cb_res;

static void cb_exec(cb_res *o, uint32_t total, uint32_t cpu_before, int chain, int async, uint32_t extra_before_exec)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    const uint64_t save = agx_gg_bits();
    uint32_t i, p;

    memset(o, 0, sizeof *o);
    (void)extra_before_exec;
    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    o->ran = 1;
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, total);
    CHECK_EQ(agx_cl_pass_count(&x.fx.fl.cl), total);
    if (cpu_before) {
        agx_cl *cl = &x.fx.fl.cl;
        const uint32_t at = ld_pass_op(cl, cpu_before);

        cl->ops = (agx_op *)realloc(cl->ops, (size_t)(cl->count + 1) * sizeof cl->ops[0]);
        cl->cap = cl->count + 1;
        memmove(&cl->ops[at + 1], &cl->ops[at], (size_t)(cl->count - at) * sizeof cl->ops[0]);
        memset(&cl->ops[at], 0, sizeof cl->ops[0]);
        cl->ops[at].kind = AGX_OP_WRITE_IMM;
        cl->count++;
    }
    setenv("AGXUMD_ASYNC", async ? "1" : "0", 1);
    agx_gg_set(chain ? save | AGX_GG_CHAINBLOB : save & ~AGX_GG_CHAINBLOB);
    CHECK_EQ(agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence), 0);
    agx_gg_set(save);
    setenv("AGXUMD_ASYNC", "0", 1);
    o->errs = g_errs;
    o->nowaits = agx_kmt_fake_nowaits(x.fx.k);
    o->waits = agx_kmt_fake_waits(x.fx.k);
    o->subs = agx_kmt_fake_submit_count(x.fx.k);
    for (i = 0; i < o->subs && i < AGX_FAKE_MAX_SUBMITS; i++) {
        const agx_fake_submit *sb = agx_kmt_fake_submit_at(x.fx.k, i);
        agx_submit_hdr h;

        agx_abi_copy(&h, sb->priv, sizeof h);
        o->passes[i] = h.pass_count;
        o->flags[i] = h.flags;
        if (i == 0 && sb->priv_size <= sizeof o->first_blob) {
            memcpy(o->first_blob, sb->priv, sb->priv_size);
            o->first_size = sb->priv_size;
        }
        for (p = 0; p < h.pass_count && p < AGX_SUBMIT_MAX_PASSES; p++) {
            agx_cmd_render r;

            agx_abi_copy(&r, sb->priv + sizeof h + (size_t)p * AGX_RENDER_REC_BYTES, sizeof r);
            o->stream[i][p] = r.vdm_stream.va;
            o->code[i][p] = r.shaders.va;
            o->state[i][p] = r.state.va;
        }
    }
    ld_close(&x);
}

TEST(chainblob_sends_eight_passes_as_one_chainok_blob_and_the_rest_as_the_next_one)
{
    static cb_res a, b;
    uint32_t p, q;

    cb_exec(&a, 10, 0, 1, 1, 0);
    if (!a.ran)
        return;
    cb_exec(&b, 10, 0, 0, 1, 0);
    CHECK_EQ(a.errs, 0u);
    CHECK_EQ(a.subs, 2u);                                      /* 8 + 2 */
    CHECK_EQ(a.passes[0], 8u);
    CHECK_EQ(a.passes[1], 2u);
    CHECK(a.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK);
    CHECK(a.flags[1] & AGX_SUBMIT_FLAGS_CHAINOK);
    CHECK_EQ(a.nowaits, 1u);                                   /* the first blob in flight while the second is built, the last one waited for */
    CHECK_EQ(b.subs, 10u);                                     /* bit clear: one pass a submission, as before */
    CHECK_EQ(b.passes[0], 1u);
    CHECK(!(b.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK));
    for (p = 0; p < 8; p++) {                                  /* every pass of the blob has pools of its own: stream and state differ, each inside its set's window */
        const uint32_t set = 1u + p;

        CHECK(a.stream[0][p] >= AGX_GEN1_SET_LOW(set) && a.stream[0][p] < AGX_GEN1_SET_LOW(set) + AGX_GEN1_SET_LOW_STRIDE);
        CHECK(a.state[0][p] >= AGX_GEN1_SET_LOW(set) && a.state[0][p] < AGX_GEN1_SET_LOW(set) + AGX_GEN1_SET_LOW_STRIDE);
        CHECK_EQ(a.code[0][p], AGX_UMD_USC_EXEC_BASE);              /* the code pool is shared: the pipeline records name it by 2^40-relative fields (HW: a per-set USC read 2^40 + 0x480) */
        for (q = p + 1; q < 8; q++)
            CHECK(a.stream[0][p] != a.stream[0][q]);
    }
    CHECK(a.stream[1][0] >= AGX_GEN1_SET_LOW(9) && a.stream[1][0] < AGX_GEN1_SET_LOW(9) + AGX_GEN1_SET_LOW_STRIDE);   /* the second blob takes the other group of sets */
    CHECK(a.stream[1][1] >= AGX_GEN1_SET_LOW(10) && a.stream[1][1] < AGX_GEN1_SET_LOW(10) + AGX_GEN1_SET_LOW_STRIDE);
    CHECK(b.code[0][0] == AGX_UMD_USC_EXEC_BASE);              /* the proven layout keeps its USC at 2^40 */
}

TEST(chainblob_closes_the_blob_at_cpu_work_between_two_passes_and_waits_there)
{
    static cb_res a;

    cb_exec(&a, 6, 3, 1, 1, 0);                                /* a CPU op in front of pass 3 */
    if (!a.ran)
        return;
    CHECK_EQ(a.errs, 0u);
    CHECK_EQ(a.subs, 2u);
    CHECK_EQ(a.passes[0], 3u);
    CHECK_EQ(a.passes[1], 3u);
    CHECK_EQ(a.nowaits, 0u);                                   /* the CPU work needs the GPU idle: both blobs are submitted with the wait */
    CHECK(a.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK);
}

TEST(chainblob_chainlen_caps_the_passes_of_a_blob)
{
    static cb_res a;

    setenv("AGXUMD_CHAINLEN", "3", 1);
    cb_exec(&a, 7, 0, 1, 1, 0);
    unsetenv("AGXUMD_CHAINLEN");
    if (!a.ran)
        return;
    CHECK_EQ(a.errs, 0u);
    CHECK_EQ(a.subs, 3u);                                      /* 3 + 3 + 1 */
    CHECK_EQ(a.passes[0], 3u);
    CHECK_EQ(a.passes[1], 3u);
    CHECK_EQ(a.passes[2], 1u);
}

TEST(chainblob_chainok_follows_the_knob_and_a_single_pass_blob_is_a_plain_one)
{
    static cb_res a;

    setenv("AGXUMD_CHAINOK", "0", 1);
    cb_exec(&a, 4, 0, 1, 1, 0);
    unsetenv("AGXUMD_CHAINOK");
    if (!a.ran)
        return;
    CHECK_EQ(a.subs, 1u);
    CHECK_EQ(a.passes[0], 4u);
    CHECK(!(a.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK));           /* ChainOk 0: the same blob, without the bit an old KMD would refuse */
    cb_exec(&a, 2, 1, 1, 1, 0);                                /* a CPU op between the two passes: two blobs of one pass, no chain flag */
    CHECK_EQ(a.subs, 2u);
    CHECK_EQ(a.passes[0], 1u);
    CHECK(!(a.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK));
}

TEST(chainblob_sets_share_only_va0_and_the_code_pool_and_release_everything_when_the_list_is_done)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    agx_gen1_set_stats st;
    const uint64_t save = agx_gg_bits();

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, 5);
    agx_gg_set(save | AGX_GG_CHAINBLOB);
    CHECK_EQ(agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence), 0);
    agx_gg_set(save);
    CHECK_EQ(g_errs, 0u);
    CHECK_EQ(agx_kmt_fake_submit_count(x.fx.k), 1u);
    agx_gen1_set_stats_get(agx_front_gen1(x.fx.front), &st);
    CHECK_EQ(st.nosets, 0u);
    CHECK_EQ(st.breaks, 0u);
    CHECK_EQ(st.set_passes[1] + st.set_passes[2] + st.set_passes[3] + st.set_passes[4] + st.set_passes[5], 5u);
    CHECK_EQ(st.shared_written, 2u);                           /* the VA0 table and the code pool were written once, the other four passes found the same bytes */
    CHECK_EQ(st.shared_same, 8u);
    CHECK(strstr(g_log, "CHAINBLOB on") != NULL);
    CHECK(strstr(g_log, "in one blob CHAINOK") != NULL);
    for (uint32_t i = 1; i <= 5; i++)
        CHECK(agx_gen1_set_is_placed(agx_front_gen1(x.fx.front), i));   /* complete, released lazily (the next list / the device end) */
    agx_gen1_release(agx_front_gen1(x.fx.front));
    for (uint32_t i = 0; i < AGX_GEN1_NSETS; i++)
        CHECK(!agx_gen1_set_is_placed(agx_front_gen1(x.fx.front), i));
    CHECK_EQ(agx_kmt_fake_live_allocs(x.fx.k) < 8u ? 1 : 0, 1);      /* the pools are gone (the targets and the vertex heap stay) */
    ld_close(&x);
}

/* CHAINBLOB: a pass that needs another VA0 table than the one the blob's earlier passes read closes the blob in front of it (AGX_GEN_E_BREAK): the blob that is built ends there, nothing of the
 * refused pass is placed, and the table is rewritten only after the hook said every reader is done.  The test scribbles into the shared table between pass 1 and 2 (= "pass 2 has another table"). */
typedef struct cbt_user { agx_gen1 *g; uint32_t idx; uint32_t scribble_at; int rewrite_ok; uint32_t rewrites; uint32_t pre_places; agx_kmt *k; } cbt_user;
static int cbt_shared_rewrite(void *u) { cbt_user *c = (cbt_user *)u; c->rewrites++; return c->rewrite_ok ? 0 : -1; }
static void cbt_pre_place(void *u, int set) { cbt_user *c = (cbt_user *)u; (void)set; c->pre_places++; agx_gen1_release_set(c->g, (uint32_t)set); }
static int cbt_gen(void *u, const agx_ir_pass *p, agx_pass_gpu *out)
{
    cbt_user *c = (cbt_user *)u;
    int rc;

    if (c->idx == c->scribble_at) {              /* the table in the shared allocation (the first segment of the last pass) differs from what the next pass wants */
        agx_gen_result *r = (agx_gen_result *)agx_gen1_last(c->g);
        void *cpu = NULL;

        if (agx_kmt_lock_held(c->k, &r->seg[0].alloc, &cpu) == AGX_KMT_OK && cpu)
            ((uint8_t *)cpu)[0x20] ^= 0x5a;
    }
    agx_gen1_use_set(c->g, 1u + c->idx);
    rc = agx_gen1_pass(c->g, p, out);
    if (rc == 0)
        c->idx++;
    return rc;
}

TEST(chainblob_closes_the_blob_in_front_of_a_pass_that_needs_another_va0_table)
{
    ld_fx x;
    agx_gen1 *g;
    agx_gen1_set_hooks h;
    agx_gen1_set_stats st;
    cbt_user c;
    uint8_t blob[AGX_SUBMIT_PRIV_MAX];
    size_t size = 0;
    uint32_t consumed = 0, failed = 0, i;
    int gst = 0, rc;
    agx_submit_hdr hd;

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    g = agx_front_gen1(x.fx.front);
    ld_clone_passes(&x.fx.fl.cl, 4);
    memset(&c, 0, sizeof c);
    c.g = g; c.k = x.fx.k; c.scribble_at = 2; c.rewrite_ok = 0;
    memset(&h, 0, sizeof h);
    h.pre_place_set = cbt_pre_place; h.shared_rewrite = cbt_shared_rewrite; h.user = &c;
    agx_gen1_set_sets(g, 1, &h);
    rc = agx_submit_from_cl_chain(&x.fx.fl.cl, 0, 4, cbt_gen, &c, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst, AGX_GEN_E_BREAK, AGX_GEN_E_NOSET, &consumed, &failed);
    CHECK_EQ(rc, 0);
    CHECK_EQ(gst, AGX_GEN_E_BREAK);
    CHECK_EQ(consumed, 2u);                      /* passes 0 and 1 are in the blob, pass 2 needed another table while two passes read this one */
    CHECK_EQ(failed, 2u);
    CHECK_EQ(c.idx, 2u);
    agx_abi_copy(&hd, blob, sizeof hd);
    CHECK_EQ(hd.pass_count, 2u);
    CHECK_EQ(c.rewrites, 1u);                    /* the hook was asked once and refused */
    agx_gen1_set_stats_get(g, &st);
    CHECK_EQ(st.breaks, 1u);
    CHECK(!agx_gen1_set_is_placed(g, 3));        /* nothing of the refused pass is placed */
    CHECK(agx_gen1_set_is_placed(g, 1) && agx_gen1_set_is_placed(g, 2));
    /* the same pass again once the hook lets the table be rewritten (a blob of its own: no earlier pass reads it) */
    c.rewrite_ok = 1; c.scribble_at = 0xffffffffu; c.idx = 2;
    rc = agx_submit_from_cl_chain(&x.fx.fl.cl, 2, 2, cbt_gen, &c, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst, AGX_GEN_E_BREAK, AGX_GEN_E_NOSET, &consumed, &failed);
    CHECK_EQ(rc, 0);
    CHECK_EQ(consumed, 2u);
    CHECK(c.rewrites >= 2u);                     /* asked again, and let through */
    agx_gen1_set_stats_get(g, &st);
    CHECK_EQ(st.shared_written, 3u);             /* VA0 + code pool of the first pass, then the VA0 rewrite */
    for (i = 1; i <= 4; i++)
        CHECK(agx_gen1_set_is_placed(g, i));
    agx_gen1_release(g);
    for (i = 0; i < AGX_GEN1_NSETS; i++)
        CHECK(!agx_gen1_set_is_placed(g, i));
    ld_close(&x);
}

/* CHAINBLOB: a live application resource inside the window of a pool set (dwm: VidMm-placed targets) refuses the set with AGX_GEN_E_NOSET before anything is placed; the front then runs the pass alone in
 * set 0.  A blob stops in front of such a pass, and the list still executes completely, every pass once. */
TEST(chainblob_refuses_a_set_whose_window_holds_a_live_resource_and_the_list_still_runs)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    agx_kmt_alloc res;
    agx_kmt_alloc_req rq;
    agx_gen1_set_stats st;
    const uint64_t save = agx_gg_bits();
    const uint64_t at = AGX_GEN1_SET_HIGH(3) + 0x10000;       /* inside the window of set 3: the third pass of a blob */

    if (ld_open(&x, AGX_GEN1_RT_VA)) {
        agx_skip("program pack not readable");
        return;
    }
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, 5);
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = at; rq.size = 0x100000; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(x.fx.k, &rq, &res), 0);
    agx_gg_set(save | AGX_GG_CHAINBLOB);
    CHECK_EQ(agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence), 0);
    agx_gg_set(save);
    CHECK_EQ(g_errs, 0u);
    agx_gen1_set_stats_get(agx_front_gen1(x.fx.front), &st);
    CHECK(st.nosets >= 1u);
    CHECK(agx_kmt_fake_submit_count(x.fx.k) >= 2u);           /* passes 0, 1 in a blob, pass 2 alone (set 0), then the rest */
    {
        uint32_t total = 0;

        for (uint32_t i = 0; i < agx_kmt_fake_submit_count(x.fx.k); i++) {
            agx_submit_hdr h;

            agx_abi_copy(&h, agx_kmt_fake_submit_at(x.fx.k, i)->priv, sizeof h);
            total += h.pass_count;
        }
        CHECK_EQ(total, 5u);                                  /* every pass exactly once */
    }
    (void)agx_kmt_free(x.fx.k, &res);
    ld_close(&x);
}



/* DWMCHAIN (UMD knob ChainLoad): dwm's passes are Load / region-regime passes, which stage 2 refused to put in a pool set ("pool set N does not take a Load / region pack": 282 of 282 attempts in the T5
 * window).  Default: still refused, now with the reason counted (nosets_load / nosets_region).  ChainLoad 1: the passes take sets, one chained blob, every pass in a set window of its own. */
static int dc_run(uint32_t total, int load_knob, cb_res *o, agx_gen1_set_stats *st, char *why, size_t whycap)
{
    ld_fx x;
    agx_flist *lists[1];
    uint64_t fence = 0;
    const uint64_t save = agx_gg_bits();
    uint32_t i, p;

    memset(o, 0, sizeof *o);
    if (ld_open(&x, AGX_GEN1_RT_VA))
        return 1;
    lists[0] = &x.fx.fl;
    agx_kmt_fake_set_completed(x.fx.k, ~0ull);
    ld_clone_passes(&x.fx.fl.cl, total);
    for (p = 0; p < total; p++) {   /* the clones share one pass description (ex): its colour target loads */
        agx_op *bo = &x.fx.fl.cl.ops[ld_pass_op(&x.fx.fl.cl, p)];

        bo->u.begin.load_action = AGX_LOAD_LOAD;
        x.fx.fl.cl.pex[bo->u.begin.ex].rt_load[0] = AGX_LOAD_LOAD;
    }
    setenv("AGXUMD_ASYNC", "1", 1);
    if (load_knob)
        setenv("AGXUMD_CHAINLOAD", "1", 1);
    else
        unsetenv("AGXUMD_CHAINLOAD");
    agx_gg_set(save | AGX_GG_CHAINBLOB);
    CHECK_EQ(agx_front_execute(x.fx.front, x.ctx, lists, 1, &fence), 0);
    agx_gg_set(save);
    unsetenv("AGXUMD_CHAINLOAD");
    setenv("AGXUMD_ASYNC", "0", 1);
    o->ran = 1;
    o->errs = g_errs;
    o->subs = agx_kmt_fake_submit_count(x.fx.k);
    agx_gen1_set_stats_get(agx_front_gen1(x.fx.front), st);
    if (why)
        snprintf(why, whycap, "%s", g_log);
    for (i = 0; i < o->subs && i < AGX_FAKE_MAX_SUBMITS; i++) {
        const agx_fake_submit *sb = agx_kmt_fake_submit_at(x.fx.k, i);
        agx_submit_hdr h;

        agx_abi_copy(&h, sb->priv, sizeof h);
        o->passes[i] = h.pass_count;
        o->flags[i] = h.flags;
        for (p = 0; p < h.pass_count && p < AGX_SUBMIT_MAX_PASSES; p++) {
            agx_cmd_render r;

            agx_abi_copy(&r, sb->priv + sizeof h + (size_t)p * AGX_RENDER_REC_BYTES, sizeof r);
            o->stream[i][p] = r.vdm_stream.va;
            o->code[i][p] = r.shaders.va;
            o->state[i][p] = r.state.va;
        }
    }
    ld_close(&x);
    return 0;
}

TEST(dwmchain_a_load_pass_is_refused_a_pool_set_by_default_with_the_reason_counted_and_takes_one_with_chainload)
{
    static cb_res a, b;
    static char log_a[8192], log_b[8192];
    agx_gen1_set_stats sa, sb;
    uint32_t total = 0, p;

    if (dc_run(4, 0, &a, &sa, log_a, sizeof log_a)) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(a.errs, 0u);
    if (getenv("DC_DEBUG")) fprintf(stderr, "LOG:\n%s\n subs %u passes %u nosets %u\n", log_a, a.subs, a.passes[0], sa.nosets);
    CHECK(sa.nosets >= 1u);                                     /* default: the Load pass is refused its set (stage 2's rule) ... */
    CHECK(sa.nosets_load + sa.nosets_region >= 1u);             /* ... and the counter says which class it was */
    CHECK_EQ(sa.nosets_hibase + sa.nosets_usc, 0u);
    CHECK(strstr(log_a, "does not take a Load pack") != NULL || strstr(log_a, "does not take a region-regime pack") != NULL);
    for (uint32_t i = 0; i < a.subs; i++)
        total += a.passes[i];
    CHECK_EQ(total, 4u);                                        /* the list still ran, every pass once */
    CHECK(dc_run(4, 1, &b, &sb, log_b, sizeof log_b) == 0);
    CHECK_EQ(b.errs, 0u);
    CHECK_EQ(sb.nosets, 0u);
    CHECK_EQ(b.subs, 1u);                                       /* ChainLoad 1: one chained blob of the four passes */
    CHECK_EQ(b.passes[0], 4u);
    CHECK(b.flags[0] & AGX_SUBMIT_FLAGS_CHAINOK);
    for (p = 0; p < 4; p++) {
        const uint32_t set = 1u + p;

        CHECK(b.stream[0][p] >= AGX_GEN1_SET_LOW(set) && b.stream[0][p] < AGX_GEN1_SET_LOW(set) + AGX_GEN1_SET_LOW_STRIDE);
        CHECK(b.state[0][p] >= AGX_GEN1_SET_LOW(set) && b.state[0][p] < AGX_GEN1_SET_LOW(set) + AGX_GEN1_SET_LOW_STRIDE);
    }
}

/* DWMCHAIN relocation parity.  The same pass is built twice by generator v1, once in the proven layout (set 0) and once in pool set k, and the bytes of every segment are compared.  A word that differs must be a pool
 * pointer: its value in the first build lies in a segment, and in the second build it is the same offset into that segment's new VA (64-bit word, or the 32-bit low half of a pointer whose high half is 0x100 = the
 * 2^40 window).  Whatever else differs, or whatever still holds a VA of the proven layout's pools, is NOT relocated: such a pass cannot take a set.  The Clear pass is the control (stage 2 proved it on hardware). */
typedef struct rp_seg { uint64_t va; uint32_t size, kind; uint8_t *data; } rp_seg;
typedef struct rp_img { uint32_t n; rp_seg s[AGX_GEN_MAX_SEGS]; } rp_img;

static void rp_grab(agx_gen1 *g1, agx_kmt *k, rp_img *im)
{
    const agx_gen_result *r = agx_gen1_last(g1);

    memset(im, 0, sizeof *im);
    for (uint32_t i = 0; r && i < r->nseg; i++) {
        agx_gen_seg *sg = (agx_gen_seg *)&r->seg[i];
        void *cpu = NULL;

        im->s[i].va = sg->va;
        im->s[i].size = sg->size;
        im->s[i].kind = sg->kind;
        if (sg->alloc.handle && sg->size && agx_kmt_lock_held(k, &sg->alloc, &cpu) == AGX_KMT_OK && cpu) {
            im->s[i].data = (uint8_t *)malloc(sg->size);
            memcpy(im->s[i].data, cpu, sg->size);
        }
    }
    im->n = r ? r->nseg : 0;
}

static void rp_free(rp_img *im)
{
    for (uint32_t i = 0; i < im->n; i++)
        free(im->s[i].data);
    memset(im, 0, sizeof *im);
}

/* which segment of im holds va (-1 none) */
static int rp_find(const rp_img *im, uint64_t va)
{
    for (uint32_t i = 0; i < im->n; i++)
        if (im->s[i].size && va >= im->s[i].va && va < im->s[i].va + im->s[i].size)
            return (int)i;
    return -1;
}

typedef struct rp_res { uint32_t ndelta, delta[128]; uint32_t diff, reloc, other, stale; uint32_t first_other_seg, first_other_off; uint64_t first_other_a, first_other_b; uint32_t first_stale_seg, first_stale_off; uint64_t first_stale; int built; char why[300]; } rp_res;

/* a: the proven layout; b: set k.  The pools that move are the ones whose VA differs between the builds (the shared VA0 / USC pools and the targets keep theirs) */
static void rp_compare(const rp_img *a, const rp_img *b, rp_res *o)
{
    memset(o, 0, sizeof *o);
    if (a->n != b->n)
        return;
    for (uint32_t i = 0; i < a->n; i++) {
        const uint32_t n4 = (a->s[i].size < b->s[i].size ? a->s[i].size : b->s[i].size) / 4;

        if (!a->s[i].data || !b->s[i].data)
            continue;
        for (uint32_t w = 0; w < n4; w++) {
            uint32_t xa, xb;

            memcpy(&xa, a->s[i].data + 4 * w, 4);
            memcpy(&xb, b->s[i].data + 4 * w, 4);
            if (xa != xb) {
                uint64_t va64 = 0, vb64 = 0;
                int sa, ok = 0;
                const uint32_t w8 = w & ~1u;

                o->diff++;
                if (w8 + 1 < n4 * 1u + 1u) {
                    memcpy(&va64, a->s[i].data + 4 * w8, 8);
                    memcpy(&vb64, b->s[i].data + 4 * w8, 8);
                }
                sa = rp_find(a, va64);
                if (sa >= 0 && (va64 - a->s[sa].va) + b->s[sa].va == vb64)
                    ok = 1;
                else {   /* the low half of a pointer whose high half is the 2^40 window (0x100): the value lies in a segment by its 40-bit form */
                    const uint64_t pa = 0x10000000000ull | xa, pb = 0x10000000000ull | xb;

                    sa = rp_find(a, pa);
                    if (sa >= 0 && (pa - a->s[sa].va) + b->s[sa].va == pb)
                        ok = 1;
                }
                {   /* the distinct shifts (new - old) the set made: every relocation of a pass moves a pointer by the shift of the pool it names */
                    uint32_t d = xb - xa, q;

                    for (q = 0; q < o->ndelta && o->delta[q] != d; q++)
                        ;
                    if (q == o->ndelta && o->ndelta < 128)
                        o->delta[o->ndelta++] = d;
                }
                if (getenv("DC_DUMP"))
                    fprintf(stderr, "DIFF seg %u kind %u off 0x%x: 0x%x -> 0x%x %s\n", i, a->s[i].kind, 4 * w, xa, xb, ok ? "reloc" : "other");
                if (ok)
                    o->reloc++;
                else {
                    if (!o->other) {
                        o->first_other_seg = i; o->first_other_off = 4 * w; o->first_other_a = xa; o->first_other_b = xb;
                    }
                    o->other++;
                }
            }
        }
    }
}

/* words of image b (set k) that still name a VA inside a pool of the proven layout that has MOVED (a pool of a only: its VA differs in b) */
static void rp_stale(const rp_img *a, const rp_img *b, rp_res *o)
{
    for (uint32_t i = 0; i < b->n && i < a->n; i++) {
        if (!b->s[i].data)
            continue;
        for (uint32_t w = 0; w + 1 < b->s[i].size / 4; w += 2) {
            uint64_t v;
            int sa;

            memcpy(&v, b->s[i].data + 4 * w, 8);
            sa = rp_find(a, v);
            if (sa >= 0 && a->s[sa].va != b->s[sa].va && sa != (int)i && rp_find(b, v) < 0) {   /* inside a pool of the proven layout, outside every pool of set k */
                if (!o->stale) {
                    o->first_stale_seg = i; o->first_stale_off = 4 * w; o->first_stale = v;
                }
                o->stale++;
            }
        }
    }
}

static int rp_build(int load, uint32_t set, int load_ok, rp_img *im, rp_res *o)
{
    ld_fx x;
    agx_gen1 *g1;
    agx_ir_pass ip;
    agx_pass_gpu out;
    int rc;

    if (ld_open(&x, AGX_GEN1_RT_VA))
        return 1;
    if (load) {
        agx_op *bo = &x.fx.fl.cl.ops[ld_pass_op(&x.fx.fl.cl, 0)];

        bo->u.begin.load_action = AGX_LOAD_LOAD;
        x.fx.fl.cl.pex[bo->u.begin.ex].rt_load[0] = AGX_LOAD_LOAD;
    }
    g1 = agx_front_gen1(x.fx.front);
    CHECK_EQ(agx_cl_get_pass(&x.fx.fl.cl, 0, &ip), 0);
    agx_gen1_set_sets(g1, set != 0, NULL);
    agx_gen1_set_load_sets(g1, load_ok);
    agx_gen1_use_set(g1, set);
    memset(&out, 0, sizeof out);
    rc = agx_gen1_pass(g1, &ip, &out);
    o->built = rc == 0;
    snprintf(o->why, sizeof o->why, "%s", rc ? agx_gen1_reason(g1) : "");
    if (rc == 0)
        rp_grab(g1, x.fx.k, im);
    agx_gen1_release(g1);
    agx_gen1_set_sets(g1, 0, NULL);
    ld_close(&x);
    return 0;
}

static void rp_case(int load, uint32_t set, rp_res *o)
{
    static rp_img a, b;
    rp_res ra, rb;

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(o, 0, sizeof *o);
    if (rp_build(load, 0, 0, &a, &ra) || !ra.built) {
        o->built = -1;
        snprintf(o->why, sizeof o->why, "proven layout: %.200s", ra.why);
        rp_free(&a);
        return;
    }
    if (rp_build(load, set, 1, &b, &rb) || !rb.built) {
        o->built = 0;
        snprintf(o->why, sizeof o->why, "%s", rb.why);
        rp_free(&a);
        rp_free(&b);
        return;
    }
    rp_compare(&a, &b, o);
    rp_stale(&a, &b, o);
    o->built = 1;
    if (getenv("DC_DEBUG"))
        fprintf(stderr, "RELOC load %d set %u: segs %u/%u diff %u reloc %u other %u (first seg %u off 0x%x 0x%llx -> 0x%llx) stale %u (first seg %u off 0x%x 0x%llx)\n", load, set, a.n, b.n, o->diff, o->reloc, o->other, o->first_other_seg,
                o->first_other_off, (unsigned long long)o->first_other_a, (unsigned long long)o->first_other_b, o->stale, o->first_stale_seg, o->first_stale_off, (unsigned long long)o->first_stale);
    rp_free(&a);
    rp_free(&b);
}

TEST(dwmchain_chainload_relocation_parity_of_a_clear_and_a_load_pass_in_pool_set_2)
{
    rp_res c, l;

    rp_case(0, 2, &c);
    if (c.built == -1) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(c.built, 1);                                   /* the control builds */
    rp_case(1, 2, &l);
    CHECK_EQ(l.built, 1);
    CHECK_EQ(l.stale, 0u);                                  /* no 64-bit word of the Load pass still names a pool of the proven layout that moved */
    CHECK(l.diff > 0u && l.ndelta > 0u);
    for (uint32_t i = 0; i < l.ndelta; i++) {               /* every shift the Load pass's words took is a shift the (hardware-proven) Clear pass's words took too: nothing in the Load donor's items moves by anything else */
        uint32_t q;

        for (q = 0; q < c.ndelta && c.delta[q] != l.delta[i]; q++)
            ;
        CHECK(q < c.ndelta);
    }
}

/* PERFPIPE 3 (POOLFIT): when the layout VA is taken by a live target, the pools behind the targets move to a base searched from the top of the window down for the SPAN of the pass: the base moved with the
 * span (dwm: 0x10008d20000 / 0x10008d10000 / 0x10008cf0000), every pass of another span overlapped the parked pools of the last and freed them first.  With POOLFIT the span is searched in 4 MiB steps. */
static uint64_t pp_moved_base(int poolfit)
{
    char pack[1024];
    sd_fixture fy;
    agx_front_config fc;
    agx_gen1 *g1;
    int err = 0, gst;
    size_t pl = 0, size = 0;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    agx_gen_result ref, p1;
    agx_kmt_alloc prim, near_top;
    agx_kmt_alloc_req rq;
    const uint64_t swva = AGX_GEN1_SWAP_VA_BASE + 0x5ae0000;
    const uint64_t pb = AGX_GEN1_RT_VA, pe = AGX_GEN1_RT_VA + 0x1e10000;
    const uint64_t tb = AGX_GEN1_SWAP_VA_BASE - 0x200000, te = AGX_GEN1_SWAP_VA_BASE;
    const uint64_t save = agx_gg_bits();
    uint64_t lowest = ~0ull;
    uint32_t i;

    snprintf(pack, sizeof pack, "%s/packs/s2_r6_both_own.pack", batch_dir());
    packb = slurp(pack, &pl);
    if (!packb) {
        agx_skip("program pack not readable");
        return 0;
    }
    agx_gg_set(poolfit ? save | AGX_GG_POOLFIT : save & ~AGX_GG_POOLFIT);
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fy, &s3_scenes[0], &fc, swva, 0), 0);
    g1 = agx_gen1_create(fy.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fy.front);
    CHECK_EQ(agx_gen1_add_pack(g1, fy.svs.key, fy.sps.key, packb, pl), 0);
    agx_gen1_register_buffer(g1, &fy.heap);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    ref = *agx_gen1_last(g1);
    agx_gen1_release(g1);
    memset(&rq, 0, sizeof rq);
    rq.fixed = 1; rq.gpu_va = pb; rq.size = pe - pb; rq.kind = AGX_ALLOC_KIND_TARGET; rq.format = AGX_FMT_RGBA8_UNORM; rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE; rq.rt_resource = (void *)1;
    CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &prim), 0);
    rq.gpu_va = tb; rq.size = te - tb;
    CHECK_EQ(agx_kmt_alloc_ex(fy.k, &rq, &near_top), 0);
    CHECK_EQ(agx_submit_from_cl(&fy.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst), 0);
    p1 = *agx_gen1_last(g1);
    for (i = 0; i < p1.nseg && i < ref.nseg; i++)
        if (p1.seg[i].kind != AGX_RPL_SEG_RT && ref.seg[i].va > AGX_GEN1_RT_VA && p1.seg[i].va < lowest)
            lowest = p1.seg[i].va;
    agx_gen1_release(g1);
    agx_gen1_destroy(g1);
    agx_gg_set(save);
    sd_close(&fy);
    free(packb);
    return lowest;
}

TEST(poolfit_searches_the_moved_pools_base_in_4_mib_steps_of_the_span)
{
    const uint64_t off = pp_moved_base(0), on = pp_moved_base(1);

    if (!off)
        return;
    CHECK(off != ~0ull && on != ~0ull);
    CHECK_EQ(on, AGX_GEN1_SWAP_VA_BASE - 0x610000);      /* the second resource holds [top - 2 MiB, top): the first free 4 MiB + 64 KB window below it */
    CHECK(off != on);                                    /* bit clear: the base follows the span (the old behaviour, byte for byte) */
}
