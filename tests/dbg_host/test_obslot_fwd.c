// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obslot_boot.c: where the boot's slot comes from (measured, parent, none), the forward record, the shadow line and the dual decision.
 * The slot bytes are packed here from the derive fixture's slot, independently of obslot.c's parser (offsets from obslot.h's table). */
#include "derive_fx.h"
#include "lifeline_gpt.h"
#include "nvme_wlatch.h"
#include "apple_accept.h"
#include "obslot_boot.h"

static void p32(u8 *p, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void p64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

/* the region bytes of a slot view, sealed */
static void pack(const struct obslot_view *s, u8 out[OBSLOT_REGION_SIZE])
{
    u32 size = OBSLOT_FIXED_SIZE + 32;

    memset(out, 0, OBSLOT_REGION_SIZE);
    memcpy(out, OBSLOT_MAGIC, 8);
    p32(out + OBSLOT_OFF_VERSION, 1);
    p32(out + OBSLOT_OFF_SIZE, size);
    memcpy(out + OBSLOT_OFF_INSTALL, s->install_id, 16);
    memcpy(out + OBSLOT_OFF_VGID, s->vgid, 16);
    memcpy(out + OBSLOT_OFF_DISK, s->disk_guid, 16);
    memcpy(out + OBSLOT_OFF_NGUID, s->nguid, 16);
    memcpy(out + OBSLOT_OFF_EUI64, s->eui64, 8);
    p64(out + OBSLOT_OFF_NSZE, s->nsze);
    p32(out + OBSLOT_OFF_LBA, s->lba_bytes);
    p32(out + OBSLOT_OFF_MODE, s->mode);
    p64(out + OBSLOT_OFF_AFIRST, s->area_first);
    p64(out + OBSLOT_OFF_ALAST, s->area_last);
    p32(out + OBSLOT_OFF_ACOUNT, s->apple_count);
    memcpy(out + OBSLOT_OFF_ENTRIES, s->apple_entries, (size_t)s->apple_count * 128);
    memcpy(out + OBSLOT_OFF_ASHA, s->apple_sha256, 32);
    memcpy(out + OBSLOT_OFF_LOGGUID, s->log_guid, 16);
    p64(out + OBSLOT_OFF_LOGFIRST, s->log_first);
    p64(out + OBSLOT_OFF_LOGLAST, s->log_last);
    strcpy((char *)out + OBSLOT_OFF_SEALED, "test");
    sha256(out, size - 32, out + size - 32);
}

static _Alignas(8) u8 own[OBSLOT_REGION_SIZE];   /* the slot region of this image's package */
static _Alignas(8) u8 fwdbuf[OBSLOT_REGION_SIZE]; /* the debug region's forward area */
static u8 rec[OBSLOT_FWD_REC_SIZE];
static struct cx c;

static void fresh(void)
{
    obslot_boot_reset_for_test();
    nvme_wlatch_reset_for_test();
    memset(own, 0, sizeof own);
    memset(fwdbuf, 0, sizeof fwdbuf);
    memset(rec, 0, sizeof rec);
    base(&c);
    pack(&c.s, own);
}

static void init(bool sideloaded, const u8 *o, const u8 *fwd, const u8 *r, const u8 *vgid)
{
    struct obslot_boot_in in = {.own = o, .own_avail = o ? OBSLOT_REGION_SIZE : 0, .sideloaded = sideloaded, .fwd = fwd, .fwd_avail = fwd ? OBSLOT_REGION_SIZE : 0,
                                .fwd_rec = r, .chosen_vgid = vgid};
    obslot_boot_init(&in);
}

static bool has(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

static void describe(char *buf, u32 max)
{
    obslot_boot_describe(buf, max);
}

/* ---- slot origin ---- */

TEST(fwd_normal_boot_takes_the_package_slot_as_measured)
{
    char t[256];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    CHECK(obslot_boot_get() != NULL);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_MEASURED);
    describe(t, sizeof t);
    CHECK(has(t, "obslot: id=") && has(t, "vgid=ok") && has(t, "mode=2") && has(t, "src=measured"));
}

TEST(fwd_empty_package_slot_is_empty_and_none)
{
    char t[256];

    fresh();
    memset(own, 0, sizeof own);
    init(false, own, NULL, NULL, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    describe(t, sizeof t);
    CHECK_STR(t, "obslot: empty src=none\n");
}

TEST(fwd_no_package_at_all_is_none)
{
    char t[256];

    fresh();
    init(false, NULL, NULL, NULL, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    describe(t, sizeof t);
    CHECK_STR(t, "obslot: empty src=none\n");
}

TEST(fwd_own_avail_is_clamped_to_the_headers_slot_size)
{
    char t[256];

    CHECK_EQ(obslot_own_avail(OBSLOT_REGION_SIZE), OBSLOT_REGION_SIZE);
    CHECK_EQ(obslot_own_avail(0x1000), 0x1000);
    CHECK_EQ(obslot_own_avail(OBSLOT_REGION_SIZE + 0x1000), OBSLOT_REGION_SIZE);
    CHECK_EQ(obslot_own_avail(0), 0);
    /* a header claiming a short region: the parse sees only that many bytes and refuses, it never reads past them */
    fresh();
    {
        struct obslot_boot_in in = {.own = own, .own_avail = obslot_own_avail(0x1000), .chosen_vgid = c.vgid};
        obslot_boot_init(&in);
    }
    CHECK(obslot_boot_get() == NULL);
    CHECK(obslot_boot_src() == OBSLOT_SRC_NONE);
    describe(t, sizeof t);
    CHECK(has(t, "obslot: bad "));
}

TEST(fwd_bad_slot_names_the_reason_and_is_none)
{
    char t[256];

    fresh();
    own[OBSLOT_OFF_ENTRIES + 3] ^= 1; /* under an intact trailer: the hash no longer matches */
    init(false, own, NULL, NULL, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    describe(t, sizeof t);
    CHECK_STR(t, "obslot: bad slot-hash src=none\n");
}

TEST(fwd_measured_slot_vgid_from_chosen)
{
    u8 other[16];
    char t[256];
    struct obslot_shadow sh;
    enum obslot_src src;
    const struct obslot_view *v;

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    describe(t, sizeof t);
    CHECK(has(t, "vgid=ok"));
    obslot_boot_reset_for_test();
    memcpy(other, c.vgid, 16);
    other[0] ^= 0xff;
    init(false, own, NULL, NULL, other);
    describe(t, sizeof t);
    CHECK(has(t, "src=measured") && has(t, "vgid=DIFFERS"));
    v = obslot_boot_shadow_view(&src);
    obslot_shadow_eval(&sh, 0, "", &(struct med_window){.first = c.s.area_first, .last = c.s.area_last, .enabled = true}, NULL, false, v, src, &c.v, &c.g, other);
    CHECK_STR(sh.newr.why, "slot-vgid");
    CHECK_STR(sh.verdict, "new-refused");
}

TEST(fwd_unknown_chosen_vgid_is_reported_and_derive_refuses)
{
    char t[256];
    struct obslot_shadow sh;
    enum obslot_src src;
    const struct obslot_view *v;

    fresh();
    init(false, own, NULL, NULL, NULL);
    describe(t, sizeof t);
    CHECK(has(t, "vgid=unknown"));
    v = obslot_boot_shadow_view(&src);
    obslot_shadow_eval(&sh, 0, "", &(struct med_window){.first = c.s.area_first, .last = c.s.area_last, .enabled = true}, NULL, false, v, src, &c.v, &c.g, NULL);
    CHECK(sh.newr.rc != 0);
}

TEST(fwd_init_twice_ignored)
{
    u8 empty[OBSLOT_REGION_SIZE] = {0};

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    init(false, empty, NULL, NULL, c.vgid); /* a second init with another source changes nothing */
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_MEASURED);
    CHECK(obslot_boot_done());
}

/* ---- sideload forwarding ---- */

/* the parent boots measured and forwards; returns the bytes written */
static u32 parent_forwards(void)
{
    u32 n;

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    n = obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec);
    return n;
}

#if !OB_GATE_IGNORE_PARENT_SLOT
TEST(fwd_parent_slot_forwarded)
{
    u8 child_own[OBSLOT_REGION_SIZE] = {0};
    u8 saved_rec[OBSLOT_FWD_REC_SIZE];
    u32 n = parent_forwards();
    char t[256];
    struct obslot_view parent_view;

    CHECK_EQ(n, OBSLOT_REGION_SIZE);
    memcpy(saved_rec, rec, sizeof rec);
    parent_view = *obslot_boot_get();
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, saved_rec, c.vgid); /* the child's own region is the published object's empty slot */
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_PARENT);
    CHECK(obslot_boot_get() != NULL);
    CHECK_MEM(obslot_boot_get()->install_id, parent_view.install_id, 16);
    CHECK_EQ(obslot_boot_get()->area_first, parent_view.area_first);
    describe(t, sizeof t);
    CHECK(has(t, "src=parent") && has(t, "vgid=ok"));
    /* a grandchild: the child forwards what it holds, again as parent */
    memset(fwdbuf, 0, sizeof fwdbuf);
    CHECK_EQ(obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec), n);
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, rec, c.vgid);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_PARENT);
}

