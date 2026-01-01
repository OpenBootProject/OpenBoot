// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "fixtures.h"

struct rec { uint8_t id, state; int16_t x, y; };
/* record extents +12, +14 (u16 LE); frame() leaves them 0 = small contact. wh[i] = {+12, +14} of record i */
struct wh { uint16_t w, h; };

/* a 0x75 frame: header with timestamp and button, then n records */
static uint32_t frame(uint8_t *b, const struct rec *r, uint32_t n, int button)
{
    memset(b, 0, 38 + 30 * n);
    b[0] = 0x75;
    b[4] = 0x10;
    b[22] = (uint8_t)n;
    b[23] = (uint8_t)button;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *p = b + 38 + 30 * i;
        p[0] = r[i].id;
        p[1] = r[i].state;
        p[4] = (uint8_t)r[i].x; p[5] = (uint8_t)((uint16_t)r[i].x >> 8);
        p[6] = (uint8_t)r[i].y; p[7] = (uint8_t)((uint16_t)r[i].y >> 8);
    }
    return 38 + 30 * n;
}

static int build(struct obhid_ptp *p, const struct rec *r, uint32_t n, int button, uint8_t *out)
{
    uint8_t b[38 + 30 * 8];
    return obhid_ptp_build(p, b, frame(b, r, n, button), out, 40);
}

static void ptp_mode(struct obhid_ptp *p)
{
    uint8_t set[2] = {OBHID_RID_INPUT_MODE, 3};
    obhid_ptp_init(p);
    CHECK_EQ(obhid_feature_set(p, set, 2), 0);
}

/* finger i of report 3 */
#define TIP(o, i)  (((o)[1 + 6 * (i)] >> 1) & 1)
#define CID(o, i)  ((o)[2 + 6 * (i)])
#define FX(o, i)   ((o)[3 + 6 * (i)] | (o)[4 + 6 * (i)] << 8)
#define FY(o, i)   ((o)[5 + 6 * (i)] | (o)[6 + 6 * (i)] << 8)
#define COUNT(o)   ((o)[33])

TEST(test_ptp_fixture_frames)
{
    struct obhid_ptp p;
    uint8_t out[40];
    int prev = 0;

    ptp_mode(&p);
    for (int i = 0; i < FX_TOUCH_N; i++) {
        const uint8_t *b = fx_touch[i].data;
        int active = 0;
        for (int k = 0; k < b[22]; k++)
            active += b[38 + 30 * k + 1] >= 3 && b[38 + 30 * k + 1] <= 5;   /* the firmware's touching set */
        if (active > OBHID_PTP_CONTACTS)
            active = OBHID_PTP_CONTACTS;
        int rc = obhid_ptp_build(&p, b, fx_touch[i].len, out, sizeof out);
        if (rc == 0) {
            CHECK_EQ(active + prev, 0);   /* silent only when nothing is down and nothing arrives */
            continue;
        }
        int tips = 0;
        CHECK_EQ(rc, 35);
        CHECK(COUNT(out) <= OBHID_PTP_CONTACTS);
        for (int k = 0; k < COUNT(out); k++)
            tips += TIP(out, k);
        CHECK(tips <= active);   /* a capture gap can leave a stale id that holds a slot for one frame */
        prev = tips;
    }
}

TEST(test_ptp_xy_map)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec lo = {1, 4, -7456, 9283}, hi = {1, 4, 7924, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &lo, 1, 0, out), 35);
    CHECK_EQ(FX(out, 0), 0);
    CHECK_EQ(FY(out, 0), 0);
    CHECK_EQ(build(&p, &hi, 1, 0, out), 35);
    CHECK_EQ(FX(out, 0), 15380);
    CHECK_EQ(FY(out, 0), 9283);
    CHECK_EQ(out[0], 3);
    CHECK_EQ(out[1] & 0x03, 3);   /* confidence + tip */
    CHECK_EQ(out[31] | out[32] << 8, 0x10 * 10);
}

TEST(test_ptp_clamp)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r[4] = {{1, 4, -8000, 0}, {2, 4, 9000, 0}, {3, 4, 0, -500}, {4, 4, 0, 9500}};

    ptp_mode(&p);
    CHECK_EQ(build(&p, r, 4, 0, out), 35);
    CHECK_EQ(FX(out, 0), 0);
    CHECK_EQ(FX(out, 1), 15380);
    CHECK_EQ(FY(out, 2), 9426);
    CHECK_EQ(FY(out, 3), 0);
}

