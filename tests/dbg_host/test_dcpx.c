// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_proto.c: the dcpext port-service frames (plan tb5-dp v2 section 5.3). The AP -> DCP layouts are pinned to the KDK const table and
 * m1n1's dptx_port_ep.c (sizes, group, command, data_len, magic, attribute words); the DCP -> AP reply offsets to the KDK handlers of
 * L-dp-video 4.2 (relative to the detected header, both forms). The AFKEPV2 reply frame is INFERRED (marked). No hardware capture of
 * the port service exists yet: the first raw dump of a run replaces the INFERRED goldens. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "dcp_zc_proto.h"
#include "dcpx/dcpx_proto.h"
#include "dcpx/dcpx_sess.h"
#include "dcpx/dcpx_txq.h"

static u32 ld32(const u8 *p)
{
    u32 v;

    memcpy(&v, p, 4);
    return v;
}

static u64 ld64(const u8 *p)
{
    u64 v;

    memcpy(&v, p, 8);
    return v;
}

static void st32(u8 *p, u32 v)
{
    memcpy(p, &v, 4);
}

TEST(ap_call_sizes_groups_and_header)
{
    u8 b[0x100];
    static const struct {
        unsigned op;
        u32 size;
        u16 group;
    } want[] = {{6, 0x10, 0}, {7, 0x10, 0}, {8, 0x20, 8}, {0x0b, 0x20, 0}, {0x0c, 0x30, 0}};

    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
        memset(b, 0xee, sizeof b);
        CHECK_EQ(dcpx_ap_call(b, sizeof b, want[i].op, 0, 0), 0x40 + want[i].size);
        CHECK_EQ(b[0] | b[1] << 8, 0);
        CHECK_EQ(b[2] | b[3] << 8, want[i].group);
        CHECK_EQ(ld32(b + 4), want[i].op);
        CHECK_EQ(ld32(b + 8), want[i].size);
        CHECK_EQ(ld32(b + 0x0c), 0x69706378);
        for (u32 k = 0x10; k < 0x40 + want[i].size; k++)
            if (b[k])
                CHECK_EQ(k, 0); /* everything else zero */
    }
    CHECK_EQ(dcpx_ap_call(b, sizeof b, 9, 0, 0), 0);
    CHECK_EQ(dcpx_ap_call(b, 0x40 + 0x2f, 0x0c, 0, 0), 0); /* cap short */
}

TEST(connect_word_of_xdr_a_at_0x40_and_hpd_bool_at_0x50)
{
    u8 b[0x100];

    /* tb_dp_connect_to_word(1, 0, 0): low 0x101 (role 1, supportsHPD), high 0x8011 (dpin0 + 1 | atc1 << 4 | connected) */
    CHECK_EQ(dcpx_ap_call(b, sizeof b, 0x0b, 0x0000801100000101ull, 0), 0x60);
    CHECK_EQ(ld32(b + 0x40), 0x101);
    CHECK_EQ(ld32(b + 0x44), 0x8011);
    CHECK_EQ(dcpx_ap_call(b, sizeof b, 0x0c, 0x0000801100000101ull, 0), 0x70);
    CHECK_EQ(ld32(b + 0x40), 0x101);
    CHECK_EQ(ld32(b + 0x44), 0x8011);
    CHECK_EQ(dcpx_ap_call(b, sizeof b, 8, 0, 1), 0x60);
    CHECK_EQ(ld32(b + 0x50), 1);
    CHECK_EQ(dcpx_ap_call(b, sizeof b, 8, 0, 0), 0x60);
    CHECK_EQ(ld32(b + 0x50), 0);
    CHECK_EQ(dcpx_svc_reply_check(b, 0x60, 8, 8), 0);
    CHECK_EQ(dcpx_svc_reply_check(b, 0x60, 0, 8), -1);
    CHECK_EQ(dcpx_svc_reply_check(b, 0x3f, 8, 8), -1);
}

/* a DCP -> AP call of form 0x40 (magic +0x0c) or 0x44 (magic +0x10) with data_len bytes of data */
static u32 mkcall(u8 *b, u32 hdr, u32 id, u32 dlen, u32 total)
{
    memset(b, 0, total);
    if (hdr == 0x40) {
        b[2] = 3;
        st32(b + 4, id);
        st32(b + 8, dlen);
        st32(b + 0x0c, 0x69706378);
    } else {
        st32(b + 8, id);
        st32(b + 0x0c, dlen);
        st32(b + 0x10, 0x69706378);
    }
    return total;
}

TEST(call_decode_detects_both_header_forms)
{
    u8 b[0x200];
    struct dcpx_call c;

    mkcall(b, 0x40, 9, 0x20, 0x60);
    CHECK_EQ(dcpx_call_decode(b, 0x60, &c), 0);
    CHECK_EQ(c.hdr, 0x40);
    CHECK_EQ(c.id, 9);
    CHECK_EQ(c.group, 3);
    CHECK_EQ(c.data_len, 0x20);
    mkcall(b, 0x44, 0x15, 0x6c, 0x44 + 0xa0);
    CHECK_EQ(dcpx_call_decode(b, 0x44 + 0xa0, &c), 0);
    CHECK_EQ(c.hdr, 0x44);
    CHECK_EQ(c.id, 0x15);
    CHECK_EQ(c.data_len, 0x6c);
    /* truncated or no magic */
    mkcall(b, 0x40, 9, 0x21, 0x60);
    CHECK_EQ(dcpx_call_decode(b, 0x60, &c), -1);
    mkcall(b, 0x44, 9, 0x20, 0x60);
    CHECK_EQ(dcpx_call_decode(b, 0x63, &c), -1);
    CHECK_EQ(dcpx_call_decode(b, 0x43, &c), -1);
    memset(b, 0, 0x60);
    CHECK_EQ(dcpx_call_decode(b, 0x60, &c), -1);
}

TEST(set_link_rate_request_and_reply_follow_the_header_form)
{
    u8 b[0x200], r[0x200];
    struct dcpx_call c;
    struct dcpx_answer a = {0};

    for (u32 hdr = 0x40; hdr <= 0x44; hdr += 4) {
        u32 n = mkcall(b, hdr, 9, 0x20, hdr + 0x20);

        b[hdr + 0x10] = 0x1e; /* the rate byte, +0x50 in the 0x40 form */
        st32(b + hdr, 0xdeadbeef);
        CHECK_EQ(dcpx_call_decode(b, n, &c), 0);
        CHECK_EQ(dcpx_call_u8(&c, 0x10, 0), 0x1e);
        a.retcode = 0;
        a.value = 0x1e;
        CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), n);
        CHECK_EQ(ld32(r + hdr), 0);
        CHECK_EQ(ld32(r + hdr + 0x10), 0x1e);
        CHECK_EQ(ld32(r + (hdr == 0x40 ? 0x0c : 0x10)), 0x69706378); /* the header is kept */
    }
}

