// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stddef.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_submit.h"
#include "agx_chan.h"
#include "agx_fwring.h"

static fake_os f;
static agx_dev dev;
static struct agx_chans chans;
static struct agx_submit sub;

static struct { unsigned role; uint64_t word; } sent[8];
static size_t nsent;
static agx_status kick_status;

static agx_status capture_kick(agx_dev *d, unsigned role, uint64_t word)
{
    if (nsent < 8) {
        sent[nsent].role = role;
        sent[nsent].word = word;
    }
    nsent++;
    return kick_status;
}

static struct agx_chan_ring *dc0(void) { return &chans.ring[AGX_CHAN_RING_DEVCTL(0)]; }

static void setup(void)
{
    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os };
    CHECK_EQ(agx_chan_init(&dev, &chans), AGX_OK);
    chans.submission_enabled = 1;
    chans.send_kick = capture_kick;
    sub = (struct agx_submit){0};
    nsent = 0;
    kick_status = AGX_OK;
}

static void teardown(void) { agx_chan_fini(&dev, &chans); }

TEST(devctl_allowlist_refuses_fatal_and_every_other_opcode) {
    setup();
    for (uint32_t op = 0; op < 0x40; op++) {
        uint32_t w0 = dc0()->hdr->write, w1 = chans.ring[AGX_CHAN_RING_DEVCTL(1)].hdr->write;
        uint64_t fence = 0xdead;
        agx_status st = agx_submit_devctl(&dev, &sub, op, NULL, &fence);

        if (op == 0x1b) {
            CHECK(agx_submit_devctl_allowed(op));
            CHECK_EQ(st, AGX_OK);
            sub = (struct agx_submit){0};
            continue;
        }
        CHECK(!agx_submit_devctl_allowed(op));
        CHECK_EQ(st, AGX_EINVAL);
        CHECK_EQ(dc0()->hdr->write, w0);
        CHECK_EQ(chans.ring[AGX_CHAN_RING_DEVCTL(1)].hdr->write, w1);
        CHECK_EQ(fence, 0xdead);
        CHECK(!sub.pending);
        CHECK_EQ(sub.fence_submitted, 0);
    }
    /* the firmware-fatal role-0 opcodes (FW0 11b item 4) and out-of-table values are refused explicitly */
    static const uint32_t fatal[] = { 0x0b, 0x0c, 0x0d, 0x24, 0x2c, 0x40, 0x100, 0x8000001b, 0xffffffffu };
    for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); i++)
        CHECK(!agx_submit_devctl_allowed(fatal[i]));
    CHECK_EQ(dc0()->hdr->write, 1); /* only the one 0x1b push above */
    teardown();
}

TEST(devctl_round_trip_fake_consumer) {
    uint64_t fence = 0;
    uint8_t payload[60];

    setup();
    memset(payload, 0x5a, sizeof(payload));
    dc0()->hdr->write = dc0()->hdr->read = dc0()->hdr->cfi = 7; /* ring not at index 0 */
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, payload, &fence), AGX_OK);
    CHECK_EQ(fence, 1);
    CHECK_EQ(sub.fence_submitted, 1);
    CHECK_EQ(sub.target, 8);
    CHECK(sub.pending);
    CHECK_EQ(dc0()->hdr->write, 8);
    {
        agx_devctl_entry want = { .opcode = 0x1b };
        memcpy(want.payload, payload, 60);
        CHECK_MEM(dc0()->entries + 7 * 64, &want, 64);
    }
    CHECK_EQ(nsent, 1);
    CHECK_EQ(sent[0].role, 0);
    CHECK_EQ(sent[0].word, 0x84000000000011ULL);
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_EAGAIN); /* read still 7 */
    CHECK(sub.pending);
    dc0()->hdr->read = 8; /* the fake firmware consumed it */
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK(!sub.pending);
    CHECK_EQ(sub.fence_completed, 1);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    teardown();
}

TEST(zero_payload_when_null) {
    uint64_t fence;

    setup();
    memset(dc0()->entries, 0xa5, 64);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(*(uint32_t *)dc0()->entries, 0x1b);
    for (int i = 4; i < 64; i++)
        CHECK_EQ(dc0()->entries[i], 0);
    teardown();
}

TEST(devctl_completes_when_the_firmware_resyncs_read_to_the_tail) {
    uint64_t fence;

    setup();
    /* the firmware moves read := tail without stepping through the entry (G-2 3.5): same value as the target */
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(sub.target, 1);
    dc0()->hdr->cfi = 1;
    dc0()->hdr->read = 1;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 1);

    /* wrap: write 255 -> target 0 */
    dc0()->hdr->write = dc0()->hdr->read = dc0()->hdr->cfi = 255;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(sub.target, 0);
    CHECK_EQ(fence, 2);
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_EAGAIN);
    dc0()->hdr->read = 0;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 2);

    /* a read index that is not a valid u8 value (a corrupt or half-written word) never completes a request (Review Focus 1) */
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(sub.target, 1);
    dc0()->hdr->read = 0x101;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_EAGAIN);
    dc0()->hdr->read = 0xffffffffu;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_EAGAIN);
    CHECK_EQ(agx_submit_fence(&sub), 2);
    teardown();
}

TEST(fence_advances_on_completion_only) {
    uint64_t fence;

    setup();
    CHECK_EQ(agx_submit_fence(&sub), 0);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(fence, 1);
    CHECK_EQ(agx_submit_fence(&sub), 0); /* submitted, not completed */
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_EAGAIN);
    CHECK_EQ(agx_submit_fence(&sub), 0);
    dc0()->hdr->read = dc0()->hdr->write;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    /* polling again with nothing pending changes nothing */
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(fence, 2);
    CHECK_EQ(agx_submit_fence(&sub), 1); /* monotonic: still the completed one */
    dc0()->hdr->read = dc0()->hdr->write;
    CHECK_EQ(agx_submit_poll(&dev, &sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 2);
    teardown();
}