#endif
TEST(fwd_child_slot_ignored)
{
    /* the parent holds nothing; the sideloaded image carries a perfectly valid slot of its own: it is not the child's slot */
    char t[256];
    enum obslot_src src;

    fresh();
    init(true, own, NULL, NULL, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_NONE);
    describe(t, sizeof t);
    CHECK(has(t, "obslot: none (sideloaded, no parent slot) src=none"));
    CHECK(obslot_boot_shadow_view(&src) != NULL);
    CHECK_EQ(src, OBSLOT_SRC_SIDELOAD_SHADOW);
}

#if !OB_GATE_IGNORE_PARENT_SLOT
TEST(fwd_child_slot_ignored_even_when_the_parent_has_another)
{
    u8 child_own[OBSLOT_REGION_SIZE];
    struct cx other;
    u8 saved_rec[OBSLOT_FWD_REC_SIZE];

    parent_forwards();
    memcpy(saved_rec, rec, sizeof rec);
    other = c;
    other.s.area_first += 1000; /* the image's own slot names a wider-looking, different area */
    pack(&other.s, child_own);
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, saved_rec, c.vgid);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_PARENT);
    CHECK_EQ(obslot_boot_get()->area_first, c.s.area_first); /* the parent's */
}
#endif

TEST(fwd_shadow_slot_not_latched_and_not_forwarded)
{
    struct obslot_shadow sh;
    struct med_window w, w2;
    char why[64];
    enum obslot_src src;
    const struct obslot_view *v;

    fresh();
    init(true, own, NULL, NULL, c.vgid);
    CHECK_EQ(obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec), 0); /* not forwarded */
    CHECK(obslot_fwd_decode(rec, &(struct obslot_fwd){0}) == false);
    v = obslot_boot_shadow_view(&src);
    obslot_shadow_eval(&sh, 0, "", &(struct med_window){.first = c.s.area_first, .last = c.s.area_last, .enabled = true}, &(struct med_window){.first = c.s.log_first, .last = c.s.log_last, .enabled = true}, true, v, src, &c.v, &c.g, c.vgid);
    CHECK_STR(sh.verdict, "agree"); /* the shadow print uses it */
    CHECK_EQ(sh.src, OBSLOT_SRC_SIDELOAD_SHADOW);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why)); /* ...and nothing opens from it */
    CHECK(!w.enabled && !w2.enabled);
    CHECK(has(why, "new=not-authoritative"));
    CHECK(!nvme_wlatch_is_set());
}