TEST(value_calls_write_u64_at_hdr_0x10_and_retcode_at_hdr)
{
    static const u32 ids[] = {4, 7, 8, 0xa, 0xc, 0x10, 0x11, 0x12, 0x1a};
    u8 b[0x100], r[0x100];
    struct dcpx_call c;
    struct dcpx_answer a = {.retcode = 0, .value = 0x1122334455667788ull};

    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        u32 n = mkcall(b, 0x40, ids[i], 0x20, 0x60);

        memset(b + 0x40, 0xaa, 0x20);
        CHECK_EQ(dcpx_call_decode(b, n, &c), 0);
        CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), n);
        CHECK_EQ(ld32(r + 0x40), 0);
        CHECK_EQ(ld64(r + 0x50), 0x1122334455667788ull);
    }
    /* GetSupportsHPD = 1 for the tunnel; GetMaxDriveSettings u64 + u32 */
    mkcall(b, 0x40, 2, 0x20, 0x60);
    dcpx_call_decode(b, 0x60, &c);
    a.value = 3;
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0x60);
    CHECK_EQ(ld64(r + 0x50), 3);
    CHECK_EQ(ld32(r + 0x58), 3);
    /* too short for the field: refused */
    mkcall(b, 0x40, 7, 0x10, 0x50);
    CHECK_EQ(dcpx_call_decode(b, 0x50, &c), 0);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0);
    /* cap short */
    mkcall(b, 0x40, 7, 0x20, 0x60);
    dcpx_call_decode(b, 0x60, &c);
    CHECK_EQ(dcpx_call_reply(r, 0x5f, &c, &a), 0);
}

TEST(downspread_reply_is_the_27_3_layout)
{
    u8 b[0x100], r[0x100];
    struct dcpx_call c;
    struct dcpx_answer a = {.retcode = 0, .value = 0};

    mkcall(b, 0x40, 0xd, 0x30, 0x70);
    memset(b + 0x40, 0x55, 0x30);
    b[0x40] = 0x1e; /* the rate it asks about, +0x40 u8 */
    dcpx_call_decode(b, 0x70, &c);
    CHECK_EQ(dcpx_call_u8(&c, 0, 0), 0x1e);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0x70);
    CHECK_EQ(r[0x60], 0);
    CHECK_EQ(ld32(r + 0x50), 0);
    CHECK_EQ(ld32(r + 0x40), 0);
    mkcall(b, 0x40, 0xd, 0x20, 0x60); /* +0x60 is past the end */
    dcpx_call_decode(b, 0x60, &c);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0);
}

TEST(set_display_hints_keeps_the_request_and_writes_alloc_and_status)
{
    u8 b[0x200], r[0x200];
    struct dcpx_call c;
    struct dcpx_answer a = {.retcode = 0x77, .status = 0, .main_ufp = 0, .peer_ufp = 0};

    mkcall(b, 0x40, 0x15, 0xa0, 0xe0);
    for (u32 k = 0x40; k < 0xe0; k++)
        b[k] = (u8)k;
    dcpx_call_decode(b, 0xe0, &c);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0xe0);
    CHECK_MEM(r + 0x40, b + 0x40, 0x6c); /* the hints, 0x40..0xab, untouched; no retcode at +0x40 */
    for (u32 k = 0xb0; k < 0xc8; k++)
        CHECK_EQ(r[k], 0);
    CHECK_EQ(ld32(r + 0xd0), 0);
    CHECK_EQ(r[0xd4], 0xd4); /* past the status: untouched */
    /* 0x44 form: everything 4 later */
    mkcall(b, 0x44, 0x15, 0xa0, 0xe4);
    memset(b + 0x44, 0x99, 0xa0);
    dcpx_call_decode(b, 0xe4, &c);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0xe4);
    CHECK_EQ(ld32(r + 0xb4), 0);
    CHECK_EQ(ld32(r + 0xd4), 0);
    CHECK_EQ(ld32(r + 0x44), 0x99999999);
    /* short buffer refused */
    mkcall(b, 0x40, 0x15, 0x90, 0xd0);
    dcpx_call_decode(b, 0xd0, &c);
    CHECK_EQ(dcpx_call_reply(r, sizeof r, &c, &a), 0);
}

TEST(call_names)
{
    CHECK_STR(dcpx_call_name(0), "Activate");
    CHECK_STR(dcpx_call_name(9), "SetLinkRate");
    CHECK_STR(dcpx_call_name(0x15), "SetDisplayHints");
    CHECK_STR(dcpx_call_name(0x1a), "GetVirtualDeviceMode");
    CHECK_STR(dcpx_call_name(0x1b), "?");
}

/* AFKEPV2 command from the DCP: heads, then (inline) the call at +0x20 */
TEST(entry_parse_command_inline_and_oob)
{
    u8 d[0x100];
    struct dcpx_entry e;

    memset(d, 0, sizeof d);
    d[0] = 5;
    d[2] = 4; /* channel 4 */
    st32(d + 4, 0x80 - 8);
    d[8] = 0x42;
    d[0x10] = 0xc0;
    d[0x11] = 1;
    d[0x19] = 7;
    st32(d + 0x1c, 0x1000);
    CHECK_EQ(dcpx_entry_parse(d, 0x80, &e), 0);
    CHECK_EQ(e.channel, 4);
    CHECK_EQ(e.cls, 1);
    CHECK_EQ(e.type, 0xc0);
    CHECK_EQ(e.seq, 7);
    CHECK_EQ(e.word, 0x1000);
    CHECK_EQ(e.oob, 0);
    CHECK_EQ(e.body - d, 0x20);
    CHECK_EQ(e.blen, 0x60);
    CHECK_EQ(e.tag, 0x42);
    d[0x18] = 1;
    st32(d + 0x30, 0x4000);
    st32(d + 0x34, 0x90);
    CHECK_EQ(dcpx_entry_parse(d, 0x80, &e), 0);
    CHECK_EQ(e.oob, 1);
    CHECK_EQ(e.rxlen, 0x4000);
    CHECK_EQ(e.txlen, 0x90);
    CHECK_EQ(e.body - d, 0x38);
    CHECK_EQ(dcpx_entry_parse(d, 0x37, &e), -1);
    CHECK_EQ(dcpx_entry_parse(d, 0x17, &e), -1);
    d[0x11] = 3;
    CHECK_EQ(dcpx_entry_parse(d, 0x80, &e), -1);
}

/* INFERRED layout (recon-afk-ap-side Q4, the AP's own reply writer): class 2, seq echoed, retcode 0, body inline at +0x20 */
TEST(reply_frame_inline_and_oob_inferred)
{
    u8 d[0x100], o[0x100], body[0x30];
    struct dcpx_entry e;

    memset(d, 0, sizeof d);
    d[2] = 4;
    d[8] = 0x99;
    d[0x10] = 0xc0;
    d[0x11] = 1;
    d[0x19] = 9;
    dcpx_entry_parse(d, 0x60, &e);
    memset(body, 0x5a, sizeof body);
    CHECK_EQ(dcpx_frame_reply(o, sizeof o, 3, &e, body, sizeof body, 0, 0), 0x50);
    CHECK_EQ(o[0], 3);
    CHECK_EQ(o[2], 4);
    CHECK_EQ(ld32(o + 4), 0x48);
    CHECK_EQ(o[8], 0x99);
    CHECK_EQ(o[0x10], 0xc0);
    CHECK_EQ(o[0x11], 2);
    CHECK_EQ(o[0x18], 0);
    CHECK_EQ(o[0x19], 9);
    CHECK_EQ(ld32(o + 0x1c), 0);
    CHECK_MEM(o + 0x20, body, sizeof body);
    e.txbuf = 0x1234000;
    e.txlen = 0x90;
    CHECK_EQ(dcpx_frame_reply(o, sizeof o, 3, &e, NULL, 0, 0x10010000000ull, 0xa0), 0x38);
    CHECK_EQ(o[0x18], 1);
    CHECK_EQ(ld64(o + 0x20), 0x10010000000ull);
    CHECK_EQ(ld64(o + 0x28), 0x1234000);
    CHECK_EQ(ld32(o + 0x30), 0xa0);
    CHECK_EQ(ld32(o + 0x34), 0x90);
    CHECK_EQ(dcpx_frame_reply(o, 0x4f, 3, &e, body, sizeof body, 0, 0), 0);
}

