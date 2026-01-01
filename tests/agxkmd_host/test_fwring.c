// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_fwring.h"
#include "agx_fwinit.h"
#include "agx_irq.h"

/* Fake firmware producer: writes 0x48-byte entries into the bound records and advances header dword 8. */

static void (*real_clean)(agx_os *os, const void *va, size_t bytes);
static fake_os f;
static agx_dev dev;
static struct agx_fwinit fw;
static struct agx_fwring_set set;

static void setup(void)
{
    fake_os_init(&f);
    f.low_pa = 1;
    dev = (agx_dev){ .os = &f.os };
    fw = (struct agx_fwinit){ .role = 0 }; /* AU4-4: slot-2 VAs from the gart record bases (was gpu_va_base 0xf00000000) */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwring_bind(&set, &fw), AGX_OK);
}

static void teardown(void)
{
    agx_fwinit_free(&dev, &fw);
}

static uint8_t *t2p(unsigned e) { return (uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[e]; }

/* firmware posts one entry of 18 dwords into ring k at the current write index and publishes the new write index */
static void post(unsigned k, const uint32_t e[AGX_FWRING_DWORDS])
{
    struct agx_fwring *r = &set.ring[k];
    uint32_t w = r->hdr[8];

    memcpy((uint8_t *)r->data + (size_t)w * AGX_FWRING_ENTRY, e, AGX_FWRING_ENTRY);
    r->hdr[8] = (w + 1) % r->slots;
}

static void entry(uint32_t e[AGX_FWRING_DWORDS], uint32_t type)
{
    memset(e, 0, AGX_FWRING_ENTRY);
    e[0] = type;
    for (unsigned i = 6; i < AGX_FWRING_DWORDS; i++)
        e[i] = 0xe0000000u | (type << 8) | i; /* recognisable filler */
}

TEST(fwring_masks_and_slots_match_kb) {
    setup();
    /* D 27.3 literals: {mask, slots} per ring kind */
    CHECK_EQ(set.ring[AGX_FWR_EVENT].mask, 0x2a000ffd3ULL);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].slots, 0x100);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].mask, 0x20);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].slots, 0x200);
    CHECK_EQ(set.ring[AGX_FWR_STATS].mask, 0x15fff0000ULL);
    CHECK_EQ(set.ring[AGX_FWR_STATS].slots, 0x100);
    for (unsigned i = 0; i < AGX_FWRING_LOGS; i++) {
        CHECK_EQ(set.ring[AGX_FWR_LOG0 + i].mask, 0x4);
        CHECK_EQ(set.ring[AGX_FWR_LOG0 + i].slots, 0x100);
    }
    /* headers and records are the table-2 entries 16..24; the nine logs are contiguous in e17 (0x30 apart) and e21 (0x4800 apart) */
    CHECK(set.ring[AGX_FWR_EVENT].hdr == (volatile uint32_t *)t2p(16));
    CHECK(set.ring[AGX_FWR_EVENT].data == t2p(20));
    CHECK(set.ring[AGX_FWR_TRACE].hdr == (volatile uint32_t *)t2p(18));
    CHECK(set.ring[AGX_FWR_TRACE].data == t2p(23));
    CHECK(set.ring[AGX_FWR_STATS].hdr == (volatile uint32_t *)t2p(19));
    CHECK(set.ring[AGX_FWR_STATS].data == t2p(24));
    for (unsigned i = 0; i < AGX_FWRING_LOGS; i++) {
        CHECK(set.ring[AGX_FWR_LOG0 + i].hdr == (volatile uint32_t *)(t2p(17) + 0x30 * i));
        CHECK(set.ring[AGX_FWR_LOG0 + i].data == t2p(21) + 0x4800 * i);
    }
    /* the record areas hold exactly slots x 0x48 bytes (entry sizes of the fwinit table) */
    CHECK_EQ(agx_fwinit_t2[20].size, 0x100 * AGX_FWRING_ENTRY);
    CHECK_EQ(agx_fwinit_t2[21].size, AGX_FWRING_LOGS * 0x100 * AGX_FWRING_ENTRY);
    CHECK_EQ(agx_fwinit_t2[23].size, 0x200 * AGX_FWRING_ENTRY);
    CHECK_EQ(agx_fwinit_t2[24].size, 0x100 * AGX_FWRING_ENTRY);
    CHECK(agx_fwring_ready(&set));
    teardown();
}

TEST(fwring_bind_refuses_an_unallocated_fw_and_role_1) {
    struct agx_fwinit none;
    struct agx_fwring_set s;

    memset(&s, 0, sizeof(s)); /* bind returns before zeroing s on EINVAL; agx_fwring_ready reads it */
    memset(&none, 0, sizeof(none));
    CHECK_EQ(agx_fwring_bind(&s, &none), AGX_EINVAL);
    CHECK_EQ(agx_fwring_bind(&s, NULL), AGX_EINVAL);
    CHECK_EQ(agx_fwring_bind(NULL, &none), AGX_EINVAL);
    CHECK(!agx_fwring_ready(&s));
    setup();
    fw.role = 1;
    CHECK_EQ(agx_fwring_bind(&s, &fw), AGX_EUNRESOLVED);
    CHECK(!agx_fwring_ready(&s));
    fw.role = 0;
    teardown();
}

TEST(fwring_drains_all_four_kinds) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 7); post(AGX_FWR_EVENT, e);               /* channel error */
    entry(e, 5); post(AGX_FWR_TRACE, e);
    entry(e, 5); post(AGX_FWR_TRACE, e);
    entry(e, 16); post(AGX_FWR_STATS, e);              /* bit 16 of 0x15fff0000 */
    for (unsigned i = 0; i < AGX_FWRING_LOGS; i++) {
        entry(e, 2);
        post(AGX_FWR_LOG0 + i, e);
    }
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1 + 2 + 1 + AGX_FWRING_LOGS);
    CHECK_EQ(set.chan_errors, 1);
    CHECK_EQ(set.other, 2 + 1 + AGX_FWRING_LOGS);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].consumed, 1);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].consumed, 2);
    CHECK_EQ(set.ring[AGX_FWR_STATS].consumed, 1);
    for (unsigned k = 0; k < AGX_FWR_COUNT; k++) {
        CHECK_EQ(set.ring[k].proto_err, 0);
        CHECK_EQ(set.ring[k].hdr[0], set.ring[k].hdr[8]); /* every ring is empty again */
    }
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);          /* nothing more: idempotent */
    CHECK(agx_fwring_ready(&set));
    teardown();
}