#if !OB_GATE_IGNORE_PARENT_SLOT /* it needs a parent slot to tamper with */
TEST(fwd_tampered_forward_is_none)
{
    u8 child_own[OBSLOT_REGION_SIZE] = {0};
    u8 r2[OBSLOT_FWD_REC_SIZE];
    u32 n = parent_forwards();

    (void)n;
    /* a byte of the forwarded slot changed */
    fwdbuf[OBSLOT_OFF_MODE] ^= 1;
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, rec, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    fwdbuf[OBSLOT_OFF_MODE] ^= 1;
    /* the record's CRC wrong */
    memcpy(r2, rec, sizeof r2);
    r2[12] ^= 0x10;
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, r2, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    /* the record names a larger size than the slot declares: the hash is of other bytes */
    {
        struct obslot_fwd f;

        CHECK(obslot_fwd_decode(rec, &f));
        f.size += 64;
        obslot_fwd_encode(r2, &f);
    }
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, r2, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    /* no record, or a record with the bytes unreadable */
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, NULL, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    obslot_boot_reset_for_test();
    init(true, child_own, NULL, rec, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    /* the untouched pair still works */
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, rec, c.vgid);
    CHECK(obslot_boot_get() != NULL);
}
#endif

TEST(fwd_record_fields)
{
    struct obslot_fwd f = {.size = 0x4020, .src = OBSLOT_SRC_MEASURED}, g;
    u8 r[OBSLOT_FWD_REC_SIZE];

    memset(f.sha256, 0x77, 32);
    obslot_fwd_encode(r, &f);
    CHECK(obslot_fwd_decode(r, &g));
    CHECK_EQ(g.size, 0x4020);
    CHECK_MEM(g.sha256, f.sha256, 32);
    r[20] = 1; /* padding is part of the CRC: a changed byte fails there; with a fixed CRC it still fails the zero check */
    CHECK(!obslot_fwd_decode(r, &g));
    f.src = OBSLOT_SRC_SIDELOAD_SHADOW; /* a shadow slot is never forwarded */
    obslot_fwd_encode(r, &f);
    CHECK(!obslot_fwd_decode(r, &g));
    f.src = OBSLOT_SRC_PARENT;
    f.size = 0;
    obslot_fwd_encode(r, &f);
    CHECK(!obslot_fwd_decode(r, &g));
    f.size = OBSLOT_REGION_SIZE + 1;
    obslot_fwd_encode(r, &f);
    CHECK(!obslot_fwd_decode(r, &g));
    memset(r, 0, sizeof r);
    CHECK(!obslot_fwd_decode(r, &g));
}