TEST(announce_name_and_channel)
{
    u8 d[0x80];
    char n[40];

    memset(d, 0, sizeof d);
    d[2] = 5;
    d[0x10] = 0x11;
    memcpy(d + 0x18, "dcpdptx-port-epic", 18);
    memcpy(d + 0x50, "AppleDCPDPTXRemotePort", 23);
    CHECK_EQ(dcpx_announce(d, sizeof d, n, sizeof n), 5);
    CHECK_STR(n, "dcpdptx-port-epic");
    CHECK(dcpx_has_str(d, sizeof d, "AppleDCPDPTXRemotePort"));
    CHECK(!dcpx_has_str(d, sizeof d, "AppleDCPDPTXRemote"));
    CHECK(!dcpx_has_str(d, sizeof d, "disp0-service"));
    d[0x11] = 1;
    CHECK_EQ(dcpx_announce(d, sizeof d, n, sizeof n), -1);
    d[0x11] = 0;
    memset(d + 0x18, 'a', 32);
    CHECK_EQ(dcpx_announce(d, sizeof d, n, sizeof n), -1);
}

static void mode(u8 *e, u32 valid, u32 w, u32 h, u32 fps)
{
    memset(e, 0, 24);
    st32(e, valid);
    st32(e + 4, w);
    st32(e + 8, h);
    st32(e + 12, fps);
    e[16] = (u8)w;
}

TEST(pick_mode_tolerant_fps_prefers_exact)
{
    u8 tm[12 + 5 * 24], cm[12 + 2 * 24], body[48];
    u32 picked = 99;

    memset(tm, 0, sizeof tm);
    st32(tm + 8, 5);
    mode(tm + 12, 1, 3840, 2160, 60u << 16);
    mode(tm + 36, 0, 1920, 1080, 60u << 16);           /* invalid */
    mode(tm + 60, 1, 1920, 1080, (60u << 16) - 0x0f5c); /* 59.94 */
    mode(tm + 84, 1, 1920, 1080, 60u << 16);
    mode(tm + 108, 1, 1920, 1080, 50u << 16);
    memset(cm, 0, sizeof cm);
    st32(cm + 8, 2);
    st32(cm + 12, 0);
    st32(cm + 36, 1);
    cm[40] = 0x77;
    CHECK_EQ(dcpx_pick_mode(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, body, &picked), 0);
    CHECK_EQ(picked, 3);
    CHECK_MEM(body, tm + 84, 24);
    CHECK_MEM(body + 24, cm + 36, 24);
    mode(tm + 84, 1, 1920, 1080, 61u << 16);
    CHECK_EQ(dcpx_pick_mode(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, body, &picked), 0);
    CHECK_EQ(picked, 2);
    CHECK_EQ(dcpx_pick_mode(tm, sizeof tm, cm, sizeof cm, 1280, 720, 60, body, &picked), 3);
    st32(cm + 36, 0);
    CHECK_EQ(dcpx_pick_mode(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, body, &picked), 2);
    CHECK_EQ(dcpx_pick_mode(tm, 11, cm, sizeof cm, 1920, 1080, 60, body, &picked), 1);
    st32(tm + 8, 100); /* the stated count capped by the bytes */
    CHECK_EQ(dcpx_mode_count(tm, sizeof tm), 5);
    CHECK(dcpx_mode_entry(tm, sizeof tm, 5) == NULL);
}

TEST(dart_range_words)
{
    struct dcpx_range_words w = {0xdead, 0xbeef, 0xf00d};

    /* explicit values: iova 0x10020000000 = page 0x4008000, 3600 pages -> last page 0x4008e0f; words are the page numbers << 2 */
    CHECK_EQ(dcpx_dart_range_words(0, 0x10020000000ull, 3600, &w), 0);
    CHECK_EQ(w.start, 0x10020000);
    CHECK_EQ(w.end, 0x1002383c);
    CHECK_EQ(w.cmd, 0xe100);
    /* one page: start == end; sid goes to the low byte */
    CHECK_EQ(dcpx_dart_range_words(16, 0x10020004000ull, 1, &w), 0);
    CHECK_EQ(w.start, 0x10020004);
    CHECK_EQ(w.end, 0x10020004);
    CHECK_EQ(w.cmd, 0xe110);
    /* refused: nothing written */
    w.start = 1; w.end = 2; w.cmd = 3;
    CHECK_EQ(dcpx_dart_range_words(0, 0x10020000000ull, 0, &w), -1);
    CHECK_EQ(dcpx_dart_range_words(0, 0x10020001000ull, 1, &w), -1);
    CHECK_EQ(dcpx_dart_range_words(0, ~0ull & ~0x3fffull, 2, &w), -1);
    CHECK_EQ(dcpx_dart_range_words(0, 0x4000000000000ull, 1, &w), -1); /* word above 32 bits */
    CHECK_EQ(dcpx_dart_range_words(0, 0x10020000000ull, 1, NULL), -1);
    CHECK_EQ(w.start, 1);
    CHECK_EQ(w.end, 2);
    CHECK_EQ(w.cmd, 3);
}

