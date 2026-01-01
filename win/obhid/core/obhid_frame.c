// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DockChannel RX framer (E§1.2). A frame is header (8, 0x12, size, seq, iface, 0), size payload bytes padded to 4, then the
 * checksum word. Bad input never stops the framer: it drops words up to the next possible header and rescans what it holds. */
#include <string.h>
#include "obhid.h"

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint32_t obhid_csum(const uint8_t *p, uint32_t len)
{
    uint32_t s = 0;
    for (uint32_t i = 0; i + 4 <= len; i += 4)
        s += le32(p + i);
    return 0xffffffffu - s;
}

/* Drop words from the front up to the next word that could start a header (never the first one). */
static void drop_to_next_header(struct obhid_rx *rx, struct obhid_diag *d)
{
    uint32_t skip = 4;
    while (skip < rx->have && !(rx->buf[skip] == 8 && rx->buf[skip + 1] == 0x12))
        skip += 4;
    for (uint32_t i = skip; i < rx->have; i++)
        rx->buf[i - skip] = rx->buf[i];
    rx->have -= skip;
    rx->need = 0;
    d->resync_words += skip / 4;
}

int obhid_rx_word(struct obhid_rx *rx, uint32_t w, struct obhid_diag *d)
{
    int resynced = 0;

    /* the frame returned by the last call is still at the front: remove it, keep what follows */
    if (rx->need != 0 && rx->have >= rx->need) {
        for (uint32_t i = rx->need; i < rx->have; i++)
            rx->buf[i - rx->need] = rx->buf[i];
        rx->have -= rx->need;
        rx->need = 0;
    }
    memcpy(rx->buf + rx->have, &w, 4);
    rx->have += 4;

    for (;;) {
        if (rx->have < 8)
            return resynced ? OBHID_RX_RESYNC : OBHID_RX_MORE;

        uint32_t size = rx->buf[2] | (uint32_t)rx->buf[3] << 8;
        if (rx->buf[0] != 8 || rx->buf[1] != 0x12 || size > OBHID_MAX_PAYLOAD) {
            d->rx_desync++;
            drop_to_next_header(rx, d);
            resynced = 1;
            continue;
        }
        rx->need = 8 + ((size + 3) & ~3u) + 4;
        if (rx->have < rx->need)
            return resynced ? OBHID_RX_RESYNC : OBHID_RX_MORE;

        if (obhid_csum(rx->buf, rx->need - 4) == le32(rx->buf + rx->need - 4)) {
            rx->iface = rx->buf[5];
            rx->size = size;
            return OBHID_RX_FRAME;
        }
        d->rx_badcsum++;
        drop_to_next_header(rx, d);
        resynced = 1;
    }
}