TEST(fwd_nothing_to_forward_gives_a_zero_record)
{
    u8 zero[OBSLOT_FWD_REC_SIZE] = {0};
    u8 child_own[OBSLOT_REGION_SIZE] = {0};
    char t[256];

    fresh();
    memset(own, 0, sizeof own);
    init(false, own, NULL, NULL, c.vgid); /* the published object: empty */
    memset(rec, 0xee, sizeof rec);
    CHECK_EQ(obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec), 0);
    CHECK_MEM(rec, zero, sizeof rec);
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, rec, c.vgid);
    CHECK(obslot_boot_get() == NULL);
    describe(t, sizeof t);
    CHECK(has(t, "none (sideloaded, no parent slot)"));
}

TEST(fwd_too_small_target_forwards_nothing)
{
    u8 small[64];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    CHECK_EQ(obslot_boot_forward(small, sizeof small, rec), 0);
}

#if !OB_GATE_IGNORE_PARENT_SLOT
TEST(fwd_the_view_lies_in_private_storage)
{
    fresh();
    init(false, own, NULL, NULL, c.vgid);
    memset(own, 0xaa, sizeof own); /* the package region changes after init: the copy does not */
    CHECK_EQ(obslot_boot_get()->area_first, c.s.area_first);
    CHECK_EQ(obslot_boot_get()->mode, OBSLOT_MODE_LOG);
}
#endif