TEST(dart_flush_word_and_map_bound)
{
    CHECK_EQ(dcpx_dart_flush_word(23), 0x117);
    CHECK_EQ(dcpx_dart_flush_word(0), 0x100);
    /* pool 4 MiB at 0x10080000000, fb 32 MiB at 0x10090000000 */
    CHECK(dcpx_map_allowed(0x10080000000ull, 0x400000, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(dcpx_map_allowed(0x10080004000ull, 0x4000, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(dcpx_map_allowed(0x10090000000ull, 0x2000000, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(!dcpx_map_allowed(0x10080000000ull, 0x400001, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(!dcpx_map_allowed(0x1007ffffffful, 2, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(!dcpx_map_allowed(0x10090000000ull, 0x2000001, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(!dcpx_map_allowed(0x10080000000ull, 0, 0x10080000000ull, 0x400000, 0x10090000000ull, 0x2000000));
    CHECK(!dcpx_map_allowed(0xfffffffffffff000ull, 0x2000, 0xfffffffffffff000ull, 0x1000, 0, 0));
    CHECK(!dcpx_map_allowed(0x10080000000ull, 0x4000, 0, 0, 0, 0)); /* no pool, no fb: nothing */
}

/* W3 guard item G-1: the third map bound */
TEST(map_bound_third_bound_slot_ranges)
{
    const u64 pool = 0x10080000000ull, fb = 0x10090000000ull, gram = 0x800000000ull;
    struct dcpx_range r[8] = {{0}};

    /* no slot range: exactly the old bound (a guest-RAM range is refused) */
    CHECK(!dcpx_map_allowed_slots(gram, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(!dcpx_map_allowed_slots(gram, 0x4000, pool, 0x400000, fb, 0x2000000, NULL, 0));
    CHECK(dcpx_map_allowed_slots(pool, 0x4000, pool, 0x400000, fb, 0x2000000, NULL, 0));
    CHECK(dcpx_map_allowed_slots(fb, 0x2000000, pool, 0x400000, fb, 0x2000000, r, 8));
    r[7] = (struct dcpx_range){gram + 0x10000000ull, 507 * 0x4000ull};
    r[2] = (struct dcpx_range){gram + 0x20000000ull, 0x400000};
    /* wholly inside an admitted range */
    CHECK(dcpx_map_allowed_slots(gram + 0x10000000ull, 507 * 0x4000ull, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(dcpx_map_allowed_slots(gram + 0x10000000ull + 0x4000, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(dcpx_map_allowed_slots(gram + 0x20000000ull + 0x3fc000, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    /* one byte / page past either end, before it, straddling two ranges, an unadmitted neighbour: refused */
    CHECK(!dcpx_map_allowed_slots(gram + 0x10000000ull, 507 * 0x4000ull + 1, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(!dcpx_map_allowed_slots(gram + 0x10000000ull - 0x4000, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(!dcpx_map_allowed_slots(gram + 0x10000000ull + 506 * 0x4000ull, 0x8000, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(!dcpx_map_allowed_slots(gram + 0x30000000ull, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    CHECK(!dcpx_map_allowed_slots(gram + 0x10000000ull, 0, pool, 0x400000, fb, 0x2000000, r, 8)); /* len 0 */
    /* an empty entry (len 0) admits nothing, whatever its pa */
    r[3] = (struct dcpx_range){gram + 0x30000000ull, 0};
    CHECK(!dcpx_map_allowed_slots(gram + 0x30000000ull, 0x4000, pool, 0x400000, fb, 0x2000000, r, 8));
    /* only the first n entries count */
    CHECK(!dcpx_map_allowed_slots(gram + 0x10000000ull, 0x4000, pool, 0x400000, fb, 0x2000000, r, 7));
    /* EL2's own memory is never a slot range by this function's doing: it only compares; the admission (dcpx_map_check) is in the svc core */
    CHECK(!dcpx_map_allowed_slots(0xfffffffffffff000ull, 0x2000, 0, 0, 0, 0, r, 8));
}

/* ---- the sessions: four of them, no shared state (plan W1 step 3, R-D3) ---- */

static void sess_clear(void)
{
    for (unsigned i = 0; i < DCPX_NSESS; i++)
        memset(&dcpx_sess(i)->z, 0, sizeof dcpx_sess(i)->z);
}

TEST(sessions_four_distinct_and_out_of_range_is_null)
{
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        CHECK(dcpx_sess(i) != NULL);
        CHECK_EQ(dcpx_sess(i)->idx, i);
        CHECK(dcpx_sess(i) == dcpx_sess(i)); /* stable */
        for (unsigned k = i + 1; k < DCPX_NSESS; k++)
            CHECK(dcpx_sess(i) != dcpx_sess(k));
        CHECK_EQ(dcpx_info(dcpx_sess(i))->attach_rc, 1); /* never run */
    }
    CHECK(dcpx_sess(DCPX_NSESS) == NULL);
    CHECK(dcpx_sess(~0u) == NULL);
}

TEST(session_paths_per_instance_session0_is_the_old_instance)
{
    static const char *const asc[] = {"/arm-io/dcpext0", "/arm-io/dcpext1", "/arm-io/dcpext2", "/arm-io/dcpext3"};

    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        const struct dcpx_sess *s = dcpx_sess(i);
        char want[40];

        CHECK_STR(s->p_asc, asc[i]);
        snprintf(want, sizeof want, "/arm-io/dart-dcpext%u", i);
        CHECK_STR(s->p_dcp_dart, want);
        snprintf(want, sizeof want, "/arm-io/dart-dispext%u", i);
        CHECK_STR(s->p_disp_dart, want);
        snprintf(want, sizeof want, "mapper-dcpext%u", i);
        CHECK_STR(s->p_mapper, want);
    }
    /* the strings the monitor's answers carry for dcpext0 are the pre-session constants */
    CHECK_STR(dcpx_sess(0)->p_asc, "/arm-io/dcpext0");
    CHECK_STR(dcpx_sess(0)->p_dcp_dart, "/arm-io/dart-dcpext0");
    CHECK_STR(dcpx_sess(0)->p_disp_dart, "/arm-io/dart-dispext0");
    CHECK_STR(dcpx_sess(0)->p_mapper, "mapper-dcpext0");
}

TEST(two_sessions_with_different_fake_darts_share_nothing)
{
    static const struct dcpx_io io0 = {.asc_reg0 = 0x100000000ull, .dart_dcp = 0x110000000ull, .dart_disp = 0x120000000ull, .dart_compat = "dart,t8110"};
    static const struct dcpx_io io2 = {.asc_reg0 = 0x300000000ull, .dart_dcp = 0x310000000ull, .dart_disp = 0x320000000ull, .dart_compat = "dart,t8110"};
    struct dcpx_sess *a = dcpx_sess(0), *c = dcpx_sess(2);

    sess_clear();
    a->z.io = &io0;
    c->z.io = &io2;
    a->z.dcp.base = io0.dart_dcp;
    a->z.dcp.l0 = 0x10bffdd0000ull;
    a->z.dcp.sid = 23;
    c->z.dcp.base = io2.dart_dcp;
    c->z.dcp.l0 = 0x10bffe10000ull;
    c->z.dcp.sid = 24;
    a->z.pool = 0x10080000000ull;
    c->z.pool = 0x10090000000ull;
    a->z.tbl_used = 3;
    a->info.tables = 3;
    a->info.msgs = 11;
    c->z.crashed = true;
    CHECK(a->z.io != c->z.io);
    CHECK_EQ(a->z.dcp.base, 0x110000000ull);
    CHECK_EQ(c->z.dcp.base, 0x310000000ull);
    CHECK_EQ(a->z.dcp.l0, 0x10bffdd0000ull);
    CHECK_EQ(c->z.dcp.l0, 0x10bffe10000ull);
    CHECK_EQ(a->z.dcp.sid, 23);
    CHECK_EQ(c->z.dcp.sid, 24);
    CHECK_EQ(a->z.pool, 0x10080000000ull);
    CHECK_EQ(c->z.pool, 0x10090000000ull);
    CHECK_EQ(c->z.tbl_used, 0);
    CHECK_EQ(dcpx_info(c)->tables, 0);
    CHECK_EQ(dcpx_info(a)->msgs, 11);
    CHECK_EQ(dcpx_info(c)->msgs, 0);
    CHECK(!dcpx_crashed(a));
    CHECK(dcpx_crashed(c));
    /* sessions 1 and 3 untouched */
    CHECK(dcpx_sess(1)->z.io == NULL && dcpx_sess(3)->z.io == NULL);
    CHECK_EQ(dcpx_info(dcpx_sess(1))->msgs, 0);
    c->z.crashed = false;
    a->info.tables = 0;
    a->info.msgs = 0;
    sess_clear();
}

TEST(attached_is_any_session_latched_session2_alone)
{
    sess_clear();
    CHECK(!dcpx_attached());
    dcpx_sess(2)->z.latched = true; /* session 2 alone */
    CHECK(dcpx_attached());
    dcpx_sess(2)->z.latched = false;
    CHECK(!dcpx_attached());
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        dcpx_sess(i)->z.latched = true;
        CHECK(dcpx_attached());
        dcpx_sess(i)->z.latched = false;
        CHECK(!dcpx_attached());
    }
    dcpx_sess(0)->z.latched = true;
    dcpx_sess(3)->z.latched = true;
    CHECK(dcpx_attached());
    dcpx_sess(0)->z.latched = false;
    CHECK(dcpx_attached()); /* 3 still holds the latch */
    dcpx_sess(3)->z.latched = false;
    CHECK(!dcpx_attached());
}

/* ---- the no-wait mode: the deferred out slot and the log ring (dcpx_txq.c) ---- */

struct txsink {
    bool room; /* the mailbox has room */
    u32 ep[DCPX_TXQ_DEPTH];
    u64 msg[DCPX_TXQ_DEPTH];
    u32 n;
};

static bool tx_try(void *ctx, u32 ep, u64 msg)
{
    struct txsink *k = ctx;

    if (!k->room || k->n >= DCPX_TXQ_DEPTH)
        return false;
    k->ep[k->n] = ep;
    k->msg[k->n++] = msg;
    return true;
}

TEST(txq_full_a2i_defers_and_keeps_order)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = false};

    CHECK(!dcpx_txq_pending(&q));
    for (u32 i = 0; i < DCPX_TXQ_DEPTH; i++)
        CHECK(dcpx_txq_put(&q, 0x10 + i, 0x100 + i, 1000 + i));
    CHECK(dcpx_txq_pending(&q));
    CHECK_EQ(q.deferred, DCPX_TXQ_DEPTH);
    CHECK_EQ(dcpx_txq_drain(&q, 2000, tx_try, &k), 0); /* still full: nothing sent, nothing lost */
    CHECK(!q.stalled && q.n == DCPX_TXQ_DEPTH);
    k.room = true;
    for (u32 left = DCPX_TXQ_DEPTH; left; left -= left < DCPX_TXQ_PASS ? left : DCPX_TXQ_PASS)
        CHECK_EQ(dcpx_txq_drain(&q, 3000, tx_try, &k), left < DCPX_TXQ_PASS ? left : DCPX_TXQ_PASS); /* one pass is bounded */
    CHECK(!dcpx_txq_pending(&q));
    CHECK_EQ(k.n, DCPX_TXQ_DEPTH);
    for (u32 i = 0; i < DCPX_TXQ_DEPTH; i++)
        CHECK(k.ep[i] == 0x10 + i && k.msg[i] == 0x100 + i);
    CHECK_EQ(q.late, DCPX_TXQ_DEPTH);
}

TEST(txq_order_survives_wrap_and_partial_drain)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = true};

    for (u32 round = 0; round < 6; round++) { /* the head index wraps the depth more than once */
        k.n = 0;
        k.room = false;
        CHECK(dcpx_txq_put(&q, 1, round * 10 + 1, 5));
        CHECK(dcpx_txq_put(&q, 2, round * 10 + 2, 5));
        CHECK(dcpx_txq_put(&q, 3, round * 10 + 3, 5));
        k.room = true;
        CHECK_EQ(dcpx_txq_drain(&q, 6, tx_try, &k), 3);
        CHECK(k.msg[0] == round * 10 + 1 && k.msg[1] == round * 10 + 2 && k.msg[2] == round * 10 + 3);
    }
}

static bool one_then_full(void *ctx, u32 ep, u64 msg)
{
    struct txsink *k = ctx;
    bool ok = tx_try(ctx, ep, msg);

    k->room = false; /* the mailbox takes one frame, then is full again */
    return ok;
}

TEST(txq_partial_drain_keeps_the_rest_in_order)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = true};

    for (u32 i = 0; i < 3; i++)
        CHECK(dcpx_txq_put(&q, 7, 0x40 + i, 10));
    CHECK_EQ(dcpx_txq_drain(&q, 11, one_then_full, &k), 1);
    CHECK_EQ(q.n, 2);
    k.room = true;
    CHECK_EQ(dcpx_txq_drain(&q, 12, tx_try, &k), 2);
    CHECK(k.msg[0] == 0x40 && k.msg[1] == 0x41 && k.msg[2] == 0x42);
}

TEST(txq_queue_full_refuses_and_counts)
{
    struct dcpx_txq q = {0};

    for (u32 i = 0; i < DCPX_TXQ_DEPTH; i++)
        CHECK(dcpx_txq_put(&q, 1, i, 0));
    CHECK(!dcpx_txq_put(&q, 1, 99, 0));
    CHECK_EQ(q.refused, 1);
    CHECK_EQ(q.n, DCPX_TXQ_DEPTH);
    CHECK_EQ(q.q[(q.head + DCPX_TXQ_DEPTH - 1) % DCPX_TXQ_DEPTH].msg, DCPX_TXQ_DEPTH - 1); /* the refused frame is not in it */
}

/* a doorbell that waits takes the newer write pointer: no second slot; other messages and other endpoints keep theirs */
TEST(txq_doorbells_of_one_ring_share_a_slot)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = true};

    CHECK(dcpx_txq_bell(&q, 0x2c, 0xa2ull << 48 | 0x80, 0));
    CHECK(dcpx_txq_bell(&q, 0x23, 0xa2ull << 48 | 0x100, 0));
    CHECK(dcpx_txq_put(&q, 0x2c, 0xa1ull << 48, 0));
    for (u32 i = 2; i < 1000; i++)
        CHECK(dcpx_txq_bell(&q, 0x2c, 0xa2ull << 48 | i * 0x80, i));
    CHECK_EQ(q.n, 3);
    CHECK_EQ(q.merged, 998);
    CHECK_EQ(q.q[q.head].t_us, 0); /* it has waited since the first */
    CHECK_EQ(dcpx_txq_drain(&q, 5, tx_try, &k), 3);
    CHECK(k.ep[0] == 0x2c && k.msg[0] == (0xa2ull << 48 | 999 * 0x80) && k.ep[1] == 0x23 && k.msg[2] == 0xa1ull << 48);
}

TEST(txq_ceiling_counts_a_stall_and_keeps_the_frames)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = false};

    CHECK(dcpx_txq_put(&q, 1, 0xaa, 1000000));
    CHECK_EQ(dcpx_txq_drain(&q, 1000000 + DCPX_TXQ_CEIL_US - 1, tx_try, &k), 0); /* one tick short of the ceiling */
    CHECK(!q.stalled);
    CHECK_EQ(dcpx_txq_drain(&q, 1000000 + DCPX_TXQ_CEIL_US, tx_try, &k), 0);
    CHECK(q.stalled);
    CHECK_EQ(dcpx_txq_drain(&q, 1000000 + 2 * DCPX_TXQ_CEIL_US, tx_try, &k), 0);
    CHECK_EQ(q.stalls, 1); /* one stall, however long */
    CHECK(dcpx_txq_put(&q, 1, 0xbb, 1000000 + 2 * DCPX_TXQ_CEIL_US));
    k.room = true;
    CHECK_EQ(dcpx_txq_drain(&q, 1000000 + 3 * DCPX_TXQ_CEIL_US, tx_try, &k), 2); /* late, in order, nothing lost */
    CHECK(k.msg[0] == 0xaa && k.msg[1] == 0xbb);
    CHECK(!q.stalled);
}

TEST(txq_ceiling_counts_from_the_head_not_the_newest)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = false};

    CHECK(dcpx_txq_put(&q, 1, 1, 0));
    CHECK(dcpx_txq_put(&q, 1, 2, DCPX_TXQ_CEIL_US - 10));
    CHECK_EQ(dcpx_txq_drain(&q, DCPX_TXQ_CEIL_US, tx_try, &k), 0);
    CHECK_EQ(q.stalls, 1); /* the head is 200 ms old, the second is not */
}

TEST(txq_a_sent_frame_does_not_age)
{
    struct dcpx_txq q = {0};
    struct txsink k = {.room = true};

    CHECK(dcpx_txq_put(&q, 1, 1, 0));
    CHECK_EQ(dcpx_txq_drain(&q, 10 * DCPX_TXQ_CEIL_US, tx_try, &k), 1); /* late but out: no stall */
    CHECK_EQ(q.stalls, 0);
}

TEST(lring_keeps_the_last_64_and_counts_all)
{
    struct dcpx_lring r = {0};
    char b[32];

    CHECK_EQ(dcpx_lring_kept(&r), 0);
    CHECK(dcpx_lring_get(&r, 0) == NULL);
    CHECK_EQ(DCPX_LRING_LINES, 64);
    for (u32 i = 0; i < 100; i++) {
        snprintf(b, sizeof b, "line %u", i);
        dcpx_lring_put(&r, b);
    }
    CHECK_EQ(r.total, 100);
    CHECK_EQ(dcpx_lring_kept(&r), DCPX_LRING_LINES);
    CHECK(!strcmp(dcpx_lring_get(&r, 0), "line 36"));
    CHECK(!strcmp(dcpx_lring_get(&r, 63), "line 99"));
    CHECK(dcpx_lring_get(&r, 64) == NULL);
}

TEST(lring_collapses_repeats_and_keeps_the_others)
{
    struct dcpx_lring r = {0};
    char b[32];

    CHECK_EQ(DCPX_LRING_LEN, 160);
    CHECK(!dcpx_lring_put(&r, "a"));
    CHECK(!dcpx_lring_put(&r, "flood"));
    for (u32 i = 0; i < 1000; i++)
        CHECK(dcpx_lring_put(&r, "flood"));
    CHECK_EQ(r.total, 1002);
    CHECK_EQ(dcpx_lring_kept(&r), 2);
    CHECK(!strcmp(dcpx_lring_get(&r, 0), "a"));
    CHECK(!strcmp(dcpx_lring_get(&r, 1), "flood (x1000)"));
    CHECK(!dcpx_lring_put(&r, "b")); /* a different line: stored, the repeat count stays with "flood" */
    CHECK(!strcmp(dcpx_lring_get(&r, 1), "flood (x1000)"));
    CHECK(!strcmp(dcpx_lring_get(&r, 2), "b"));
    CHECK(!dcpx_lring_put(&r, "flood")); /* not the newest: stored again */
    CHECK(!strcmp(dcpx_lring_get(&r, 3), "flood"));
    /* the slots wrap by stored lines only: 100 distinct lines, with repeats between, keep the last 64 */
    for (u32 i = 0; i < 100; i++) {
        snprintf(b, sizeof b, "line %u", i);
        dcpx_lring_put(&r, b);
        dcpx_lring_put(&r, b);
    }
    CHECK_EQ(dcpx_lring_kept(&r), DCPX_LRING_LINES);
    CHECK(!strcmp(dcpx_lring_get(&r, 0), "line 36 (x1)"));
    CHECK(!strcmp(dcpx_lring_get(&r, 63), "line 99 (x1)"));
    CHECK_EQ(r.total, 1004 + 200);
}

TEST(lring_repeat_compares_the_cut_line)
{
    struct dcpx_lring r = {0};
    char big[300], big2[300];

    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = 0;
    memcpy(big2, big, sizeof big);
    big2[250] = 'y'; /* differs only past the cut: the same ring line */
    CHECK(!dcpx_lring_put(&r, big));
    CHECK(dcpx_lring_put(&r, big2));
    CHECK_EQ(dcpx_lring_kept(&r), 1);
    CHECK_EQ(strlen(dcpx_lring_get(&r, 0)), DCPX_LRING_LEN - 1 + strlen(" (x1)"));
    big2[10] = 'y'; /* differs inside */
    CHECK(!dcpx_lring_put(&r, big2));
    CHECK_EQ(dcpx_lring_kept(&r), 2);
}

TEST(lring_cuts_a_long_line_and_stays_terminated)
{
    struct dcpx_lring r = {0};
    char big[300];

    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = 0;
    dcpx_lring_put(&r, big);
    CHECK_EQ(strlen(dcpx_lring_get(&r, 0)), DCPX_LRING_LEN - 1);
    dcpx_lring_put(&r, "short");
    CHECK(!strcmp(dcpx_lring_get(&r, 1), "short"));
}

/* ---- W2c step 1: the no-wait iBoot-interface post (dcpx_ib_post, src/dcpx/dcpx.c) ----
 * dcpx.c itself is not linked here (it drives the mailbox); what decides its behaviour is pure and lives in dcpx_proto.c: the allowlist and the
 * OOB / inline choice. The frame is dcpzc_ib_payload + dcpzc_frame_cmd_* exactly as dcpx_mode's ib_cmd builds it (checked below with the same builders). */

TEST(ib_post_allows_only_ops_2_to_6_and_the_three_swap_ops)
{
    /* W3 guard item G-3: the allowlist grows by exactly 0xf, 0x10, 0x12 */
    for (u32 op = 0; op < 0x40; op++)
        CHECK_EQ(dcpx_ib_op_ok(op), (op >= 2 && op <= 6) || op == 0xf || op == 0x10 || op == 0x12);
    CHECK(dcpx_ib_op_ok(DCPZC_OP_SET_POWER));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_GET_HPD));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_GET_TIMING));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_GET_COLOR));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_SET_MODE));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_SWAP_BEGIN)); /* 0xf */
    CHECK(dcpx_ib_op_ok(DCPZC_OP_SET_LAYER));
    CHECK(dcpx_ib_op_ok(DCPZC_OP_SWAP_END));
    /* everything else stays refused */
    CHECK(!dcpx_ib_op_ok(DCPZC_OP_SWAP_TS));   /* 0x11 */
    CHECK(!dcpx_ib_op_ok(DCPZC_OP_SWAP_WAIT)); /* 0x13 */
    CHECK(!dcpx_ib_op_ok(DCPZC_OP_SET_PROPERTY)); /* 0xb */
    CHECK(!dcpx_ib_op_ok(DCPZC_OP_GET_PROPERTY)); /* 0xc */
    CHECK(!dcpx_ib_op_ok(0));
    CHECK(!dcpx_ib_op_ok(1));
    CHECK(!dcpx_ib_op_ok(7));
    CHECK(!dcpx_ib_op_ok(0xffffffffu));
}

TEST(ib_post_bodies_of_the_swap_ops)
{
    static const u8 zero12[12], nz[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    u8 b[48] = {0};

    CHECK(dcpx_ib_body_ok(DCPX_IB_SWAP_BEGIN, NULL, 0));
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SWAP_BEGIN, b, 4));
    CHECK(dcpx_ib_body_ok(DCPX_IB_SWAP_END, zero12, 12));
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SWAP_END, nz, 12)); /* only the zero body (the commit) */
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SWAP_END, zero12, 11));
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SWAP_END, zero12, 13));
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SWAP_END, NULL, 12));
    /* set_layer is never posted from a caller's bytes (dcpx_ib_post_layer builds it) */
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SET_LAYER, b, 0xd8));
    CHECK(!dcpx_ib_body_ok(DCPX_IB_SET_LAYER, NULL, 0));
    /* the refused ops stay refused whatever the body */
    CHECK(!dcpx_ib_body_ok(DCPZC_OP_SWAP_TS, b, 8));
    CHECK(!dcpx_ib_body_ok(DCPZC_OP_SWAP_WAIT, b, 16));
    CHECK(!dcpx_ib_body_ok(DCPZC_OP_SET_PROPERTY, b, 12));
    /* ops 2..6: no body rule here (unchanged) */
    for (u32 op = 2; op <= 6; op++)
        CHECK(dcpx_ib_body_ok(op, b, 0));
}

