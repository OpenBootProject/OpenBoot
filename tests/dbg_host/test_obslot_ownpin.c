// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The N1 pin of a sideloaded development image (OB_SIDELOAD_OWN_PIN, owner decision 2026-12-06; obslot_boot.h). Built twice:
 *   obslot_ownpin      -DOB_SIDELOAD_OWN_PIN=1: only the pin fields of the image's own slot are taken, and only when the parent's slot pins nothing, the own slot parses and
 *                      names the same install and group; every other case is today's behaviour (the authoritative slot, nothing else).
 *   obslot_ownpin_off  the default build: a perfect own slot changes nothing; obslot_boot_n1_view() is obslot_boot_get().
 * The pure selection (obslot_ownpin_select) is built for the host in both. The slot bytes are packed here from obslot.h's offset table, independently of obslot.c. */
#include "derive_fx.h"
#include "lifeline_gpt.h"
#include "nvme_wlatch.h"
#include "apple_accept.h"
#include "obslot_boot.h"
#include "fwpin.h"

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

/* the region bytes of a slot view, sealed; version 2 with the view's pin when s->version == 2 */
static void pack(const struct obslot_view *s, u8 out[OBSLOT_REGION_SIZE])
{
    u32 size = OBSLOT_FIXED_SIZE + 32;

    memset(out, 0, OBSLOT_REGION_SIZE);
    memcpy(out, OBSLOT_MAGIC, 8);
    p32(out + OBSLOT_OFF_VERSION, s->version == 2 ? 2 : 1);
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
    if (s->version == 2) {
        p32(out + OBSLOT_OFF_N1SIZE, s->n1_size);
        memcpy(out + OBSLOT_OFF_N1SHA, s->n1_sha256, 32);
        memcpy(out + OBSLOT_OFF_ESPGUID, s->esp_guid, 16);
    }
    sha256(out, size - 32, out + size - 32);
}

/* the N1 blob of the tests and its pin */
static u8 blob[4096];

static void pin(struct obslot_view *s, const u8 *esp)
{
    s->version = 2;
    s->n1_size = sizeof blob;
    sha256(blob, sizeof blob, s->n1_sha256);
    memcpy(s->esp_guid, esp, 16);
}

static _Alignas(8) u8 parent_slot[OBSLOT_REGION_SIZE]; /* the installed object's (H5-like) slot: v1, no pin */
static _Alignas(8) u8 own[OBSLOT_REGION_SIZE];         /* the sideloaded image's own package slot */
static _Alignas(8) u8 fwdbuf[OBSLOT_REGION_SIZE];
static _Alignas(8) u8 fwdcopy[OBSLOT_REGION_SIZE];
static u8 rec[OBSLOT_FWD_REC_SIZE];
static struct cx c;
static struct obslot_view own_s; /* the own slot's fields before packing */
static const u8 ESP_A[16] = {0xa7, 0xfb, 0xe8, 0x22, 0x58, 0xd2, 0x1b, 0x42, 0x9f, 0x4b, 0xf8, 0x87, 0xfd, 0x55, 0x47, 0x3b};

static void init(bool sideloaded, const u8 *o, const u8 *fwd, const u8 *r)
{
    struct obslot_boot_in in = {.own = o, .own_avail = o ? OBSLOT_REGION_SIZE : 0, .sideloaded = sideloaded, .fwd = fwd, .fwd_avail = fwd ? OBSLOT_REGION_SIZE : 0,
                                .fwd_rec = r, .chosen_vgid = c.vgid};
    obslot_boot_init(&in);
}