TEST(test_ptp_lift_reported_once)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec down = {1, 4, 0, 0}, lift = {1, 7, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &down, 1, 0, out), 35);
    CHECK_EQ(TIP(out, 0), 1);
    CHECK_EQ(build(&p, &lift, 1, 0, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(TIP(out, 0), 0);
    CHECK_EQ(build(&p, &lift, 1, 0, out), 0);
}

TEST(test_ptp_caps_five)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r[7];

    for (int i = 0; i < 7; i++)
        r[i] = (struct rec){(uint8_t)(i + 1), 4, 0, 0};
    ptp_mode(&p);
    CHECK_EQ(build(&p, r, 7, 0, out), 35);
    CHECK_EQ(COUNT(out), 5);
    CHECK_EQ(CID(out, 4), 5);
}

TEST(test_ptp_absent_contact_released)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r = {1, 4, 100, 200};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &r, 1, 0, out), 35);
    CHECK_EQ(build(&p, 0, 0, 0, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 1);
    CHECK_EQ(TIP(out, 0), 0);
    CHECK_EQ(build(&p, 0, 0, 0, out), 0);

    obhid_ptp_init(&p);   /* mouse mode: the n == 0 frame forgets the last position */
    CHECK_EQ(build(&p, &r, 1, 0, out), 6);
    CHECK_EQ(p.have_last, 1);
    CHECK_EQ(build(&p, 0, 0, 0, out), 6);
    CHECK_EQ(p.have_last, 0);
}

TEST(test_ptp_lost_lift_record)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec two[2] = {{1, 4, 0, 0}, {2, 4, 0, 0}}, only2 = {2, 4, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, two, 2, 0, out), 35);
    CHECK_EQ(build(&p, &only2, 1, 0, out), 35);
    CHECK_EQ(COUNT(out), 2);
    CHECK_EQ(CID(out, 0), 2);
    CHECK_EQ(TIP(out, 0), 1);
    CHECK_EQ(CID(out, 1), 1);
    CHECK_EQ(TIP(out, 1), 0);
    CHECK_EQ(build(&p, &only2, 1, 0, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 2);
}

TEST(test_ptp_button)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r = {1, 4, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &r, 1, 1, out), 35);
    CHECK_EQ(out[34], 1);
    CHECK_EQ(build(&p, &r, 1, 0, out), 35);
    CHECK_EQ(out[34], 0);
}

TEST(test_mouse_mode0)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec a = {1, 4, 100, 200}, b = {1, 4, 110, 185};

    obhid_ptp_init(&p);
    CHECK_EQ(build(&p, &a, 1, 1, out), 6);
    CHECK_EQ(out[0], 2);
    CHECK_EQ(out[1], 1);
    CHECK_EQ(out[2] | out[3] << 8, 0);   /* no motion on the first frame */
    CHECK_EQ(out[4] | out[5] << 8, 0);
    CHECK_EQ(build(&p, &b, 1, 0, out), 6);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(out[2], 10);                /* x right */
    CHECK_EQ(out[4], 15);                /* y down on screen is smaller device y */
}

TEST(test_feature_get_set)
{
    struct obhid_ptp p;
    uint8_t out[300], in[2];

    obhid_ptp_init(&p);
    CHECK_EQ(obhid_feature_get(&p, 4, out, sizeof out), 2);
    CHECK_EQ(out[1], 0x05);
    CHECK_EQ(obhid_feature_get(&p, 5, out, sizeof out), 257);
    CHECK_MEM(out + 1, obhid_ptphqa_blob, 256);
    CHECK_EQ(obhid_feature_get(&p, 5, out, 256), -1);
    CHECK_EQ(obhid_feature_get(&p, 6, out, sizeof out), 2);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(obhid_feature_get(&p, 8, out, sizeof out), 2);
    CHECK_EQ(out[1], 3);
    in[0] = 6; in[1] = 3;
    CHECK_EQ(obhid_feature_set(&p, in, 2), 0);
    CHECK_EQ(p.mode, 3);
    in[0] = 8; in[1] = 0xFD;
    CHECK_EQ(obhid_feature_set(&p, in, 2), 0);
    CHECK_EQ(p.sel, 1);
    CHECK_EQ(obhid_feature_get(&p, 1, out, sizeof out), -1);
    in[0] = 4;
    CHECK_EQ(obhid_feature_set(&p, in, 2), -1);
}

