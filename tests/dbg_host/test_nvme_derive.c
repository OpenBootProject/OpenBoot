// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* derive_window (openboot/src/nvme_derive.c): the owner layout, fresh and empty areas, a Setup result, and the hostile cases of
 * (T2) with the exact refusal each must give. */
#include "nvme_window_cfg.h"

#include "derive_fx.h"

TEST(derive_synthetic_owner_layout_with_log)
{
    static struct cx c;
    base(&c);
    accepts(&c);
    CHECK(c.w2.enabled);
    CHECK_EQ(c.w2.first, LOG_FIRST);
    CHECK_EQ(c.w2.last, LOG_LAST);
    CHECK_EQ(c.esp[15], 0xb4);
    CHECK_EQ(c.s.apple_count, 3); /* ISC, APFS, Recovery */
}

TEST(derive_owner_fixture_equals_med_window_check)
{
    static struct cx c;
    FILE *f = fopen("fixtures/j716s_gpt_raw.bin", "rb");
    memset(&c, 0, sizeof(c));
    CHECK(f && fread(&c.r, 1, sizeof(c.r), f) == sizeof(c.r));
    if (f)
        fclose(f);
    CHECK_EQ(gpt_read(zrd, &c.r, 4096, NSZE, &c.v, scratch, sizeof(scratch)), 0);
    CHECK(c.v.match);
    memset(c.vgid, 0x5a, 16);
    memset(c.g.nguid, 0x11, 16);
    memset(c.g.eui64, 0x22, 8);
    c.g.nsze = NSZE;
    c.g.lba_bytes = 4096;
    c.g.nn = c.g.nsid = 1;
    reslot(&c, NVME_WINDOW_FIRST, NVME_WINDOW_LAST, c.v.e[6].uniq); /* slot 6 is OBLLLOG */
    accepts(&c);

    struct med_window_cfg cfg = {.first = NVME_WINDOW_FIRST,
                                 .last = NVME_WINDOW_LAST,
                                 .disk_guid = NVME_WINDOW_DISK_GUID,
                                 .esp = NVME_WINDOW_ESP_GUID,
                                 .win = NVME_WINDOW_WIN_GUID,
                                 .msr = NVME_WINDOW_MSR_GUID,
                                 .winre = NVME_WINDOW_WINRE_GUID,
                                 .apple_digest = NVME_WINDOW_APPLE_DIGEST,
                                 .apple_count = NVME_WINDOW_APPLE_COUNT,
                                 .lba_bytes = 4096};
    struct med_window w;
    const char *why;
    CHECK_EQ(med_window_check(&c.v, &cfg, &w, &why), 0);
    CHECK_EQ(w.first, c.w.first);
    CHECK_EQ(w.last, c.w.last);
    CHECK(c.w2.enabled);
    CHECK_EQ(c.w2.first, c.v.e[6].first);
    CHECK_EQ(c.w2.last, c.v.e[6].last);
    {
        static const u8 want[16] = NVME_WINDOW_ESP_GUID;
        CHECK_MEM(c.esp, want, 16);
    }
}

TEST(derive_fresh_area_with_only_an_esp)
{
    static struct cx c;
    base(&c);
    memset(E(&c, 5), 0, 3 * 128);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    accepts(&c);
    CHECK_EQ(c.esp[15], 0xb4);
}

TEST(derive_empty_area_has_no_esp)
{
    static struct cx c;
    base(&c);
    memset(E(&c, 4), 0, 4 * 128);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    accepts(&c);
    for (int i = 0; i < 16; i++)
        CHECK_EQ(c.esp[i], 0);
}