TEST(fwd_vgid_text_matches_the_installer_byte_order)
{
    u8 g[16];
    static const u8 want[16] = {0x33, 0x22, 0x11, 0x00, 0x55, 0x44, 0x77, 0x66, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

    /* tools/slot/mkslot.py guid_arg is uuid.UUID(s).bytes_le; the firmware parses /chosen apfs-preboot-uuid with ll_gpt_parse_guid */
    CHECK(ll_gpt_parse_guid("00112233-4455-6677-8899-aabbccddeeff", g));
    CHECK_MEM(g, want, 16);
}

/* ---- the shadow line ---- */

static struct med_window W(u64 f, u64 l)
{
    struct med_window w = {.first = f, .last = l, .enabled = true};
    return w;
}

static void eval(struct obslot_shadow *sh, int old_rc, const char *old_why, const struct med_window *ow, const struct med_window *ow2, bool has2)
{
    enum obslot_src src;
    const struct obslot_view *v = obslot_boot_shadow_view(&src);

    obslot_shadow_eval(sh, old_rc, old_why, ow, ow2, has2, v, src, &c.v, &c.g, c.vgid);
}

TEST(fwd_shadow_agrees_on_the_owner_layout)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last);
    char line[200], want[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, &b, true);
    CHECK_STR(sh.verdict, "agree");
    obslot_shadow_format(line, sizeof line, &sh, "ans-native");
    snprintf(want, sizeof want, "shadow: window old=%lu-%lu+%lu-%lu new=%lu-%lu+%lu-%lu verdict=agree src=measured path=ans-native\n", a.first, a.last, b.first, b.last,
             a.first, a.last, b.first, b.last);
    CHECK_STR(line, want);
}

TEST(fwd_shadow_mediator_has_no_second_window_so_it_is_not_judged)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last);

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK_STR(sh.verdict, "agree"); /* the slot names an OBLLLOG window the old mediator path never had */
    CHECK(sh.newr.has2 && !sh.oldr.has2);
}

TEST(fwd_shadow_disagrees_when_the_windows_differ)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first + 1, c.s.area_last), b = W(c.s.log_first, c.s.log_last), b2 = W(c.s.log_first, c.s.log_last - 1);

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, &b, true);
    CHECK_STR(sh.verdict, "disagree");
    a.first = c.s.area_first;
    eval(&sh, 0, "", &a, &b2, true); /* the second window differs */
    CHECK_STR(sh.verdict, "disagree");
    eval(&sh, 0, "", &a, NULL, true); /* the old path has a second window concept and none here */
    CHECK_STR(sh.verdict, "disagree");
}

TEST(fwd_shadow_slot_empty_is_a_verdict_of_its_own)
{
    struct obslot_shadow sh;
    struct med_window a = W(1, 2);
    char line[200];

    fresh();
    memset(own, 0, sizeof own);
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK_STR(sh.verdict, "slot-empty");
    CHECK_EQ(sh.src, OBSLOT_SRC_NONE);
    obslot_shadow_format(line, sizeof line, &sh, "nvme-med");
    CHECK_STR(line, "shadow: window old=1-2 new=refused:slot-empty verdict=slot-empty src=none path=nvme-med\n");
}

TEST(fwd_shadow_readonly_slot)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last);

    fresh();
    c.s.mode = OBSLOT_MODE_READONLY;
    memset(c.s.log_guid, 0, 16);
    c.s.log_first = c.s.log_last = 0;
    pack(&c.s, own);
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK_STR(sh.verdict, "slot-readonly");
}

TEST(fwd_shadow_refusals_of_either_side)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last);
    char line[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, -1, "no-gpt", NULL, NULL, false);
    CHECK_STR(sh.verdict, "old-refused");
    obslot_shadow_format(line, sizeof line, &sh, "nvme-med");
    CHECK(has(line, "old=refused:no-gpt new=") && has(line, "verdict=old-refused"));
    /* the live GPT changed under the slot: the new side refuses, the old accepts */
    st64(E(&c, 3) + 40, NSZE - 6 - 0x2000); /* macOS shrinks the Recovery entry */
    reread(&c, true);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK_STR(sh.verdict, "new-refused");
    CHECK_STR(sh.newr.why, "apple-entries");
    eval(&sh, -1, "apple-digest", NULL, NULL, false);
    CHECK_STR(sh.verdict, "both-refused");
}

TEST(fwd_shadow_no_view_refuses_cleanly)
{
    struct obslot_shadow sh;
    struct med_window a = W(1, 2);

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    obslot_shadow_eval(&sh, 0, "", &a, NULL, false, obslot_boot_get(), OBSLOT_SRC_MEASURED, NULL, &c.g, c.vgid);
    CHECK(sh.newr.rc != 0);
    CHECK_STR(sh.newr.why, "gpt-geometry");
}

/* ---- dual and the latch ---- */