TEST(fwring_stops_on_type_outside_mask_without_ack) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 1); post(AGX_FWR_EVENT, e);
    entry(e, 2); post(AGX_FWR_EVENT, e);   /* type 2 is not in 0x2a000ffd3 */
    entry(e, 4); post(AGX_FWR_EVENT, e);   /* behind the bad entry: must not be touched */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 1);  /* the first was acked, the bad one was not */
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.faults, 0);
    CHECK(!agx_fwring_ready(&set));
    CHECK(strstr(f.last_log, "fwring") != NULL);  /* the entry is logged */
    /* a stopped ring is not drained again and does not count again */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 1);
    teardown();
}

TEST(fwring_a_stopped_ring_does_not_stop_the_others) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 3); post(AGX_FWR_TRACE, e);   /* trace accepts only type 5 */
    entry(e, 2); post(AGX_FWR_LOG0 + 3, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK(set.ring[AGX_FWR_TRACE].stopped);
    CHECK(!set.ring[AGX_FWR_LOG0 + 3].stopped);
    CHECK_EQ(set.ring[AGX_FWR_LOG0 + 3].consumed, 1);
    teardown();
}

TEST(fwring_ack_stores_the_new_read_index) {
    uint32_t e[AGX_FWRING_DWORDS];
    struct agx_fwring *r;

    setup();
    r = &set.ring[AGX_FWR_EVENT];
    entry(e, 7); post(AGX_FWR_EVENT, e);
    entry(e, 7); post(AGX_FWR_EVENT, e);
    entry(e, 7); post(AGX_FWR_EVENT, e);
    CHECK_EQ(r->hdr[0], 0);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 3);
    CHECK_EQ(r->hdr[0], 3);                    /* read := read + 1 per entry, stored in header dword 0 */
    CHECK_EQ(r->hdr[8], 3);                    /* the write index is the firmware's: untouched */
    CHECK_EQ(r->hdr[4], 0);                    /* cfi (+0x10) is not ours either */
    /* the records stay as the firmware left them: the drain never writes one */
    CHECK_EQ(((const uint32_t *)r->data)[0], 7);
    CHECK_EQ(((const uint32_t *)(r->data + 2 * AGX_FWRING_ENTRY))[17], 0xe0000711u);
    teardown();
}

TEST(fwring_wraps_at_256_and_512) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    /* the event ring: advance both indices to 250, then 12 entries wrap through slot 255 -> 0 */
    set.ring[AGX_FWR_EVENT].hdr[0] = 250;
    set.ring[AGX_FWR_EVENT].hdr[8] = 250;
    for (unsigned i = 0; i < 12; i++) {
        entry(e, 7);
        e[6] = i;
        post(AGX_FWR_EVENT, e);
    }
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[8], 6);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 12);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 6);
    CHECK_EQ(set.chan_errors, 12);
    /* the trace ring has 512 slots: index 255 -> 256 does not wrap, 511 -> 0 does */
    set.ring[AGX_FWR_TRACE].hdr[0] = 510;
    set.ring[AGX_FWR_TRACE].hdr[8] = 510;
    for (unsigned i = 0; i < 4; i++) {
        entry(e, 5);
        post(AGX_FWR_TRACE, e);
    }
    CHECK_EQ(set.ring[AGX_FWR_TRACE].hdr[8], 2);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 4);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].hdr[0], 2);
    set.ring[AGX_FWR_TRACE].hdr[0] = 255;
    set.ring[AGX_FWR_TRACE].hdr[8] = 255;
    entry(e, 5);
    post(AGX_FWR_TRACE, e);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].hdr[8], 256);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].hdr[0], 256);
    CHECK_EQ(set.ring[AGX_FWR_TRACE].proto_err, 0);
    teardown();
}

TEST(fwring_a_full_ring_of_255_pending_entries_drains_in_one_call) {
    setup();
    /* a full ring: write one behind read, 255 pending */
    set.ring[AGX_FWR_EVENT].hdr[0] = 0;
    set.ring[AGX_FWR_EVENT].hdr[8] = 255;
    for (unsigned i = 0; i < 255; i++) {
        uint32_t e[AGX_FWRING_DWORDS];

        entry(e, 7);
        memcpy((uint8_t *)set.ring[AGX_FWR_EVENT].data + (size_t)i * AGX_FWRING_ENTRY, e, AGX_FWRING_ENTRY);
    }
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 255);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 255);
    teardown();
}

/* a firmware that keeps posting while the host drains (T15 L-1, final-review L-9): the clean after every ack publishes two new entries,
 * so the write index never reaches the read index and only the per-ring bound ends the drain */
static void busy_fw_clean(agx_os *os, const void *va, size_t bytes)
{
    struct agx_fwring *r = &set.ring[AGX_FWR_EVENT];

    (void)os; (void)va; (void)bytes;
    r->hdr[8] = (r->hdr[0] + 2u) % r->slots;
}

TEST(fwring_drain_is_bounded_at_slots_entries_per_ring) {
    setup();
    real_clean = f.os.dcache_clean;
    f.os.dcache_clean = busy_fw_clean;
    set.ring[AGX_FWR_EVENT].hdr[0] = 0;
    set.ring[AGX_FWR_EVENT].hdr[8] = 2;   /* data is all zero: type-0 entries are in the mask */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 256);   /* exactly slots, not "until empty" */
    f.os.dcache_clean = real_clean;
    CHECK_EQ(set.ring[AGX_FWR_EVENT].consumed, 256);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 0);   /* 256 acks wrap the read index back to 0 */
    CHECK(!set.ring[AGX_FWR_EVENT].stopped);
    teardown();
}

TEST(fwring_stops_on_a_write_index_beyond_slots) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 7); post(AGX_FWR_EVENT, e);
    set.ring[AGX_FWR_EVENT].hdr[8] = 256;  /* firmware wrote an index >= slots */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 0);  /* nothing acked, nothing read out of range */
    CHECK_EQ(set.chan_errors, 0);
    CHECK(!agx_fwring_ready(&set));
    teardown();

    setup();
    set.ring[AGX_FWR_TRACE].hdr[8] = 0x200;        /* slots of the trace ring */
    set.ring[AGX_FWR_STATS].hdr[8] = 0xffffffffu;
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_TRACE].stopped);
    CHECK(set.ring[AGX_FWR_STATS].stopped);
    CHECK(!set.ring[AGX_FWR_EVENT].stopped);
    teardown();

    /* a read index beyond slots (never ours to produce, but the header is shared memory) is the same stop */
    setup();
    set.ring[AGX_FWR_LOG0].hdr[0] = 0x100;
    set.ring[AGX_FWR_LOG0].hdr[8] = 1;
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_LOG0].stopped);
    CHECK_EQ(set.ring[AGX_FWR_LOG0].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_LOG0].hdr[0], 0x100);
    teardown();
}