TEST(derive_setup_result_with_new_guids)
{
    static struct cx c;
    base(&c);
    put(&c, 4, GFX_ESP, "11111111-0000-0000-0000-000000000001", 0xA000100, 0xA0200FF);
    put(&c, 5, GFX_MSR, "11111111-0000-0000-0000-000000000002", 0xA020100, 0xA0210FF);
    put(&c, 6, GFX_BASIC, "11111111-0000-0000-0000-000000000003", 0xA021100, 0xE7398FF);
    put(&c, 7, GFX_WINRE, "11111111-0000-0000-0000-000000000004", 0xE739900, 0xE7798FF);
    reread(&c, true);
    accepts(&c); /* the slot does not name them */
    CHECK_EQ(c.esp[0], 0x11);
    CHECK_EQ(c.esp[15], 0x01);
}

TEST(derive_empty_and_readonly_slot_give_no_window)
{
    static struct cx c;
    base(&c);
    CHECK_EQ(derive_window(NULL, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why), -1);
    CHECK_STR(c.why, "slot-empty");
    c.s.mode = OBSLOT_MODE_READONLY;
    refuses(&c, "slot-readonly");
}

TEST(derive_binding_refusals)
{
    static struct cx c;
    base(&c);
    c.vgid[0] ^= 1;
    refuses(&c, "slot-vgid");
    base(&c);
    c.s.nsze++;
    refuses(&c, "slot-geometry");
    base(&c);
    c.g.nguid[3] ^= 1;
    refuses(&c, "slot-geometry");
    base(&c);
    c.g.eui64[7] ^= 1;
    refuses(&c, "slot-geometry");
    base(&c);
    c.g.nn = 3; /* the Apple ANS reports NN 3: not a condition, the window is bound to NSID 1 */
    accepts(&c);
    c.g.nn = 0;
    accepts(&c);
    base(&c);
    c.g.nsid = 2; /* the identity read is of another namespace than the bound one */
    refuses(&c, "ns-id");
    base(&c);
    c.g.nsid = 0; /* no bound namespace identified */
    refuses(&c, "ns-id");
    base(&c);
    c.s.disk_guid[9] ^= 1;
    refuses(&c, "disk-guid");
    base(&c);
    c.s.lba_bytes = c.g.lba_bytes = 512;
    refuses(&c, "lba-size");
}

TEST(derive_canonical_geometry_refusals)
{
    static struct cx c;
    u8 *h1;

    base(&c); /* alt_lba of the primary one short of the last LBA: the reader then takes the backup array block for a header */
    h1 = c.r.blk[1];
    st64(h1 + 32, NSZE - 2);
    reread(&c, false);
    refuses(&c, "gpt-geometry");

    base(&c); /* backup header, array and the primary's alt_lba all moved one LBA down */
    c.r.bak_hdr_lba = NSZE - 2;
    c.r.bak_arr_lba = NSZE - 6;
    st64(c.r.blk[1] + 32, NSZE - 2);
    st64(c.r.blk[10] + 24, NSZE - 2);
    st64(c.r.blk[10] + 72, NSZE - 6);
    reread(&c, false);
    refuses(&c, "gpt-geometry");

    base(&c); /* primary array announced at LBA 3 */
    st64(c.r.blk[1] + 72, 3);
    reread(&c, false);
    refuses(&c, "gpt-geometry");

    base(&c); /* 127 entries */
    c.r.blk[1][80] = 127;
    c.r.blk[10][80] = 127;
    reread(&c, false);
    refuses(&c, "gpt-geometry");

    base(&c); /* backup header is not a header */
    memset(c.r.blk[10], 0, 92);
    reread(&c, false);
    refuses(&c, "gpt-geometry");
}

TEST(derive_header_field_refusals)
{
    static struct cx c;

    base(&c);
    c.r.blk[1][11] = 1; /* revision 0x01010000 */
    reread(&c, false);
    refuses(&c, "gpt-rev");

    base(&c); /* header size 96 with a CRC over 96 bytes: the reader accepts it, the rule does not */
    c.r.blk[1][12] = 96;
    {
        u8 *h = c.r.blk[1];
        memset(h + 16, 0, 4);
        u32 crc = dbg_crc32(0, h, 96);
        memcpy(h + 16, &crc, 4);
    }
    CHECK_EQ(gpt_read(zrd, &c.r, 4096, NSZE, &c.v, scratch, sizeof(scratch)), 0);
    refuses(&c, "gpt-hdrsize");

    base(&c); /* a header byte changed without its CRC */
    c.r.blk[1][52] ^= 1;
    CHECK_EQ(gpt_read(zrd, &c.r, 4096, NSZE, &c.v, scratch, sizeof(scratch)), 0);
    refuses(&c, "gpt-crc");
}