TEST(dual_agree_opens)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    char why[64], line[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, &b, true);
    CHECK(obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK(w.enabled && w.first == a.first && w.last == a.last && w2.enabled && w2.first == b.first);
    obslot_boot_latch(&w, &w2);
    CHECK(nvme_wlatch_is_set());
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.first, 8));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.last + 1, 1) || (a.last + 1 >= b.first));
    obslot_dual_format(line, sizeof line, &sh, true);
    CHECK(has(line, "nvme: dual old=ok new=ok window="));
}

TEST(dual_differ_refuses)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first + 1, c.s.area_last), w, w2;
    char why[64], line[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK(has(why, "DIFFER old=") && !w.enabled);
    obslot_boot_latch(&w, &w2);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, c.s.area_first + 5, 1));
    obslot_dual_format(line, sizeof line, &sh, false);
    CHECK_STR(line, "nvme: dual old=ok new=ok window=refused\n");
}

TEST(dual_old_refused_refuses)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), w, w2;
    char why[64], line[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, -1, "no-gpt", NULL, NULL, false);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK_STR(why, "refused old=no-gpt|new=ok");
    CHECK(!w.enabled && !w2.enabled);
    obslot_boot_latch(&w, &w2);
    CHECK(nvme_wlatch_is_set() && !nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.first, 1));
    obslot_dual_format(line, sizeof line, &sh, false);
    CHECK_STR(line, "nvme: dual old=no-gpt new=ok window=refused\n");
}

TEST(dual_new_refused_refuses)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), w, w2;
    char why[64], line[200];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    st64(E(&c, 3) + 40, NSZE - 6 - 0x2000);
    reread(&c, true);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK_STR(why, "refused old=ok|new=apple-entries");
    CHECK(!w.enabled && !w2.enabled);
    obslot_boot_latch(&w, &w2);
    CHECK(nvme_wlatch_is_set() && !nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.first, 1));
    obslot_dual_format(line, sizeof line, &sh, false);
    CHECK_STR(line, "nvme: dual old=ok new=apple-entries window=refused\n");
}

TEST(fwd_dual_empty_slot_never_opens)
{
    struct obslot_shadow sh;
    struct med_window a = W(1, 2), w, w2;
    char why[64];

    fresh();
    memset(own, 0, sizeof own);
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, NULL, false);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK_STR(why, "refused old=ok|new=slot-empty");
}

/* the controller's NN (3 on the Apple ANS) is not an input of the decision: only the bound namespace's identity is */
TEST(fwd_controller_nn_is_not_a_condition)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    char why[64];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    c.g.nn = 3;
    eval(&sh, 0, "", &a, &b, true);
    CHECK_STR(sh.newr.why, "");
    CHECK(obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    fresh();
    init(false, own, NULL, NULL, c.vgid);
    c.g.nsid = 2; /* the namespace the identity was read from is not the bound one */
    eval(&sh, 0, "", &a, &b, true);
    CHECK_STR(sh.newr.why, "ns-id");
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
}

/* ---- the accepted Apple-entry digest (ob-apple-accept) in the boot-time decision ---- */

/* macOS shrank Recovery (slot 3 of the fixture): the live Apple set is no longer the slot's; returns the accept value of exactly this live set */
static void apple_changed(u8 val[APPLE_ACCEPT_LEN])
{
    struct med_window w, w2;
    const char *why;
    u8 sha[32];

    st64(E(&c, 3) + 40, 0xE8F5C23 - 0x1000);
    reread(&c, true);
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &w, &w2, NULL, &why, sha), 0);
    apple_accept_value(c.s.install_id, sha, val);
}

TEST(accept_stored_digest_opens_the_slot_window_on_the_next_boot)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    u8 val[APPLE_ACCEPT_LEN];
    char why[64];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    apple_changed(val);
    eval(&sh, 0, "", &a, &b, true);
    CHECK_STR(sh.newr.why, "apple-entries"); /* without the stored digest: refused, as before */
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, NULL, 0));
    CHECK(sh.newr.rc != 0 && !sh.accepted);
    CHECK(obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
    CHECK(sh.accepted && sh.newr.rc == 0);
    CHECK(sh.newr.first == a.first && sh.newr.last == a.last && sh.newr.has2 && sh.newr.first2 == b.first);
    CHECK_STR(sh.verdict, "agree");
    CHECK(obslot_dual_decide(&sh, &w, &w2, why, sizeof why)); /* the old check agrees on the window: it opens */
    obslot_boot_latch(&w, &w2);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.first, 8));
}