TEST(second_submit_while_pending_is_eagain) {
    uint64_t fence = 0;

    setup();
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    fence = 0xdead;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EAGAIN);
    CHECK_EQ(fence, 0xdead);
    CHECK_EQ(dc0()->hdr->write, 1); /* no second push */
    CHECK_EQ(nsent, 1);             /* no second kick */
    CHECK_EQ(sub.fence_submitted, 1);
    /* not-allowed is still EINVAL, not EAGAIN, while pending */
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x0b, NULL, &fence), AGX_EINVAL);
    teardown();
}

TEST(wait_times_out_and_counts) {
    uint64_t fence;

    setup();
    CHECK_EQ(agx_submit_wait(&dev, &sub, 100), AGX_OK); /* nothing pending */
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    CHECK_EQ(agx_submit_wait(&dev, &sub, 100), AGX_ETIMEDOUT);
    CHECK_EQ(sub.timeouts, 1);
    CHECK_EQ(f.udelays, 10);
    CHECK_EQ(f.udelay_us, 100);
    CHECK(sub.pending); /* the firmware may still finish it */
    CHECK_EQ(agx_submit_fence(&sub), 0);
    CHECK_EQ(agx_submit_wait(&dev, &sub, 0), AGX_ETIMEDOUT); /* one poll, no delay */
    CHECK_EQ(sub.timeouts, 2);
    CHECK_EQ(f.udelays, 10);
    dc0()->hdr->read = dc0()->hdr->write;
    CHECK_EQ(agx_submit_wait(&dev, &sub, 100), AGX_OK);
    CHECK_EQ(sub.timeouts, 2);
    CHECK_EQ(f.udelays, 10); /* completed at the first poll */
    CHECK_EQ(agx_submit_fence(&sub), 1);
    CHECK_EQ(AGX_SUBMIT_DEVCTL_TIMEOUT_US, 2000000u);
    teardown();
}

static unsigned wait_polls;
static void complete_after_three_delays(agx_os *os, uint32_t us)
{
    if (++wait_polls == 3)
        dc0()->hdr->read = dc0()->hdr->write;
}

TEST(wait_returns_ok_as_soon_as_the_read_index_arrives) {
    uint64_t fence;

    setup();
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    wait_polls = 0;
    f.os.udelay = complete_after_three_delays;
    CHECK_EQ(agx_submit_wait(&dev, &sub, AGX_SUBMIT_DEVCTL_TIMEOUT_US), AGX_OK);
    CHECK_EQ(wait_polls, 3);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    CHECK_EQ(sub.timeouts, 0);
    teardown();
}

/* T16 review L-1: a 32-bit `waited` wrapped for timeout_us in 0xfffffffb..0xffffffff and a firmware that never answers held the caller
 * forever. The spy answers only after 2^29 + 2 steps, far beyond timeout / 10 = 429496729 steps: a correct wait gives up before that. */
static uint64_t long_wait_steps;
static void complete_after_2_29_steps(agx_os *os, uint32_t us)
{
    if (++long_wait_steps == (1ull << 29) + 2)
        dc0()->hdr->read = dc0()->hdr->write;
}

TEST(wait_with_the_largest_timeout_gives_up_instead_of_wrapping) {
    uint64_t fence;

    setup();
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    long_wait_steps = 0;
    f.os.udelay = complete_after_2_29_steps;
    CHECK_EQ(agx_submit_wait(&dev, &sub, 0xffffffffu), AGX_ETIMEDOUT);
    CHECK(long_wait_steps <= 429496730ull);
    CHECK_EQ(sub.timeouts, 1);
    CHECK(sub.pending);
    teardown();
}

/* T16 review L-4: submit pushes, cleans, kicks and waits on ring DEVCTL(0) only, so every opcode the allowlist ever takes must be a role-0
 * opcode: widening the allowlist to a role-1 opcode must fail here, not time out on hardware. */
TEST(every_allowed_devctl_opcode_is_role_0) {
    unsigned allowed = 0;

    for (uint32_t op = 0; op < 0x40; op++) {
        uint64_t fence;
        uint32_t w0, w1;

        if (!agx_submit_devctl_allowed(op))
            continue;
        setup();
        w0 = dc0()->hdr->write;
        w1 = chans.ring[AGX_CHAN_RING_DEVCTL(1)].hdr->write;
        CHECK_EQ(agx_submit_devctl(&dev, &sub, op, NULL, &fence), AGX_OK);
        CHECK_EQ(dc0()->hdr->write, w0 + 1);
        CHECK_EQ(chans.ring[AGX_CHAN_RING_DEVCTL(1)].hdr->write, w1);
        CHECK_EQ(nsent, 1);
        CHECK_EQ(sent[0].role, 0);
        teardown();
        allowed++;
    }
    CHECK_EQ(allowed, 1); /* {0x1b}: a second entry must bring its own review of this test */
}

/* AU1-7 (VR 3 V-3, PROVEN bytes at FW VA 0xfffffc00000487e8): opcodes whose table byte is 0, i.e. not counted into e718 */
TEST(uncounted_mask_matches_the_firmware_table) {
    static const uint32_t uncounted[] = { 0x00, 0x0e, 0x13, 0x14, 0x15, 0x1a, 0x1b, 0x22, 0x2a, 0x2e, 0x2f, 0x3d, 0x3e, 0x3f };
    uint64_t m = 0;

    for (size_t i = 0; i < sizeof(uncounted) / sizeof(uncounted[0]); i++)
        m |= 1ULL << uncounted[i];
    CHECK_EQ(AGX_DEVCTL_UNCOUNTED_MASK, m);
    for (uint32_t op = 0; op < 0x40; op++) {
        _Bool u = 0;
        for (size_t i = 0; i < sizeof(uncounted) / sizeof(uncounted[0]); i++)
            u |= uncounted[i] == op;
        CHECK_EQ(agx_devctl_counted(op), !u);
    }
    /* outside the table: unknown, treated as counted */
    CHECK(agx_devctl_counted(0x40));
    CHECK(agx_devctl_counted(0x100));
    CHECK(agx_devctl_counted(0x8000001b));
    CHECK(agx_devctl_counted(0xffffffffu));
}

