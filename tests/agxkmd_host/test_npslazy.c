// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* NP-S1 (knob LazyInval): the extent flag of the process's mapped-extent list (core: real code) and text guards of the Windows-only glue. */
#include "agx_test.h"
#include "agx_m2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

static char *body_of(const char *src, const char *sig)
{
    const char *s = strstr(src, sig), *e;
    char *out;

    if (!s || !(e = strstr(s, "\n}\n")))
        return NULL;
    out = malloc((size_t)(e - s) + 4);
    memcpy(out, s, (size_t)(e - s) + 3);
    out[(e - s) + 3] = 0;
    return out;
}

TEST(nps1_vmap_flag_default_add_is_cpu_visible) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    CHECK_EQ(agx_vmap_add(&m, 0x10000, 0x80000, 0x10000), AGX_OK);
    CHECK_EQ(m.n, 1);
    CHECK_EQ(m.e[0].nocpu, 0);
}

TEST(nps1_vmap_extents_merge_only_with_the_same_flag) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    /* a CPU-visible extent, then a GPU-only one that continues it in va and pa: never one extent */
    CHECK_EQ(agx_vmap_add_f(&m, 0x10000, 0x80000, 0x10000, 0), AGX_OK);
    CHECK_EQ(agx_vmap_add_f(&m, 0x20000, 0x90000, 0x10000, 1), AGX_OK);
    CHECK_EQ(m.n, 2);
    CHECK_EQ(m.e[0].nocpu, 0);
    CHECK_EQ(m.e[1].nocpu, 1);
    /* the same flag merges, before and after */
    CHECK_EQ(agx_vmap_add_f(&m, 0x30000, 0xa0000, 0x10000, 1), AGX_OK);
    CHECK_EQ(m.n, 2);
    CHECK_EQ(m.e[1].bytes, 0x20000);
    CHECK_EQ(agx_vmap_add_f(&m, 0x40000, 0xb0000, 0x10000, 0), AGX_OK);
    CHECK_EQ(m.n, 3);
    /* a hole filled by a GPU-only run between two CPU-visible ones does not bridge them */
    agx_vmap_init(&m);
    CHECK_EQ(agx_vmap_add_f(&m, 0x10000, 0x80000, 0x10000, 0), AGX_OK);
    CHECK_EQ(agx_vmap_add_f(&m, 0x30000, 0xa0000, 0x10000, 0), AGX_OK);
    CHECK_EQ(agx_vmap_add_f(&m, 0x20000, 0x90000, 0x10000, 1), AGX_OK);
    CHECK_EQ(m.n, 3);
    CHECK_EQ(m.e[1].nocpu, 1);
}

TEST(nps1_vmap_remove_keeps_the_flag_of_both_halves) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    CHECK_EQ(agx_vmap_add_f(&m, 0x10000, 0x80000, 0x40000, 1), AGX_OK);
    CHECK_EQ(agx_vmap_remove(&m, 0x20000, 0x10000), AGX_OK);   /* a split */
    CHECK_EQ(m.n, 2);
    CHECK_EQ(m.e[0].nocpu, 1);
    CHECK_EQ(m.e[1].nocpu, 1);
    CHECK_EQ(m.e[1].va, 0x30000);
    CHECK_EQ(m.e[1].pa, 0x80000 + 0x20000);
}

TEST(nps1_vmap_copy_and_range_pieces_carry_the_flag) {
    struct agx_vmap m, c;

    agx_vmap_init(&m);
    agx_vmap_init(&c);
    CHECK_EQ(agx_vmap_add_f(&m, 0x10000, 0x80000, 0x10000, 1), AGX_OK);
    CHECK_EQ(agx_vmap_copy(&c, &m), AGX_OK);
    CHECK_EQ(c.e[0].nocpu, 1);
    {   /* agx_vmap_clip and the range phase live in core/agx_gpu_submit.c (not in this group): text guard */
        char *g = slurp("../../win/gpu/agxkmd/core/agx_gpu_submit.c");

        CHECK(g && strstr(g, "out[k].nocpu = e[i].nocpu;") != NULL && strstr(g, "piece.nocpu = e->nocpu;") != NULL);
        free(g);
    }
}

/* ---- text guards of the glue ---- */
TEST(nps1_knob_default_all_bits_and_clamped) {
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");

    CHECK(aux != NULL);
    CHECK(aux && strstr(aux, "{L\"LazyInval\", offsetof(struct agx_params, lazy_inval)}") != NULL);
    CHECK(aux && strstr(aux, "p->lazy_inval = 7;") != NULL);   /* DEF219: the default is all three NP-S1 bits */
    CHECK(aux && strstr(aux, "p->lazy_inval &= 7u;") != NULL);
    free(aux);
}