/* M-1: the read-index store is cleaned right after it (Ruling D-3); the spy sees the value in memory at the moment of each clean */
static struct { const void *va; size_t bytes; uint32_t val; } spy[16];
static unsigned nspy;
static void spy_clean(agx_os *os, const void *va, size_t bytes)
{
    if (nspy < 16) {
        spy[nspy].va = va;
        spy[nspy].bytes = bytes;
        spy[nspy].val = va ? *(const volatile uint32_t *)va : 0;
        nspy++;
    }
    real_clean(os, va, bytes);
}

TEST(fwring_read_index_store_is_cleaned_after_every_ack) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    for (unsigned i = 0; i < 3; i++) {
        entry(e, AGX_FWR_TYPE_CHAN_ERR);
        post(AGX_FWR_EVENT, e);
    }
    real_clean = f.os.dcache_clean;
    f.os.dcache_clean = spy_clean;
    nspy = 0;
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 3);
    f.os.dcache_clean = real_clean;
    CHECK_EQ(nspy, 3);
    for (unsigned i = 0; i < nspy && i < 3; i++) {
        const uint8_t *h = (const uint8_t *)&set.ring[AGX_FWR_EVENT].hdr[0];

        CHECK((const uint8_t *)spy[i].va <= h && h < (const uint8_t *)spy[i].va + spy[i].bytes);
        CHECK_EQ(spy[i].val, i + 1);
    }
    teardown();
}

static void take(uint32_t out[4]) { agx_fwring_take_stamps(&set, out); }

TEST(fwring_type1_sets_stamp_bits_from_the_four_words) {
    uint32_t e[AGX_FWRING_DWORDS], st[4];

    setup();
    entry(e, 1);
    e[1] = 0x1; e[2] = 0x80000000u; e[3] = 0; e[4] = 0x2;
    e[5] = 0; /* n = 0 */
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    take(st);
    CHECK_EQ(st[0], 0x1);          /* index 0 */
    CHECK_EQ(st[1], 0x80000000u);  /* index 63 */
    CHECK_EQ(st[2], 0);
    CHECK_EQ(st[3], 0x2);          /* index 97 */
    /* the take cleared them */
    take(st);
    CHECK_EQ(st[0] | st[1] | st[2] | st[3], 0);
    /* two entries OR together; items (n = 5) are accepted and ignored */
    entry(e, 1); e[1] = 0x4; e[5] = 5; post(AGX_FWR_EVENT, e);
    entry(e, 1); e[1] = 0x10; e[4] = 0x80000000u; e[5] = 3; post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 2);
    take(st);
    CHECK_EQ(st[0], 0x14);
    CHECK_EQ(st[3], 0x80000000u);  /* index 127 */
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 0);
    teardown();
}

TEST(fwring_type1_n_is_the_u16_at_0x14_and_the_upper_half_is_not_n) {
    uint32_t e[AGX_FWRING_DWORDS], st[4];

    setup();
    entry(e, 1);
    e[1] = 0x8;
    e[5] = 0x00ff0005u; /* u16 at +0x14 = 5; the bytes at +0x16.. belong to item 0 and are never read */
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    take(st);
    CHECK_EQ(st[0], 0x8);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 0);
    teardown();
}

TEST(fwring_type1_with_more_than_five_items_is_a_protocol_error) {
    uint32_t e[AGX_FWRING_DWORDS], st[4];

    setup();
    entry(e, 1);
    e[1] = 0xffffffffu;
    e[5] = 6; /* n > 5 */
    post(AGX_FWR_EVENT, e);
    entry(e, 7);
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 0);  /* not acked */
    take(st);
    CHECK_EQ(st[0] | st[1] | st[2] | st[3], 0);   /* no stamp taken from a bad entry */
    CHECK_EQ(set.chan_errors, 0);                  /* the entry behind it is not consumed */
    CHECK(strstr(f.last_log, "more than 5") != NULL);  /* the 18 dwords are logged (T15 L-2, final-review L-9) */
    CHECK(strstr(f.last_log, "ffffffff") != NULL);
    CHECK(!agx_fwring_ready(&set));
    teardown();
}

TEST(fwring_type1_zero_bitmap_continuation_signals_nothing) {
    uint32_t e[AGX_FWRING_DWORDS], st[4];

    setup();
    entry(e, 1);
    e[1] = e[2] = e[3] = e[4] = 0;
    e[5] = 5; /* continuation: zero bitmaps, items follow */
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    take(st);
    CHECK_EQ(st[0] | st[1] | st[2] | st[3], 0);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 0);
    CHECK_EQ(set.other, 0);
    CHECK(agx_fwring_ready(&set));
    teardown();
}

TEST(fwring_type4_latches_the_fault_record) {
    uint32_t e[AGX_FWRING_DWORDS], e2[AGX_FWRING_DWORDS];

    setup();
    entry(e, 4);
    e[1] = 0x11111111u; e[2] = 0x22222222u; e[3] = 0xffffffffu;
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.faults, 1);
    CHECK_MEM(set.last_fault, e, AGX_FWRING_ENTRY);
    entry(e2, 4);
    e2[1] = 0x33333333u; e2[3] = 5;
    post(AGX_FWR_EVENT, e2);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.faults, 2);
    CHECK_MEM(set.last_fault, e2, AGX_FWRING_ENTRY); /* the newest wins */
    CHECK_EQ(set.chan_errors, 0);
    teardown();
}

TEST(fwring_other_accepted_event_types_are_counted_and_consumed) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 0); post(AGX_FWR_EVENT, e);   /* bit 0 of 0x2a000ffd3 */
    entry(e, 33); post(AGX_FWR_EVENT, e);  /* bit 33 */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 2);
    CHECK_EQ(set.other, 2);
    CHECK_EQ(set.faults + set.chan_errors, 0);
    /* types 64 and above can never be in a 64-bit mask, whatever the shift would do on a given compiler */
    entry(e, 64); post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    teardown();
}