TEST(ib_wait_body_is_the_poll_form_only)
{
    u32 b[4] = {9, 9, 9, 9};

    CHECK_EQ(dcpx_ib_wait_body(0, b), -1); /* no id, no question */
    CHECK_EQ(b[2], 9);
    CHECK_EQ(dcpx_ib_wait_body(77, b), 0);
    CHECK_EQ(b[0], 0);
    CHECK_EQ(b[1], 77);
    CHECK_EQ(b[2], 0x80000001u); /* bit 31: never the form that sleeps in the DCP */
    CHECK_EQ(b[3], 0);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_SWAP_WAIT), 0);
}

TEST(ib_post_swap_frames_equal_dcp_zcs_builders)
{
    u8 pay[0x100], lay[0x100], zero[12] = {0};
    u32 n;

    /* swap_begin: header only, OOB (dcp_zc: ib_cmd(SWAP_BEGIN, NULL, 0, true)) */
    n = dcpzc_ib_payload(pay, sizeof pay, DCPX_IB_SWAP_BEGIN, NULL, 0);
    CHECK_EQ(n, 16);
    CHECK_EQ(ld32(pay), 0xf);
    CHECK_EQ(dcpx_ib_op_oob(DCPX_IB_SWAP_BEGIN), 1);
    /* swap_end: header + 12 zero bytes, inline */
    n = dcpzc_ib_payload(pay, sizeof pay, DCPX_IB_SWAP_END, zero, sizeof zero);
    CHECK_EQ(n, 16 + 12);
    CHECK_EQ(ld32(pay), 0x12);
    CHECK_EQ(dcpx_ib_op_oob(DCPX_IB_SWAP_END), 0);
    /* set_layer: the 0xe8-byte v13_3 payload, inline */
    n = dcpzc_layer_v13_3(lay, sizeof lay, 0x10020000000ull, 1920, 1080, 7680, DCPZC_FMT_BGRA);
    CHECK_EQ(n, 0xe8);
    CHECK_EQ(ld32(lay), 0x10);
    CHECK_EQ(dcpx_ib_op_oob(DCPX_IB_SET_LAYER), 0);
    /* the OOB / inline choice of the first W2c ops did not move */
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_GET_HPD), 1);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_SET_MODE), 0);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_SWAP_TS), 0);
    for (u32 op = 0; op < 0x40; op++)
        CHECK_EQ(dcpx_ib_op_oob(op), (op >= 3 && op <= 5) || op == 0xf);
}