TEST(derive_array_and_copy_refusals)
{
    static struct cx c;

    base(&c); /* an entry changed in the primary array only, both headers resealed */
    E(&c, 1)[40] ^= 1;
    reread(&c, false);
    refuses(&c, "gpt-mismatch");

    base(&c); /* the same without resealing: the array CRC fails */
    E(&c, 1)[40] ^= 1;
    CHECK_EQ(gpt_read(zrd, &c.r, 4096, NSZE, &c.v, scratch, sizeof(scratch)), 0);
    refuses(&c, "gpt-crc");
}

TEST(derive_array_over_16k_cannot_be_read)
{
    static struct cx c;

    base(&c); /* a header announcing 256 entries (CRC resealed): gpt_read refuses it, there is no view to derive from */
    c.r.blk[1][81] = 1;
    c.r.blk[1][80] = 0;
    gfx_recrc(&c.r);
    CHECK_EQ(gpt_read(zrd, &c.r, 4096, NSZE, &c.v, scratch, sizeof(scratch)), -1);
}

TEST(derive_area_refusals)
{
    static struct cx c;

    base(&c);
    c.s.area_first = 0;
    refuses(&c, "usable");
    base(&c);
    c.s.area_first = 3;
    refuses(&c, "usable");
    base(&c);
    c.s.area_last = NSZE + 10;
    refuses(&c, "usable");
    base(&c);
    c.s.area_last = c.v.pri.last_usable + 1;
    refuses(&c, "usable");
    base(&c);
    c.s.area_first = GFX_WIN_LAST;
    c.s.area_last = GFX_WIN_FIRST;
    refuses(&c, "usable");
}

TEST(derive_entry_range_refusals)
{
    static struct cx c;
    u64 f;

    base(&c); /* first > last */
    f = 0x30000;
    st64(E(&c, 3) + 32, f + 10);
    st64(E(&c, 3) + 40, f);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "usable");

    base(&c); /* past last_usable */
    st64(E(&c, 3) + 40, NSZE);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "usable");
}

TEST(derive_windows_only_inside_the_area)
{
    static struct cx c;

    base(&c); /* WinRE grows past the area's end */
    st64(E(&c, 7) + 40, GFX_WIN_LAST + 0x100);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "straddle");

    base(&c); /* a Basic Data entry from outside that reaches into the area */
    put(&c, 8, GFX_BASIC, "22222222-0000-0000-0000-000000000001", GFX_WIN_FIRST - 0x100, GFX_WIN_FIRST + 0x100);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "straddle");

    base(&c); /* an APFS entry inside the area */
    put(&c, 6, "7C3457EF-0000-11AA-AA11-00306543ECAC", "22222222-0000-0000-0000-000000000002", 0xA021100, 0xE7398FF);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "type");
}

TEST(derive_esp_rules)
{
    static struct cx c;

    base(&c);
    put(&c, 8, GFX_ESP, "22222222-0000-0000-0000-000000000003", 0xA030000, 0xA03FFFF);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "esp-dup");

    base(&c); /* an ESP outside the area, honestly part of the Apple set */
    put(&c, 8, GFX_ESP, "22222222-0000-0000-0000-000000000004", 0xE790000, 0xE79FFFF);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "esp-outside");
}

TEST(derive_guid_rules)
{
    static struct cx c;

    base(&c);
    memcpy(E(&c, 6) + 16, E(&c, 5) + 16, 16);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "dup-guid");

    base(&c); /* a used entry without a unique GUID */
    memset(E(&c, 6) + 16, 0, 16);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "dup-guid");
}

