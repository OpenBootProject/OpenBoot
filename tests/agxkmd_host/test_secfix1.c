// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECFIX1 (2026-11-28): the small security fixes of SECREV.md: F4 (TLB invalidate fails closed), F5 (partial unmaps), F6 (replay files admin-only), F7 (KSM user window reserved), F9 (escapes), F11 (comments).
 * The pure parts run for real; the Windows-only glue is checked by its text, like test_glue.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_chan.h"
#include "agx_gpuva.h"
#include "agx_kicklat.h"
#include "agx_m2.h"
#include "agx_ptxlat.h"
#include "agx_sdcheck.h"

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
    const char *s = strstr(src, sig);
    const char *e;
    char *out;

    if (!s)
        return NULL;
    e = strstr(s, "\n}\n");
    if (!e)
        return NULL;
    out = malloc((size_t)(e - s) + 4);
    memcpy(out, s, (size_t)(e - s) + 3);
    out[(e - s) + 3] = 0;
    return out;
}

static int before(const char *t, const char *a, const char *b)
{
    const char *pa = t ? strstr(t, a) : NULL, *pb = t ? strstr(t, b) : NULL;

    return pa && pb && pa < pb;
}

#define KMD "../../win/gpu/agxkmd/"

/* ---- F4: the TLB invalidate fails closed ---- */

static void tlbi_fails(agx_os *os, uint64_t operand)
{
    (void)operand;
    os->tlbi_failed = 1; /* what the Windows hook does when the monitor refuses */
}

TEST(f4_a_tlbi_hook_that_reports_failure_makes_the_core_refuse_the_removal_and_the_wrapper_say_not_done) {
    static fake_os f;
    static agx_dev dev;

    fake_os_init(&f);
    memset(&dev, 0, sizeof dev);
    dev.os = &f.os;
    f.os.tlbi_failed = 0;
    CHECK_EQ(agx_uat_ctx_invalidate(&dev, 3, AGX_UAT_INV_CPU, 0, f.os.tlbi_asid), AGX_OK); /* a hook that works: done */
    CHECK(agx_tlbi_asid(&f.os, 3ull << 48));
    f.os.tlbi_asid = tlbi_fails;
    CHECK(!agx_tlbi_asid(&f.os, 3ull << 48)); /* the wrapper reports "not done" */
    f.os.tlbi_failed = 0;
    CHECK_EQ(agx_uat_ctx_invalidate(&dev, 3, AGX_UAT_INV_CPU, 0, f.os.tlbi_asid), AGX_EIO); /* the core refuses: removal / install is not done */
    f.os.tlbi_asid = NULL;
    f.os.tlbi_failed = 0;
    CHECK(!agx_tlbi_asid(&f.os, 3ull << 48)); /* no hook at all (the monitor lacks the HVC): not done */
    CHECK_EQ(agx_uat_ctx_invalidate(&dev, 3, AGX_UAT_INV_CPU, 0, NULL), AGX_EINVAL);
}