/* the parent (slot `parent_slot`, measured) forwards; then the own slot of the child is packed from own_s */
static void setup(bool parent_pinned)
{
    for (u32 i = 0; i < sizeof blob; i++)
        blob[i] = (u8)(i * 7 + 3);
    obslot_boot_reset_for_test();
    nvme_wlatch_reset_for_test();
    memset(fwdbuf, 0, sizeof fwdbuf);
    memset(rec, 0, sizeof rec);
    base(&c);
    memset(c.s.install_id, 0xb1, 16);
    if (parent_pinned) {
        struct obslot_view p = c.s;

        pin(&p, ESP_A);
        p.n1_sha256[0] ^= 0xff; /* the parent's pin is another file than the own slot's */
        pack(&p, parent_slot);
    } else {
        pack(&c.s, parent_slot); /* v1: no pin, as H5's */
    }
    init(false, parent_slot, NULL, NULL);
    CHECK_EQ(obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec), OBSLOT_REGION_SIZE);
    memcpy(fwdcopy, fwdbuf, sizeof fwdcopy);
    obslot_boot_reset_for_test();
    own_s = c.s;
    pin(&own_s, ESP_A);
    pack(&own_s, own);
}

static void child(void)
{
    init(true, own, fwdbuf, rec);
}

static bool has(const char *t, const char *n)
{
    return strstr(t, n) != NULL;
}

/* ---- the pure selection (both builds) ---- */

static struct obslot_view vparent, vown, vout, sentinel;

static void views(void)
{
    base(&c);
    memset(c.s.install_id, 0xb1, 16);
    for (u32 i = 0; i < sizeof blob; i++)
        blob[i] = (u8)(i * 7 + 3);
    vparent = c.s; /* v1 */
    vown = c.s;
    pin(&vown, ESP_A);
    vown.area_first += 1000; /* the own slot's other fields differ: none of them may be taken */
    vown.mode = OBSLOT_MODE_READONLY;
    memset(vown.disk_guid, 0x77, 16);
    memset(&sentinel, 0xa5, sizeof sentinel);
    vout = sentinel;
}

TEST(ownpin_select_takes_only_the_three_pin_fields)
{
    struct obslot_view want;

    views();
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_USED);
    want = vparent;
    want.version = 2;
    want.n1_size = vown.n1_size;
    memcpy(want.n1_sha256, vown.n1_sha256, 32);
    memcpy(want.esp_guid, vown.esp_guid, 16);
    CHECK_MEM(&vout, &want, sizeof want); /* window, mode, ids, apple set, tp, sealed_by, trailer: the parent's */
    CHECK_EQ(vout.area_first, vparent.area_first);
    CHECK_EQ(vout.mode, vparent.mode);
    CHECK_MEM(vout.install_id, vparent.install_id, 16);
}

TEST(ownpin_select_refuses_everything_else_and_leaves_out_alone)
{
    struct obslot_view p2, o;

    views();
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_MEASURED, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_NOT_SIDELOADED);
    CHECK_EQ(obslot_ownpin_select(NULL, OBSLOT_SRC_NONE, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_NO_PARENT);
    CHECK_EQ(obslot_ownpin_select(NULL, OBSLOT_SRC_PARENT, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_NO_PARENT);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_SIDELOAD_SHADOW, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_NO_PARENT);
    p2 = vparent;
    pin(&p2, ESP_A);
    CHECK_EQ(obslot_ownpin_select(&p2, OBSLOT_SRC_PARENT, OBSLOT_OK, &vown, &vout), OBSLOT_OWNPIN_PARENT_PINNED);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_EMPTY, &vown, &vout), OBSLOT_OWNPIN_OWN_EMPTY);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, NULL, &vout), OBSLOT_OWNPIN_OWN_EMPTY);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_BAD_HASH, &vown, &vout), OBSLOT_OWNPIN_OWN_BAD);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_BAD_FIELD, &vown, &vout), OBSLOT_OWNPIN_OWN_BAD);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_BAD_MAGIC, &vown, &vout), OBSLOT_OWNPIN_OWN_BAD);
    o = vown;
    o.version = 1;
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OWN_NO_PIN);
    o = vown;
    o.n1_size = 0;
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OWN_NO_PIN);
    o = vown;
    memset(o.esp_guid, 0, 16);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OWN_NO_PIN);
    o = vown;
    memset(o.n1_sha256, 0, 32);
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OWN_NO_PIN);
    o = vown;
    o.install_id[15] ^= 1;
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OTHER_INSTALL);
    o = vown;
    o.vgid[0] ^= 1;
    CHECK_EQ(obslot_ownpin_select(&vparent, OBSLOT_SRC_PARENT, OBSLOT_OK, &o, &vout), OBSLOT_OWNPIN_OTHER_VGID);
    CHECK_MEM(&vout, &sentinel, sizeof vout); /* no refusal wrote *out */
}