TEST(test_feature_input_mode_invalid_is_mouse)
{
    struct obhid_ptp p;
    uint8_t out[40], in[2] = {6, 7};
    struct rec r = {1, 4, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(obhid_feature_set(&p, in, 2), 0);
    CHECK_EQ(obhid_feature_get(&p, 6, out, sizeof out), 2);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(build(&p, &r, 1, 0, out), 6);
    CHECK_EQ(out[0], 2);
}

/* ---- Input Mode switch: every held contact and the button up once, then nothing until all contacts are up (C2) ---- */

TEST(test_ptp_all_up_mode3)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec two[2] = {{1, 4, 100, 200}, {2, 4, 300, 400}};
    struct rec lift1 = {1, 4, 0, 0}, touch3 = {3, 3, 50, 60};   /* state 3: state 1 is not touching (CU1-1) */

    ptp_mode(&p);
    CHECK_EQ(build(&p, two, 2, 1, out), 35);
    CHECK_EQ(out[34], 1);
    CHECK_EQ(p.button, 1);
    CHECK_EQ(p.last_scan, 0x10 * 10);
    memset(out, 0xEE, sizeof out);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 35);
    CHECK_EQ(out[0], 3);
    CHECK_EQ(out[1], 0x01);              /* Confidence 1, Tip 0 */
    CHECK_EQ(CID(out, 0), 1);
    CHECK_EQ(out[7], 0x01);
    CHECK_EQ(CID(out, 1), 2);
    CHECK_EQ(FX(out, 0) | FY(out, 0) | FX(out, 1) | FY(out, 1), 0);
    for (int i = 13; i < 31; i++)
        CHECK_EQ(out[i], 0);             /* contacts 2..4 unused */
    CHECK_EQ(out[31] | out[32] << 8, 0x10 * 10);   /* last Scan Time */
    CHECK_EQ(COUNT(out), 2);
    CHECK_EQ(out[34], 0);                /* button up */
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(p.button, 0);
    CHECK_EQ(p.have_last, 0);
    CHECK_EQ(p.wait_up, 1);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 0);   /* nothing held any more: no second report */
    /* a frame that still lists a touching record (here the lift-state 4 of id 1): nothing */
    CHECK_EQ(build(&p, &lift1, 1, 0, out), 0);
    CHECK_EQ(build(&p, two, 2, 1, out), 0);
    CHECK_EQ(p.wait_up, 1);
    CHECK_EQ(p.ndown, 0);
    /* a frame with no records clears the wait, reports nothing */
    CHECK_EQ(build(&p, NULL, 0, 0, out), 0);
    CHECK_EQ(p.wait_up, 0);
    /* the next touching frame is reported */
    CHECK_EQ(build(&p, &touch3, 1, 0, out), 35);
    CHECK_EQ(CID(out, 0), 3);
    CHECK_EQ(TIP(out, 0), 1);
    CHECK_EQ(COUNT(out), 1);
}

TEST(test_ptp_all_up_mode0)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r = {1, 4, 100, 200};
    static const uint8_t up[6] = {2, 0, 0, 0, 0, 0};

    obhid_ptp_init(&p);
    CHECK_EQ(build(&p, &r, 1, 1, out), 6);
    CHECK_EQ(p.button, 1);
    CHECK_EQ(p.ndown, 1);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 6);
    CHECK_MEM(out, up, 6);
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(p.button, 0);
    CHECK_EQ(p.have_last, 0);
    CHECK_EQ(p.wait_up, 1);
    CHECK_EQ(build(&p, &r, 1, 0, out), 0);   /* held back until a frame without a touching record */
}

TEST(test_ptp_all_up_nothing_held)
{
    struct obhid_ptp p;
    uint8_t out[40];

    ptp_mode(&p);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 0);
    CHECK_EQ(p.wait_up, 0);
    obhid_ptp_init(&p);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 0);
    CHECK_EQ(p.wait_up, 0);
}

TEST(test_ptp_all_up_button)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec down = {1, 4, 0, 0}, lift = {1, 7, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &down, 1, 1, out), 35);
    CHECK_EQ(build(&p, &lift, 1, 1, out), 35);   /* contact lifted, button still held */
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(p.button, 1);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 35);
    CHECK_EQ(out[0], 3);
    CHECK_EQ(COUNT(out), 0);
    CHECK_EQ(out[34], 0);
    CHECK_EQ(p.button, 0);
    CHECK_EQ(p.wait_up, 1);
}