TEST(every_allowed_devctl_opcode_is_uncounted) {
    for (uint32_t op = 0; op < 0x40; op++)
        if (agx_submit_devctl_allowed(op))
            CHECK(!agx_devctl_counted(op));
    CHECK(agx_submit_devctl_allowed(0x1b) && !agx_devctl_counted(0x1b));
}

/* The host cookie (config +0x1c99) has no proven writer rule (VR S3, UNRESOLVED). This test proves that a full 0x1b round trip
 * (submit, fake firmware consumes, wait) issues no MMIO write at all and never touches a config-sized coherent block the test
 * holds as a sentinel; the submit core holds no pointer to the config block. The check on the real config block
 * +0x1c99..+0x1c9c is test_fwinit.c:535-550 (AU1-5). */
TEST(devctl_submit_never_touches_the_cookie) {
    uint64_t fence = 0;
    uint8_t *cfg;
    size_t i;
    uint64_t pa;

    setup();
    cfg = agx_alloc_coherent(&f.os, 0x2000, 0x4000, &pa);
    CHECK(cfg != NULL);
    memset(cfg, 0xa5, 0x2000);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    dc0()->hdr->read = sub.target; /* the fake firmware consumed it */
    CHECK_EQ(agx_submit_wait(&dev, &sub, AGX_SUBMIT_DEVCTL_TIMEOUT_US), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    for (i = 0; i < 0x2000; i++)
        if (cfg[i] != 0xa5)
            CHECK_EQ(i, 0xffffffff);
    CHECK_EQ(f.nwrites, 0);
    agx_free_coherent(&f.os, cfg, 0x2000);
    teardown();
}

/* T15 review carry: the pushed entry and the write index are cleaned, in that order, before the kick */
static struct { const void *va; size_t bytes; uint32_t val; size_t kicks_before; } spy[16];
static unsigned nspy;
static void spy_clean(agx_os *os, const void *va, size_t bytes)
{
    if (nspy < 16) {
        spy[nspy].va = va;
        spy[nspy].bytes = bytes;
        spy[nspy].val = va ? *(const volatile uint32_t *)va : 0;
        spy[nspy].kicks_before = nsent;
        nspy++;
    }
}

TEST(devctl_submit_cleans_the_entry_then_the_write_index_before_the_kick) {
    uint64_t fence;
    void (*real_clean)(agx_os *, const void *, size_t);
    const uint8_t *wr;
    const uint8_t *ent;

    setup();
    dc0()->hdr->write = dc0()->hdr->read = 3;
    wr = (const uint8_t *)&dc0()->hdr->write;
    ent = dc0()->entries + 3 * 64;
    real_clean = f.os.dcache_clean;
    f.os.dcache_clean = spy_clean;
    nspy = 0;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_OK);
    f.os.dcache_clean = real_clean;
    CHECK_EQ(nspy, 2);
    if (nspy != 2) {
        teardown();
        return;
    }
    /* first clean covers the 64-byte entry and sees opcode 0x1b already in memory */
    CHECK((const uint8_t *)spy[0].va <= ent && ent + 64 <= (const uint8_t *)spy[0].va + spy[0].bytes);
    CHECK_EQ(spy[0].val, 0x1b);
    /* second clean covers the write word and sees the new index 4 */
    CHECK((const uint8_t *)spy[1].va <= wr && wr + 4 <= (const uint8_t *)spy[1].va + spy[1].bytes);
    CHECK_EQ(spy[1].val, 4);
    CHECK_EQ(spy[0].kicks_before, 0);
    CHECK_EQ(spy[1].kicks_before, 0);
    CHECK_EQ(nsent, 1);
    teardown();
}

TEST(submit_refuses_before_touching_the_ring_when_kicks_cannot_be_sent) {
    uint64_t fence = 0xdead;

    setup();
    chans.submission_enabled = 0;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EINVAL);
    CHECK_EQ(dc0()->hdr->write, 0);
    CHECK(!sub.pending);
    chans.submission_enabled = 1;
    chans.send_kick = NULL;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EUNRESOLVED);
    CHECK_EQ(dc0()->hdr->write, 0);
    CHECK(!sub.pending);
    CHECK_EQ(sub.fence_submitted, 0);
    CHECK_EQ(fence, 0xdead);
    /* NULL arguments and an unbound device */
    CHECK_EQ(agx_submit_devctl(NULL, &sub, 0x1b, NULL, &fence), AGX_EINVAL);
    CHECK_EQ(agx_submit_devctl(&dev, NULL, 0x1b, NULL, &fence), AGX_EINVAL);
    teardown();
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EINVAL); /* dev->chans cleared by fini */
}

TEST(full_ring_changes_nothing) {
    uint64_t fence = 0xdead;

    setup();
    dc0()->hdr->write = 9;
    dc0()->hdr->read = 10; /* (write+1)&0xff == read */
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EIO);
    CHECK_EQ(dc0()->hdr->write, 9);
    CHECK(!sub.pending);
    CHECK_EQ(sub.fence_submitted, 0);
    CHECK_EQ(nsent, 0);
    CHECK_EQ(fence, 0xdead);
    teardown();
}

TEST(a_failed_kick_after_the_push_leaves_the_request_pending) {
    uint64_t fence = 0;

    setup();
    kick_status = AGX_EAGAIN;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EAGAIN);
    CHECK_EQ(dc0()->hdr->write, 1); /* the entry is in the ring and cannot be withdrawn */
    CHECK(sub.pending);
    CHECK_EQ(fence, 1);
    CHECK_EQ(sub.fence_submitted, 1);
    CHECK_EQ(agx_submit_fence(&sub), 0);
    kick_status = AGX_OK;
    CHECK_EQ(agx_submit_devctl(&dev, &sub, 0x1b, NULL, &fence), AGX_EAGAIN); /* pending: nothing more is pushed */
    CHECK_EQ(dc0()->hdr->write, 1);
    teardown();
}