TEST(ownpin_names)
{
    CHECK_STR(obslot_ownpin_name(OBSLOT_OWNPIN_USED), "used");
    CHECK_STR(obslot_ownpin_name(OBSLOT_OWNPIN_PARENT_PINNED), "parent-pinned");
    CHECK_STR(obslot_ownpin_name(OBSLOT_OWNPIN_OTHER_VGID), "own-other-vgid");
    CHECK_STR(obslot_ownpin_name((enum obslot_ownpin)99), "?");
    CHECK_EQ(OBSLOT_OWNPIN_NOT_SIDELOADED, 0); /* a zeroed state never reads as used */
}

#if OB_SIDELOAD_OWN_PIN
/* ---- the boot state with the switch ---- */

TEST(ownpin_on_sideloaded_under_a_v1_parent_takes_the_own_pin_only)
{
    const struct obslot_view *a, *n;
    char t[256];
    const char *why;
    u8 fwd2[OBSLOT_REGION_SIZE];
    u8 rec2[OBSLOT_FWD_REC_SIZE];

    setup(false);
    child();
    a = obslot_boot_get();
    n = obslot_boot_n1_view();
    CHECK(a && n && a != n);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_PARENT);
    CHECK_EQ(a->version, 1); /* the authoritative slot is the parent's, untouched */
    CHECK_EQ(a->n1_size, 0);
    CHECK(obslot_boot_n1_own());
    CHECK_EQ(n->n1_size, sizeof blob);
    CHECK_MEM(n->n1_sha256, own_s.n1_sha256, 32);
    CHECK_MEM(n->esp_guid, ESP_A, 16);
    CHECK_MEM(n->install_id, a->install_id, 16);
    CHECK_EQ(n->area_first, a->area_first);
    CHECK_EQ(n->area_last, a->area_last);
    CHECK_EQ(n->log_first, a->log_first);
    CHECK_EQ(n->mode, a->mode);
    CHECK_MEM(n->sha256, a->sha256, 32); /* the parent's trailer: the merged copy is a view, never bytes */
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK(has(t, "obslot: n1 pin src=own-slot size=4096 sha="));
    CHECK(has(t, "esp=a7fbe822 (OB_SIDELOAD_OWN_PIN)\n"));
    /* EL2 still checks the bytes against the pin */
    CHECK_EQ(fwpin_check(n, blob, sizeof blob, &why), FWPIN_OK);
    blob[100] ^= 1;
    CHECK_EQ(fwpin_check(n, blob, sizeof blob, &why), FWPIN_SHA256);
    CHECK_STR(why, "sha256");
    blob[100] ^= 1;
    CHECK_EQ(fwpin_check(n, blob, sizeof blob - 1, &why), FWPIN_SIZE);
    CHECK_EQ(fwpin_check(a, blob, sizeof blob, &why), FWPIN_NO_PIN); /* the parent's slot alone still pins nothing */
    /* a window on another ESP than the own pin's contradicts it */
    {
        u8 other[16];

        memset(other, 0x33, 16);
        CHECK_EQ(fwpin_esp(n, other, &why), FWPIN_ESP);
        CHECK_EQ(fwpin_esp(n, ESP_A, &why), FWPIN_OK);
    }
    /* what the child forwards is the parent's slot, byte for byte: the merged pin never travels */
    CHECK_EQ(obslot_boot_forward(fwd2, sizeof fwd2, rec2), OBSLOT_REGION_SIZE);
    CHECK_MEM(fwd2, fwdcopy, OBSLOT_REGION_SIZE);
}