TEST(test_ptp_all_up_cap_and_sel)
{
    struct obhid_ptp p;
    uint8_t out[40], in[2] = {OBHID_RID_FUNC_SWITCH, 2};   /* Selective Reporting: button only */
    struct rec r = {1, 4, 0, 0};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &r, 1, 0, out), 35);
    CHECK_EQ(obhid_ptp_all_up(&p, out, 34), -1);   /* too small: nothing changes */
    CHECK_EQ(p.ndown, 1);
    CHECK_EQ(p.wait_up, 0);
    CHECK_EQ(obhid_feature_set(&p, in, 2), 0);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 35);
    CHECK_EQ(COUNT(out), 0);                       /* surface reporting off, as build_ptp */
    CHECK_EQ(out[1], 0);
}

/* build with explicit extents */
static int buildw(struct obhid_ptp *p, const struct rec *r, const struct wh *e, uint32_t n, uint8_t *out)
{
    uint8_t b[38 + 30 * 8];
    uint32_t len = frame(b, r, n, 0);

    for (uint32_t i = 0; i < n; i++) {
        uint8_t *q = b + 38 + 30 * i;
        q[12] = (uint8_t)e[i].w; q[13] = (uint8_t)(e[i].w >> 8);
        q[14] = (uint8_t)e[i].h; q[15] = (uint8_t)(e[i].h >> 8);
    }
    return obhid_ptp_build(p, b, len, out, 40);
}

#define CONF(o, i) ((o)[1 + 6 * (i)] & 1)
#define FLAGS(o, i) ((o)[1 + 6 * (i)] & 3)
#define MDX(o) ((int16_t)((o)[2] | (o)[3] << 8))
#define MDY(o) ((int16_t)((o)[4] | (o)[5] << 8))

TEST(test_ptp_conf_fixtures)
{
    struct obhid_ptp p;
    uint8_t out[40];

    ptp_mode(&p);
    for (int i = 0; i < FX_TOUCH_N; i++) {
        const uint8_t *b = fx_touch[i].data;

        for (int k = 0; k < b[22]; k++)   /* G4§3.4: captured axes stay <= 1627 */
            CHECK((b[38 + 30 * k + 12] | b[38 + 30 * k + 13] << 8) <= 1627 &&
                  (b[38 + 30 * k + 14] | b[38 + 30 * k + 15] << 8) <= 1627);
        if (obhid_ptp_build(&p, b, fx_touch[i].len, out, sizeof out) == 35)
            for (int k = 0; k < COUNT(out); k++)
                CHECK_EQ(CONF(out, k), 1);
    }
}

TEST(test_ptp_conf_palm_sticky)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r1 = {1, 4, 0, 0}, lift = {1, 7, 0, 0}, r2 = {2, 4, 0, 0};
    struct wh big = {3000, 0}, small = {900, 0};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, &r1, &big, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x02);
    CHECK_EQ(buildw(&p, &r1, &small, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x02);
    CHECK_EQ(buildw(&p, &lift, &small, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x00);
    CHECK_EQ(buildw(&p, &r2, &small, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x03);
}

TEST(test_ptp_conf_boundary)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r[4] = {{1, 4, 0, 0}, {2, 4, 0, 0}, {3, 4, 0, 0}, {4, 4, 0, 0}};
    struct wh e[4] = {{2500, 0}, {2501, 0}, {0, 2501}, {2500, 2500}};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, r, e, 4, out), 35);
    CHECK_EQ(CONF(out, 0), 1);
    CHECK_EQ(CONF(out, 1), 0);
    CHECK_EQ(CONF(out, 2), 0);
    CHECK_EQ(CONF(out, 3), 1);
}