TEST(dm_submit_is_unresolved_without_ring_write) {
    agx_dm_entry e = { .channel = 0x1234, .type = AGX_DM_CL, .stamp = 1, .slot = 2 };

    setup();
    for (unsigned ring = 0; ring < AGX_CHAN_DM_RINGS; ring++) {
        CHECK_EQ(agx_submit_dm(&dev, ring, &e), AGX_EUNRESOLVED);
        CHECK_EQ(chans.ring[ring].hdr->write, 0);
    }
    CHECK_EQ(agx_submit_dm(&dev, 0, NULL), AGX_EUNRESOLVED);
    CHECK_EQ(nsent, 0);
    CHECK(strstr(f.last_log, "dm-record") != NULL);
    teardown();
}

/* A8-L6 (final-review L-6): the DMA-buffer fence that DxgkDdiQueryCurrentFence reports. dxgkrnl reads CurrentFence as the last completed
 * DMA-buffer SubmissionFenceId, so it must never be the devctl counter of agx_submit. 32-bit WDDM fence ids; "after" is serial-number order.
 * Who completes a fence (the event type-1 stamp to fence mapping, G-3 U1/U2, U-4) is UNRESOLVED and has no caller. */
TEST(dmafence_starts_at_zero_and_null_is_zero) {
    struct agx_dmafence f = {0};

    CHECK_EQ(agx_dmafence_current(&f), 0);
    CHECK_EQ(agx_dmafence_current(NULL), 0);
    CHECK_EQ(agx_dmafence_submit(NULL, 1), AGX_EINVAL);
    CHECK_EQ(agx_dmafence_complete(NULL, 1), AGX_EINVAL);
}

TEST(dmafence_completed_never_runs_ahead_of_submitted) {
    struct agx_dmafence f = {0};

    CHECK_EQ(agx_dmafence_complete(&f, 1), AGX_EINVAL);  /* nothing submitted */
    CHECK_EQ(agx_dmafence_current(&f), 0);
    CHECK_EQ(agx_dmafence_submit(&f, 5), AGX_OK);
    CHECK_EQ(agx_dmafence_current(&f), 0);               /* submitting completes nothing */
    CHECK_EQ(agx_dmafence_complete(&f, 6), AGX_EINVAL);  /* past the last submitted */
    CHECK_EQ(agx_dmafence_current(&f), 0);
    CHECK_EQ(agx_dmafence_complete(&f, 3), AGX_OK);      /* WDDM: completing 3 completes everything up to 3 */
    CHECK_EQ(agx_dmafence_current(&f), 3);
    CHECK_EQ(agx_dmafence_complete(&f, 3), AGX_EINVAL);  /* not an advance */
    CHECK_EQ(agx_dmafence_complete(&f, 2), AGX_EINVAL);  /* never goes back */
    CHECK_EQ(agx_dmafence_current(&f), 3);
    CHECK_EQ(agx_dmafence_complete(&f, 5), AGX_OK);
    CHECK_EQ(agx_dmafence_current(&f), 5);
}

TEST(dmafence_submit_ids_only_advance) {
    struct agx_dmafence f = {0};

    CHECK_EQ(agx_dmafence_submit(&f, 0), AGX_EINVAL);    /* 0 is "nothing" */
    CHECK_EQ(agx_dmafence_submit(&f, 7), AGX_OK);
    CHECK_EQ(agx_dmafence_submit(&f, 7), AGX_EINVAL);
    CHECK_EQ(agx_dmafence_submit(&f, 6), AGX_EINVAL);
    CHECK_EQ(f.submitted, 7);
    CHECK_EQ(agx_dmafence_submit(&f, 8), AGX_OK);
    CHECK_EQ(f.submitted, 8);
}

TEST(dmafence_refuses_a_high_first_id_and_zero_at_the_wrap) {
    struct agx_dmafence f = {0};
    struct agx_dmafence w = { .submitted = 0xffffffffu, .completed = 0xffffffffu };

    /* first id after a zeroed struct must be 1..0x7fffffff (open design decision, see agx_submit.h) */
    CHECK_EQ(agx_dmafence_submit(&f, 0x80000000u), AGX_EINVAL);
    CHECK_EQ(agx_dmafence_submit(&f, 0xffffffffu), AGX_EINVAL);
    CHECK_EQ(f.submitted, 0);
    CHECK_EQ(f.completed, 0);
    /* id 0 is always refused, also right after 0xffffffff */
    CHECK_EQ(agx_dmafence_submit(&w, 0), AGX_EINVAL);
    CHECK_EQ(w.submitted, 0xffffffffu);
    CHECK_EQ(agx_dmafence_submit(&w, 1), AGX_OK);
    CHECK_EQ(w.submitted, 1);
    CHECK_EQ(w.completed, 0xffffffffu);
}

TEST(dmafence_orders_ids_across_the_32_bit_wrap) {
    struct agx_dmafence f = { .submitted = 0xfffffffeu, .completed = 0xfffffffeu };

    CHECK_EQ(agx_dmafence_submit(&f, 0xffffffffu), AGX_OK);
    CHECK_EQ(agx_dmafence_submit(&f, 2), AGX_OK);        /* 2 is after 0xffffffff in serial order */
    CHECK_EQ(agx_dmafence_complete(&f, 0xffffffffu), AGX_OK);
    CHECK_EQ(agx_dmafence_current(&f), 0xffffffffu);
    CHECK_EQ(agx_dmafence_complete(&f, 1), AGX_OK);
    CHECK_EQ(agx_dmafence_current(&f), 1);
    CHECK_EQ(agx_dmafence_complete(&f, 0xffffffffu), AGX_EINVAL); /* before 1 now */
    CHECK_EQ(agx_dmafence_current(&f), 1);
}