TEST(ib_post_oob_for_the_gets_inline_for_the_sets_as_dcpx_mode)
{
    /* dcpx_mode: GET_HPD / GET_TIMING / GET_COLOR oob = true; SET_POWER / SET_MODE oob = false */
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_GET_HPD), 1);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_GET_TIMING), 1);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_GET_COLOR), 1);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_SET_POWER), 0);
    CHECK_EQ(dcpx_ib_op_oob(DCPZC_OP_SET_MODE), 0);
}

TEST(ib_post_frames_are_the_ib_cmd_frames_for_each_op)
{
    u8 body[DCPX_MODE_BODY], pay[0x100], a[0x140], b[0x140];
    u32 on = 1;

    for (unsigned i = 0; i < sizeof body; i++)
        body[i] = (u8)(0x30 + i);
    for (u32 op = DCPZC_OP_SET_POWER; op <= DCPZC_OP_SET_MODE; op++) {
        const void *bd = op == DCPZC_OP_SET_POWER ? (const void *)&on : op == DCPZC_OP_SET_MODE ? (const void *)body : NULL;
        u32 bl = op == DCPZC_OP_SET_POWER ? sizeof on : op == DCPZC_OP_SET_MODE ? sizeof body : 0;
        u32 plen = dcpzc_ib_payload(pay, sizeof pay, op, bd, bl), n1, n2;

        CHECK_EQ(plen, 16 + bl);
        CHECK_EQ(ld32(pay), op);
        if (dcpx_ib_op_oob(op)) {
            n1 = dcpzc_frame_cmd_oob(a, sizeof a, 7, 3, 9, 0x1000, 0x2000, plen, pay, plen);
            n2 = dcpzc_frame_cmd_inline(b, sizeof b, 7, 3, 9, pay, plen);
            CHECK(n1 != n2); /* the OOB form carries the buffer addresses, not the payload */
        } else {
            n1 = dcpzc_frame_cmd_inline(a, sizeof a, 7, 3, 9, pay, plen);
            CHECK(n1 >= plen); /* the inline form carries the payload itself */
            n2 = n1;
            (void)n2;
        }
        CHECK(n1 != 0);
    }
}