TEST(derive_apple_set_refusals)
{
    static struct cx c;

    base(&c); /* resized by one LBA */
    E(&c, 1)[40] -= 1;
    reread(&c, true);
    refuses(&c, "apple-entries");

    base(&c); /* deleted */
    memset(E(&c, 1), 0, 128);
    reread(&c, true);
    refuses(&c, "apple-count");

    base(&c); /* name changed */
    E(&c, 1)[56] ^= 1;
    reread(&c, true);
    refuses(&c, "apple-entries");

    base(&c); /* Recovery rewritten: type and unique GUID of another kind */
    put(&c, 3, "7C3457EF-0000-11AA-AA11-00306543ECAC", "33333333-0000-0000-0000-000000000001", 0xE7B5C2F, 0xE8F5C23);
    reread(&c, true);
    refuses(&c, "apple-entries");

    base(&c); /* an Apple entry added */
    put(&c, 8, "7C3457EF-0000-11AA-AA11-00306543ECAC", "33333333-0000-0000-0000-000000000002", 0xE790000, 0xE79FFFF);
    reread(&c, true);
    refuses(&c, "apple-count");

    base(&c); /* the slot claims one entry too many */
    c.s.apple_count = 4;
    refuses(&c, "apple-count");
}

TEST(derive_log_rules)
{
    static struct cx c;
    u8 log_guid[16];

    base(&c); /* the log GUID on two entries */
    memcpy(log_guid, c.v.e[2].uniq, 16);
    memcpy(E(&c, 8) + 16, log_guid, 16);
    memcpy(E(&c, 8), E(&c, 2), 16);
    st64(E(&c, 8) + 32, 0xE790000);
    st64(E(&c, 8) + 40, 0xE79FFFF);
    reread(&c, true);
    refuses(&c, "log-dup");

    base(&c); /* the log GUID names an entry inside the area */
    memcpy(log_guid, c.v.e[6].uniq, 16);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, log_guid);
    refuses(&c, "log-inside");

    base(&c); /* the log range grows into Recovery */
    st64(E(&c, 2) + 40, 0xE7B5C30);
    reread(&c, true);
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, c.v.e[2].uniq);
    refuses(&c, "log-overlap");

    base(&c); /* the slot recorded another range */
    c.s.log_last -= 1;
    refuses(&c, "log-overlap");

    base(&c); /* no log GUID in the slot: the log entry is then just another Apple-set entry, and no second window exists */
    reslot(&c, GFX_WIN_FIRST, GFX_WIN_LAST, NULL);
    accepts(&c);
    CHECK(!c.w2.enabled);
    CHECK_EQ(c.s.apple_count, 4);
}

TEST(derive_live_apple_skips_r3_and_returns_the_digest)
{
    static struct cx c;
    u8 sha[32];

    base(&c);
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why, sha), 0);
    CHECK_MEM(sha, c.s.apple_sha256, 32);

    E(&c, 1)[40] -= 1; /* macOS resized an Apple entry after the install */
    reread(&c, true);
    CHECK_EQ(run(&c), -1);
    CHECK_STR(c.why, "apple-entries");
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why, sha), 0);
    CHECK(memcmp(sha, c.s.apple_sha256, 32) != 0);

    base(&c); /* everything but R3 still applies */
    c.vgid[2] ^= 1;
    CHECK_EQ(derive_window_live_apple(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why, sha), -1);
    CHECK_STR(c.why, "slot-vgid");
}

TEST(derive_esp_out_may_be_null)
{
    static struct cx c;
    base(&c);
    CHECK_EQ(derive_window(&c.s, &c.v, &c.g, c.vgid, &c.w, &c.w2, NULL, &c.why), 0);
}