TEST(ownpin_on_a_tampered_own_slot_is_todays_behaviour)
{
    char t[256];

    setup(false);
    own[OBSLOT_OFF_N1SIZE] ^= 1; /* the pin itself, after sealing: the trailer no longer matches */
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    CHECK(!obslot_boot_n1_own());
    CHECK_EQ(obslot_boot_n1_view()->n1_size, 0);
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: own-bad slot-hash\n");
}

TEST(ownpin_on_a_tampered_trailer_is_todays_behaviour)
{
    setup(false);
    own[OBSLOT_FIXED_SIZE] ^= 0x80; /* the trailer byte */
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
}

TEST(ownpin_on_an_own_slot_of_another_install_or_group_is_todays_behaviour)
{
    char t[256];

    setup(false);
    own_s.install_id[3] ^= 0x10;
    pack(&own_s, own);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: own-other-install\n");
    setup(false);
    own_s.vgid[9] ^= 0x01;
    pack(&own_s, own);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
}

TEST(ownpin_on_an_own_v1_slot_is_todays_behaviour)
{
    char t[256];

    setup(false);
    own_s.version = 1;
    pack(&own_s, own);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: own-no-pin\n");
}

TEST(ownpin_on_an_empty_own_slot_is_todays_behaviour)
{
    char t[256];

    setup(false);
    memset(own, 0, sizeof own);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: own-empty\n");
    setup(false);
    init(true, NULL, fwdbuf, rec); /* no package at all */
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    CHECK(!obslot_boot_n1_own());
}

TEST(ownpin_with_a_pinned_parent_keeps_the_parents_pin)
{
    char t[256];

    setup(true);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    CHECK(!obslot_boot_n1_own());
    CHECK(memcmp(obslot_boot_n1_view()->n1_sha256, own_s.n1_sha256, 32) != 0);
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: parent-pinned\n");
}

TEST(ownpin_without_a_parent_slot_gives_no_pin)
{
    char t[256];

    setup(false);
    init(true, own, NULL, NULL); /* the parent withheld its slot (noslot) or had none */
    CHECK(obslot_boot_get() == NULL);
    CHECK(obslot_boot_n1_view() == NULL);
    CHECK(!obslot_boot_n1_own());
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: no-parent\n");
}

TEST(ownpin_on_a_measured_boot_is_the_measured_slot)
{
    char t[256];

    setup(false);
    init(false, own, NULL, NULL);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_MEASURED);
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    CHECK(!obslot_boot_n1_own());
    obslot_boot_ownpin_describe(t, sizeof t);
    CHECK_STR(t, "obslot: n1 pin own-slot not used: not-sideloaded\n");
}

TEST(ownpin_before_init_is_nothing)
{
    obslot_boot_reset_for_test();
    CHECK(obslot_boot_n1_view() == NULL);
    CHECK(!obslot_boot_n1_own());
}

TEST(ownpin_does_not_change_the_window)
{
    struct obslot_window s;
    struct med_window w, w2;
    char why[64];
    enum obslot_src src;
    const struct obslot_view *v;

    setup(false);
    own_s.area_first += 1000; /* the own slot names another area: the window stays the parent's */
    pack(&own_s, own);
    child();
    CHECK(obslot_boot_n1_own());
    v = obslot_boot_shadow_view(&src);
    CHECK(v == obslot_boot_get());
    CHECK_EQ(src, OBSLOT_SRC_PARENT);
    obslot_window_eval(&s, v, src, &c.v, &c.g, c.vgid);
    CHECK(obslot_window_decide(&s, &w, &w2, why, sizeof why));
    CHECK_EQ(w.first, c.s.area_first);
}
#else
/* ---- the default build ---- */

TEST(ownpin_off_a_perfect_own_slot_changes_nothing)
{
    const char *why;

    setup(false);
    child();
    CHECK(obslot_boot_n1_view() == obslot_boot_get());
    CHECK_EQ(obslot_boot_n1_view()->n1_size, 0);
    CHECK_EQ(fwpin_check(obslot_boot_n1_view(), blob, sizeof blob, &why), FWPIN_NO_PIN);
}
#endif