TEST(accept_wrong_digest_or_install_id_or_set_refuses)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    u8 val[APPLE_ACCEPT_LEN], bad[APPLE_ACCEPT_LEN];
    char why[64];

    fresh();
    init(false, own, NULL, NULL, c.vgid);
    apple_changed(val);
    eval(&sh, 0, "", &a, &b, true);
    memcpy(bad, val, sizeof bad);
    bad[APPLE_ACCEPT_LEN - 1] ^= 1; /* a digest of another set */
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, bad, sizeof bad));
    memcpy(bad, val, sizeof bad);
    bad[6] ^= 1; /* another install id */
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, bad, sizeof bad));
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val - 1)); /* truncated */
    CHECK(sh.newr.rc != 0 && !sh.accepted);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    /* the digest of this set no longer matches once macOS changes the set again */
    st64(E(&c, 0) + 40, 0x500000);
    reread(&c, true);
    eval(&sh, 0, "", &a, &b, true);
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
}

TEST(accept_never_overrides_geometry_or_the_old_check)
{
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    u8 val[APPLE_ACCEPT_LEN];
    char why[64];

    /* the old check refuses: the accepted digest does not excuse it */
    fresh();
    init(false, own, NULL, NULL, c.vgid);
    apple_changed(val);
    eval(&sh, -1, "apple-entries", NULL, NULL, true);
    CHECK(obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
    CHECK_STR(sh.verdict, "old-refused");
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK(has(why, "refused old=apple-entries"));

    /* a foreign entry inside the area: another rule fails on the live set, nothing is accepted */
    fresh();
    init(false, own, NULL, NULL, c.vgid);
    apple_changed(val);
    put(&c, 5, GFX_LINUX, "88888888-0000-0000-0000-000000000001", 0xA020100, 0xA02A0FF);
    reread(&c, true);
    eval(&sh, 0, "", &a, &b, true);
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
    /* another disk size */
    fresh();
    init(false, own, NULL, NULL, c.vgid);
    apple_changed(val);
    c.g.nsze += 1;
    eval(&sh, 0, "", &a, &b, true);
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
    /* an empty slot has nothing to accept */
    fresh();
    memset(own, 0, sizeof own);
    init(false, own, NULL, NULL, c.vgid);
    eval(&sh, 0, "", &a, &b, true);
    CHECK(!obslot_shadow_accept(&sh, obslot_boot_get(), &c.v, &c.g, c.vgid, val, sizeof val));
}

#if OB_GATE_IGNORE_PARENT_SLOT
/* ---- the gate build: a forwarded parent slot is discarded, the slot is empty, the latch cannot open ---- */
TEST(gate_forwarded_parent_slot_is_ignored_and_dual_refuses_slot_empty)
{
    u8 child_own[OBSLOT_REGION_SIZE] = {0};
    u8 saved_rec[OBSLOT_FWD_REC_SIZE];
    struct obslot_shadow sh;
    struct med_window a = W(c.s.area_first, c.s.area_last), b = W(c.s.log_first, c.s.log_last), w, w2;
    char why[96];

    CHECK(parent_forwards() == OBSLOT_REGION_SIZE); /* a real forward is present */
    memcpy(saved_rec, rec, sizeof rec);
    obslot_boot_reset_for_test();
    init(true, child_own, fwdbuf, saved_rec, c.vgid);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_NONE);
    CHECK(obslot_boot_get() == NULL);
    eval(&sh, 0, "", &a, &b, true);
    CHECK(!obslot_dual_decide(&sh, &w, &w2, why, sizeof why));
    CHECK(has(why, "refused old=ok|new=slot-empty"));
    CHECK(!w.enabled);
    obslot_boot_latch(&w, &w2);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, a.first, 8)); /* nothing writable */
}
#endif