/* final-review-5 L-4 (A8-L6 review L-1): the old form of this test held a local agx_dmafence nothing could reach, so it could not fail. Now the
 * adapter-shaped pair is wired the way the glue will wire it: a DMA-buffer submission waits on its stamp word through agx_compl, and the devctl
 * round trip runs to completion beside it. The fence moves only when the stamp word reaches the requested value, never on the devctl read index. */
TEST(devctl_completion_never_moves_the_dma_buffer_fence) {
    uint64_t fence = 0;
    uint32_t words[AGX_STAMP_COUNT] = {0}, v = 0, n = 99;
    struct { struct agx_submit *sub; struct agx_dmafence d; struct agx_compl c; } a = { .sub = &sub };

    setup();
    agx_compl_init(&a.c, words);
    CHECK_EQ(agx_compl_record(&a.c, &a.d, &f.os, 1, 3, &v), AGX_OK);
    CHECK_EQ(agx_submit_devctl(&dev, a.sub, 0x1b, NULL, &fence), AGX_OK);
    dc0()->hdr->read = dc0()->hdr->write; /* firmware consumed it */
    CHECK_EQ(agx_submit_poll(&dev, a.sub), AGX_OK);
    CHECK_EQ(agx_submit_fence(a.sub), 1);
    CHECK_EQ(agx_compl_poll(&a.c, &a.d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_dmafence_current(&a.d), 0);              /* the devctl completion is not a stamp */
    words[3] = v;                                          /* the firmware's store (FUN_18a14:228) */
    CHECK_EQ(agx_compl_poll(&a.c, &a.d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(agx_dmafence_current(&a.d), 1);
    CHECK_EQ(agx_submit_fence(a.sub), 1);                 /* and the stamp moves nothing of the devctl fence */
    teardown();
}

/* A10-COMPL: the id-0 decision (A8-L6 re-review L-4). agx_dmafence_submit never accepts 0, so 0 is never a submitted id: completing it at the
 * wrap would report CurrentFence 0 ("nothing completed") after 0xffffffff had completed. Refused, nothing changed. */
TEST(dmafence_complete_refuses_id_0_also_at_the_wrap) {
    struct agx_dmafence w = { .submitted = 1, .completed = 0xffffffffu };

    CHECK_EQ(agx_dmafence_complete(&w, 0), AGX_EINVAL);
    CHECK_EQ(w.completed, 0xffffffffu);
    CHECK_EQ(agx_dmafence_current(&w), 0xffffffffu);
    CHECK_EQ(agx_dmafence_complete(&w, 1), AGX_OK);
    CHECK_EQ(agx_dmafence_current(&w), 1);
    w = (struct agx_dmafence){0};
    CHECK_EQ(agx_dmafence_complete(&w, 0), AGX_EINVAL);   /* and on a zeroed struct */
}

/* final-review-5 L-4 (A8-L6 review L-3, mutant M10): the barriers of the agx_dmafence accessors, guarded by behaviour through the host-only
 * hook in agx_submit_dmb. submit and complete: the barrier runs before the store (the field still holds the old value at the barrier).
 * current: the barrier runs after the load (a store the hook makes at the barrier is not in the returned value). */
extern void (*agx_submit_host_dmb_hook)(void);
static struct agx_dmafence *dmb_f;
static unsigned dmb_calls;
static uint32_t dmb_seen_submitted, dmb_seen_completed;
static uint32_t dmb_poke; /* nonzero: the hook stores it into dmb_f->completed */
static void dmb_spy(void)
{
    dmb_calls++;
    dmb_seen_submitted = dmb_f->submitted;
    dmb_seen_completed = dmb_f->completed;
    if (dmb_poke)
        dmb_f->completed = dmb_poke;
}

TEST(dmafence_barriers_sit_before_the_stores_and_after_the_load) {
    struct agx_dmafence d = {0};

    dmb_f = &d;
    dmb_poke = 0;
    agx_submit_host_dmb_hook = dmb_spy;
    dmb_calls = 0;
    CHECK_EQ(agx_dmafence_submit(&d, 4), AGX_OK);
    CHECK_EQ(dmb_calls, 1);
    CHECK_EQ(dmb_seen_submitted, 0);                       /* release: barrier, then the store */
    dmb_calls = 0;
    CHECK_EQ(agx_dmafence_complete(&d, 2), AGX_OK);
    CHECK_EQ(dmb_calls, 1);
    CHECK_EQ(dmb_seen_completed, 0);
    dmb_calls = 0;
    dmb_poke = 3;
    CHECK_EQ(agx_dmafence_current(&d), 2);                /* acquire: the load, then the barrier */
    CHECK_EQ(dmb_calls, 1);
    CHECK_EQ(d.completed, 3);
    agx_submit_host_dmb_hook = NULL;
}

/* ---- A10-COMPL: the completion source (G-3 sec 3-4, U1/U2; design U-4) ---- */

/* IOGPUEventMachine::testStamp kext code [PROVEN]: (int)requested - (int)completed < 1, the unmasked word (G-3 U7). */
TEST(stamp_reached_is_the_signed_unmasked_teststamp_compare) {
    CHECK(agx_stamp_reached(0x100, 0x100));
    CHECK(agx_stamp_reached(0x100, 0x200));
    CHECK(!agx_stamp_reached(0x200, 0x100));
    CHECK(!agx_stamp_reached(0x1ff, 0x105));               /* a low-byte mask would call this reached */
    CHECK(agx_stamp_reached(0xffffff00u, 0x00000000u));    /* serial order across the wrap */
    CHECK(!agx_stamp_reached(0x00000000u, 0xffffff00u));
}

/* AGXEventMachine::writeStamp kext code [PROVEN]: a new value must be the previous one + 0x100, else the kext panics. */
TEST(stamp_step_is_previous_plus_0x100) {
    CHECK_EQ(AGX_STAMP_STEP, 0x100);
    CHECK_EQ(AGX_STAMP_COUNT, 128);
    CHECK(agx_stamp_step_ok(0x1200, 0x1300));
    CHECK(!agx_stamp_step_ok(0x1200, 0x1200));
    CHECK(!agx_stamp_step_ok(0x1200, 0x1301));
    CHECK(!agx_stamp_step_ok(0x1200, 0x1400));
    CHECK(agx_stamp_step_ok(0xffffff00u, 0));
}

/* The descriptor as the firmware reads it (G-3 4.2 step 3, fw bfb0:337 local_118 = R + 0x2140, :1453 [6], :1471 [7]; FUN_18a14:219-228). */
TEST(stamp_desc_read_takes_the_firmware_offsets) {
    static uint8_t rec[0x2240];
    struct agx_stamp_desc d;
    uint64_t p = 0x0000123456789abcULL;
    uint32_t v = 0x4300, i = 77, s = 9, m = 0x80;

    memset(rec, 0xa5, sizeof(rec));
    memcpy(rec + 0x2140, &p, 8);
    memcpy(rec + 0x2150, &v, 4);
    memcpy(rec + 0x2154, &i, 4);
    memcpy(rec + 0x2158, &s, 4);
    memcpy(rec + 0x215c, &m, 4);
    agx_stamp_desc_read(rec, &d);
    CHECK_EQ(AGX_DM_REC1_STAMP_DESC, 0x2140);
    CHECK_EQ(d.ptr, p);
    CHECK_EQ(d.value, v);
    CHECK_EQ(d.index, i);
    CHECK_EQ(d.slot, s);
    CHECK_EQ(d.mask, m);
}

TEST(compl_without_stamp_words_refuses_stamp_word_and_changes_nothing) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t v = 0xdead, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, NULL);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 0, &v), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "stamp-word") != NULL);
    CHECK_EQ(v, 0xdead);
    CHECK_EQ(d.submitted, 0);
    CHECK_EQ(c.tail, 0);
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);   /* nothing pending: no word is needed */
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_compl_poll(NULL, &d, &f.os, &n), AGX_EINVAL);
    CHECK_EQ(agx_compl_record(NULL, &d, &f.os, 1, 0, &v), AGX_EINVAL);
}