TEST(test_ptp_conf_mouse_ignores_palm)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec a[2] = {{1, 4, 100, 100}, {2, 4, 500, 500}};
    struct rec b[2] = {{1, 4, 140, 160}, {2, 4, 510, 530}};
    struct rec pa = {1, 4, 300, 300}, pb = {1, 4, 350, 380};
    struct wh e[2] = {{3000, 0}, {900, 0}};

    obhid_ptp_init(&p);
    CHECK_EQ(buildw(&p, a, e, 2, out), 6);
    CHECK_EQ(MDX(out), 0);
    CHECK_EQ(buildw(&p, b, e, 2, out), 6);
    CHECK_EQ(MDX(out), 10);    /* follows id 2 only */
    CHECK_EQ(MDY(out), -30);
    CHECK_EQ(buildw(&p, &pa, e, 1, out), 6);   /* palm alone: no motion */
    CHECK_EQ(MDX(out), 0);
    CHECK_EQ(buildw(&p, &pb, e, 1, out), 6);
    CHECK_EQ(MDX(out), 0);
    CHECK_EQ(MDY(out), 0);
}

TEST(test_ptp_conf_all_up_keeps)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r[2] = {{1, 4, 0, 0}, {2, 4, 0, 0}};
    struct wh e[2] = {{3000, 0}, {900, 0}};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, r, e, 2, out), 35);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x00);   /* palm stays Confidence 0 */
    CHECK_EQ(FLAGS(out, 1), 0x01);
}

/* slot index of the contact id in a report, or -1 */
static int slot_of(const uint8_t *o, uint8_t id)
{
    for (int i = 0; i < COUNT(o); i++)
        if (CID(o, i) == id)
            return i;
    return -1;
}

/* The device's usual lift is absence from the next frame: the palm's lift keeps Confidence 0 (review M1). */
TEST(test_ptp_conf_palm_absent_lift)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec one = {1, 4, 0, 0}, none[1] = {{0}};
    struct wh big = {3000, 0};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, &one, &big, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x02);
    CHECK_EQ(build(&p, none, 0, 0, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 1);
    CHECK_EQ(FLAGS(out, 0), 0x00);

    ptp_mode(&p);
    struct rec two[2] = {{1, 4, 0, 0}, {2, 4, 0, 0}}, only2 = {2, 4, 0, 0};
    struct wh e[2] = {{3000, 0}, {900, 0}}, e2 = {900, 0};

    CHECK_EQ(buildw(&p, two, e, 2, out), 35);
    CHECK_EQ(buildw(&p, &only2, &e2, 1, out), 35);
    CHECK_EQ(COUNT(out), 2);
    CHECK(slot_of(out, 1) >= 0 && slot_of(out, 2) >= 0);
    CHECK_EQ(FLAGS(out, slot_of(out, 1)), 0x00);
    CHECK_EQ(FLAGS(out, slot_of(out, 2)), 0x03);
}

/* down_remove moves the confidence flag with the contact id (review M2). */
TEST(test_ptp_conf_remove_shifts)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec f1[2] = {{1, 4, 0, 0}, {2, 4, 0, 0}};
    struct rec f2[2] = {{1, 7, 0, 0}, {2, 4, 0, 0}};
    struct rec f3 = {2, 4, 0, 0};
    struct wh e1[2] = {{3000, 0}, {900, 0}}, e2[2] = {{900, 0}, {900, 0}}, e3 = {900, 0};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, f1, e1, 2, out), 35);
    CHECK_EQ(FLAGS(out, slot_of(out, 1)), 0x02);
    CHECK_EQ(FLAGS(out, slot_of(out, 2)), 0x03);
    CHECK_EQ(buildw(&p, f2, e2, 2, out), 35);
    CHECK(slot_of(out, 1) >= 0 && slot_of(out, 2) >= 0);
    CHECK_EQ(FLAGS(out, slot_of(out, 1)), 0x00);
    CHECK_EQ(FLAGS(out, slot_of(out, 2)), 0x03);
    CHECK_EQ(buildw(&p, &f3, &e3, 1, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 2);
    CHECK_EQ(FLAGS(out, 0), 0x03);
}

/* ---- CU1-1: Tip only for the firmware's touching states 3, 4, 5 (mtp_rtkit 0x10088ec-0x10088f8); a held contact listed
 * in any other state lifts ---- */

static int build_rec(struct obhid_ptp *p, uint8_t id, uint8_t state, int16_t x, int16_t y, uint8_t *out)
{
    struct rec r = {id, state, x, y};
    return build(p, &r, 1, 0, out);
}