/* AU2-3 (U-16): event types 4 and 7 decoded, type-7 bounds, restart latch, owed devctl replies. VR2 Q4 [PROVEN] drain:214-299. */

static unsigned owed_logs(unsigned type)
{
    char want[96];
    unsigned n = 0;

    snprintf(want, sizeof want, "event type %u owes a devctl reply that is not sent (UNRESOLVED)", type);
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        if (strstr(f.log_hist[i], want))
            n++;
    return n;
}

static void post_chan_err(uint32_t k, uint32_t arg2, uint32_t idx, uint32_t val)
{
    uint32_t e[AGX_FWRING_DWORDS];

    entry(e, AGX_FWR_TYPE_CHAN_ERR);
    e[1] = k; e[2] = arg2; e[3] = idx; e[4] = val;
    post(AGX_FWR_EVENT, e);
}

TEST(chan_err_kind_5_stops_the_ring_without_ack) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    post_chan_err(4, 2, 0xffffffffu, 0);  /* K 4 and arg2 2 are the largest accepted */
    post_chan_err(5, 0, 0xffffffffu, 0);  /* K 5: "Ring entry contains bad data" */
    entry(e, 4); post(AGX_FWR_EVENT, e);  /* behind the bad entry: not touched */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 1);   /* the bad entry stays unacked */
    CHECK_EQ(set.chan_errors, 1);                  /* only the good one counted */
    CHECK_EQ(set.faults, 0);
    CHECK_EQ(set.replies_owed, 1);                 /* the stopped entry owes nothing */
    CHECK(strstr(f.last_log, "stopped") != NULL && strstr(f.last_log, "00000005") != NULL); /* the 18 dwords are logged */
    CHECK(!agx_fwring_ready(&set));
    teardown();
}

TEST(chan_err_arg2_3_stops_the_ring_without_ack) {
    setup();
    post_chan_err(0, 3, 0xffffffffu, 0);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 0);
    CHECK_EQ(set.chan_errors, 0);
    CHECK_EQ(set.replies_owed, 0);
    CHECK(strstr(f.last_log, "stopped") != NULL);
    CHECK(!agx_fwring_ready(&set));
    teardown();
}

TEST(chan_err_fields_are_decoded) {
    setup();
    post_chan_err(1, 2, 7, 0x300);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.chan_errors, 1);
    CHECK_EQ(set.last_chan_err.kind, 1);
    CHECK_EQ(set.last_chan_err.arg2, 2);
    CHECK_EQ(set.last_chan_err.stamp_idx, 7);
    CHECK_EQ(set.last_chan_err.stamp_val, 0x300);
    post_chan_err(4, 0, 0xffffffffu, 0xdeadbe00u);   /* the newest wins; 0xffffffff is kept as it is */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.last_chan_err.kind, 4);
    CHECK_EQ(set.last_chan_err.stamp_idx, 0xffffffffu);
    CHECK_EQ(set.last_chan_err.stamp_val, 0xdeadbe00u);
    CHECK(agx_fwring_ready(&set));
    teardown();
}

TEST(restart_record_is_decoded_and_latched) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    CHECK(!set.restart_latched);
    entry(e, AGX_FWR_TYPE_FAULT);
    e[1] = 0x89abcdefu; e[2] = 0x01234567u; e[3] = 0xffffffffu;
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK(set.restart_latched);
    CHECK_EQ(set.last_restart.fw_qword, 0x0123456789abcdefULL);
    CHECK_EQ(set.last_restart.stamp_idx, 0xffffffffu);
    CHECK_EQ(set.faults, 1);                          /* the T15 counters keep their meaning */
    CHECK_MEM(set.last_fault, e, AGX_FWRING_ENTRY);
    entry(e, AGX_FWR_TYPE_FAULT);
    e[1] = 1; e[2] = 2; e[3] = 5;
    post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK(set.restart_latched);                       /* a second restart keeps the latch and replaces the record */
    CHECK_EQ(set.last_restart.fw_qword, 0x0000000200000001ULL);
    CHECK_EQ(set.last_restart.stamp_idx, 5);
    CHECK_EQ(set.faults, 2);
    CHECK_EQ(set.replies_owed, 0);                    /* type 4 owes no reply */
    teardown();
}

TEST(types_6_and_9_after_restart_are_acked_and_counted_as_dropped) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 6); post(AGX_FWR_EVENT, e);               /* before the restart: accepted, reply owed */
    entry(e, 9); post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_FAULT); post(AGX_FWR_EVENT, e);
    entry(e, 6); post(AGX_FWR_EVENT, e);               /* after: dropped, as the kext drops them (drain:255, :471) */
    entry(e, 9); post(AGX_FWR_EVENT, e);
    entry(e, 6); post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_CHAN_ERR); post(AGX_FWR_EVENT, e);  /* types 7 and 0xf are not dropped */
    entry(e, AGX_FWR_TYPE_RT_DONE); post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 8);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].hdr[0], 8);       /* all acked */
    CHECK(set.restart_latched);
    CHECK_EQ(set.dropped_after_restart, 3);
    CHECK_EQ(set.other, 3);                            /* 6 and 9 before the restart, 0xf after; the dropped three are not in `other` */
    CHECK_EQ(set.replies_owed, 4);                     /* 6, 9 before; 7 and 0xf after; the dropped three owe nothing */
    CHECK_EQ(set.chan_errors, 1);
    CHECK_EQ(set.owed_logged & ((1u << 6) | (1u << 9)), (1u << 6) | (1u << 9));
    CHECK(agx_fwring_ready(&set));
    teardown();
}