TEST(derive_zero_or_missing_live_vgid_and_null_arguments)
{
    static struct cx c;
    static const u8 zero[16];

    base(&c);
    memset(c.s.vgid, 0, 16); /* a zeroed slot binding against a zeroed live value must not match */
    memset(c.vgid, 0, 16);
    refuses(&c, "slot-vgid");
    base(&c);
    memset(c.vgid, 0, 16);
    refuses(&c, "slot-vgid");
    base(&c);
    CHECK_EQ(derive_window(&c.s, &c.v, &c.g, NULL, &c.w, &c.w2, c.esp, &c.why), -1);
    CHECK_STR(c.why, "slot-vgid");
    CHECK_EQ(derive_window(&c.s, &c.v, NULL, c.vgid, &c.w, &c.w2, c.esp, &c.why), -1);
    CHECK_STR(c.why, "slot-geometry");
    CHECK_EQ(derive_window(&c.s, NULL, &c.g, c.vgid, &c.w, &c.w2, c.esp, &c.why), -1);
    CHECK_STR(c.why, "gpt-geometry");
    CHECK_EQ(memcmp(c.vgid, zero, 16) != 0, 1);
}

/* ---- the rules that keep a window off the GPT structures: LBA 0-5 (PMBR, headers, primary array) and nsze-5..nsze-1 (backup array, backup header) ----
 * A header can say whatever its CRC allows. These cases use a disk with no entries, so nothing else refuses the area: only the rule can. */
static void empty_disk(struct cx *c)
{
    base(c);
    memset(E(c, 0), 0, 8 * 128);
}

static void set_usable(struct cx *c, u64 fu, u64 lu)
{
    st64(c->r.blk[1] + 40, fu);
    st64(c->r.blk[1] + 48, lu);
    st64(c->r.blk[10] + 40, fu);
    st64(c->r.blk[10] + 48, lu);
}

TEST(derive_a_header_lying_about_first_usable_cannot_open_the_primary_array)
{
    static struct cx c;
    u64 lie[] = {0, 1, 2, 3, 5};

    for (u32 i = 0; i < sizeof(lie) / sizeof(lie[0]); i++) {
        empty_disk(&c);
        set_usable(&c, lie[i], NSZE - 6);
        reread(&c, true);
        reslot(&c, lie[i], 1000000, NULL); /* an area that starts inside LBA 0-5 */
        refuses(&c, "gpt-geometry");
    }
    empty_disk(&c); /* the honest bound is accepted */
    set_usable(&c, 6, NSZE - 6);
    reread(&c, true);
    reslot(&c, 6, 1000000, NULL);
    accepts(&c);
}

TEST(derive_a_header_lying_about_last_usable_cannot_open_the_backup_structures)
{
    static struct cx c;
    u64 lie[] = {NSZE - 5, NSZE - 4, NSZE - 2, NSZE - 1, NSZE, ~0ull};

    for (u32 i = 0; i < sizeof(lie) / sizeof(lie[0]); i++) {
        empty_disk(&c);
        set_usable(&c, 6, lie[i]);
        reread(&c, true);
        reslot(&c, 1000000, lie[i], NULL);
        refuses(&c, "gpt-geometry");
    }
    empty_disk(&c);
    set_usable(&c, 6, NSZE - 6);
    reread(&c, true);
    reslot(&c, 1000000, NSZE - 6, NULL);
    accepts(&c);
    CHECK_EQ(c.w.last, NSZE - 6);
}

TEST(derive_backup_header_must_point_back_at_lba_1)
{
    static struct cx c;
    u64 alt[] = {0, 2, 7, NSZE - 1};

    for (u32 i = 0; i < sizeof(alt) / sizeof(alt[0]); i++) {
        base(&c);
        st64(c.r.blk[10] + 32, alt[i]);
        reread(&c, false);
        refuses(&c, "gpt-geometry");
    }
}

TEST(derive_backup_array_must_sit_right_before_the_backup_header)
{
    static struct cx c;
    u64 el[] = {NSZE - 6, NSZE - 4, NSZE - 1, 2};

    for (u32 i = 0; i < sizeof(el) / sizeof(el[0]); i++) {
        base(&c);
        st64(c.r.blk[10] + 72, el[i]);
        reread(&c, false);
        refuses(&c, "gpt-geometry");
    }
}