TEST(compl_record_refuses_bad_index_bad_id_and_a_full_queue_without_a_trace) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v = 0xdead;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, AGX_STAMP_COUNT, &v), AGX_EINVAL); /* index 0..127 (128-bit mask, init cap 128) */
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 0, 1, &v), AGX_EINVAL);               /* agx_dmafence_submit refuses id 0 */
    CHECK_EQ(v, 0xdead);
    CHECK_EQ(c.tail, 0);
    CHECK_EQ(c.req_valid[0], 0);
    for (uint32_t i = 0; i < AGX_COMPL_DEPTH; i++)
        CHECK_EQ(agx_compl_record(&c, &d, &f.os, i + 1, 1, &v), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, AGX_COMPL_DEPTH + 1, 1, &v), AGX_EAGAIN);
    CHECK_EQ(d.submitted, AGX_COMPL_DEPTH);                /* the refused id was not handed to the fence */
    CHECK_EQ(c.requested[1], AGX_COMPL_DEPTH * AGX_STAMP_STEP);
}

TEST(compl_record_hands_out_previous_plus_0x100_seeded_from_the_word) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v = 0;

    fake_os_init(&f);
    words[5] = 0x1200;
    words[6] = 0xffffff07u;
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 5, &v), AGX_OK);
    CHECK_EQ(v, 0x1300);                                   /* idle: requested = completed, then the step */
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 5, &v), AGX_OK);
    CHECK_EQ(v, 0x1400);                                   /* from the last value handed out, not from the word */
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 3, 6, &v), AGX_OK);
    CHECK_EQ(v, 0x00000007u);                              /* the low byte stays, the serial wraps */
    CHECK(agx_stamp_step_ok(0xffffff07u, v));
    CHECK_EQ(d.submitted, 3);
    CHECK_EQ(agx_dmafence_current(&d), 0);                 /* recording completes nothing */
}

TEST(compl_poll_completes_the_reached_prefix_in_submission_order) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v2, v3, n;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 10, 5, &v1), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 11, 6, &v2), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 12, 5, &v3), AGX_OK);
    words[6] = v2;                                         /* the second is done, the first is not */
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_dmafence_current(&d), 0);                 /* reporting 11 would also complete 10 */
    words[5] = v1;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 2);
    CHECK_EQ(agx_dmafence_current(&d), 11);
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_dmafence_current(&d), 11);
    words[5] = v3;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(agx_dmafence_current(&d), 12);
    CHECK_EQ(c.head, c.tail);
}

/* final-review A10-COMPL M-1: the GPU finished two submissions of one stamp index within one poll period, so the word already holds the
 * second value. The word is compared with the newest value queued for that index, not with the head entry's value. */
TEST(compl_poll_one_word_at_the_second_value_of_an_index_completes_both) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v2, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 4, &v1), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 4, &v2), AGX_OK);
    words[4] = v2;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 2);
    CHECK_EQ(agx_dmafence_current(&d), 2);
    CHECK_EQ(c.stopped, 0);
}

/* The same rule with an unreached entry of another index between the two: the word ahead of the head's value is fine while it is not ahead of
 * the newest value for its index, and the prefix stops at the unreached entry. */
TEST(compl_poll_word_ahead_of_head_value_but_not_of_newest_completes_the_prefix) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v2, v3, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 4, &v1), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 5, &v2), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 3, 4, &v3), AGX_OK);
    words[4] = v3;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(agx_dmafence_current(&d), 1);
    CHECK_EQ(c.stopped, 0);
    words[5] = v2;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 2);
    CHECK_EQ(agx_dmafence_current(&d), 3);
    CHECK_EQ(c.stopped, 0);
}