TEST(f4_the_windows_glue_has_no_el1_fallback_as_a_success_path_and_marks_the_gpu_lost) {
    char *o = slurp(KMD "wddm/agx_os_wdm.c"), *w = slurp(KMD "wddm/agx_wddm.c");
    char *hook = o ? body_of(o, "static void agx_os_wdm_tlbi_asid_hook(") : NULL;
    char *mode = o ? body_of(o, "unsigned agx_os_wdm_set_tlbi_mode(") : NULL;
    char *helper = w ? body_of(w, "static _Bool agx_wddm_gpu_tlbi(") : NULL;

    CHECK(hook && mode && helper);
    /* mode: a failed probe leaves the effective mode 0 and the hook NULL; never 1 */
    CHECK(mode && strstr(mode, "w->tlbi_eff = 0;") != NULL && strstr(mode, "w->tlbi_eff = 1;") == NULL && strstr(mode, "w->tlbi_eff = mode;") != NULL);
    CHECK(mode && before(mode, "w->tlbi_eff = mode;", "w->os.tlbi_asid = w->tlbi_eff ? agx_os_wdm_tlbi_asid_hook : NULL;"));
    /* the hook: the EL1 form only in mode 3 and never counted as done; an HVC failure sets tlbi_failed, there is no EL1 call in the failure branch */
    CHECK(hook && strstr(hook, "if (w->tlbi_eff == 3) {") != NULL && strstr(hook, "w->os.tlbi_failed = 1;") != NULL);
    CHECK(hook && before(hook, "w->os.tlbi_failed = 1;", "}\n}") && strstr(hook, "if (w->tlbi_eff == 2)") == NULL);
    /* the glue: every consumer goes through the helper, which marks the GPU LOST */
    CHECK(helper && strstr(helper, "InterlockedExchange(&a->gpu_lost, 1)") != NULL && strstr(helper, "agx_tlbi_asid(&a->os.os, agx_uat_tlbi_asid_operand(ctx))") != NULL);
    CHECK(w && strstr(w, "(void)agx_tlbi_asid(&a->os.os, agx_uat_tlbi_asid_operand(p->bound_ctx))") == NULL);
    CHECK(w && strstr(w, "agx_wddm_gpu_tlbi(a, ctx, \"unbind\")") != NULL && strstr(w, "agx_wddm_gpu_tlbi(a, p->bound_ctx, \"DestroyProcess\")") != NULL &&
          strstr(w, "agx_wddm_gpu_tlbi(a, p->bound_ctx, \"unmap / replace\")") != NULL);
    free(o); free(w); free(hook); free(mode); free(helper);
}

TEST(f4_the_monitor_implements_the_gpu_tlbi_hvc) {
    char *cfg = slurp("../../openboot/src/el2_guest_cfg.h"), *g = slurp("../../openboot/src/el2_guest.c");

    CHECK(cfg && strstr(cfg, "#define EL2_HVC_FID_GPU_TLBI 0xC6000006U") != NULL && strstr(cfg, "#define EL2_GPU_TLBI_OP_PROBE 0") != NULL);
    CHECK(g && strstr(g, "case EL2_HVC_OB_GPU_TLBI:") != NULL && strstr(g, "guest_gpu_tlbi(operand)") != NULL);
    free(cfg); free(g);
}

/* ---- F5: partial unmaps ---- */

static fake_os fx;
static struct agx_uat bx, cx;
static struct agx_xl_ctx xc;
static const struct agx_xl_seg seg[1] = {{0x1000000000ull, 0x900000000ull, 0x10000000ull}};
#define VA0 0x10000000ull

static void xsetup(void)
{
    fake_os_init(&fx);
    CHECK_EQ(agx_uat_init(&bx, &fx.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cx, &bx, &fx.os), AGX_OK);
    agx_xl_init(&xc, &cx, seg, 1, 1);
}

static uint64_t xleaf_pa(uint64_t va)
{
    const unsigned top = va >> 36 & 63, pd = va >> 25 & 2047, pt = va >> 14 & 2047;
    uint64_t pa = 0;
    enum agx_uat_class cls;
    _Bool b1;

    if (!cx.leaf[0][top] || !cx.leaf[0][top][pd] || !agx_uat_pte_decode(cx.leaf[0][top][pd][pt], &pa, &cls, &b1))
        return 0;
    return pa;
}

static void xmap16(void)
{
    struct agx_xl_pte e[16];
    struct agx_xl_upd u = {.level = 0, .use64k = 0, .first_pte_va = VA0, .num = 16, .e = e};

    for (unsigned i = 0; i < 16; i++)
        e[i] = (struct agx_xl_pte){.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x20000 + i * 0x1000ull) >> 12};
    CHECK_EQ(agx_xl_apply(&xc, &u, NULL), AGX_OK);
}