/* ---- OB_DCPX_EDID: the CopyEDID frame and the reply parser (synthetic EDID, no monitor data) ---- */

/* n blocks: block 0 has the header, mfg bytes 0x11 0x22, product 0x33 0x44, ext count n - 1; every block sums to 0 */
static void synth_edid(u8 *e, u32 n)
{
    static const u8 h[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};

    memset(e, 0, n * 128);
    memcpy(e, h, 8);
    e[8] = 0x11;
    e[9] = 0x22;
    e[10] = 0x33;
    e[11] = 0x44;
    for (u32 b = 0; b < n; b++) {
        u8 sum = 0;

        if (b)
            e[b * 128] = 0x02; /* an extension tag */
        if (!b)
            e[126] = (u8)(n - 1);
        for (u32 k = 0; k < 127; k++)
            sum = (u8)(sum + e[b * 128 + k]);
        e[b * 128 + 127] = (u8)(0 - sum);
    }
}

/* a reply: rc, stated length, then `pre` bytes of prefix (an OSData-like blob) and the n EDID blocks at +0x70 */
static u32 synth_reply(u8 *rx, u32 cap, u32 rc, u32 pre, const u8 *edid, u32 elen, u32 stated)
{
    memset(rx, 0, cap);
    st32(rx + 0x50, rc);
    st32(rx + 0x60, stated);
    for (u32 i = 0; i < pre; i++)
        rx[0x70 + i] = (u8)(0xd3 + i); /* never the header: byte 1 of the pattern is 0xff, none of these runs 7 times */
    memcpy(rx + 0x70 + pre, edid, elen);
    return 0x70 + pre + elen;
}