TEST(types_6_7_9_15_count_replies_owed) {
    uint32_t e[AGX_FWRING_DWORDS];
    const uint32_t types[] = { AGX_FWR_TYPE_MEM_REQ, AGX_FWR_TYPE_CHAN_ERR, AGX_FWR_TYPE_UMA_REQ, AGX_FWR_TYPE_RT_DONE };

    setup();
    CHECK_EQ(AGX_FWR_TYPE_MEM_REQ, 6);
    CHECK_EQ(AGX_FWR_TYPE_UMA_REQ, 9);
    CHECK_EQ(AGX_FWR_TYPE_RT_DONE, 0xf);
    CHECK_EQ(AGX_FWR_CHAN_ERR_KINDS, 5);
    CHECK_EQ(AGX_FWR_CHAN_ERR_ARG2, 3);
    for (unsigned r = 0; r < 2; r++)
        for (unsigned i = 0; i < 4; i++) {
            entry(e, types[i]);
            e[1] = 0; e[2] = 0;
            post(AGX_FWR_EVENT, e);
        }
    entry(e, 0); post(AGX_FWR_EVENT, e);               /* a type that owes nothing */
    entry(e, 1); e[5] = 0; post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 10);
    CHECK_EQ(set.replies_owed, 8);
    CHECK_EQ(set.chan_errors, 2);
    CHECK_EQ(set.other, 7);                            /* 6, 9, 0xf twice, plus type 0 */
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(owed_logs(types[i]), 1);              /* once per type per bind, not per entry */
    CHECK_EQ(owed_logs(0), 0);
    CHECK_EQ(owed_logs(1), 0);
    teardown();
}

TEST(bind_clears_the_latch_and_counters) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, AGX_FWR_TYPE_FAULT); e[1] = 3; e[2] = 4; e[3] = 5; post(AGX_FWR_EVENT, e);
    entry(e, 6); post(AGX_FWR_EVENT, e);
    entry(e, 9); post(AGX_FWR_EVENT, e);
    post_chan_err(2, 1, 9, 0x11);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 4);
    CHECK(set.restart_latched);
    CHECK_EQ(set.dropped_after_restart, 2);
    CHECK_EQ(set.replies_owed, 1);
    CHECK_EQ(agx_fwring_bind(&set, &fw), AGX_OK);
    CHECK(!set.restart_latched);
    CHECK_EQ(set.dropped_after_restart, 0);
    CHECK_EQ(set.replies_owed, 0);
    CHECK_EQ(set.last_restart.fw_qword, 0);
    CHECK_EQ(set.last_restart.stamp_idx, 0);
    CHECK_EQ(set.last_chan_err.kind, 0);
    CHECK_EQ(set.last_chan_err.stamp_val, 0);
    CHECK_EQ(set.faults + set.chan_errors + set.other, 0);
    CHECK_EQ(set.owed_logged, 0);
    /* the once-per-bind log is armed again: type 7 was logged in the first bind and logs again after the new bind */
    {
        unsigned before = owed_logs(7);

        memset(t2p(16), 0, 0x30);                      /* a fresh firmware: indices back to 0 */
        memset(t2p(20), 0, 0x48 * 256);
        post_chan_err(2, 1, 9, 0x11);
        CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
        CHECK_EQ(set.replies_owed, 1);
        CHECK_EQ(owed_logs(7), before + 1);
    }
    teardown();
}

TEST(fwring_drain_on_an_unbound_set_does_nothing) {
    struct agx_fwring_set s;

    memset(&s, 0, sizeof(s));
    fake_os_init(&f);
    CHECK_EQ(agx_fwring_drain(&s, &f.os), 0);
    CHECK_EQ(agx_fwring_drain(NULL, &f.os), 0);
    CHECK(!agx_fwring_ready(&s));
    CHECK(!agx_fwring_ready(NULL));
}

TEST(irq_450_wanted_only_after_fwring_ready) {
    /* agx_irq_line_wanted is unchanged: 450 is still not wanted by itself (Ruling D-8) */
    CHECK(!agx_irq_line_wanted(450));
    CHECK(!agx_irq_line_wanted_with(450, 0));
    CHECK(agx_irq_line_wanted_with(450, 1));
    /* the flag changes nothing for any other line */
    static const uint32_t lines[] = { 2800, 2463, 2465, 2797, 2798, 2799, 2806, 2448, 2449, 2450, 2451, 0, 1, 449, 451 };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        CHECK_EQ(agx_irq_line_wanted_with(lines[i], 0), agx_irq_line_wanted(lines[i]));
        CHECK_EQ(agx_irq_line_wanted_with(lines[i], 1), agx_irq_line_wanted(lines[i]));
    }
    /* end to end with a bound set */
    setup();
    CHECK(agx_irq_line_wanted_with(450, agx_fwring_ready(&set)));
    uint32_t e[AGX_FWRING_DWORDS];
    entry(e, 3); post(AGX_FWR_TRACE, e);
    agx_fwring_drain(&set, &f.os);
    CHECK(!agx_irq_line_wanted_with(450, agx_fwring_ready(&set))); /* a stopped ring withdraws it */
    teardown();
}

/* ---- AU3-4: 0xe730 recovery packet and GPU MMU fault record (U-16f), VR3 Q6 ---- */

TEST(recovery_decode_reads_the_e730_packet) {
    static uint8_t e730[0x4b00];

    memset(e730, 0xcc, sizeof(e730));
    *(uint32_t *)(e730 + AGX_E730_RCV_FLAG) = 0x11111111u;
    *(uint32_t *)(e730 + AGX_E730_RCV_A8) = 0x22222222u;
    *(uint32_t *)(e730 + AGX_E730_RCV_KIND) = 3;
    *(uint64_t *)(e730 + AGX_E730_RCV_SELECT) = 0x3344556677889900ULL;
    *(uint64_t *)(e730 + AGX_E730_RCV_B8) = 0xaabbccddeeff0011ULL;
    struct agx_fwr_recovery r;
    memset(&r, 0x5a, sizeof(r));
    agx_fwr_recovery_decode(e730, &r);
    CHECK_EQ(r.flag, 0x11111111u);
    CHECK_EQ(r.a8, 0x22222222u);
    CHECK_EQ(r.kind, 3);
    CHECK_EQ(r.kind_class, 5);
    CHECK_EQ(r.select_src, 0x3344556677889900ULL);
    CHECK_EQ(r.b8, 0xaabbccddeeff0011ULL);
    /* offsets pinned (VR3 Q6, drain case 4) */
    CHECK_EQ(AGX_E730_RCV_FLAG, 0x4a9c);
    CHECK_EQ(AGX_E730_RCV_A8, 0x4aa8);
    CHECK_EQ(AGX_E730_RCV_KIND, 0x4aac);
    CHECK_EQ(AGX_E730_RCV_SELECT, 0x4ab0);
    CHECK_EQ(AGX_E730_RCV_B8, 0x4ab8);
    CHECK_EQ(AGX_GFX_OFF_MMU_FAULT_SEL, 0xd800);
    CHECK_EQ(AGX_GFX_OFF_MMU_FAULT_STAT, 0xd8c0);
    CHECK_EQ(AGX_GFX_OFF_MMU_FAULT_ADDR, 0xd8c8);
}