TEST(nps1_glue_skips_only_flagged_extents_behind_the_knob) {
    char *w = slurp("../../win/gpu/agxkmd/wddm/agx_wddm.c"), *cb, *da, *pu, *st;

    CHECK(w != NULL);
    if (!w)
        return;
    cb = body_of(w, "static void agx_wddm_cache_cb(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)\n{");
    CHECK(cb && strstr(cb, "e[i].nocpu && (a->prm.lazy_inval & 1u) && agx_wddm_owed_add(a, &e[i])") != NULL);
    CHECK(cb && strstr(cb, "(phase == 1 || phase == 2)") != NULL);   /* phase 0 (the clean) is never skipped */
    /* the skip is before the deferral and before the invalidate */
    CHECK(cb && strstr(cb, "agx_wddm_owed_add") && strstr(cb, "agx_wddm_defer_add") && strstr(cb, "agx_wddm_owed_add") < strstr(cb, "agx_wddm_defer_add"));
    da = body_of(w, "static BOOLEAN agx_wddm_defer_add(AGX_ADAPTER *a, const struct agx_vmap_ext *e)\n{");
    CHECK(da && strstr(da, "!(a->prm.lazy_inval & 4u)") != NULL);
    pu = body_of(w, "static void agx_wddm_pb_update(");
    CHECK(pu && strstr(pu, "(a->prm.lazy_inval & 1u) && u->hAllocation != NULL && ((const AGX_ALLOC *)u->hAllocation)->gpu_only") != NULL);
    CHECK(pu && strstr(pu, "p->xl.ext_nocpu = 0;") != NULL);   /* reset after each update: a CPU-visible allocation's update never inherits it */
    /* an owed extent runs at every destruction of a GPU-only allocation */
    st = body_of(w, "static NTSTATUS AgxDdiDestroyAllocation(");
    CHECK(st && strstr(st, "agx_wddm_owed_settle(a, 0, 0)") != NULL);
    free(cb); free(da); free(pu); free(st);
    free(w);
}

TEST(nps1_paging_ops_settle_overlapping_ranges_only_with_the_knob) {
    char *w = slurp("../../win/gpu/agxkmd/wddm/agx_wddm.c"), *ps, *os, *bp;

    CHECK(w != NULL);
    if (!w)
        return;
    ps = body_of(w, "static void agx_wddm_pb_settle(");
    CHECK(ps && strstr(ps, "if (!(a->prm.lazy_inval & 3u)) {\n        agx_wddm_defer_settle(a);\n        return;") != NULL);   /* knob off: the old call */
    CHECK(ps && strstr(ps, "DXGK_OPERATION_FILL") && strstr(ps, "DXGK_OPERATION_TRANSFER") && strstr(ps, "DXGK_OPERATION_NOTIFY_RESIDENCY"));
    CHECK(ps && strstr(ps, "agx_wddm_owed_settle(a, 0, 0)") != NULL);   /* no range: everything */
    os = body_of(w, "static unsigned agx_wddm_owed_settle(AGX_ADAPTER *a, uint64_t pa, uint64_t bytes)\n{");
    CHECK(os && strstr(os, "run[n].nocpu = 0;") != NULL);   /* the run goes through the hook as a plain invalidate (no loop back into the owed list) */
    bp = body_of(w, "static NTSTATUS AgxDdiBuildPagingBuffer(");
    CHECK(bp && strstr(bp, "agx_wddm_pb_settle(a, pb);") != NULL);
    CHECK(bp && strstr(bp, "agx_wddm_defer_settle(a);") == NULL);
    free(ps); free(os); free(bp);
    free(w);
}

TEST(nps1_umd_bit_is_in_the_default) {
    char *f = slurp("../../win/gpu/agxumd/agxumd_front.c");
    char *h = slurp("../../win/gpu/agxumd/agxumd_kmt.h");

    CHECK(f != NULL && h != NULL);
    CHECK(f && strstr(f, "f->rdefer_swap = (rd & 2) != 0;") != NULL);
    CHECK(f && strstr(f, "(f->rdefer_swap || (!agx_gen1_rt_in_swap_window(") != NULL);
    CHECK(h && strstr(h, "#define AGXUMD_DEF_RENDERDEFER  3 ") != NULL);   /* DEF219: the default value has bit 1 set (RenderDefer 1 = the 218 behaviour) */
    free(f);
    free(h);
}