TEST(derive_primary_header_must_sit_at_lba_1_with_its_array_at_2)
{
    static struct cx c;

    base(&c);
    st64(c.r.blk[1] + 72, 3); /* primary array LBA lies */
    reread(&c, false);
    refuses(&c, "gpt-geometry");
}

/* Identify Controller NN and the NSID 2 probe to the active namespace count (nvme_ctrl_nn, nvme_nn_decide) */
static void ctrl_page(u8 pg[4096], u32 nn)
{
    memset(pg, 0, 4096);
    for (int b = 0; b < 4; b++)
        pg[516 + b] = (u8)(nn >> (8 * b));
}

TEST(ctrl_nn_reads_bytes_516_to_519_little_endian)
{
    static u8 pg[4096];
    u32 nn = 99;

    ctrl_page(pg, 1);
    CHECK(nvme_ctrl_nn(pg, &nn) && nn == 1);
    ctrl_page(pg, 0x01020304);
    CHECK(nvme_ctrl_nn(pg, &nn) && nn == 0x01020304);
    memset(pg, 0, sizeof pg);
    pg[515] = 0xFF; /* neighbours are not part of the field */
    pg[520] = 0xFF;
    CHECK(!nvme_ctrl_nn(pg, &nn) && nn == 0); /* NN 0 is not a valid count */
    CHECK(!nvme_ctrl_nn(NULL, &nn) && nn == 0);
}

static void idns_page(u8 pg[4096], u64 nsze, u8 nguid, u8 eui)
{
    memset(pg, 0, 4096);
    for (int b = 0; b < 8; b++)
        pg[b] = (u8)(nsze >> (8 * b));
    memset(pg + 104, nguid, 16);
    memset(pg + 120, eui, 8);
}

TEST(ns_table_lists_every_namespace_and_the_bound_one_first)
{
    static u8 p1[4096], p2[4096], p3[4096];
    struct nvme_ns_ent e[3];
    char line[512];
    u32 n;

    idns_page(p1, 0xe8f5c29, 0, 0);
    idns_page(p2, 0x4000, 0xab, 0xcd);
    idns_page(p3, 0, 0, 0);
    nvme_ns_ent_parse(&e[0], 1, p1);
    nvme_ns_ent_parse(&e[1], 2, p2);
    nvme_ns_ent_parse(&e[2], 3, p3);
    n = nvme_ns_table_format(line, sizeof line, e, 3);
    CHECK_EQ(n, strlen(line));
    CHECK_STR(line,
              "nvme: ns table: nsid=1 nsze=0x000000000e8f5c29 nguid=00000000000000000000000000000000 eui64=0000000000000000"
              " | nsid=2 nsze=0x0000000000004000 nguid=abababababababababababababababab eui64=cdcdcdcdcdcdcdcd"
              " | nsid=3 nsze=0x0000000000000000 nguid=00000000000000000000000000000000 eui64=0000000000000000 inactive\n");
}

TEST(ns_table_unreadable_and_truncation)
{
    struct nvme_ns_ent e[2];
    char line[40];
    u32 n;

    nvme_ns_ent_parse(&e[0], 1, NULL);
    CHECK(!e[0].ok);
    nvme_ns_ent_parse(&e[1], 12, NULL);
    n = nvme_ns_table_format(line, sizeof line, e, 2);
    CHECK(n < sizeof line && line[n] == 0); /* cut at the buffer, never past it */
    {
        char big[256];

        nvme_ns_table_format(big, sizeof big, e, 2);
        CHECK_STR(big, "nvme: ns table: nsid=1 unreadable | nsid=12 unreadable\n");
    }
    CHECK_EQ(nvme_ns_table_format(line, 0, e, 2), 0);
}

TEST(nn_is_not_a_derive_condition_and_the_slot_binds_the_nsid_identity)
{
    static struct cx c;

    base(&c);
    c.g.nn = 3;
    accepts(&c);
    c.g.nguid[0] ^= 1; /* the slot copied to another disk (or the bound namespace changed identity) still refuses */
    refuses(&c, "slot-geometry");
}