TEST(edid_call_frame_is_exact)
{
    static u8 b[0x70 + DCPX_EDID_CAP + 8];

    memset(b, 0xee, sizeof b);
    CHECK_EQ(dcpx_edid_call(b, sizeof b, DCPX_EDID_CAP), 0x70 + DCPX_EDID_CAP);
    CHECK_EQ(ld32(b + 0x00), 0x00010000);
    CHECK_EQ(ld32(b + 0x04), 7);
    CHECK_EQ(ld32(b + 0x08), DCPX_EDID_CAP + 0x30);
    CHECK_EQ(ld32(b + 0x0c), 0x69706378);
    CHECK_EQ(ld32(b + 0x40), DCPX_EDID_CAP);
    for (u32 k = 0x10; k < 0x70 + DCPX_EDID_CAP; k++)
        if (!(k >= 0x40 && k < 0x44) && b[k])
            CHECK_EQ(k, 0); /* everything but the cap word is zero */
    CHECK_EQ(b[0x70 + DCPX_EDID_CAP], 0xee); /* nothing past the frame */
    CHECK_EQ(dcpx_edid_call(b, 0x70 + DCPX_EDID_CAP - 1, DCPX_EDID_CAP), 0);
    CHECK_EQ(dcpx_edid_call(b, sizeof b, 0), 0);
}

TEST(edid_parse_header_at_offset_zero)
{
    static u8 rx[0x2000], out[DCPX_EDID_MAX], e[256];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 2);
    len = synth_reply(rx, sizeof rx, 0, 0, e, 256, 256);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_OK);
    CHECK_EQ(i.off, 0);
    CHECK_EQ(i.blocks, 2);
    CHECK_EQ(i.want, 2);
    CHECK_EQ(i.bad_mask, 0);
    CHECK_EQ(i.mfg, 0x1122);
    CHECK_EQ(i.prod, 0x4433);
    CHECK(!memcmp(out, e, 256));
}

TEST(edid_parse_header_behind_a_16_byte_prefix)
{
    static u8 rx[0x2000], out[DCPX_EDID_MAX], e[384];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 3);
    len = synth_reply(rx, sizeof rx, 0, 16, e, 384, 16 + 384);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_OK);
    CHECK_EQ(i.off, 16);
    CHECK_EQ(i.blocks, 3);
    CHECK_EQ(i.dlen, 400);
    CHECK(!memcmp(out, e, 384));
}

TEST(edid_parse_absent_short_rc_and_nodata)
{
    static u8 rx[0x400], out[DCPX_EDID_MAX], e[128];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 1);
    e[1] = 0xfe; /* not a header */
    len = synth_reply(rx, sizeof rx, 0, 8, e, 128, 136);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_NOHDR);
    CHECK_EQ(dcpx_edid_parse(rx, 0x6f, out, &i), DCPX_EDID_SHORT);
    synth_edid(e, 1);
    len = synth_reply(rx, sizeof rx, 0xe00002c2, 0, e, 128, 128);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_RC);
    CHECK_EQ(i.rc, 0xe00002c2);
    len = synth_reply(rx, sizeof rx, 0, 0, e, 128, 0);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_NODATA);
    len = synth_reply(rx, sizeof rx, 0, 0, e, 128, 5); /* stated length shorter than the pattern */
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_NOHDR);
}

TEST(edid_parse_truncated_keeps_whole_blocks)
{
    static u8 rx[0x2000], out[DCPX_EDID_MAX], e[384];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 3);
    len = synth_reply(rx, sizeof rx, 0, 0, e, 384, 300); /* the stated length cuts block 2 */
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_TRUNC);
    CHECK_EQ(i.want, 3);
    CHECK_EQ(i.blocks, 2);
    CHECK_EQ(i.avail, 300);
    len = synth_reply(rx, sizeof rx, 0, 0, e, 100, 100); /* not even one block */
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_TRUNC);
    CHECK_EQ(i.blocks, 0);
    /* the stated length is longer than the reply buffer: capped by the bytes present */
    len = synth_reply(rx, 0x70 + 128, 0, 0, e, 128, 0x5000);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_TRUNC);
}

TEST(edid_parse_extension_count_is_capped_at_seven)
{
    static u8 rx[0x2000], out[DCPX_EDID_MAX + 128], e[255 * 128];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 9);
    e[126] = 255; /* a bogus count: 256 blocks asked for */
    {
        u8 sum = 0;

        for (u32 k = 0; k < 127; k++)
            sum = (u8)(sum + e[k]);
        e[127] = (u8)(0 - sum);
    }
    len = synth_reply(rx, sizeof rx, 0, 0, e, 9 * 128, 9 * 128);
    memset(out, 0x5a, sizeof out);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_OK);
    CHECK_EQ(i.want, 8);
    CHECK_EQ(i.blocks, 8);
    CHECK_EQ(out[DCPX_EDID_MAX], 0x5a); /* never past 1024 bytes */
}

TEST(edid_parse_reports_bad_block_sums_in_a_mask)
{
    static u8 rx[0x2000], out[DCPX_EDID_MAX], e[384];
    struct dcpx_edid_info i;
    u32 len;

    synth_edid(e, 3);
    e[128 + 5] ^= 1; /* block 1 */
    e[2 * 128 + 127] ^= 0x80; /* block 2 */
    len = synth_reply(rx, sizeof rx, 0, 0, e, 384, 384);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_OK);
    CHECK_EQ(i.bad_mask, 6);
    e[128 + 5] ^= 1;
    e[2 * 128 + 127] ^= 0x80;
    e[20] ^= 1; /* block 0 */
    len = synth_reply(rx, sizeof rx, 0, 0, e, 384, 384);
    CHECK_EQ(dcpx_edid_parse(rx, len, out, &i), DCPX_EDID_OK);
    CHECK_EQ(i.bad_mask, 1);
}