TEST(recovery_kind_class_table) {
    /* kext 363.3.1 drainFirmwareEventRing kext.c:241-268: kind 1 leaves accel+0x1c798 unwritten (restartWorkQueue: class 1), 5 -> 7, 6 -> 8 */
    static const uint8_t want[7] = { 2, 1, 4, 5, 6, 7, 8 };
    static uint8_t e730[0x4b00];

    for (uint32_t k = 0; k < 7; k++) {
        struct agx_fwr_recovery r;
        *(uint32_t *)(e730 + AGX_E730_RCV_KIND) = k;
        agx_fwr_recovery_decode(e730, &r);
        CHECK_EQ(r.kind_class, want[k]);
    }
    /* k > 6 is 2 */
    uint32_t big[] = { 7, 8, 0x100, 0xffffffffu };
    for (unsigned i = 0; i < 4; i++) {
        struct agx_fwr_recovery r;
        *(uint32_t *)(e730 + AGX_E730_RCV_KIND) = big[i];
        agx_fwr_recovery_decode(e730, &r);
        CHECK_EQ(r.kind_class, 2);
    }
}

TEST(gate23_replies_and_gpuph_residency) { /* rt-fw-prep-report.md part 2 */
    uint32_t e[AGX_FWRING_DWORDS] = {0};
    uint8_t p[60];
    struct agx_fwr_gpuph g;

    e[0] = 7; e[1] = 1; e[2] = 2; e[3] = 5; e[4] = 0x1234;
    agx_fwr_chan_err_reply(e, 0xfffffc0000123480ull, p);
    CHECK_EQ(*(uint32_t *)(p + 0), 2u);
    CHECK_EQ(*(uint32_t *)(p + 4), 0x00123480u);
    CHECK_EQ(*(uint32_t *)(p + 8), 0xfffffc00u);
    CHECK_EQ(*(uint32_t *)(p + 12), 0x1234u);
    CHECK_EQ(p[16] | p[59], 0);
    e[0] = 0xf; e[1] = 0x17;
    agx_fwr_rt_done_reply(e, p);
    CHECK_EQ(*(uint32_t *)(p + 0), 0x17u);
    CHECK_EQ(p[4] | p[59], 0);
    memset(&g, 0, sizeof g);
    memset(e, 0, sizeof e);
    e[0] = AGX_FWR_STAT_PERF; e[1] = 1000; e[8] = 3;          /* enters P3 at t = 1000 */
    agx_fwr_gpuph_add(&g, e);
    e[1] = 3400; e[8] = 7; e[16] = 25;                          /* 2400 ticks in P3, 25 % booked to OFF */
    agx_fwr_gpuph_add(&g, e);
    e[1] = 4400; e[8] = 7; e[16] = 0;
    agx_fwr_gpuph_add(&g, e);
    CHECK(g.ticks[3] == 1800 && g.ticks[0] == 600 && g.ticks[7] == 1000);
    CHECK(g.enter[3] == 1 && g.enter[7] == 1 && g.n == 3 && g.bad == 0);
    e[8] = 16;
    agx_fwr_gpuph_add(&g, e);
    CHECK_EQ(g.bad, 1u);
}

TEST(fault_select_formula) {
    CHECK_EQ(agx_fwr_fault_select(0x3f), 0xc000f);
    CHECK_EQ(agx_fwr_fault_select(0x5), 0x40001);
    CHECK_EQ(agx_fwr_fault_select(0), 0);
    /* only bits 5:0 of the source matter */
    CHECK_EQ(agx_fwr_fault_select(0xffffffffffffffc0ULL), 0);
    CHECK_EQ(agx_fwr_fault_select(0x3ULL), 0xc0000);
}

TEST(fault_decode_fields) {
    struct agx_mmu_fault m;

    memset(&m, 0, sizeof(m));
    CHECK(agx_mmu_fault_decode(0x3fffffffULL, 0, &m));
    CHECK(m.valid);
    CHECK_EQ(m.reason, 7);
    CHECK_STR(m.reason_str, "<invalid>");
    CHECK_EQ(m.is_read, 1);
    CHECK_EQ(m.level, 3);
    CHECK_EQ(m.requestor, 0xff);
    CHECK_EQ(m.f22_17, 0x3f);
    CHECK_EQ(m.sideband, 0x7f);

    /* single-bit vectors pin every field position */
    CHECK(agx_mmu_fault_decode(1u | (1u << 17), 0, &m));
    CHECK_EQ(m.f22_17, 1); CHECK_EQ(m.requestor, 0); CHECK_EQ(m.sideband, 0);
    CHECK(agx_mmu_fault_decode(1u | (1u << 22), 0, &m));
    CHECK_EQ(m.f22_17, 0x20); CHECK_EQ(m.sideband, 0);
    CHECK(agx_mmu_fault_decode(1u | (1u << 23), 0, &m));
    CHECK_EQ(m.sideband, 1); CHECK_EQ(m.f22_17, 0);
    CHECK(agx_mmu_fault_decode(1u | (1u << 29), 0, &m));
    CHECK_EQ(m.sideband, 0x40);
    CHECK(agx_mmu_fault_decode(1u | (1u << 16), 0, &m));
    CHECK_EQ(m.requestor, 0x80); CHECK_EQ(m.f22_17, 0);

    CHECK(agx_mmu_fault_decode(0x1u | (2u << 1) | (5u << 9), 0, &m));
    CHECK_EQ(m.reason, 2);
    CHECK_STR(m.reason_str, "Write Only");
    CHECK_EQ(m.requestor, 5);
    CHECK_EQ(m.is_read, 0);
    CHECK_EQ(m.level, 0);
    CHECK_EQ(m.f22_17, 0);
    CHECK_EQ(m.sideband, 0);

    static const char *const names[] = { "Page Invalid", "AF fault", "Write Only", "Read Only", "No Access", "<invalid>" };
    for (unsigned r = 0; r < 8; r++) {
        CHECK(agx_mmu_fault_decode(1u | (r << 1), 0, &m));
        CHECK_EQ(m.reason, r);
        CHECK_STR(m.reason_str, names[r < 5 ? r : 5]);
    }
    /* level is bits 8:7, is_read is bit 4, bits above 29 are not part of the record */
    CHECK(agx_mmu_fault_decode(1u | (2u << 7), 0, &m));
    CHECK_EQ(m.level, 2);
    CHECK_EQ(m.is_read, 0);
    CHECK(agx_mmu_fault_decode(1u | (1u << 4), 0, &m));
    CHECK_EQ(m.is_read, 1);
    CHECK(agx_mmu_fault_decode(0xc0000001ULL | (0x5aULL << 32), 0, &m));
    CHECK_EQ(m.sideband, 0);
    CHECK_EQ(m.requestor, 0);
}

