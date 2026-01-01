// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "ui_mtp.h"
#include "fixtures.h"

/* A DockChannel RX frame carrying `payload` for `iface`: header, payload padded to 4, checksum. */
static uint32_t frame_of(uint8_t *o, uint8_t type, uint8_t iface, const uint8_t *payload, uint32_t size)
{
    uint32_t pad = (size + 3) & ~3u, total = 8 + pad;
    memset(o, 0, total + 4);
    o[0] = 8; o[1] = type; o[2] = (uint8_t)size; o[3] = (uint8_t)(size >> 8); o[5] = iface;
    memcpy(o + 8, payload, size);
    uint32_t c = obhid_csum(o, total);
    memcpy(o + total, &c, 4);
    return total + 4;
}

static uint32_t word_at(const uint8_t *p) { uint32_t w; memcpy(&w, p, 4); return w; }

static int feed(struct obhid_rx *rx, struct obhid_diag *d, const uint8_t *p, uint32_t len)
{
    int r = OBHID_RX_MORE;
    for (uint32_t i = 0; i < len; i += 4) {
        int x = obhid_rx_word(rx, word_at(p + i), d);
        if (x != OBHID_RX_MORE)
            r = x;
    }
    return r;
}

TEST(test_frame_csum_matches_el2)
{
    uint8_t out[128], body[40];
    for (int i = 0; i < 40; i++)
        body[i] = (uint8_t)(i * 7 + 1);
    uint32_t n = mtp_build_frame(out, 5, 2, 0x80, body, 40);
    CHECK_EQ(obhid_csum(out, n - 4), mtp_csum(out, n - 4));
    CHECK_EQ(obhid_csum(out, n - 4), word_at(out + n - 4));
}

TEST(test_frame_all_fixtures)
{
    struct obhid_rx rx; struct obhid_diag d;
    uint8_t f[8 + 2048 + 4];
    memset(&rx, 0, sizeof rx); memset(&d, 0, sizeof d);
    uint32_t frames = 0;
    const struct fx_report *sets[3] = {fx_keylog, fx_touch, fx_if0};
    const int n[3] = {FX_KEYLOG_N, FX_TOUCH_N, FX_IF0_N};
    for (int s = 0; s < 3; s++)
        for (int i = 0; i < n[s]; i++) {
            uint32_t len = frame_of(f, 0x12, sets[s][i].iface, sets[s][i].data, sets[s][i].len);
            CHECK_EQ(feed(&rx, &d, f, len), OBHID_RX_FRAME);
            CHECK_EQ(rx.iface, sets[s][i].iface);
            CHECK_EQ(rx.size, sets[s][i].len);
            CHECK_MEM(rx.buf + 8, sets[s][i].data, sets[s][i].len);
            frames++;
        }
    CHECK_EQ(frames, 114);
    CHECK_EQ(d.rx_desync, 0);
    CHECK_EQ(d.rx_badcsum, 0);
}

TEST(test_frame_resync_after_garbage)
{
    struct obhid_rx rx; struct obhid_diag d;
    uint8_t f[256], g[256], buf[1024];
    memset(&rx, 0, sizeof rx); memset(&d, 0, sizeof d);
    uint32_t n = 0;
    for (int i = 0; i < 13; i++, n += 4) {
        uint32_t w = 0xdeadbeef;
        memcpy(buf + n, &w, 4);
    }
    /* a frame cut off half way through its payload */
    uint32_t cut = frame_of(f, 0x12, 1, fx_touch[1].data, fx_touch[1].len);
    memcpy(buf + n, f, (cut - 4) / 2); n += (cut - 4) / 2 & ~3u;
    uint32_t a = frame_of(f, 0x12, 1, fx_touch[0].data, fx_touch[0].len);
    memcpy(buf + n, f, a); n += a;
    uint32_t b = frame_of(g, 0x12, 2, fx_keylog[0].data, fx_keylog[0].len);
    memcpy(buf + n, g, b); n += b;

    int frames = 0;
    for (uint32_t i = 0; i < n; i += 4)
        if (obhid_rx_word(&rx, word_at(buf + i), &d) == OBHID_RX_FRAME) {
            const struct fx_report *want = frames == 0 ? &fx_touch[0] : &fx_keylog[0];
            CHECK_EQ(rx.iface, want->iface);
            CHECK_EQ(rx.size, want->len);
            CHECK_MEM(rx.buf + 8, want->data, want->len);
            frames++;
        }
    CHECK_EQ(frames, 2);
    CHECK(d.rx_desync >= 1);
    CHECK(d.resync_words >= 13);
}

TEST(test_frame_oversize_rejected)
{
    struct obhid_rx rx; struct obhid_diag d;
    uint8_t f[8 + 2052 + 4], big[2052];
    memset(&rx, 0, sizeof rx); memset(&d, 0, sizeof d);
    memset(big, 0x5a, sizeof big);
    uint32_t len = frame_of(f, 0x12, 1, big, 2052);
    CHECK_EQ(feed(&rx, &d, f, len), OBHID_RX_RESYNC);
    CHECK(d.rx_desync >= 1);
    CHECK(rx.have <= sizeof rx.buf);
}

TEST(test_frame_tx_type_rejected)
{
    struct obhid_rx rx; struct obhid_diag d;
    uint8_t f[64];
    memset(&rx, 0, sizeof rx); memset(&d, 0, sizeof d);
    uint32_t len = frame_of(f, 0x11, 2, fx_keylog[0].data, fx_keylog[0].len);
    CHECK(feed(&rx, &d, f, len) != OBHID_RX_FRAME);
    CHECK(d.rx_desync >= 1);
}