TEST(test_ptp_tip_states)
{
    struct obhid_ptp p;
    uint8_t out[40];

    ptp_mode(&p);
    CHECK_EQ(build_rec(&p, 1, 1, 10, 20, out), 0);   /* created, not past the touch threshold */
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(build_rec(&p, 1, 2, 10, 20, out), 0);
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(build_rec(&p, 1, 6, 10, 20, out), 0);   /* released and not held */
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(build_rec(&p, 1, 3, 10, 20, out), 35);
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 1);
    CHECK_EQ(FLAGS(out, 0), 0x03);
    CHECK_EQ(build_rec(&p, 1, 4, 10, 20, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x03);
    CHECK_EQ(build_rec(&p, 1, 5, 10, 20, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x03);
    CHECK_EQ(build_rec(&p, 1, 6, 10, 20, out), 35);  /* released earlier and still tracked: the held contact lifts */
    CHECK_EQ(COUNT(out), 1);
    CHECK_EQ(CID(out, 0), 1);
    CHECK_EQ(FLAGS(out, 0), 0x01);                   /* Tip 0, Confidence 1 */
    CHECK_EQ(p.ndown, 0);
    CHECK_EQ(build_rec(&p, 1, 3, 10, 20, out), 35);  /* re-press with the same id */
    CHECK_EQ(FLAGS(out, 0), 0x03);
    CHECK_EQ(p.ndown, 1);
}

TEST(test_ptp_held_listed_lifts)
{
    static const uint8_t states[] = {0, 1, 2, 6, 7};
    struct obhid_ptp p;
    uint8_t out[40];

    for (unsigned i = 0; i < sizeof states; i++) {
        ptp_mode(&p);
        CHECK_EQ(build_rec(&p, 1, 4, 100, 200, out), 35);
        CHECK_EQ(TIP(out, 0), 1);
        CHECK_EQ(build_rec(&p, 1, states[i], 111, 222, out), 35);
        CHECK_EQ(COUNT(out), 1);
        CHECK_EQ(CID(out, 0), 1);
        CHECK_EQ(FLAGS(out, 0), 0x01);
        CHECK_EQ(FX(out, 0), 111 + 7456);            /* the record's own x/y */
        CHECK_EQ(FY(out, 0), 9283 - 222);
        CHECK_EQ(p.ndown, 0);
        CHECK_EQ(build(&p, NULL, 0, 0, out), 0);     /* n = 0 next: nothing more */
    }
}

TEST(test_ptp_held_listed_lift_keeps_nc)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r = {1, 4, 0, 0}, l = {1, 6, 0, 0};
    struct wh big = {3000, 0}, small = {900, 0};

    ptp_mode(&p);
    CHECK_EQ(buildw(&p, &r, &big, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x02);                   /* non-confident Tip */
    CHECK_EQ(buildw(&p, &l, &small, 1, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x00);                   /* stored Confidence 0, Tip 0 */
    CHECK_EQ(p.ndown, 0);
}

TEST(test_ptp_wait_up_fw_set)
{
    struct obhid_ptp p;
    uint8_t out[40];
    struct rec r = {1, 4, 0, 0}, a[2] = {{1, 1, 0, 0}, {2, 6, 0, 0}}, n3 = {3, 3, 5, 6};

    ptp_mode(&p);
    CHECK_EQ(build(&p, &r, 1, 0, out), 35);
    CHECK_EQ(obhid_ptp_all_up(&p, out, sizeof out), 35);
    CHECK_EQ(p.wait_up, 1);
    CHECK_EQ(build(&p, a, 2, 0, out), 0);            /* states 1 and 6 are not touching: the wait ends */
    CHECK_EQ(p.wait_up, 0);
    CHECK_EQ(build(&p, &n3, 1, 0, out), 35);
    CHECK_EQ(TIP(out, 0), 1);
    CHECK_EQ(CID(out, 0), 3);
}

TEST(test_ptp_fixture_no_hover_tip)
{
    struct obhid_ptp p;
    uint8_t out[40];
    static const int idx[] = {0, 4, 6};

    ptp_mode(&p);
    for (unsigned i = 0; i < sizeof idx / sizeof idx[0]; i++) {
        CHECK(fx_touch[idx[i]].data[22] >= 1);
        CHECK_EQ(fx_touch[idx[i]].data[38 + 1], 1);  /* a record in state 1 */
        CHECK_EQ(obhid_ptp_build(&p, fx_touch[idx[i]].data, fx_touch[idx[i]].len, out, sizeof out), 0);
        CHECK_EQ(p.ndown, 0);
    }
}

/* CU1-2: one record 1/state 4 with record +2, +3, +12, +14 set as given (layout: MTP firmware serializer 0x10191e4) */
static int build_raw(struct obhid_ptp *p, uint8_t cls, uint8_t side, uint16_t a12, uint16_t a14, uint8_t *out)
{
    uint8_t b[38 + 30];
    struct rec r = {1, 4, 0, 0};
    uint32_t n = frame(b, &r, 1, 0);
    uint8_t *q = b + 38;

    q[2] = cls; q[3] = side;
    q[12] = (uint8_t)a12; q[13] = (uint8_t)(a12 >> 8);
    q[14] = (uint8_t)a14; q[15] = (uint8_t)(a14 >> 8);
    return obhid_ptp_build(p, b, n, out, 40);
}

/* +12 = 0x9C40 is read unsigned (40000 > 2500 -> non-confident). A signed reader sees -25536 and turns confident. */
TEST(test_ptp_axis_unsigned)
{
    struct obhid_ptp p;
    uint8_t out[40];

    ptp_mode(&p);
    CHECK_EQ(build_raw(&p, 0, 0, 0x9C40, 0, out), 35);
    CHECK_EQ(FLAGS(out, 0), 0x02);
    ptp_mode(&p);
    CHECK_EQ(build_raw(&p, 0, 0, 0, 0x9C40, out), 35);   /* the +14 axis too */
    CHECK_EQ(FLAGS(out, 0), 0x02);
}

/* Confidence does not read the firmware's class (+2) or side (+3) bytes (design Ruling, Q-R1-A (e) / Q-R1-B) */
TEST(test_ptp_conf_ignores_fw_class)
{
    static const uint8_t cls[] = {0, 1, 2, 7, 10, 12, 13, 14};
    static const uint8_t side[] = {0, 1, 0xff};
    struct obhid_ptp p;
    uint8_t out[40];

    for (unsigned i = 0; i < sizeof cls; i++)
        for (unsigned j = 0; j < sizeof side; j++) {
            ptp_mode(&p);
            CHECK_EQ(build_raw(&p, cls[i], side[j], 900, 800, out), 35);
            CHECK_EQ(FLAGS(out, 0), 0x03);
            ptp_mode(&p);
            CHECK_EQ(build_raw(&p, cls[i], side[j], 2501, 800, out), 35);
            CHECK_EQ(FLAGS(out, 0), 0x02);
        }
}

static int find_cid(const uint8_t *out, uint8_t id)
{
    for (int k = 0; k < (int)COUNT(out); k++)
        if (CID(out, k) == id)
            return k;
    return -1;
}

/* The captured class-12 click contacts (record +2 == 12, state 4, small axes) are confident: class 12 is the MTP
 * tracker's default partner class, not a palm test (mtp_rtkit 0x1007978-0x1007a10; design amendment round 2, U2-f/U2-g). */
TEST(test_ptp_fixture_class12_confident)
{
    static const unsigned fi[] = {1, 2, 20, 21, 42};
    static const uint8_t id[] = {1, 1, 8, 8, 9};
    static const unsigned rec[] = {0, 0, 0, 0, 3};
    static const unsigned w[] = {1124, 1089, 1099, 1087, 822};
    static const unsigned h[] = {849, 850, 764, 749, 583};
    struct obhid_ptp p;
    uint8_t out[40];

    for (unsigned n = 0; n < 5; n++) {
        const uint8_t *r = fx_touch[fi[n]].data + 38 + 30 * rec[n];

        if (n == 0 || n == 2 || n == 3 || n == 4)
            ptp_mode(&p);
        CHECK_EQ(r[0], id[n]);
        CHECK_EQ(r[1], 4);
        CHECK_EQ(r[2], 12);
        CHECK_EQ(r[12] | r[13] << 8, (int)w[n]);
        CHECK_EQ(r[14] | r[15] << 8, (int)h[n]);
        CHECK_EQ(obhid_ptp_build(&p, fx_touch[fi[n]].data, fx_touch[fi[n]].len, out, sizeof out), 35);
        int k = find_cid(out, id[n]);
        CHECK(k >= 0);
        if (k >= 0)
            CHECK_EQ(out[1 + 6 * k], 0x03);
        if (fi[n] == 1 || fi[n] == 20)
            CHECK_EQ(out[34], 1);
    }
}