TEST(f5a_a_4kb_invalidation_unmaps_the_whole_leaf) {
    struct agx_xl_pte inv[1];
    struct agx_xl_upd ui = {.level = 0, .use64k = 0, .first_pte_va = VA0 + 0x5000, .num = 1, .e = inv}; /* page 5: inside leaf 1 (pages 4..7) */
    struct agx_xl_res r;

    memset(inv, 0, sizeof inv);
    xsetup();
    xmap16();
    CHECK(xleaf_pa(VA0 + 0x4000) != 0);
    CHECK_EQ(agx_xl_apply(&xc, &ui, &r), AGX_OK);
    CHECK_EQ(xleaf_pa(VA0 + 0x4000), 0u);   /* no live translation of the touched leaf is left */
    CHECK(xleaf_pa(VA0) != 0 && xleaf_pa(VA0 + 0x8000) != 0); /* the other leaves stay */
    CHECK_EQ(xc.n_unmap_part, 3u);           /* the three neighbour pages that went with it */
    CHECK(r.inv_bytes != 0);
}

TEST(f5a_a_run_that_starts_and_ends_inside_leaves_unmaps_both_edge_leaves) {
    struct agx_xl_pte inv[7];
    struct agx_xl_upd ui = {.level = 0, .use64k = 0, .first_pte_va = VA0 + 0x1000, .num = 7, .e = inv}; /* pages 1..7 */

    memset(inv, 0, sizeof inv);
    xsetup();
    xmap16();
    CHECK_EQ(agx_xl_apply(&xc, &ui, NULL), AGX_OK);
    CHECK_EQ(xleaf_pa(VA0), 0u);
    CHECK_EQ(xleaf_pa(VA0 + 0x4000), 0u);
    CHECK(xleaf_pa(VA0 + 0x8000) != 0);
    CHECK_EQ(xc.n_unmap_part, 1u);
    CHECK_EQ(xc.n_refused, 0u);
}

TEST(f5b_a_refused_entry_does_not_skip_the_later_invalid_entries) {
    struct agx_xl_pte e[6];
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 6, .e = e}; /* 64 KB entries: 0..5 */
    struct agx_xl_res r;

    xsetup();
    /* map entries 3 and 4 first (one 64 KB entry each = 4 leaves each) */
    memset(e, 0, sizeof e);
    e[3] = (struct agx_xl_pte){.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x30000) >> 12};
    e[4] = (struct agx_xl_pte){.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x40000) >> 12};
    CHECK_EQ(agx_xl_apply(&xc, &u, NULL), AGX_OK);
    CHECK(xleaf_pa(VA0 + 3 * 0x10000) != 0 && xleaf_pa(VA0 + 4 * 0x10000) != 0);
    /* the same update again: entry 1 is valid but names no segment (refused), entries 3 and 4 become invalid and must be unmapped although they come after the refusal */
    memset(e, 0, sizeof e);
    e[1] = (struct agx_xl_pte){.valid = 1, .segment = 7, .page_addr = 0x1000};
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_SEGMENT);
    CHECK_EQ(r.bad_entry, 1u);
    CHECK_EQ(xleaf_pa(VA0 + 3 * 0x10000), 0u);
    CHECK_EQ(xleaf_pa(VA0 + 4 * 0x10000), 0u);
    CHECK_EQ(xc.n_refused, 1u);
}

/* ---- F6: a replay file only from an admin-only place ---- */

static uint8_t sd[512];
static size_t sdn;

static void put16(size_t o, unsigned v) { sd[o] = (uint8_t)v; sd[o + 1] = (uint8_t)(v >> 8); }
static void put32(size_t o, uint32_t v) { put16(o, v & 0xffff); put16(o + 2, v >> 16); }