TEST(fault_decode_address_42_bits_shifted_6) {
    struct agx_mmu_fault m;

    CHECK(agx_mmu_fault_decode(1, 0xffffffffffffffffULL, &m));
    CHECK_EQ(m.addr, 0xffffffffffc0ULL);
    CHECK(agx_mmu_fault_decode(1, 0x1, &m));
    CHECK_EQ(m.addr, 0x40);
    CHECK(agx_mmu_fault_decode(1, 1ULL << 42, &m));
    CHECK_EQ(m.addr, 0);
    CHECK(agx_mmu_fault_decode(1, 0x3ffffffffffULL, &m));
    CHECK_EQ(m.addr, 0xffffffffffc0ULL);
}

TEST(fault_decode_invalid_leaves_output_untouched) {
    struct agx_mmu_fault m, ref;

    memset(&m, 0x77, sizeof(m));
    memcpy(&ref, &m, sizeof(m));
    CHECK(!agx_mmu_fault_decode(0x3ffffffeULL, 0xffffffffffffffffULL, &m));
    CHECK_MEM(&m, &ref, sizeof(m));
    CHECK(!agx_mmu_fault_decode(0, 0, &m));
    CHECK_MEM(&m, &ref, sizeof(m));
    CHECK(agx_mmu_fault_decode(1, 0, NULL)); /* NULL out: still reports validity, stores nothing */
}

struct fault_order { uint64_t seq[8]; unsigned n; uint8_t is_write[8]; };
static struct fault_order fo;
static void fo_read(fake_os *ff, uint64_t addr) { (void)ff; fo.seq[fo.n] = addr; fo.is_write[fo.n++] = 0; }
static void fo_write(fake_os *ff, uint64_t addr) { (void)ff; fo.seq[fo.n] = addr; fo.is_write[fo.n++] = 1; }

TEST(fault_read_order_is_select_then_d8c8_then_d8c0) {
    fake_os_init(&f);
    agx_dev d = { .os = &f.os, .gfx_base = 0x2300000000ULL };
    uint64_t st = 0, ad = 0;

    fake_os_set64(&f, d.gfx_base + 0xd8c0, 0x1234567ULL);
    fake_os_set64(&f, d.gfx_base + 0xd8c8, 0x89abcdefULL);
    memset(&fo, 0, sizeof(fo));
    f.on_read = fo_read;
    f.on_write = fo_write;
    CHECK_EQ(agx_mmu_fault_read(&d, 0x3f, &st, &ad), AGX_OK);
    CHECK_EQ(fo.n, 3);
    CHECK_EQ(fo.seq[0], 0x2300000000ULL + 0xd800);
    CHECK_EQ(fo.is_write[0], 1);
    CHECK_EQ(fo.seq[1], 0x2300000000ULL + 0xd8c8);
    CHECK_EQ(fo.is_write[1], 0);
    CHECK_EQ(fo.seq[2], 0x2300000000ULL + 0xd8c0);
    CHECK_EQ(fo.is_write[2], 0);
    size_t nw;
    const struct fake_os_write *w = fake_os_writes(&f, &nw);
    CHECK_EQ(nw, 1);
    CHECK_EQ(w[0].addr, 0x2300000000ULL + 0xd800);
    CHECK_EQ(w[0].width, 64);
    CHECK_EQ(w[0].value, 0xc000f);
    CHECK_EQ(st, 0x1234567ULL);
    CHECK_EQ(ad, 0x89abcdefULL);
    /* NULL arguments: nothing touched */
    memset(&fo, 0, sizeof(fo));
    CHECK_EQ(agx_mmu_fault_read(NULL, 1, &st, &ad), AGX_EINVAL);
    CHECK_EQ(agx_mmu_fault_read(&d, 1, NULL, &ad), AGX_EINVAL);
    CHECK_EQ(agx_mmu_fault_read(&d, 1, &st, NULL), AGX_EINVAL);
    agx_dev d0 = { .os = NULL, .gfx_base = d.gfx_base }; /* FR2-TEXT (AU3-4 L-1): an unbound dev is refused before any access */
    CHECK_EQ(agx_mmu_fault_read(&d0, 1, &st, &ad), AGX_EINVAL);
    CHECK_EQ(fo.n, 0);
    f.on_read = NULL;
    f.on_write = NULL;
}

TEST(fault_read_is_not_called_from_the_drain) {
    /* a type-4 entry is drained with no MMIO access at all (AU3-4: the select write waits for Q-A3 and the maintainer, U-16f-HW1) */
    setup();
    uint32_t e[AGX_FWRING_DWORDS];
    entry(e, 4);
    post(AGX_FWR_EVENT, e);
    memset(&fo, 0, sizeof(fo));
    f.on_read = fo_read;
    f.on_write = fo_write;
    f.nwrites = 0;
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    CHECK_EQ(set.faults, 1);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(fo.n, 0);
    f.on_read = NULL;
    f.on_write = NULL;
    teardown();
}