/* The firmware stores exactly the descriptor's value (FUN_18a14:228), so a word after every value handed out for its index is not a
 * completion: the source stops (protocol error), completes nothing, and stays stopped until agx_compl_init. */
TEST(compl_poll_stops_on_a_word_ahead_of_every_requested_value) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v2, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 2, &v1), AGX_OK);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 2, &v2), AGX_OK);
    words[2] = v2 + AGX_STAMP_STEP;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_EIO);
    CHECK_EQ(n, 0);
    CHECK(c.stopped);
    CHECK_EQ(c.proto_err, 1);
    CHECK_EQ(agx_dmafence_current(&d), 0);
    words[2] = v2;                                         /* a later sane word does not restart it */
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_EIO);
    CHECK_EQ(agx_dmafence_current(&d), 0);
    CHECK_EQ(c.proto_err, 1);
}

/* final-review-7 M-1 (A11-M1): agx_compl_record runs on another CPU while the poll DPC runs (agx_submit.h, single producer / single
 * consumer). The hook fires at the poll's first barrier, the acquire right after its tail read: there "the other CPU" records a second
 * submission on the same stamp index (published after the poll's tail snapshot) and "the firmware" completes both, storing the second value.
 * The word is then after every value inside the snapshot but not after a value handed out before it was read: the poll must re-read tail
 * before it declares a protocol error, complete entry 1 (the prefix walk stays on the snapshot) and leave entry 2 to the next poll. */
static struct agx_compl race_c;
static struct agx_dmafence race_d;
static uint32_t race_words[AGX_STAMP_COUNT], race_v2, race_extra; /* race_extra: added to the stored word (0 = exactly v2) */
static agx_status race_st;
static unsigned race_armed;
static void race_record_at_the_poll_barrier(void)
{
    if (!race_armed)
        return;
    race_armed = 0;                                        /* once; agx_compl_record's own barriers come back here */
    race_st = agx_compl_record(&race_c, &race_d, &f.os, 2, 4, &race_v2);
    race_words[4] = race_v2 + race_extra;
}

TEST(compl_poll_rereads_tail_before_a_protocol_error_for_a_record_at_its_barrier) {
    uint32_t v1, n = 99;

    fake_os_init(&f);
    memset(race_words, 0, sizeof(race_words));
    race_d = (struct agx_dmafence){0};
    agx_compl_init(&race_c, race_words);
    CHECK_EQ(agx_compl_record(&race_c, &race_d, &f.os, 1, 4, &v1), AGX_OK);
    race_extra = 0;
    race_st = AGX_EINVAL;
    race_armed = 1;
    agx_submit_host_dmb_hook = race_record_at_the_poll_barrier;
    CHECK_EQ(agx_compl_poll(&race_c, &race_d, &f.os, &n), AGX_OK);
    agx_submit_host_dmb_hook = NULL;
    CHECK_EQ(race_armed, 0);                               /* the hook ran inside the poll */
    CHECK_EQ(race_st, AGX_OK);
    CHECK_EQ(race_v2, v1 + AGX_STAMP_STEP);
    CHECK_EQ(n, 1);                                        /* entry 1 only: entry 2 is past the poll's snapshot */
    CHECK_EQ(agx_dmafence_current(&race_d), 1);
    CHECK_EQ(race_c.stopped, 0);
    CHECK_EQ(race_c.proto_err, 0);
    CHECK_EQ(race_c.head, 1);
    CHECK_EQ(race_c.tail, 2);
    CHECK_EQ(agx_compl_poll(&race_c, &race_d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 1);                                        /* the next poll completes entry 2 */
    CHECK_EQ(agx_dmafence_current(&race_d), 2);
    CHECK_EQ(race_c.head, race_c.tail);
    CHECK_EQ(race_c.stopped, 0);
}

/* The re-read only widens the view to values handed out before the word was read: a word after the newest value of the re-read range is
 * still a protocol error (same interleaving, the stored word one step past the second value). */
TEST(compl_poll_reread_tail_still_stops_on_a_word_ahead_of_the_reread_range) {
    uint32_t v1, n = 99;

    fake_os_init(&f);
    memset(race_words, 0, sizeof(race_words));
    race_d = (struct agx_dmafence){0};
    agx_compl_init(&race_c, race_words);
    CHECK_EQ(agx_compl_record(&race_c, &race_d, &f.os, 1, 4, &v1), AGX_OK);
    race_extra = AGX_STAMP_STEP;
    race_st = AGX_EINVAL;
    race_armed = 1;
    agx_submit_host_dmb_hook = race_record_at_the_poll_barrier;
    CHECK_EQ(agx_compl_poll(&race_c, &race_d, &f.os, &n), AGX_EIO);
    agx_submit_host_dmb_hook = NULL;
    CHECK_EQ(race_armed, 0);
    CHECK_EQ(race_st, AGX_OK);
    CHECK_EQ(n, 0);
    CHECK(race_c.stopped);
    CHECK_EQ(race_c.proto_err, 1);
    CHECK_EQ(agx_dmafence_current(&race_d), 0);
    CHECK_EQ(race_c.head, 0);
}

/* final-review-7 L-2 (A11-M1): a stopped source refuses new records by name ("stopped", AGX_EIO) and changes nothing: no fence id handed
 * out, no value, no queue entry, no requested value. agx_compl_init restarts it. */
TEST(compl_record_refuses_after_the_source_stopped_and_changes_nothing) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v = 0xdead, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 2, &v1), AGX_OK);
    words[2] = v1 + AGX_STAMP_STEP;                        /* run-ahead: the source stops */
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_EIO);
    CHECK(c.stopped);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 3, &v), AGX_EIO);
    CHECK(strstr(f.last_log, "stopped") != NULL);
    CHECK(strstr(f.last_log, "fence 2 not submitted") != NULL);
    CHECK_EQ(v, 0xdead);
    CHECK_EQ(d.submitted, 1);
    CHECK_EQ(c.tail, 1);
    CHECK_EQ(c.req_valid[0], 1u << 2);                     /* index 3 got no value */
    CHECK_EQ(c.requested[3], 0);
    agx_compl_init(&c, words);                             /* the documented restart */
    d = (struct agx_dmafence){0};                          /* with the fence, as the header says for a reset */
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 3, &v), AGX_OK);
    CHECK_EQ(v, AGX_STAMP_STEP);
}