static size_t put_sid(size_t o, unsigned auth, const uint32_t *sub, unsigned n)
{
    sd[o] = 1;
    sd[o + 1] = (uint8_t)n;
    memset(sd + o + 2, 0, 6);
    sd[o + 7] = (uint8_t)auth;
    for (unsigned i = 0; i < n; i++)
        put32(o + 8 + 4 * i, sub[i]);
    return 8 + 4u * n;
}

static const uint32_t S_SYSTEM[1] = {18}, S_ADMINS[2] = {32, 544}, S_USERS[2] = {32, 545}, S_AUTH[1] = {11}, S_CREATOR[1] = {0};

/* owner SID, then an ACL of the given (type, mask, sid) aces */
struct ace { unsigned type, mask, auth; const uint32_t *sub; unsigned n; };

static void build(unsigned owner_auth, const uint32_t *owner_sub, unsigned owner_n, const struct ace *a, unsigned na, int dacl_present)
{
    size_t o = 20, p;

    memset(sd, 0, sizeof sd);
    sd[0] = 1;
    put16(2, 0x8000 | (dacl_present ? 0x4 : 0));
    put32(4, 20);
    o += put_sid(o, owner_auth, owner_sub, owner_n);
    if (!dacl_present) {
        sdn = o;
        return;
    }
    put32(16, (uint32_t)o);
    p = o + 8;
    for (unsigned i = 0; i < na; i++) {
        size_t sz = put_sid(p + 8, a[i].auth, a[i].sub, a[i].n);

        sd[p] = (uint8_t)a[i].type;
        put16(p + 2, (unsigned)(8 + sz));
        put32(p + 4, a[i].mask);
        p += 8 + sz;
    }
    sd[o] = 2;
    put16(o + 2, (unsigned)(p - o));
    put16(o + 4, na);
    sdn = p;
}

TEST(f6_sd_admin_only_accepts_system_and_admins_only_dacls) {
    const struct ace ok[] = {{0, 0x1f01ff, 5, S_SYSTEM, 1}, {0, 0x1f01ff, 5, S_ADMINS, 2}, {0, 0x1200a9, 5, S_AUTH, 1}, {0, 0x10000000, 3, S_CREATOR, 1}};
    const char *why = NULL;

    build(5, S_ADMINS, 2, ok, 4, 1);
    CHECK(agx_sd_admin_only(sd, sdn, &why));
    build(5, S_SYSTEM, 1, ok, 4, 1);
    CHECK(agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, NULL, 0, 1); /* an empty DACL: nobody has access, admin-only holds */
    CHECK(agx_sd_admin_only(sd, sdn, &why));
}

TEST(f6_sd_admin_only_refuses_a_user_owner_a_user_writer_a_null_dacl_and_malformed_blobs) {
    const struct ace users_write[] = {{0, 0x1f01ff, 5, S_SYSTEM, 1}, {0, 0x00000002, 5, S_USERS, 2}};
    const struct ace auth_modify[] = {{0, 0x1301bf, 5, S_AUTH, 1}};
    const struct ace users_read[] = {{0, 0x1200a9, 5, S_USERS, 2}};
    const struct ace gen_write[] = {{0, 0x40000000, 5, S_USERS, 2}};
    const struct ace denied[] = {{1, 0x1f01ff, 5, S_USERS, 2}};
    const struct ace unknown[] = {{4, 0x1, 5, S_SYSTEM, 1}};
    const char *why = NULL;

    build(5, S_USERS, 2, users_read, 1, 1);
    CHECK(!agx_sd_admin_only(sd, sdn, &why) && why != NULL); /* owner is a user */
    build(5, S_ADMINS, 2, users_write, 2, 1);
    CHECK(!agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, auth_modify, 1, 1); /* Authenticated Users modify, the C:\ default under a folder an admin made */
    CHECK(!agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, gen_write, 1, 1);
    CHECK(!agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, users_read, 1, 1); /* read-only for users is fine */
    CHECK(agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, denied, 1, 1);     /* a deny ACE grants nothing */
    CHECK(agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, unknown, 1, 1);
    CHECK(!agx_sd_admin_only(sd, sdn, &why) && strstr(why, "unknown") != NULL);
    build(5, S_ADMINS, 2, NULL, 0, 0);       /* NULL DACL = everyone */
    CHECK(!agx_sd_admin_only(sd, sdn, &why));
    build(5, S_ADMINS, 2, users_write, 2, 1);
    for (size_t cut = 0; cut < sdn; cut++) /* a truncated blob is refused, never read past its end (UBSan) */
        CHECK(!agx_sd_admin_only(sd, cut, NULL) || cut >= sdn);
    CHECK(!agx_sd_admin_only(NULL, 0, &why));
}

