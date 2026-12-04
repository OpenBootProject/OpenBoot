// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* mtfw_src.c: where the trackpad firmware comes from (installer plan 2.3): a validated blob of the authoritative slot, else the embedded one. Synthetic blobs only: no firmware
 * bytes live in the repository. The selection runs on the slot views obslot_boot hands out (measured, and the parent's through the forward). */
#include "derive_fx.h"
#include "mtfw_src.h"
#include "obslot_boot.h"
#include "dbg/dbg_util.h"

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
static void pack(const struct obslot_view *s, const u8 *tp, u32 tp_len, u8 out[OBSLOT_REGION_SIZE])
{
    u32 size = OBSLOT_FIXED_SIZE + tp_len + 32;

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
    if (tp_len) {
        memcpy(out + OBSLOT_FIXED_SIZE, tp, tp_len);
        p32(out + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
        p32(out + OBSLOT_OFF_TPSIZE, tp_len);
        sha256(tp, tp_len, out + OBSLOT_OFF_TPSHA);
    }
    strcpy((char *)out + OBSLOT_OFF_SEALED, "test");
    sha256(out, size - 32, out + size - 32);
}


#define TPLEN 81388u
static _Alignas(8) u8 own[OBSLOT_REGION_SIZE], fwdbuf[OBSLOT_REGION_SIZE];
static u8 rec[OBSLOT_FWD_REC_SIZE];
static u8 slot_blob[TPLEN], emb[88]; /* the embedded array is padded to 8 with zeros */
static struct cx c;

static void blobs(void)
{
    for (u32 i = 0; i < TPLEN; i++)
        slot_blob[i] = (u8)(i * 7 + 3);
    memset(emb, 0, sizeof emb);
    for (u32 i = 0; i < 81 && i < sizeof emb; i++)
        emb[i] = (u8)(0xA0 + i);
}

static void boot_with(const u8 *tp, u32 tp_len, bool measured_ok)
{
    struct obslot_boot_in in = {0};

    blobs();
    obslot_boot_reset_for_test();
    base(&c);
    pack(&c.s, tp, tp_len, own);
    if (!measured_ok)
        own[100] ^= 1; /* the sealed hash no longer matches: no slot */
    in.own = own;
    in.own_avail = OBSLOT_REGION_SIZE;
    in.chosen_vgid = c.vgid;
    obslot_boot_init(&in);
}

TEST(slot_preferred)
{
    struct mtfw_sel s;

    boot_with(slot_blob, TPLEN, true);
    CHECK(obslot_boot_get() != NULL);
    mtfw_select(&s, obslot_boot_get(), emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_SLOT);
    CHECK_EQ(s.len, TPLEN);
    CHECK(s.rejected == NULL);
    CHECK_EQ(s.crc32, dbg_crc32(0, slot_blob, TPLEN));
    CHECK(!memcmp(s.ptr, slot_blob, TPLEN));
    CHECK_STR(mtfw_src_name(s.src), "slot");
}

TEST(no_slot_falls_back_embedded_unchanged)
{
    struct mtfw_sel s;

    boot_with(slot_blob, TPLEN, false); /* a corrupt slot is no slot */
    CHECK(obslot_boot_get() == NULL);
    mtfw_select(&s, obslot_boot_get(), emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK(s.ptr == emb && s.len == 81 && s.crc32 == 0x1234 && s.rejected == NULL);
    mtfw_select(&s, NULL, emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK_STR(mtfw_src_name(s.src), "embedded");
}

TEST(slot_without_a_blob_is_not_a_rejection)
{
    struct mtfw_sel s;

    boot_with(NULL, 0, true);
    CHECK(obslot_boot_get() != NULL && obslot_boot_get()->tp_size == 0);
    mtfw_select(&s, obslot_boot_get(), emb, 81, 7);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK(s.rejected == NULL);
}

TEST(no_slot_no_embedded_none)
{
    struct mtfw_sel s;

    mtfw_select(&s, NULL, emb, 0, 0); /* a MTFW_NONE build */
    CHECK_EQ(s.src, MTFW_SRC_NONE);
    CHECK_EQ(s.len, 0);
    CHECK_STR(mtfw_src_name(s.src), "none");
    boot_with(slot_blob, TPLEN, true);
    mtfw_select(&s, obslot_boot_get(), emb, 0, 0); /* a MTFW_NONE build still takes a valid slot blob */
    CHECK_EQ(s.src, MTFW_SRC_SLOT);
}

TEST(slot_sha_bad_falls_back_embedded)
{
    struct mtfw_sel s;
    struct obslot_view v;

    boot_with(slot_blob, TPLEN, true);
    v = *obslot_boot_get();
    v.tp_sha256[5] ^= 1; /* the digest the slot names */
    mtfw_select(&s, &v, emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK_STR(s.rejected, "sha256");
    CHECK(s.ptr == emb && s.len == 81);
    v = *obslot_boot_get();
    ((u8 *)v.tp)[4000] ^= 1; /* a changed byte of the blob inside the parsed buffer (the view points into it) */
    mtfw_select(&s, &v, emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK_STR(s.rejected, "sha256");
}

TEST(slot_wrong_length_or_pointer_falls_back_embedded)
{
    struct mtfw_sel s;
    struct obslot_view v;

    boot_with(slot_blob, TPLEN, true);
    v = *obslot_boot_get();
    v.tp_size = TPLEN - 1; /* the digest covers another length */
    mtfw_select(&s, &v, emb, 81, 1);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    CHECK_STR(s.rejected, "sha256");
    v = *obslot_boot_get();
    v.tp_size = OBSLOT_TP_MAX + 1;
    mtfw_select(&s, &v, emb, 81, 1);
    CHECK_STR(s.rejected, "size");
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    v = *obslot_boot_get();
    v.tp = NULL;
    mtfw_select(&s, &v, emb, 81, 1);
    CHECK_STR(s.rejected, "no-pointer");
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
    v.tp_size = OBSLOT_TP_MAX + 1;
    mtfw_select(&s, &v, NULL, 0, 0);
    CHECK_EQ(s.src, MTFW_SRC_NONE); /* a rejected slot blob is never used, even when nothing else exists */
    CHECK(s.rejected != NULL);
}

TEST(a_sideloaded_child_uses_the_parents_blob)
{
    struct obslot_boot_in in = {0};
    struct mtfw_sel s;
    u8 child_own[OBSLOT_REGION_SIZE] = {0};
    u32 n;

    boot_with(slot_blob, TPLEN, true);
    n = obslot_boot_forward(fwdbuf, sizeof fwdbuf, rec);
    CHECK(n > 0);
    obslot_boot_reset_for_test();
    in.own = child_own;
    in.own_avail = OBSLOT_REGION_SIZE;
    in.sideloaded = true;
    in.fwd = fwdbuf;
    in.fwd_avail = OBSLOT_REGION_SIZE;
    in.fwd_rec = rec;
    in.chosen_vgid = c.vgid;
    obslot_boot_init(&in);
    CHECK_EQ(obslot_boot_src(), OBSLOT_SRC_PARENT);
    mtfw_select(&s, obslot_boot_get(), emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_SLOT);
    CHECK(!memcmp(s.ptr, slot_blob, TPLEN));
    /* a shadow slot of the child's own package is not authoritative: obslot_boot_get() never returns it, so the embedded blob stays */
    obslot_boot_reset_for_test();
    pack(&c.s, slot_blob, TPLEN, own);
    in.own = own;
    in.fwd = NULL;
    in.fwd_rec = NULL;
    obslot_boot_init(&in);
    CHECK(obslot_boot_get() == NULL);
    mtfw_select(&s, obslot_boot_get(), emb, 81, 0x1234);
    CHECK_EQ(s.src, MTFW_SRC_EMBEDDED);
}

/* the upload copies mtfw_word words: byte for byte the padded array for the embedded blob, the blob followed by zeros for a slot blob (unaligned too) */
TEST(upload_words_are_the_bytes_padded_with_zeros)
{
    struct mtfw_sel s;
    static u8 buf[TPLEN + 16];
    u8 out[TPLEN + 16];

    blobs();
    mtfw_select(&s, NULL, emb, 81, 0);
    for (u32 i = 0; i < (81 + 7) / 8; i++)
        CHECK(mtfw_word(&s, i) == ((const u64 *)emb)[i]); /* identical to what the old loop copied */
    memcpy(buf + 1, slot_blob, TPLEN); /* unaligned */
    s.ptr = buf + 1;
    s.len = TPLEN;
    s.src = MTFW_SRC_SLOT;
    memset(out, 0xEE, sizeof out);
    for (u32 i = 0; i < (TPLEN + 7) / 8; i++) {
        u64 w = mtfw_word(&s, i);

        memcpy(out + 8 * i, &w, 8);
    }
    CHECK(!memcmp(out, slot_blob, TPLEN));
    CHECK_EQ(TPLEN % 8, 4);
    CHECK(!memcmp(out + TPLEN, "\0\0\0\0", 4)); /* zero padding past the end */
    CHECK_EQ(mtfw_word(&s, (TPLEN + 7) / 8), 0); /* nothing past the end */
}

/* the release profile (installer plan 5.1) offers the selection no embedded blob at all */
TEST(release_slot_only)
{
    struct mtfw_sel s;

    boot_with(slot_blob, TPLEN, true);
    mtfw_select(&s, obslot_boot_get(), NULL, 0, 0);
    CHECK_EQ(s.src, MTFW_SRC_SLOT);
    CHECK(!memcmp(s.ptr, slot_blob, TPLEN));
}

TEST(release_without_slot_blob_none)
{
    struct mtfw_sel s;

    boot_with(NULL, 0, true); /* a slot with no trackpad blob */
    mtfw_select(&s, obslot_boot_get(), NULL, 0, 0);
    CHECK_EQ(s.src, MTFW_SRC_NONE);
    CHECK(s.ptr == NULL && s.len == 0 && s.rejected == NULL);
    boot_with(slot_blob, TPLEN, false); /* no valid slot at all */
    mtfw_select(&s, obslot_boot_get(), NULL, 0, 0);
    CHECK_EQ(s.src, MTFW_SRC_NONE);
}