/* task F item 1: the quiet drain and the read-only peek used by the timed `agxfw render 19` */
TEST(peek_type_counts_entries_of_one_type_in_a_window_without_touching_the_ring) {
    uint32_t e[AGX_FWRING_DWORDS];
    _Bool bad = 1;
    uint32_t rd0, wr0;

    setup();
    entry(e, 1); e[5] = 0; post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[1] = 0x11; post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[1] = 0x12; post(AGX_FWR_EVENT, e);
    entry(e, 1); e[5] = 0; post(AGX_FWR_EVENT, e);
    rd0 = *agx_fwring_read_word(&set, AGX_FWR_EVENT);
    wr0 = *agx_fwring_write_word(&set, AGX_FWR_EVENT);
    CHECK_EQ(rd0, 0u);
    CHECK_EQ(wr0, 4u);
    f.nlog = 0;
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 0, 4, AGX_FWR_TYPE_MEM_REQ, &bad), 2u);
    CHECK(!bad);
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 0, 1, AGX_FWR_TYPE_MEM_REQ, &bad), 0u);
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 2, 4, AGX_FWR_TYPE_MEM_REQ, &bad), 1u);
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 3, 3, AGX_FWR_TYPE_MEM_REQ, &bad), 0u); /* empty window */
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 0, 4, 1, &bad), 2u);
    CHECK_EQ(*agx_fwring_read_word(&set, AGX_FWR_EVENT), rd0); /* nothing acked, nothing consumed, nothing logged, nothing counted */
    CHECK_EQ(set.memreqs, 0u);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].consumed, 0u);
    CHECK_EQ(f.nlog, 0u);
    /* wrap-around window: from 254 to 2 on a 256-slot ring covers 254, 255, 0, 1 */
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 254, 2, AGX_FWR_TYPE_MEM_REQ, &bad), 1u); /* slot 1 */
    CHECK(!bad);
    /* an index beyond the ring is flagged, not walked */
    CHECK_EQ(agx_fwring_peek_type(&set, AGX_FWR_EVENT, 0, 256, AGX_FWR_TYPE_MEM_REQ, &bad), 0u);
    CHECK(bad);
    CHECK(agx_fwring_peek_type(NULL, AGX_FWR_EVENT, 0, 1, 6, &bad) == 0 && bad);
    CHECK(agx_fwring_write_word(NULL, AGX_FWR_EVENT) == NULL);
    teardown();
}

TEST(drain_quiet_does_the_normal_drain_with_every_log_line_muted_and_counted) {
    uint32_t e[AGX_FWRING_DWORDS];
    unsigned owed_before;

    setup();
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[1] = 0x21; e[2] = 0x22; post(AGX_FWR_EVENT, e);
    entry(e, 1); e[5] = 0; e[1] = 0x4; post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[1] = 0x31; post(AGX_FWR_EVENT, e);
    f.nlog = 0;
    owed_before = owed_logs(6);
    CHECK_EQ(agx_fwring_drain_quiet(&set, &f.os), 3u);
    CHECK_EQ(f.nlog, 0u); /* no log line at all */
    CHECK(!set.quiet);    /* the mode does not stay on */
    CHECK_EQ(set.memreqs, 2u);
    CHECK_EQ(set.memreq[1], 0x31u); /* the newest one is kept, as in a normal drain */
    CHECK_EQ(set.replies_owed, 2u);
    CHECK_EQ(set.stamps[0], 0x4u);
    CHECK_EQ(set.other, 2u);
    CHECK_EQ(set.muted, 4u); /* per type-6 entry: one owed-reply note and one "entry" line (2 x 2) */
    CHECK_EQ(*agx_fwring_read_word(&set, AGX_FWR_EVENT), 3u);
    CHECK_EQ(owed_before, 0u);
    CHECK_EQ(set.owed_logged & (1u << 6), 0u); /* not marked as logged: the next normal drain that sees a type 6 writes the line */
    entry(e, AGX_FWR_TYPE_MEM_REQ); post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1u);
    CHECK_EQ(owed_logs(6), 1u);
    teardown();
}

TEST(drain_quiet_keeps_the_entry_of_a_protocol_error_stop_and_logs_nothing) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    entry(e, 20); e[1] = 0x77; post(AGX_FWR_EVENT, e); /* type 20 is outside the event mask */
    f.nlog = 0;
    CHECK_EQ(agx_fwring_drain_quiet(&set, &f.os), 0u);
    CHECK_EQ(f.nlog, 0u);
    CHECK(set.ring[AGX_FWR_EVENT].stopped);
    CHECK_EQ(set.ring[AGX_FWR_EVENT].proto_err, 1u);
    CHECK_EQ(set.muted_stop[0], 20u);
    CHECK_EQ(set.muted_stop[1], 0x77u);
    CHECK_EQ(set.muted_stop_kind, (unsigned)AGX_FWR_EVENT);
    CHECK(set.muted_stop_why != NULL && strstr(set.muted_stop_why, "outside mask") != NULL);
    CHECK_EQ(*agx_fwring_read_word(&set, AGX_FWR_EVENT), 0u); /* unacked, as in the normal drain */
    teardown();
}

TEST(type_6_requests_drained_together_keep_their_own_dwords_by_number) {
    uint32_t e[AGX_FWRING_DWORDS];

    setup();
    /* two contexts ask in the same drain: each names its HW-buffer ID in dword 2; `memreq` keeps only the newest, the queue keeps both */
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[2] = 1; e[3] = 10; post(AGX_FWR_EVENT, e);
    entry(e, AGX_FWR_TYPE_MEM_REQ); e[2] = 2; e[3] = 20; post(AGX_FWR_EVENT, e);
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 2u);
    CHECK_EQ(set.memreqs, 2u);
    CHECK_EQ(set.memreq[2], 2u);
    CHECK(agx_fwring_memreq_nth(&set, 0) == NULL);
    CHECK(agx_fwring_memreq_nth(&set, 3) == NULL); /* not seen yet */
    CHECK_EQ(agx_fwring_memreq_nth(&set, 1)[2], 1u);
    CHECK_EQ(agx_fwring_memreq_nth(&set, 1)[3], 10u);
    CHECK_EQ(agx_fwring_memreq_nth(&set, 2)[2], 2u);
    CHECK(agx_fwring_memreq_nth(NULL, 1) == NULL);
    /* more than AGX_FWR_MEMREQ_Q behind the newest: gone (the monitor then falls back to the newest) */
    for (unsigned i = 0; i < AGX_FWR_MEMREQ_Q; i++) {
        entry(e, AGX_FWR_TYPE_MEM_REQ); e[2] = 100 + i; post(AGX_FWR_EVENT, e);
    }
    CHECK_EQ(agx_fwring_drain(&set, &f.os), AGX_FWR_MEMREQ_Q);
    CHECK_EQ(set.memreqs, 2u + AGX_FWR_MEMREQ_Q);
    CHECK(agx_fwring_memreq_nth(&set, 1) == NULL && agx_fwring_memreq_nth(&set, 2) == NULL);
    CHECK_EQ(agx_fwring_memreq_nth(&set, 3)[2], 100u);
    CHECK_EQ(agx_fwring_memreq_nth(&set, set.memreqs)[2], 100u + AGX_FWR_MEMREQ_Q - 1);
    teardown();
}