TEST(f6_the_kernel_reads_the_replay_files_only_after_the_admin_only_check_and_never_follows_reparse_points) {
    char *a = slurp(KMD "wddm/agx_wddm_aux.c");
    char *op = a ? body_of(a, "static NTSTATUS aux_open_admin_only(") : NULL;
    char *rf = a ? body_of(a, "static NTSTATUS aux_read_file(") : NULL;
    char *rj = a ? body_of(a, "_Bool agx_aux_render_job(") : NULL;

    CHECK(op && rf && rj);
    CHECK(op && strstr(op, "FILE_OPEN_REPARSE_POINT") != NULL && strstr(op, "FILE_ATTRIBUTE_REPARSE_POINT") != NULL && strstr(op, "ZwQuerySecurityObject(") != NULL && strstr(op, "agx_sd_admin_only(") != NULL);
    CHECK(op && strstr(op, "OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION") != NULL);
    CHECK(rf && strstr(rf, "aux_open_admin_only(&us, FILE_NON_DIRECTORY_FILE") != NULL && strstr(rf, "ZwCreateFile(") == NULL);
    CHECK(rj && before(rj, "aux_open_admin_only(&dir, FILE_DIRECTORY_FILE", "aux_read_file(os, &base, ext[i],"));
    free(a); free(op); free(rf); free(rj);
}

/* ---- F7: the KSM user window is reserved ---- */

TEST(f7_the_ksm_user_window_is_a_driver_reservation_and_a_process_map_there_is_refused) {
    struct agx_m2_resv rv[AGX_M2_MAX_RESV];
    enum agx_gpuva_why why = AGX_GPUVA_OK;
    unsigned n = agx_m2_reservations(rv), found = 0;

    for (unsigned i = 0; i < n; i++)
        if (rv[i].base == AGX_KSM_VAWIN_BASE && rv[i].size == AGX_KSM_VAWIN_BYTES && !rv[i].user_map)
            found++;
    CHECK_EQ(found, 1u);
    CHECK(!agx_gpuva_range_ok(AGX_KSM_VAWIN_BASE, 0x10000, &why) && why == AGX_GPUVA_E_RESERVED);
    CHECK(!agx_gpuva_range_ok(AGX_KSM_VAWIN_BASE + AGX_KSM_VAWIN_BYTES - 0x4000, 0x4000, NULL));
    CHECK(!agx_gpuva_range_ok(AGX_KSM_VAWIN_BASE - 0x4000, 0x8000, NULL));
    CHECK(agx_gpuva_range_ok(AGX_KSM_VAWIN_BASE + AGX_KSM_VAWIN_BYTES, 0x4000, NULL)); /* just above is free */
    CHECK(agx_gpuva_range_ok(AGX_KSM_VAWIN_BASE - 0x8000, 0x4000, NULL));
    xsetup();
    {   /* VidMm maps a 64 KB entry onto the HEAP page's VA: refused, nothing mapped */
        struct agx_xl_pte e[1] = {{.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x20000) >> 12}};
        struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = AGX_KSM_GEN_HEAP_VA, .num = 1, .e = e};
        struct agx_xl_res r;

        CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
        CHECK_EQ(r.why, AGX_XL_E_GPUVA);
        CHECK_EQ(xc.n_replace, 0u);
    }
}