/* final-review-7 L-2 (A11-M1): there is no withdraw. An entry recorded but never kicked (the caller's descriptor write or kick failed after
 * agx_compl_record) is never completed and blocks every later entry, also a reached one, until agx_compl_init: fail closed, no false
 * completion. The wiring task orders every refusable step before agx_compl_record (agx_submit.h). */
TEST(compl_an_entry_never_kicked_blocks_later_entries_until_init) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v1, v2, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 1, 7, &v1), AGX_OK); /* its kick fails: the firmware never stores v1 */
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 2, 8, &v2), AGX_OK);
    words[8] = v2;
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
        CHECK_EQ(n, 0);
    }
    CHECK_EQ(agx_dmafence_current(&d), 0);
    CHECK_EQ(c.stopped, 0);
    CHECK_EQ(c.head, 0);
}

/* The two unknowns of the path stay named refusals: which stamp index a DataMaster submission owns (G-3 U2) and who fills the descriptor
 * with which list slot and +0x1c mask (G-3 U1). Neither writes anything. */
TEST(compl_stamp_index_and_desc_write_are_named_refusals) {
    static uint8_t rec[0x2240], zero[0x2240];
    uint32_t idx = 0xdead;

    fake_os_init(&f);
    CHECK_EQ(agx_compl_stamp_index(&f.os, 0, &idx), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "stamp-index") != NULL);
    CHECK_EQ(idx, 0xdead);
    CHECK_EQ(agx_stamp_desc_write(&f.os, rec, 0x1000, 0x100, 1), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "stamp-desc") != NULL);
    CHECK(memcmp(rec, zero, sizeof(rec)) == 0);
}

/* End to end over the event ring: the firmware model of FUN_18a14 (store *D.ptr = D.value, set bit D.index, post one type-1 entry through
 * FUN_234c8) against agx_fwring_drain and agx_compl_poll. The type-1 bit is a wake-up hint (G-3 sec 3): a bit with no word store completes
 * nothing, and the word completes the fence whether or not the hint was taken. The descriptor is filled by the test, because its writer is
 * the stamp-desc refusal above. */
static void fw_complete(const uint8_t *rec, struct agx_fwring_set *s, int store_word)
{
    struct agx_stamp_desc dsc;
    struct agx_fwring *r = &s->ring[AGX_FWR_EVENT];
    uint32_t e[AGX_FWRING_DWORDS] = {0}, w = r->hdr[8];

    agx_stamp_desc_read(rec, &dsc);
    if (store_word)
        *(volatile uint32_t *)(uintptr_t)dsc.ptr = dsc.value;
    e[0] = AGX_FWR_TYPE_STAMPS;
    e[1 + dsc.index / 32] = 1u << (dsc.index % 32);
    memcpy((uint8_t *)(uintptr_t)r->data + (size_t)w * AGX_FWRING_ENTRY, e, AGX_FWRING_ENTRY);
    r->hdr[8] = (w + 1) % r->slots;
}

TEST(compl_end_to_end_type1_hint_then_the_word_completes_the_fence) {
    static uint8_t rec[0x2240], evdata[0x100 * AGX_FWRING_ENTRY];
    static uint32_t evhdr[12];
    static struct agx_fwring_set s;
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v, st[4], n;
    uint64_t p = (uint64_t)(uintptr_t)&words[97];
    uint32_t idx = 97;

    fake_os_init(&f);
    memset(&s, 0, sizeof(s));
    memset(evhdr, 0, sizeof(evhdr));
    s.ring[AGX_FWR_EVENT] = (struct agx_fwring){ .hdr = evhdr, .data = evdata, .slots = 0x100, .mask = 0x2a000ffd3ULL };
    s.bound = 1;
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 7, idx, &v), AGX_OK);
    memcpy(rec + 0x2140, &p, 8);
    memcpy(rec + 0x2150, &v, 4);
    memcpy(rec + 0x2154, &idx, 4);
    fw_complete(rec, &s, 0);                               /* a hint with no store */
    CHECK_EQ(agx_fwring_drain(&s, &f.os), 1);
    agx_fwring_take_stamps(&s, st);
    CHECK_EQ(st[3], 1u << 1);                              /* index 97 */
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_dmafence_current(&d), 0);
    fw_complete(rec, &s, 1);
    CHECK_EQ(agx_fwring_drain(&s, &f.os), 1);
    CHECK_EQ(words[97], v);
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(agx_dmafence_current(&d), 7);
}

/* A fence reset without agx_compl_init (for example a zeroed agx_dmafence on a new StartDevice) makes agx_dmafence_complete refuse the
 * reached id: the source stops, releases nothing, and the fence stays as it is. */
TEST(compl_poll_stops_when_the_fence_refuses_the_reached_id) {
    struct agx_compl c;
    struct agx_dmafence d = {0};
    uint32_t words[AGX_STAMP_COUNT] = {0}, v, n = 99;

    fake_os_init(&f);
    agx_compl_init(&c, words);
    CHECK_EQ(agx_compl_record(&c, &d, &f.os, 5, 0, &v), AGX_OK);
    d = (struct agx_dmafence){0};
    words[0] = v;
    CHECK_EQ(agx_compl_poll(&c, &d, &f.os, &n), AGX_EIO);
    CHECK_EQ(n, 0);
    CHECK(c.stopped);
    CHECK_EQ(c.head, 0);
    CHECK_EQ(agx_dmafence_current(&d), 0);
}