/* ---- F9: the job stamps of the caller's own process only ---- */

TEST(f9_the_jobstamp_read_returns_only_the_owners_entries_with_the_device_sequence_numbers) {
    static struct agx_jobstamp_ring r;
    static struct agx_jobstamp out[AGX_JOBSTAMP_RING];
    struct agx_kicklat k;
    uint64_t total = 0;
    unsigned n;

    memset(&r, 0, sizeof r);
    memset(&k, 0, sizeof k);
    k.found = 3;
    k.which = 2;
    for (unsigned i = 0; i < 10; i++) {
        k.start[0] = 100 + i;
        agx_jobstamp_push(&r, &k, i % 2 ? 7u : 3u); /* odd seq: context 7, even: context 3 */
    }
    n = agx_jobstamp_read_owner(&r, 0, out, AGX_JOBSTAMP_RING, &total, 7);
    CHECK_EQ(n, 5u);
    CHECK_EQ(total, 10u);
    for (unsigned i = 0; i < n; i++)
        CHECK_EQ(out[i].seq % 2, 1u);
    n = agx_jobstamp_read_owner(&r, 0, out, AGX_JOBSTAMP_RING, &total, 9); /* a context that made no job sees none */
    CHECK_EQ(n, 0u);
    n = agx_jobstamp_read_owner(&r, 4, out, 2, &total, 3); /* from seq 4, the newest 2 of context 3: 6 and 8 */
    CHECK_EQ(n, 2u);
    CHECK(out[0].seq == 6 && out[1].seq == 8);
    n = agx_jobstamp_read_owner(&r, ~0ull, out, AGX_JOBSTAMP_RING, &total, 3); /* count only */
    CHECK_EQ(n, 0u);
    CHECK_EQ(total, 10u);
    CHECK_EQ(agx_jobstamp_read(&r, 0, out, AGX_JOBSTAMP_RING, &total), 10u); /* the unfiltered form is unchanged */
    CHECK_EQ(sizeof(struct agx_jobstamp), 48u);                              /* the escape's record layout did not change */
}

TEST(f9_the_escapes_filter_by_process_use_a_per_call_buffer_and_cap_the_waiter) {
    char *w = slurp(KMD "wddm/agx_wddm.c");
    char *e = w ? body_of(w, "static NTSTATUS AgxDdiEscape(") : NULL;
    char *s = slurp(AGX_SHARED_DIR "/agx_gpu_submit.c");

    CHECK(e != NULL);
    CHECK(e && strstr(e, "static struct agx_jobstamp") == NULL && strstr(e, "ExAllocatePool2(") != NULL && strstr(e, "agx_jobstamp_read_owner(&a->g.js, from, tmp, want, &total, ctx)") != NULL);
    CHECK(e && strstr(e, "d->proc->bound_ctx") != NULL);
    CHECK(e && before(e, "InterlockedCompareExchange(slot, 1, 0)", "KeDelayExecutionThread") && strstr(e, "STATUS_DEVICE_BUSY") != NULL && strstr(e, "InterlockedExchange(slot, 0);") != NULL);
    CHECK(s && strstr(s, "g->js_owner = rc->ctx;") != NULL);
    free(w); free(e); free(s);
}

/* ---- F11: the stale comments ---- */

TEST(f11_no_comment_says_the_per_process_address_space_is_not_designed) {
    static const char *const files[] = {AGX_SHARED_DIR "/agx_gpu_submit.h", AGX_SHARED_DIR "/agx_gpu_submit.c", KMD "wddm/agx_wddm.c"};

    for (unsigned i = 0; i < 3; i++) {
        char *t = slurp(files[i]);

        CHECK(t != NULL);
        CHECK(t && strstr(t, "are not designed") == NULL && strstr(t, "is not designed") == NULL);
        CHECK(t && strstr(t, "staged_range") != NULL);
        free(t);
    }
}
