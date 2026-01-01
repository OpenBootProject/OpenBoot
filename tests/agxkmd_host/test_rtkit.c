// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_asc_mbox.h"
#include "agx_mm.h"
#include "agx_rtkit.h"
#include "agx_uat.h"
#include "fake_uat_walk.h"

#define ASC 0x2302600000ULL /* gfx-asc core block, observation asc-nodes.tsv:15 */
#define R(off) (ASC + (off))
#define PENDING_ONE 0x100000u /* OUTBOX0_CTRL bits[23:20] = 1 */
/* A 16 KiB-aligned init block VA inside the firmware CPU's slot 2 (plan AU4-1); every bank-0 VA is refused by agx_rtkit_gfx_init */
#define SLOT2_BLK 0xfffffc2000004000ULL

static fake_os f;
static agx_dev dev;
static struct agx_rtkit rk;
static struct agx_uat uat;

/* AU4-4: RTKit buffers map into the firmware CPU's slot 2 (range 9) through the shared L2; a fake shared-L2 page stands in for
 * gfx-shared-l2-region-base (M5 ADT 0x10bfff24000 [PROVEN ioreg 12271], a label here) */
static uint64_t shl2_page[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000)));
#define SHL2_PA 0x10bfff24000ULL
/* the buffer class the maintainer would decide after HWQ-A18 add. 6 item 3 (unk-Q3-r4): 0x3 (SHARED_RW). A test stand-in only; nothing in the driver sets it */
#define TEST_BUF_FLAGS 0x3u

static void setup(void)
{
    fake_os_init(&f);
    f.low_pa = 2; /* buffer PAs fit the UAT's 42-bit field, L3 PAs the shared-L2 descriptor's 41 bits */
    dev = (agx_dev){.os = &f.os, .asc_base = ASC};
    fake_os_set64(&f, AGX_OFF_ASC_GFX_RVBAR, 1); /* dev.gfx_base is 0 here: RVBAR bit 0 = image loaded (T1 precondition) */
    CHECK_EQ(agx_uat_init(&uat, &f.os), AGX_OK);
    memset(shl2_page, 0, sizeof shl2_page);
    uat.shl2 = shl2_page;
    uat.shl2_pa = SHL2_PA;
    dev.uat = &uat;
    agx_rtkit_init(&rk, &dev);
    rk.buf_flags = TEST_BUF_FLAGS; /* AU4-4 fixture line: the default (0) is UNRESOLVED and maps nothing, see buffer_request_class_unresolved_... */
}

/* INBOX items the host sent, as (word0, word1) pairs, oldest first */
static size_t sends(uint64_t out[][2], size_t max)
{
    size_t n, k = 0;
    const struct fake_os_write *w = fake_os_writes(&f, &n);

    for (size_t i = 0; i + 1 < n && k < max; i++)
        if (w[i].addr == R(AGX_ASC_INBOX0_DATA0) && w[i + 1].addr == R(AGX_ASC_INBOX0_DATA1)) {
            out[k][0] = w[i].value;
            out[k][1] = w[i + 1].value;
            k++;
        }
    return k;
}

static int polls;

static void not_full_on_third_poll(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_INBOX0_CTRL) && ++polls == 3)
        fake_os_set32(os, R(AGX_ASC_INBOX0_CTRL), 0);
}

TEST(mbox_send_waits_for_not_full) {
    uint64_t s[2][2];

    setup();
    fake_os_set32(&f, R(AGX_ASC_INBOX0_CTRL), AGX_ASC_INBOX0_CTRL_FULL);
    f.on_read = not_full_on_third_poll;
    polls = 0;
    CHECK_EQ(agx_mbox_send(&dev, 0x1122334455667788ULL, 0x20, 1000), AGX_OK);
    CHECK_EQ(polls, 3);
    CHECK_EQ(f.udelays, 2);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], 0x1122334455667788ULL);
    CHECK_EQ(s[0][1], 0x20);
}

TEST(mbox_send_times_out_when_full) {
    setup();
    fake_os_set32(&f, R(AGX_ASC_INBOX0_CTRL), AGX_ASC_INBOX0_CTRL_FULL);
    CHECK_EQ(agx_mbox_send(&dev, 1, 2, 100), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 0);
    CHECK(f.udelay_us >= 100);
}

static uint64_t reads[8];
static unsigned nreads;

static void record_reads(fake_os *os, uint64_t addr)
{
    if (nreads < 8)
        reads[nreads++] = addr;
}

TEST(mbox_recv_returns_pending_words_word1_first) {
    uint64_t m0 = 0, m1 = 0;

    setup();
    CHECK(!agx_mbox_rx_ready(&dev));
    fake_os_set64(&f, R(AGX_ASC_OUTBOX0_DATA0), 0x00100000000c000bULL);
    fake_os_set64(&f, R(AGX_ASC_OUTBOX0_DATA1), 0x0010000000000000ULL);
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), PENDING_ONE);
    CHECK(agx_mbox_rx_ready(&dev));
    f.on_read = record_reads;
    nreads = 0;
    CHECK_EQ(agx_mbox_recv(&dev, &m0, &m1, 100), AGX_OK);
    CHECK_EQ(m0, 0x00100000000c000bULL);
    CHECK_EQ(m1, 0x0010000000000000ULL);
    CHECK_EQ(nreads, 3);
    CHECK_EQ(reads[0], R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(reads[1], R(AGX_ASC_OUTBOX0_DATA0)); /* word0 first: hardware run gpu-real-m1 (the RECV1 read takes the entry) */
    CHECK_EQ(reads[2], R(AGX_ASC_OUTBOX0_DATA1));
}

TEST(asc_start_enables_outbox_then_sets_run) {
    size_t n;

    setup();
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), AGX_ASC_OUTBOX0_CTRL_EMPTY);
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(w[0].addr, R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(w[0].value, AGX_ASC_OUTBOX0_CTRL_EMPTY | AGX_ASC_OUTBOX0_CTRL_ENABLE);
    CHECK_EQ(w[1].addr, R(AGX_ASC_CPU_CONTROL));
    CHECK_EQ(w[1].value, AGX_ASC_CPU_CONTROL_RUN);
}

TEST(codec_round_trip) {
    /* START_EP for 0x20: the observation literal 0x5<<52 | ep<<32 | 2 */
    uint64_t w = agx_rtkit_make(AGX_RTKIT_EP_MGMT, AGX_RTKIT_MGMT_START_EP, (0x20ULL << 32) | 2);

    CHECK_EQ(w, 0x0050002000000002ULL);
    CHECK_EQ(agx_rtkit_msg_type(w), 5);
    CHECK_EQ(agx_rtkit_msg_type(AGX_RTKIT_HELLO_ACK_WORD), AGX_RTKIT_MGMT_HELLO_ACK);
    /* word1 as received: endpoint in [31:0], end marker in the high dword */
    CHECK_EQ(agx_rtkit_msg_ep(0x0010000000000021ULL), 0x21);
    CHECK_EQ(agx_rtkit_msg_ep(0), 0);
}

/* Scripted firmware: fw[i] is placed in the outbox once the host has sent fw[i].after items; the
 * host's read of OUTBOX0_DATA0 (the last read of the pair) pops it. */
static struct { uint64_t w0, w1; unsigned after; } fw[6];
static unsigned fw_n, fw_next;

static unsigned host_items(fake_os *os)
{
    size_t n;
    unsigned k = 0;
    const struct fake_os_write *w = fake_os_writes(os, &n);

    for (size_t i = 0; i < n; i++)
        k += w[i].addr == R(AGX_ASC_INBOX0_DATA1);
    return k;
}

static void firmware(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_OUTBOX0_CTRL)) {
        if (fw_next < fw_n && host_items(os) >= fw[fw_next].after) {
            fake_os_set64(os, R(AGX_ASC_OUTBOX0_DATA0), fw[fw_next].w0);
            fake_os_set64(os, R(AGX_ASC_OUTBOX0_DATA1), fw[fw_next].w1);
            fake_os_set32(os, R(AGX_ASC_OUTBOX0_CTRL), PENDING_ONE);
        } else {
            fake_os_set32(os, R(AGX_ASC_OUTBOX0_CTRL), 0);
        }
    } else if (addr == R(AGX_ASC_OUTBOX0_DATA0)) {
        fw_next++;
    }
}

#define HELLO(min, max) ((1ULL << 52) | ((uint64_t)(max) << 16) | (min))
#define ROLLCALL(base, bitmap) ((8ULL << 52) | ((uint64_t)(base) << 32) | (bitmap))

TEST(boot_hello_rollcall_start_endpoints_power) {
    uint64_t s[12][2];
    unsigned started_unknown = 0;

    setup();
    fw[0] = (typeof(fw[0])){HELLO(11, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(0, 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4), 0, 1};
    fw[2] = (typeof(fw[0])){ROLLCALL(1, 3) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 2};
    fw_n = 3;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(rk.state, AGX_RTKIT_ROLLCALL_DONE);
    CHECK_EQ(rk.announced, (1ULL << 1 | 1ULL << 2 | 1ULL << 3 | 1ULL << 4 | 1ULL << 0x20 | 1ULL << 0x21));
    CHECK_EQ(sends(s, 12), 10);
    CHECK_EQ(s[0][0], AGX_RTKIT_HELLO_ACK_WORD);
    CHECK_EQ(s[1][0], 0x0080000000000001ULL); /* group 0: bit0 set (no group base) */
    CHECK_EQ(s[2][0], 0x0088000100000000ULL); /* group 1 + done echoed, bit0 clear */
    /*: START_EP 0x20 and 0x21 first, then EVERY announced system endpoint ascending —
     * kdebug (3) included (S1-C item 5, the the analysis generic rule: all announced system endpoints are
     * started, known or not; the live firmware is authoritative) */
    CHECK_EQ(s[3][0], 0x0050002000000002ULL);
    CHECK_EQ(s[4][0], 0x0050002100000002ULL);
    CHECK_EQ(s[5][0], 0x0050000100000002ULL);
    CHECK_EQ(s[6][0], 0x0050000200000002ULL);
    CHECK_EQ(s[7][0], 0x0050000300000002ULL);
    CHECK_EQ(s[8][0], 0x0050000400000002ULL);
    CHECK_EQ(s[9][0], 0x00b0000000000020ULL); /* AP_PWR_STATE on */
    for (int i = 0; i < 10; i++)
        CHECK_EQ(s[i][1], AGX_RTKIT_EP_MGMT);
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        started_unknown += strstr(f.log_hist[i], "starting unknown system endpoint 0x3") != NULL;
    CHECK_EQ(started_unknown, 1); /* one bounded witness line for the kdebug start */
}

TEST(boot_rejects_unknown_version) {
    uint64_t s[2][2];

    setup();
    fw[0] = (typeof(fw[0])){HELLO(13, 14), 0, 0};
    fw_n = 1;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_EIO);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], AGX_RTKIT_HELLO_BAD_VERSION);
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_MGMT);
}

/* the leaf PTE of a VA in the test UAT as the firmware CPU walks it (slot 2 through the shared L2, AU4-4), 0 if no table covers it */
static uint64_t leaf_pte(uint64_t va)
{
    uint64_t leaf = 0;

    return fake_uat_walk(&uat, AGX_UAT_CTX_FW, va, NULL, &leaf) ? leaf : 0;
}

/* every alloc_coherent call, oldest first, and an optional failure point */
static struct { size_t bytes, align; } allocs[8];
static uint64_t first_alloc_pa; /* PA the first spied allocation returned */
static unsigned nallocs, fail_from_alloc; /* 1-based number of the first call that fails, 0 = never */
static void *(*real_alloc)(agx_os *, size_t, size_t, uint64_t *);

static void *spy_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    if (nallocs < sizeof allocs / sizeof allocs[0]) {
        allocs[nallocs].bytes = bytes;
        allocs[nallocs].align = align;
    }
    nallocs++;
    if (fail_from_alloc && nallocs >= fail_from_alloc)
        return NULL;
    {
        void *p = real_alloc(os, bytes, align, out_pa);

        if (nallocs == 1 && p != NULL)
            first_alloc_pa = *out_pa;
        return p;
    }
}

static void spy_allocs(void)
{
    real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = spy_alloc;
    nallocs = 0;
    fail_from_alloc = 0;
}

#define CRASH_REQ(count) ((1ULL << AGX_RTKIT_BUF_UNIT_SHIFT) | ((uint64_t)(count) << AGX_RTKIT_BUF_COUNT_SHIFT)) /* cmd 0, 4 KiB units, address 0 */

TEST(buffer_request_replies_with_a_uat_va_not_the_pa) {
    uint64_t s[2][2];
    uint64_t req = CRASH_REQ(4);
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, req, AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK(b->va != NULL);
    CHECK_EQ(b->bytes, 0x4000);
    CHECK_EQ(b->gpu_va, AGX_RTKIT_BUF_VA_BASE); /*: the firmware dereferences the reply address as a UAT VA */
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], req | (AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK)); /* AU4-4: the 44-bit field of the slot-2 VA */
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_CRASHLOG);
    CHECK((b->gpu_va & AGX_RTKIT_BUF_ADDR_MASK) != (b->pa & AGX_RTKIT_BUF_ADDR_MASK));
    CHECK_EQ(agx_fwcpu_reply_va(s[0][0] & AGX_RTKIT_BUF_ADDR_MASK), b->gpu_va); /* AU4-4: the firmware sign-extends the field from bit 43 back to
                                                                                  * the slot-2 VA (was: gpu_va >> 43 == 0, a bank-0 VA) */
}

TEST(buffer_is_allocated_16k_aligned_and_whole_pages) {
    setup();
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK(nallocs >= 1);
    CHECK_EQ(allocs[0].bytes, 0x4000); /* the buffer is the first allocation, the UAT tables follow */
    CHECK_EQ(allocs[0].align, 0x4000);
    CHECK_EQ(rk.shmem[AGX_RTKIT_EP_CRASHLOG].pa & 0x3fff, 0);
}

/* AU4-4 (renamed from buffer_is_mapped_with_the_firmware_leaf_template_in_bank_0, which expected class (a) 0x0080000000000c0b in bank 0): the
 * buffer is a slot-2 VA in range 9 and, with the maintainer's class (test stand-in buf_flags 0x3), its leaf is agx_uat_pte_live(pa, 0x3, bank 1) */
TEST(buffer_is_mapped_in_slot_2_with_the_shared_rw_live_leaf) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t pa, want;
    enum agx_uat_class cls;
    bool bank1;

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK(agx_fwcpu_va_ok(b->gpu_va, b->map_bytes));
    CHECK(b->gpu_va >= AGX_MM_FW9_RTKIT_BASE && b->gpu_va + b->map_bytes <= agx_mm_band_end(AGX_MM_BAND_FW9));
    CHECK_EQ(agx_uat_pte_live(b->pa & AGX_UAT_PA_MASK, 0x3, true, &want), AGX_OK);
    CHECK_EQ(leaf_pte(b->gpu_va), want);
    CHECK_EQ(leaf_pte(b->gpu_va), (b->pa & AGX_UAT_PA_MASK) | 0x00c0000000000443ULL);
    CHECK(agx_uat_pte_decode(leaf_pte(b->gpu_va), &pa, &cls, &bank1));
    CHECK_EQ(pa, b->pa & AGX_UAT_PA_MASK);
    CHECK_EQ(cls, AGX_UAT_CLASS_SHARED_RW);
    CHECK(bank1);
    CHECK_EQ(uat.root[1][2], 0); /* the driver's bank-1 root entry 2 is not written */
}

TEST(buffer_not_a_whole_number_of_pages_maps_the_rounded_up_pages_and_keeps_its_length) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_SYSLOG];
    uint64_t va;

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_SYSLOG), AGX_OK); /* 5 * 4 KiB = 0x5000 */
    va = b->gpu_va;
    CHECK_EQ(b->bytes, 0x5000);
    CHECK_EQ(b->map_bytes, 0x8000);
    CHECK_EQ(leaf_pte(va) & AGX_UAT_PA_MASK, b->pa);
    CHECK_EQ(leaf_pte(va + 0x4000) & AGX_UAT_PA_MASK, b->pa + 0x4000); /* 16 KiB-contiguous */
    CHECK_EQ(leaf_pte(va + 0x8000), 0);
}

TEST(buffers_of_two_endpoints_get_disjoint_va_ranges) {
    struct agx_rtkit_shmem *c = &rk.shmem[AGX_RTKIT_EP_CRASHLOG], *l = &rk.shmem[AGX_RTKIT_EP_SYSLOG];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(1), AGX_RTKIT_EP_SYSLOG), AGX_OK);
    CHECK_EQ(c->gpu_va, AGX_RTKIT_BUF_VA_BASE);
    CHECK_EQ(l->gpu_va, c->gpu_va + c->map_bytes);
    CHECK(leaf_pte(c->gpu_va) != 0 && leaf_pte(l->gpu_va) != 0);
}

TEST(buffer_request_without_a_uat_is_refused_before_anything_is_allocated) {
    uint64_t s[2][2];
    unsigned before;

    setup();
    dev.uat = NULL;
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_EINVAL);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(sends(s, 2), 0);
}

TEST(buffer_request_beyond_the_va_band_is_refused_before_anything_is_allocated) {
    uint64_t s[2][2];
    unsigned before;

    setup();
    rk.buf_va_next = AGX_RTKIT_BUF_VA_END - 0x4000;
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM); /* needs 0x8000, 0x4000 left */
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK); /* exactly the rest fits */
    CHECK_EQ(rk.shmem[AGX_RTKIT_EP_CRASHLOG].gpu_va + 0x4000, AGX_RTKIT_BUF_VA_END);
}

#define UNIT_REQ(unit, count) (((uint64_t)(unit) << AGX_RTKIT_BUF_UNIT_SHIFT) | ((uint64_t)(count) << AGX_RTKIT_BUF_COUNT_SHIFT)) /* cmd 0, address 0 */

/* VR 2 S6 [PROVEN FW 0x38228-0x38244, 0x3c2c4-0x3c2e8]: the firmware builders emit unit 1 (4 KiB) or unit 2 (1 MiB) only */
static void unit_is_unresolved_and_allocates_nothing(unsigned unit, unsigned count)
{
    uint64_t s[2][2];
    unsigned before;

    setup();
    before = f.live_allocs;
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(unit, count), AGX_RTKIT_EP_CRASHLOG), AGX_EUNRESOLVED);
    CHECK_EQ(nallocs, 0);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(rk.buf_va_next, 0);
    CHECK_EQ(sends(s, 2), 0);
}

TEST(buffer_request_unit_3_is_unresolved_and_allocates_nothing) {
    unit_is_unresolved_and_allocates_nothing(3, 1);
}

TEST(buffer_request_unit_0_is_unresolved_and_allocates_nothing) {
    unit_is_unresolved_and_allocates_nothing(0, 1);
    unit_is_unresolved_and_allocates_nothing(0, 0);
}

TEST(buffer_request_count_0_is_einval_and_allocates_nothing) {
    uint64_t s[2][2];
    unsigned before;
    unsigned unit;

    for (unit = 1; unit <= 2; unit++) {
        setup();
        before = f.live_allocs;
        spy_allocs();
        CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(unit, 0), AGX_RTKIT_EP_CRASHLOG), AGX_EINVAL);
        CHECK_EQ(nallocs, 0);
        CHECK_EQ(f.live_allocs, before);
        CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
        CHECK_EQ(sends(s, 2), 0);
    }
}

TEST(buffer_request_unit_1_count_255_maps_0xff000_rounded_to_16k) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 255), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(b->bytes, 0xff000);
    CHECK_EQ(b->map_bytes, 0x100000); /* 0xff000 rounded up to 16 KiB */
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], UNIT_REQ(1, 255) | (AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK)); /* AU4-4: the 44-bit field of the slot-2 VA */
}

TEST(buffer_request_unit_2_count_1_maps_one_mib) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(2, 1), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(b->bytes, 0x100000);
    CHECK_EQ(b->map_bytes, 0x100000);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], UNIT_REQ(2, 1) | (AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK)); /* AU4-4: the 44-bit field of the slot-2 VA */
}

TEST(buffer_reply_address_is_16k_aligned_in_slot_2_and_nonzero) {
    static const struct { unsigned unit, count; } reqs[] = { {1, 1}, {1, 5}, {1, 255}, {2, 1}, {2, 3} };
    uint64_t s[8][2]; /* sends() returns every reply since setup(), oldest first */
    unsigned i;

    setup();
    for (i = 0; i < sizeof reqs / sizeof reqs[0]; i++) {
        uint64_t a;
        unsigned ep = (i & 1) ? AGX_RTKIT_EP_SYSLOG : AGX_RTKIT_EP_CRASHLOG;

        rk.shmem[ep] = (struct agx_rtkit_shmem){0}; /* one slot per endpoint: free it so every request builds a reply */
        CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(reqs[i].unit, reqs[i].count), ep), AGX_OK);
        CHECK_EQ(sends(s, 8), i + 1);
        a = s[i][0] & AGX_RTKIT_BUF_ADDR_MASK;
        CHECK(a != 0);
        CHECK_EQ(a & (AGX_RTKIT_BUF_PAGE - 1), 0);
        CHECK(agx_fwcpu_va_ok(agx_fwcpu_reply_va(a), 0x4000)); /* AU4-4: in slot 2 once sign-extended (was a >> 43 == 0) */
        CHECK_EQ(s[i][0] & ~AGX_RTKIT_BUF_ADDR_MASK, UNIT_REQ(reqs[i].unit, reqs[i].count));
    }
}

/* VR2 Q2 [PROVEN armfw_g17x.0 g17s FUN_384c8]: with __rtk_crashlog_is_local = 1 the firmware offers _gCrashLog (bit 52, bits 55:54 = 0,
 * address != 0) and waits for no reply; host rule (Ruling VR2 3, INFERRED): record it, no reply, no mapping. Count 8 is INFERRED. */
#define OFFER_WORD(addr) ((1ULL << 52) | (8ULL << 44) | (addr))

TEST(crashlog_offer_is_recorded_and_gets_no_reply) {
    uint64_t s[2][2];
    unsigned before;

    setup();
    before = f.live_allocs;
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(nallocs, 0);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(rk.buf_va_next, 0);
    CHECK(rk.crashlog_offer.seen);
    CHECK_EQ(rk.crashlog_offer.addr, 0x110000ULL);
    CHECK_EQ(rk.crashlog_offer.unit, 1);
    CHECK_EQ(rk.crashlog_offer.count, 8);
    CHECK(strstr(f.last_log, "crashlog buffer offered at 0x110000 unit 1 count 8, kept by the IOP, no reply") != NULL);
}

/* SECRF F1: every offer is counted (agx_gpu_recover's reset watch ends on the count moving), also a repeat of the same record */
TEST(every_crashlog_offer_is_counted) {
    setup();
    CHECK_EQ(rk.crash_offers, 0);
    CHECK_EQ(agx_rtkit_handle(&dev, OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(rk.crash_offers, 1);
    CHECK_EQ(agx_rtkit_handle(&dev, OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(rk.crash_offers, 2);
}

TEST(crashlog_offer_twice_keeps_the_newest) {
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(agx_rtkit_handle(&dev, (2ULL << 52) | (3ULL << 44) | 0x220000ULL, AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK(rk.crashlog_offer.seen);
    CHECK_EQ(rk.crashlog_offer.addr, 0x220000ULL);
    CHECK_EQ(rk.crashlog_offer.unit, 2);
    CHECK_EQ(rk.crashlog_offer.count, 3);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(f.nlog, 2);
}

TEST(syslog_offer_stays_unresolved) {
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_SYSLOG), AGX_EUNRESOLVED);
    CHECK_EQ(sends(s, 2), 0);
    CHECK(!rk.crashlog_offer.seen);
}

TEST(crashlog_request_without_address_still_allocates_and_replies) {
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], UNIT_REQ(1, 4) | (AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK)); /* AU4-4: the 44-bit field of the slot-2 VA */
    CHECK(!rk.crashlog_offer.seen);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va != NULL);
}

/* VR2 Q2 [PROVEN]: set 1 creates 0x22 "gfx_iop_msgs" and 0x23 "gfx_iop_ints"; round-3 erratum: the host duty stays UNRESOLVED, so they are
 * logged once and never started (the start list is unchanged) */
TEST(iop_endpoints_0x22_0x23_announced_are_not_started) {
    uint64_t s[8][2];
    unsigned i, logged = 0;

    setup();
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(1, 0xf) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 1};
    fw_n = 2;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(sends(s, 8), 5);
    CHECK_EQ(s[2][0], 0x0050002000000002ULL);
    CHECK_EQ(s[3][0], 0x0050002100000002ULL);
    CHECK_EQ(s[4][0], 0x00b0000000000020ULL);
    for (i = 0; i < f.nlog && i < 64; i++) {
        logged += strstr(f.log_hist[i], "ep 0x22 announced, not started (host duty UNRESOLVED)") != NULL;
        logged += strstr(f.log_hist[i], "ep 0x23 announced, not started (host duty UNRESOLVED)") != NULL;
    }
    CHECK_EQ(logged, 2);
}

/* ---- S1-C item 5 (2026-11-16): the generic RTKit protocol lessons of the analysis latest rtkit.c
 * (a development stream 74c1bbe0, read-only). Ported into the KMD, PMP device policy excluded:
 *  - the live preloaded firmware is authoritative: the roll call drives the started set, every announced
 *    system endpoint 1..0xf is started (d2a4dc92/4c544af1), not only the static g17s list;
 *  - every announced endpoint's buffer request is answered, in the common reply format, except documented
 *    endpoint-specific formats: the analytics endpoint (0x07) takes bit 54 in its reply (e02fb14e) and
 *    hands records back with bits 55:54 = 11 (e02fb14e);
 *  - the no-payload rule: nothing is compared against a firmware payload file/image (check_no_fw_payload.sh);
 *  - the heartbeat type is NOT inferred from the PMP: the capture-gated UNKNOWN witness stands. */

TEST(boot_starts_every_announced_system_endpoint_unknown_ones_witnessed) {
    uint64_t s[12][2];

    setup();
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(0, 1u << 2 | 1u << 7 | 1u << 0xf), 0, 1};
    fw[2] = (typeof(fw[0])){ROLLCALL(1, 3) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 2};
    fw_n = 3;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    /* exactly the announced set, 0x20/0x21 first, system endpoints ascending; nothing else */
    CHECK_EQ(sends(s, 12), 9);
    CHECK_EQ(s[3][0], 0x0050002000000002ULL);
    CHECK_EQ(s[4][0], 0x0050002100000002ULL);
    CHECK_EQ(s[5][0], 0x0050000200000002ULL); /* syslog */
    CHECK_EQ(s[6][0], 0x0050000700000002ULL); /* analytics: unknown to the static list, started */
    CHECK_EQ(s[7][0], 0x0050000f00000002ULL); /* highest system endpoint of the protocol mask */
    CHECK_EQ(s[8][0], 0x00b0000000000020ULL); /* AP_PWR_STATE on */
}

TEST(boot_start_eps_pure_order_and_bounds) {
    uint8_t out[AGX_RTKIT_BOOT_MAX_START];
    uint64_t announced = (1ULL << 0x20) | (1ULL << 0x21) | (1ULL << 1) | (1ULL << 3) | (1ULL << 0xf) | (1ULL << 0x22);

    CHECK_EQ(agx_rtkit_boot_start_eps(0, out), 0);
    CHECK_EQ(agx_rtkit_boot_start_eps(announced, out), 5);
    CHECK_EQ(out[0], 0x20); /* the firmware reads its init word first */
    CHECK_EQ(out[1], 0x21);
    CHECK_EQ(out[2], 1);
    CHECK_EQ(out[3], 3);
    CHECK_EQ(out[4], 0xf);
    /* only 0x20/0x21 of the application range are ever host-started: 0x22/0x23 are firmware-started
     * (VR3 Q3) and no other application endpoint has a host duty */
    announced = ~0ULL;
    CHECK_EQ(agx_rtkit_boot_start_eps(announced, out), AGX_RTKIT_BOOT_MAX_START);
    for (unsigned i = 0; i < AGX_RTKIT_BOOT_MAX_START; i++)
        CHECK(out[i] == 0x20 || out[i] == 0x21 || (out[i] >= 1 && out[i] < 0x10));
}

TEST(boot_adapts_to_the_live_announced_set_without_a_payload_equality_gate) {
    uint64_t s[12][2];
    unsigned i, n;

    setup();
    /* a live firmware whose roll call matches no static payload: syslog+analytics+debug announced
     * with only the 0x20 GFX endpoint. Boot adapts to exactly this set — nothing is compared against
     * a payload file, an image hash or the PROVEN g17s set (S1-C item 5: the live firmware is authoritative). */
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(0, 1u << 2 | 1u << 3 | 1u << 7), 0, 1};
    fw[2] = (typeof(fw[0])){ROLLCALL(1, 1) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 2};
    fw_n = 3;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    n = (unsigned)sends(s, 12);
    CHECK_EQ(n, 8); /* HELLO_ACK, 2 roll-call replies, START 0x20/2/3/7, AP power (0x21 not announced) */
    CHECK_EQ(s[3][0], 0x0050002000000002ULL);
    CHECK_EQ(s[4][0], 0x0050000200000002ULL);
    CHECK_EQ(s[5][0], 0x0050000300000002ULL);
    CHECK_EQ(s[6][0], 0x0050000700000002ULL);
    CHECK_EQ(s[7][0], 0x00b0000000000020ULL);
    for (i = 0; i < f.nlog && i < 64; i++)
        CHECK(strstr(f.log_hist[i], "crc") == NULL && strstr(f.log_hist[i], "payload mismatch") == NULL);
}

TEST(buf_reply_word_pure_formats) {
    uint64_t r;

    /* 0xfffffc2140000000's low 44 bits are 0xc2140000000 */
    r = agx_rtkit_buf_reply_word(AGX_RTKIT_EP_SYSLOG, 1, 4, 0xfffffc2140000000ULL);
    CHECK_EQ(r, (1ULL << AGX_RTKIT_BUF_UNIT_SHIFT) | (4ULL << AGX_RTKIT_BUF_COUNT_SHIFT) | 0xc2140000000ULL);
    CHECK_EQ(r & AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG, 0); /* common format: bit 54 clear */
    /* analytics: the same fields plus bit 54 — its inbound handler drops the plain echo (the analysis e02fb14e) */
    r = agx_rtkit_buf_reply_word(AGX_RTKIT_EP_ANALYTICS, 1, 4, 0xfffffc2140000000ULL);
    CHECK_EQ(r, AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG | (1ULL << AGX_RTKIT_BUF_UNIT_SHIFT) |
                    (4ULL << AGX_RTKIT_BUF_COUNT_SHIFT) | 0xc2140000000ULL);
    /* the address is masked into the low 44 bits */
    r = agx_rtkit_buf_reply_word(3, 2, 1, 0xfffffc2140400000ULL);
    CHECK_EQ(r & AGX_RTKIT_BUF_ADDR_MASK, 0xc2140400000ULL);
    CHECK_EQ((r >> AGX_RTKIT_BUF_UNIT_SHIFT) & 3, 2);
}

TEST(analytics_buffer_request_gets_the_endpoint_specific_reply_with_bit_54) {
    uint64_t s[1][2];
    uint64_t reply;

    setup();
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 4), AGX_RTKIT_EP_ANALYTICS), AGX_OK);
    CHECK_EQ(sends(s, 1), 1);
    reply = s[0][0];
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_ANALYTICS);
    CHECK(reply & AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG); /* bit 54: the documented analytics format */
    CHECK_EQ((reply >> AGX_RTKIT_BUF_UNIT_SHIFT) & 3, 1); /* unit echoed in bits 53:52 */
    CHECK_EQ((reply >> AGX_RTKIT_BUF_COUNT_SHIFT) & 0xff, 4);
    CHECK((reply & AGX_RTKIT_BUF_ADDR_MASK) != 0);
    CHECK_EQ(rk.shmem[AGX_RTKIT_EP_ANALYTICS].gpu_va & AGX_RTKIT_BUF_ADDR_MASK, reply & AGX_RTKIT_BUF_ADDR_MASK);
    CHECK(rk.shmem[AGX_RTKIT_EP_ANALYTICS].va != NULL);
    CHECK(nallocs >= 1); /* the first mapping also allocates UAT table pages */
}

TEST(unknown_non_analytics_endpoint_buffer_request_gets_the_common_reply) {
    uint64_t s[1][2];

    setup();
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 4), 3), AGX_OK); /* kdebug: not in the static g17s set */
    CHECK_EQ(sends(s, 1), 1);
    CHECK_EQ(s[0][1], 3);
    CHECK_EQ(s[0][0] & AGX_RTKIT_BUF_REPLY_ANALYTICS_FLAG, 0); /* common format, no bit 54 */
    CHECK_EQ((s[0][0] >> AGX_RTKIT_BUF_COUNT_SHIFT) & 0xff, 4);
    CHECK(rk.shmem[3].va != NULL);
    CHECK(nallocs >= 1);
}

TEST(every_announced_endpoint_buffer_request_is_answered_with_disjoint_vas) {
    static const uint8_t eps[] = {1, 2, 3, 4, AGX_RTKIT_EP_ANALYTICS};
    uint64_t s[5][2], prev_end = AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK;

    setup();
    spy_allocs();
    for (unsigned i = 0; i < sizeof eps / sizeof eps[0]; i++)
        CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 4), eps[i]), AGX_OK);
    CHECK_EQ(sends(s, 5), 5);
    for (unsigned i = 0; i < sizeof eps / sizeof eps[0]; i++) {
        CHECK_EQ(s[i][1], eps[i]);
        CHECK((s[i][0] & AGX_RTKIT_BUF_ADDR_MASK) != 0);
        /* unit-1 count-4 = 0x4000 bytes: the band is handed out back to back, never reused */
        CHECK((s[i][0] & AGX_RTKIT_BUF_ADDR_MASK) >= prev_end);
        prev_end = (s[i][0] & AGX_RTKIT_BUF_ADDR_MASK) + 0x4000;
    }
    CHECK(nallocs >= 5); /* the first mapping also allocates UAT table pages */
    for (unsigned i = 0; i < sizeof eps / sizeof eps[0]; i++)
        CHECK(rk.shmem[eps[i]].va != NULL);
}

TEST(analytics_record_announce_is_handed_back_with_bits_55_54_set_to_11) {
    uint64_t s[1][2];
    uint64_t announce = (2ULL << AGX_RTKIT_BUF_CMD_SHIFT) | (0x1234ULL << 32) | 0x56;

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, announce, AGX_RTKIT_EP_ANALYTICS), AGX_OK);
    CHECK_EQ(sends(s, 1), 1);
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_ANALYTICS);
    /* bits 55:54 = 11 and the record index (bits 47:32) handed back; bits 31:0 are not part of the
     * record announcement and are dropped (the analysis e02fb14e) */
    CHECK_EQ(s[0][0], (3ULL << AGX_RTKIT_BUF_CMD_SHIFT) | (0x1234ULL << 32));
}

TEST(unknown_endpoint_buffer_above_the_winram_top_is_refused_without_a_reply_or_map) {
    uint64_t s[1][2];
    unsigned before;

    setup();
    spy_allocs();
    dev.winram_top = 0x1000; /* every coherent PA is above this: the S1-B refusal must fire for an unknown endpoint too */
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(1, 4), 3), AGX_EPOLICY);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[3].va == NULL);
    CHECK_EQ(sends(s, 1), 0);
}

/* ---- g17s roll call, pinned word for word (AU3-3, VR3 Q3 [PROVEN fw asm 0xfffffc00000378b0-0x3795c, 0x37644-0x3765c, 0x37674-0x376e4,
 * dispatcher 0x3756c / 0x37430]): after HELLO_ACK the firmware sends 0x0080000000000003 (base 0, eps 0 and 1, not last) and only after a host
 * reply with bit 51 clear 0x0088000100000003 (base 1, eps 0x20 and 0x21, last); a reply with bit 51 set ends the roll call. The scripted
 * firmware paces by host items sent (fw[].after), so word 2 is only placed once the reply to word 1 is in the inbox. */
#define G17S_WORD1 0x0080000000000003ULL
#define G17S_WORD2 0x0088000100000003ULL
#define ROLLCALL_BIT51 (1ULL << 51)

static void g17s_fixture(void)
{
    setup();
    /* HELLO range of the g17s firmware is not decoded (VR3 Q3 covers only the HELLO_ACK check, fw 0x37644-0x3765c); [12, 12] is INFERRED
     * from that check, and the driver accepts any range that contains 12. */
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    /* The pacing is by host item count (fw[].after), not by bit 51 of the reply: the exact-word checks below on the two replies are what
     * pin bit 51 clear, so keep them exact. */
    fw[1] = (typeof(fw[0])){G17S_WORD1, 0, 1}; /* after HELLO_ACK */
    fw[2] = (typeof(fw[0])){G17S_WORD2, 0, 2}; /* after the reply to word 1 */
    fw_n = 3;
    fw_next = 0;
    f.on_read = firmware;
}

TEST(g17s_rollcall_exact_word_sequence) {
    uint64_t s[12][2];

    CHECK_EQ(ROLLCALL(0, 3), G17S_WORD1);
    CHECK_EQ(ROLLCALL(1, 3) | AGX_RTKIT_ROLLCALL_DONE_BIT, G17S_WORD2);
    g17s_fixture();
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(rk.state, AGX_RTKIT_ROLLCALL_DONE);
    CHECK_EQ(rk.announced, 0x0000000300000003ULL);
    CHECK_EQ(fw_next, 3); /* all three scripted words were consumed; their order comes from the fixture's `after` values, not from this check */
    CHECK_EQ(sends(s, 12), 7);
    CHECK_EQ(s[0][0], 0x200000000c000cULL); /* type 2 at bit 52, version 12 twice */
    CHECK_EQ(s[1][0], 0x0080000000000001ULL);
    CHECK_EQ(s[2][0], 0x0088000100000000ULL);
    CHECK_EQ(s[3][0], 0x0050002000000002ULL);
    CHECK_EQ(s[4][0], 0x0050002100000002ULL);
    CHECK_EQ(s[5][0], 0x0050000100000002ULL);
    CHECK_EQ(s[6][0], 0x00b0000000000020ULL);
    for (int i = 0; i < 7; i++)
        CHECK_EQ(s[i][1], AGX_RTKIT_EP_MGMT);
}

TEST(g17s_hello_ack_passes_the_firmware_check) {
    uint64_t s[12][2];

    g17s_fixture();
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK(sends(s, 12) >= 1);
    CHECK_EQ((s[0][0] >> 52) & 0xf, 2); /* HELLO_ACK message type */
    CHECK_EQ(s[0][0] & 0xffff, 12);
    CHECK_EQ((s[0][0] >> 16) & 0xffff, 12);
}

TEST(g17s_rollcall_replies_start_nothing) {
    uint64_t s[12][2];

    g17s_fixture();
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK(sends(s, 12) >= 3);
    CHECK_EQ(s[1][0] & 0xffffffffULL, 1);             /* base-0 reply: only bit 0 (the management endpoint), no announced bit echoed */
    CHECK_EQ(s[2][0] & 0xffffffffULL, 0);             /* base-1 reply: bitmap 0 */
    CHECK_EQ(s[1][0] & ROLLCALL_BIT51, 0);            /* bit 51 clear: the firmware sends the next word */
    CHECK(s[2][0] & ROLLCALL_BIT51);                  /* bit 51 set: the roll call ends */
    CHECK_EQ(s[2][0] >> 32 & 0xff, 1);                /* base 1 */
}

TEST(g17s_no_start_for_unannounced_iop_endpoints) {
    uint64_t s[12][2];
    unsigned n;

    g17s_fixture();
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    n = (unsigned)sends(s, 12);
    for (unsigned i = 0; i < n; i++) {
        if (((s[i][0] >> 52) & 0xf) == 5) { /* START_EP */
            unsigned ep = (unsigned)(s[i][0] >> 32) & 0xff;
            CHECK(ep != 0x22 && ep != 0x23 && ep != 2 && ep != 4);
        }
    }
    CHECK_EQ(rk.announced & (3ULL << 34), 0);
    /* no "announced, not started" line for endpoints the firmware never announced (design.md A.3, VR3 Q3) */
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        CHECK(strstr(f.log_hist[i], "announced, not started") == NULL);
}

TEST(start_ep_expects_no_reply) {
    uint64_t s[12][2];

    g17s_fixture();
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(fw_next, 3); /* the script held nothing more: no word was waited for after the START_EPs */
    CHECK_EQ(sends(s, 12), 7);
    CHECK_EQ(rk.state, AGX_RTKIT_ROLLCALL_DONE);
}

TEST(buffer_whose_uat_map_fails_is_freed_and_not_answered) {
    uint64_t s[2][2];
    unsigned before;

    setup();
    before = f.live_allocs;
    spy_allocs();
    fail_from_alloc = 2; /* the buffer is call 1, the first UAT table of the map is call 2 */
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(f.live_allocs, before); /* the buffer is gone, and the map left nothing behind (its first table allocation failed) */
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(rk.buf_va_next, AGX_RTKIT_BUF_VA_BASE); /* the VA was not consumed */
    CHECK_EQ(sends(s, 2), 0);
}

TEST(buffer_whose_uat_map_fails_part_way_leaves_no_leaf_behind) {
    uint64_t s[2][2];
    uint64_t va = AGX_RTKIT_BUF_VA_BASE + 0x2000000 - 0x4000; /* last page of a leaf table: the second page needs a new one */

    setup();
    rk.buf_va_next = va;
    spy_allocs();
    /* AU4-4 (slot 2): 1 buffer, 2-3 the two shared-L2 mirror pages, 4 the L3 page of the first page, 5 the L3 page of the second; the slot-2
     * map allocates every L3 page before it links or writes anything, so the failure leaves no leaf and no link at all (was: mapped, then
     * cleared) */
    fail_from_alloc = 5;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(leaf_pte(va), 0);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(sends(s, 2), 0);
}

TEST(buffer_whose_uat_map_fails_part_way_while_firmware_live_keeps_the_block) {
    uint64_t s[2][2];
    uint64_t va = AGX_RTKIT_BUF_VA_BASE + 0x2000000 - 0x4000;
    uint64_t map_bytes = 0x8000; /* 5 * 4 KiB rounded up to whole 16 KiB pages */
    unsigned before;

    setup();
    uat.fw_live = true;
    rk.buf_va_next = va;
    spy_allocs();
    before = f.live_allocs;
    fail_from_alloc = 5;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(sends(s, 2), 0);
    /* AU4-4: the slot-2 map writes nothing when an L3 allocation fails (was: the first page stayed mapped); the unmap is still refused while
     * the firmware is live, so agx_rtkit keeps the block anyway (conservative, Ruling D-11) */
    CHECK_EQ(leaf_pte(va), 0);
    CHECK_EQ(f.live_allocs, before + 3); /* the block and the two mirror pages (allocs 1-3 of 5); the unlinked L3 page 4 was freed again */
    CHECK_EQ(rk.buf_leaked, 1);
    CHECK_EQ(rk.buf_va_next, va + map_bytes);
    fail_from_alloc = 0;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(1), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].gpu_va >= va + map_bytes);
    CHECK_EQ(leaf_pte(va), 0); /* the kept range was never mapped over */
    CHECK(first_alloc_pa != 0);
}

TEST(release_buffers_after_a_kept_partial_map_reports_it_and_keeps_the_band) {
    uint64_t va = AGX_RTKIT_BUF_VA_BASE + 0x2000000 - 0x4000;
    uint64_t leaf;
    unsigned before;

    setup();
    uat.fw_live = true;
    rk.buf_va_next = va;
    spy_allocs();
    fail_from_alloc = 5;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    fail_from_alloc = 0;
    leaf = leaf_pte(va);
    CHECK_EQ(leaf, 0); /* AU4-4: the failed slot-2 map wrote no leaf (was != 0); the block is kept all the same */
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_EUNRESOLVED);
    CHECK_EQ(rk.buf_va_next, va + 0x8000); /* the band is not reopened over the leaked block */
    CHECK_EQ(leaf_pte(va), leaf);
    CHECK_EQ(f.live_allocs, before);
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_EUNRESOLVED); /* repeatable */
}

TEST(release_buffers_unmaps_frees_and_reopens_the_band) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t va;
    unsigned tables;

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    va = b->gpu_va;
    tables = f.live_allocs - 1; /* UAT roots and tables stay; the buffer block goes */
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_OK);
    CHECK_EQ(f.live_allocs, tables);
    CHECK(b->va == NULL);
    CHECK_EQ(leaf_pte(va), 0);
    CHECK_EQ(rk.buf_va_next, 0);
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_OK); /* nothing left: no double free */
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(b->gpu_va, va);
}

TEST(release_buffers_keeps_pages_while_firmware_live) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t va, pa;
    unsigned before;
    void *mem;

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    va = b->gpu_va;
    mem = b->va;
    uat.gptbat[0] = agx_uat_ttb(&uat, 0);
    uat.gptbat[1] = agx_uat_ttb1(&uat, 0);
    uat.fw_live = true;
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_EUNRESOLVED);
    CHECK_EQ(f.live_allocs, before); /* nothing freed */
    CHECK(b->va == mem && b->gpu_va == va); /* and the slot is kept */
    CHECK(fake_uat_walk(&uat, 0, va, &pa, NULL)); /* the page is still mapped */
    CHECK_EQ(rk.buf_va_next != 0, 1);
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_EUNRESOLVED); /* repeatable, still no free */
    CHECK_EQ(f.live_allocs, before);
}

TEST(kick_is_refused_after_a_sapt_fault_and_sends_nothing) {
    uint64_t s[2][2];

    setup();
    rk.gfx_ready = 1;
    dev.sapt_fatal = 1; /*: fatal, no ack, no recovery in band */
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x84000000000011ULL), AGX_EIO);
    CHECK_EQ(sends(s, 2), 0);
    dev.sapt_fatal = 0;
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x84000000000011ULL), AGX_OK);
    CHECK_EQ(sends(s, 2), 1);
}

TEST(rollcall_reply_to_the_gfx_group_only_announcement_has_bit0_clear) {
    uint64_t s[6][2];

    setup();
    /*: the GFX firmware announces 0x20/0x21 as group 1 (bits 0 and 1) */
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(1, 3) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 1};
    fw_n = 2;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(sends(s, 6), 5);
    CHECK_EQ(s[1][0], 0x0088000100000000ULL); /* request & 0x8003f00000000 | 0 | bit 55 */
    CHECK_EQ(s[2][0], 0x0050002000000002ULL);
    CHECK_EQ(s[3][0], 0x0050002100000002ULL);
    CHECK_EQ(s[4][0], 0x00b0000000000020ULL); /* no standard endpoint announced, none started; AP_PWR_STATE last */
}

TEST(gfx_ready_word_on_ep_0x20_sets_ready_and_acks_on_ep_0x21) {
    uint64_t s[2][2];

    setup();
    CHECK(!rk.gfx_ready);
    CHECK_EQ(agx_rtkit_handle(&dev, AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD), AGX_OK);
    CHECK(rk.gfx_ready);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], 0x0089000000000000ULL); /* */
    CHECK_EQ(s[0][1], 0x21);                  /* corrected: not 0x20 */
}

TEST(gfx_event_word_on_ep_0x20_is_counted_and_not_answered) {
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, 0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD), AGX_OK);
    CHECK_EQ(agx_rtkit_handle(&dev, 0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD), AGX_OK);
    CHECK_EQ(rk.gfx_events, 2);
    CHECK(!rk.gfx_ready);
    CHECK_EQ(sends(s, 2), 0);
}

TEST(gfx_init_sends_init_word_on_0x20_waits_for_ready_and_acks_on_0x21) {
    uint64_t s[3][2];

    setup();
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_EIO); /* before HELLO and roll call */
    CHECK_EQ(sends(s, 3), 0);
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    fw_n = 1;
    fw_next = 0;
    f.on_read = firmware;
    /* a slot-2 VA: bits 44 and above are not part of the 44-bit field, and the firmware rebuilds the VA from the low 44 (0xfffff... | A) */
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK(rk.gfx_ready);
    CHECK_EQ(sends(s, 3), 2);
    CHECK_EQ(s[0][0], 0x0081000000000000ULL | 0xc2000004000ULL); /* */
    CHECK_EQ(agx_fwcpu_init_va(s[0][0]), SLOT2_BLK);
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_GFX_CMD);
    CHECK_EQ(s[1][0], 0x0089000000000000ULL);
    CHECK_EQ(s[1][1], AGX_RTKIT_EP_GFX_NOTES);
    CHECK_EQ(agx_rtkit_gfx_init_word(0xfffffffffffffULL), 0x0081000000000000ULL | 0xfffffffffffULL);
}

/* Plan AU2-2 acceptance: a fake firmware that offers its crashlog (VR2 Q2) before the ready word still reaches ready; the offer is recorded
 * and gets no reply (only the init word on 0x20 and the 0x89 ack on 0x21 go out). Fails on the pre-AU2-2 handler (offer -> AGX_EUNRESOLVED). */
TEST(gfx_init_reaches_ready_past_a_crashlog_offer) {
    uint64_t s[4][2];

    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){OFFER_WORD(0x110000ULL), AGX_RTKIT_EP_CRASHLOG, 1};
    fw[1] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    fw_n = 2;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK(rk.gfx_ready);
    CHECK(rk.crashlog_offer.seen);
    CHECK_EQ(rk.crashlog_offer.addr, 0x110000);
    CHECK_EQ(sends(s, 4), 2);
    CHECK_EQ(s[0][1], AGX_RTKIT_EP_GFX_CMD);
    CHECK_EQ(s[1][0], 0x0089000000000000ULL);
}

/* ---- outbox ownership: exactly one consumer at any time ----------------------------------- */

static unsigned data0_reads, dpc_sim, in_hook, sim_events;

/* the firmware script, plus a DPC that fires at every poll of OUTBOX0_CTRL (not inside the interrupt lock, where
 * no DPC can run) and a count of the outbox items popped */
static void firmware_and_dpc(fake_os *os, uint64_t addr)
{
    firmware(os, addr);
    if (addr == R(AGX_ASC_OUTBOX0_DATA0))
        data0_reads++;
    if (addr == R(AGX_ASC_OUTBOX0_CTRL) && !in_hook && !os->in_sync) {
        in_hook = 1;
        dpc_sim++;
        agx_rtkit_dpc_drain(&dev, &sim_events);
        in_hook = 0;
    }
}

static void script(unsigned n)
{
    fw_n = n;
    fw_next = 0;
    data0_reads = dpc_sim = in_hook = sim_events = 0;
}

/* The line is up, so the ISR pops the FIFO into the receive ring, then the DPC consumes the ring. The ISR's own DPC request is not what the callers count. */
static agx_status isr_and_dpc(uint32_t *ev)
{
    unsigned q = f.queued_dpcs, qo = f.queued_dpcs_outside_sync;

    agx_rtkit_isr_pull(&dev);
    f.queued_dpcs = q;
    f.queued_dpcs_outside_sync = qo;
    return agx_rtkit_dpc_drain(&dev, ev);
}

static unsigned outbox_reads;

/* counts every read of an OUTBOX0 register; the registers keep what the test set */
static void count_outbox_reads(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_OUTBOX0_CTRL) || addr == R(AGX_ASC_OUTBOX0_DATA0) || addr == R(AGX_ASC_OUTBOX0_DATA1))
        outbox_reads++;
}

static void pend_a_word(void)
{
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), PENDING_ONE);
    fake_os_set64(&f, R(AGX_ASC_OUTBOX0_DATA0), AGX_RTKIT_HELLO_ACK_WORD);
    fake_os_set64(&f, R(AGX_ASC_OUTBOX0_DATA1), AGX_RTKIT_EP_MGMT);
    f.on_read = count_outbox_reads;
    outbox_reads = 0;
}

TEST(dpc_drain_before_the_ready_word_touches_neither_the_mailbox_nor_the_state) {
    uint64_t s[2][2];
    uint32_t ev = 99;

    setup();
    pend_a_word();
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(outbox_reads, 0);         /* nothing was looked at or popped */
    CHECK_EQ(sends(s, 2), 0);          /* nothing was answered */
    CHECK_EQ(rk.state, AGX_RTKIT_IDLE);
    CHECK(!rk.rx_dpc_active);
    CHECK_EQ(f.syncs, 1);              /* only the ownership test, under the interrupt lock */
    CHECK(!agx_rtkit_rx_armed(&dev));
}

TEST(a_dpc_at_every_poll_cannot_steal_bringup_words_and_the_dpc_takes_over_after_ready) {
    uint64_t s[9][2];
    uint32_t ev;
    uint64_t crash_req = (1ULL << AGX_RTKIT_BUF_UNIT_SHIFT) | (1ULL << AGX_RTKIT_BUF_COUNT_SHIFT); /* cmd 0, 4 KiB x 1, addr 0 */

    setup();
    /* HELLO, roll call, then after the 6 host items of boot + init word the ready word; after the 0x89 ack (item 7) an
     * event word and a crashlog buffer request sit in the outbox behind it */
    fw[0] = (typeof(fw[0])){HELLO(12, 12), 0, 0};
    fw[1] = (typeof(fw[0])){ROLLCALL(1, 3) | AGX_RTKIT_ROLLCALL_DONE_BIT, 0, 1};
    fw[2] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 6};
    fw[3] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 7};
    fw[4] = (typeof(fw[0])){crash_req, AGX_RTKIT_EP_CRASHLOG, 7};
    script(5);
    f.on_read = firmware_and_dpc;

    CHECK_EQ(agx_rtkit_boot(&dev), AGX_OK);
    CHECK_EQ(data0_reads, 2);                  /* HELLO and roll call, each popped once, by boot */
    CHECK_EQ(sends(s, 9), 5);                  /* HELLO_ACK, roll-call reply, START_EP x2, AP_PWR_STATE: once each */
    CHECK(dpc_sim >= 2);                       /* the DPC did fire with a word pending, during bring-up ... */
    CHECK_EQ(sim_events, 0);
    CHECK(!agx_rtkit_rx_armed(&dev));          /* ... and the ISR gate was closed */
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK_EQ(data0_reads, 5);                  /* the ready word (popped by gfx_init) and, at the hand-off, the two words behind it, into the ring */
    CHECK_EQ(rk.rx_count, 2);
    CHECK(rk.gfx_ready);
    CHECK_EQ(sends(s, 9), 7);                  /* + init word, + 0x89 ack */
    CHECK_EQ(s[5][1], AGX_RTKIT_EP_GFX_CMD);
    CHECK_EQ(s[6][1], AGX_RTKIT_EP_GFX_NOTES);
    CHECK_EQ(rk.gfx_events, 0);                /* the two words behind the ready word were not consumed by bring-up */
    CHECK_EQ(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL, 1);
    CHECK_EQ(rk.rx_owner, AGX_RX_DPC);
    CHECK(agx_rtkit_rx_armed(&dev));
    CHECK_EQ(f.queued_dpcs, 1);                /* words pending at the hand-off: the DPC is queued, no interrupt is awaited */
    CHECK_EQ(f.queued_dpcs_outside_sync, 0);   /* from inside the interrupt lock */

    in_hook = 1;                               /* no simulated DPC inside the ISR step below */
    CHECK_EQ(isr_and_dpc(&ev), AGX_OK);        /* the FIFO is empty; the DPC consumes the ring */
    CHECK_EQ(ev, 1);
    CHECK_EQ(rk.gfx_events, 1);
    CHECK_EQ(data0_reads, 5);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va != NULL);
    CHECK_EQ(sends(s, 9), 8);                  /* the buffer reply, once */
    CHECK_EQ(s[7][1], AGX_RTKIT_EP_CRASHLOG);
    CHECK_EQ(isr_and_dpc(&ev), AGX_OK); /* nothing is handled twice */
    CHECK_EQ(ev, 0);
    CHECK_EQ(data0_reads, 5);
    CHECK_EQ(sends(s, 9), 8);
    CHECK_EQ(rk.gfx_events, 1);
    CHECK(!rk.rx_dpc_active);
}

TEST(handoff_after_ready_goes_through_the_interrupt_lock_and_queues_no_dpc_when_the_outbox_is_empty) {
    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    script(1);
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK_EQ(f.syncs, 1);
    CHECK_EQ(rk.rx_owner, AGX_RX_DPC);
    CHECK_EQ(f.queued_dpcs, 0);
}

TEST(a_failed_gfx_init_leaves_the_outbox_with_bringup) {
    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    script(0);
    f.on_read = firmware; /* the ready word never comes */
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_ETIMEDOUT);
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
    CHECK_EQ(f.syncs, 0);
    CHECK_EQ(f.queued_dpcs, 0);
}

TEST(boot_and_gfx_init_refuse_to_poll_an_outbox_the_dpc_owns) {
    uint64_t s[2][2];

    setup();
    rk.rx_owner = AGX_RX_DPC;
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    CHECK_EQ(agx_rtkit_boot(&dev), AGX_EINVAL);
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_EINVAL);
    CHECK_EQ(sends(s, 2), 0);
}

static unsigned nested_calls;
static uint32_t nested_events = 99;

/* the second sync_isr call of the outer drain is its first pop: a second DPC, on another CPU, runs here, while the first holds the claim */
static void nested_drain_on_pop(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 2) {
        nested_calls++;
        CHECK_EQ(agx_rtkit_dpc_drain(&dev, &nested_events), AGX_OK);
    }
}

TEST(a_second_dpc_does_not_consume_the_ring_while_one_is_draining) {
    uint32_t ev;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    fw[0] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    script(2);
    f.on_read = firmware;
    CHECK(agx_rtkit_isr_pull(&dev));
    CHECK_EQ(rk.rx_count, 2);
    nested_calls = 0;
    f.on_sync = nested_drain_on_pop;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(nested_calls, 1);
    CHECK_EQ(nested_events, 0);
    CHECK_EQ(ev, 2);
    CHECK_EQ(fw_next, 2); /* each word was popped from the FIFO once, by the ISR */
    CHECK_EQ(rk.gfx_events, 2);
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!rk.rx_dpc_active);
}

/* the drain's last look at the ring found it empty (sync call 3); the ISR runs just before the release (call 4) takes the lock and pushes a word */
static void isr_before_the_release(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 4) {
        fw[1].after = 0;
        CHECK(agx_rtkit_isr_pull(&dev));
    }
}

TEST(a_word_the_isr_pushes_between_the_last_look_and_the_release_is_drained_by_the_same_call) {
    uint32_t ev;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    fw[0] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 99};
    script(2);
    f.on_read = firmware;
    CHECK(agx_rtkit_isr_pull(&dev));
    f.on_sync = isr_before_the_release;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 2);
    CHECK_EQ(fw_next, 2);
    CHECK_EQ(f.syncs, 7); /* claim, pop, pop (empty), release (word seen: stay), pop, pop (empty), release (empty) */
    CHECK(!rk.rx_dpc_active);
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!agx_mbox_rx_ready(&dev));
}

TEST(disarm_returns_the_outbox_to_bringup_and_waits_for_a_running_dpc) {
    uint32_t ev = 99;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    CHECK(agx_rtkit_rx_armed(&dev));
    agx_rtkit_rx_disarm(&dev);
    CHECK(!agx_rtkit_rx_armed(&dev));
    CHECK_EQ(f.udelays, 0); /* no DPC was running */
    pend_a_word();
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(outbox_reads, 0);
    rk.rx_dpc_active = 1; /* a DPC that never leaves: the wait is bounded */
    agx_rtkit_rx_disarm(&dev);
    CHECK_EQ(f.udelay_us, AGX_RTKIT_DISARM_WAIT_US);
}

static void disarm_at_the_second_pop(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 3)
        rk.rx_owner = AGX_RX_BRINGUP; /* cb_disarm on another CPU (StopDevice), before the second pop takes the lock */
}

TEST(a_disarm_during_a_drain_stops_the_consumption_at_the_next_word) {
    uint32_t ev;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    fw[0] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    script(2);
    f.on_read = firmware;
    CHECK(agx_rtkit_isr_pull(&dev));
    f.on_sync = disarm_at_the_second_pop;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 1);
    CHECK_EQ(rk.gfx_events, 1);
    CHECK_EQ(rk.rx_count, 1); /* the second word was not handled */
    CHECK(!rk.rx_dpc_active);
}

TEST(gfx_init_word_address_is_the_gpu_va_of_the_block_masked_to_44_bits) {
    CHECK_EQ(agx_rtkit_gfx_init_word(0x0f0001c000ULL), 0x0081000f0001c000ULL); /* */
    CHECK_EQ(agx_rtkit_gfx_init_word(0), 0x0081000000000000ULL);
}

TEST(send_kick_waits_for_ready_and_goes_on_ep_0x21) {
    uint64_t s[2][2];

    setup();
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_EINVAL); /* before the ready word */
    CHECK_EQ(sends(s, 2), 0);
    rk.gfx_ready = 1;
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], 0x83000000000015ULL);
    CHECK_EQ(s[0][1], 0x21); /*: role slot +0x8a8 sends on 0x21 */
    CHECK_EQ(agx_rtkit_send_kick(&dev, 1, 0x84000000000011ULL), AGX_EUNRESOLVED); /* gfx1-asc: no mailbox */
    CHECK_EQ(sends(s, 2), 1);
}

/* ---- sends: nothing waits at DISPATCH_LEVEL, one lock serialises the inbox writers ---------- */

#define SYSLOG_ENTRY(seq) ((1ULL << AGX_RTKIT_BUF_CMD_SHIFT) | (seq)) /* ep 2 cmd 1: the host acks it with (seq | SYSLOG_ACK) */
#define SYSLOG_REPLY(seq) ((uint64_t)(seq) | AGX_RTKIT_SYSLOG_ACK)

static int inbox_full;

/* INBOX0_CTRL FULL follows inbox_full; the firmware script runs as usual */
static void inbox_gate_and_firmware(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_INBOX0_CTRL))
        fake_os_set32(os, addr, inbox_full ? AGX_ASC_INBOX0_CTRL_FULL : 0);
    firmware(os, addr);
}

/* the DPC owns the outbox, the firmware has said ready, the inbox is full or free, `n` firmware words are scripted */
static void dpc_setup(int full, unsigned n)
{
    setup();
    rk.rx_owner = AGX_RX_DPC;
    rk.gfx_ready = 1;
    inbox_full = full;
    script(n);
    f.on_read = inbox_gate_and_firmware;
}

TEST(a_dpc_reply_finds_the_inbox_full_waits_no_longer_than_a_look_and_is_queued) {
    uint64_t s[2][2];

    fw[0] = (typeof(fw[0])){SYSLOG_ENTRY(7), AGX_RTKIT_EP_SYSLOG, 0};
    dpc_setup(1, 1);
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK); /* queued counts as sent: it will go out */
    CHECK_EQ(f.udelays, 0);                            /* the old path polled up to AGX_RTKIT_SEND_TIMEOUT_US (10 s) here */
    CHECK_EQ(sends(s, 2), 0);                          /* nothing reached the inbox */
    CHECK_EQ(rk.tx_count, 1);
    CHECK_EQ(rk.txq[rk.tx_head].w0, SYSLOG_REPLY(7));
    CHECK_EQ(rk.txq[rk.tx_head].w1, AGX_RTKIT_EP_SYSLOG);
    CHECK(!rk.tx_nowait);                              /* released with the claim */
}

TEST(queued_words_go_out_in_order_when_the_inbox_frees_up) {
    uint64_t s[4][2];

    fw[0] = (typeof(fw[0])){SYSLOG_ENTRY(7), AGX_RTKIT_EP_SYSLOG, 0};
    fw[1] = (typeof(fw[0])){SYSLOG_ENTRY(8), AGX_RTKIT_EP_SYSLOG, 0};
    fw[2] = (typeof(fw[0])){SYSLOG_ENTRY(9), AGX_RTKIT_EP_SYSLOG, 99}; /* not there yet */
    dpc_setup(1, 3);
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);
    CHECK_EQ(rk.tx_count, 2);
    CHECK_EQ(sends(s, 4), 0);
    inbox_full = 0;
    fw[2].after = 0; /* the third entry arrives; its reply must queue up behind the two that wait */
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);
    CHECK_EQ(sends(s, 4), 3);
    CHECK_EQ(s[0][0], SYSLOG_REPLY(7));
    CHECK_EQ(s[1][0], SYSLOG_REPLY(8));
    CHECK_EQ(s[2][0], SYSLOG_REPLY(9));
    CHECK_EQ(rk.tx_count, 0);
}

TEST(a_kick_does_not_overtake_a_queued_reply) {
    uint64_t s[3][2];

    fw[0] = (typeof(fw[0])){SYSLOG_ENTRY(7), AGX_RTKIT_EP_SYSLOG, 0};
    dpc_setup(1, 1);
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);
    CHECK_EQ(rk.tx_count, 1);
    inbox_full = 0;
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK);
    CHECK_EQ(sends(s, 3), 2);
    CHECK_EQ(s[0][0], SYSLOG_REPLY(7));
    CHECK_EQ(s[1][0], 0x83000000000015ULL);
    CHECK_EQ(s[1][1], AGX_RTKIT_EP_GFX_NOTES);
    CHECK_EQ(rk.tx_count, 0);
}

TEST(a_kick_on_a_full_inbox_is_queued_and_asks_for_the_dpc_without_waiting) {
    uint64_t s[2][2];

    dpc_setup(1, 0);
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(rk.tx_count, 1);
    CHECK_EQ(f.queued_dpcs, 1); /* the DPC will retry */
}

TEST(a_full_send_queue_refuses_the_next_word_with_eagain) {
    dpc_setup(1, 0);
    for (unsigned i = 0; i < AGX_RTKIT_TXQ_LEN; i++)
        CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000000ULL | i), AGX_OK);
    CHECK_EQ(rk.tx_count, AGX_RTKIT_TXQ_LEN);
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000fffULL), AGX_EAGAIN);
    CHECK_EQ(rk.tx_count, AGX_RTKIT_TXQ_LEN);
    CHECK_EQ(rk.tx_refused, 1);
    CHECK_EQ(f.udelays, 0);
}

TEST(a_stuck_queue_requeues_the_dpc_a_bounded_number_of_times) {
    unsigned base;

    dpc_setup(1, 0);
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK); /* queued; budget starts at 0 */
    base = f.queued_dpcs;
    for (int i = 0; i < 12; i++)
        CHECK_EQ(isr_and_dpc(NULL), AGX_OK);
    CHECK_EQ(f.queued_dpcs - base, AGX_RTKIT_TX_REQUEUE_MAX); /* then it stops asking: no DPC loop */
    CHECK_EQ(rk.tx_stalls, 12 - AGX_RTKIT_TX_REQUEUE_MAX);
    CHECK_EQ(rk.tx_count, 1);                                 /* the word is not dropped */
    inbox_full = 0;
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);        /* the next event sends it and resets the budget */
    CHECK_EQ(rk.tx_count, 0);
    CHECK_EQ(rk.tx_requeues, 0);
}

/* another CPU's kick lands after the drain's flush and before its release; that CPU's DPC fails the claim */
static void kick_before_the_release(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 3) /* claim 1, pop 2, release 3 */
        CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK);
}

TEST(a_kick_queued_just_before_the_release_gets_a_dpc_after_it) {
    dpc_setup(1, 0);
    f.on_sync = kick_before_the_release;
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);
    CHECK_EQ(rk.tx_count, 1);
    CHECK_EQ(f.queued_dpcs, 2); /* the kick's own (wasted on the claim) and the drain's, after the release */
    CHECK(!rk.rx_dpc_active);
}

static void not_full_on_third_look(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_INBOX0_CTRL))
        fake_os_set32(os, addr, ++polls < 3 ? AGX_ASC_INBOX0_CTRL_FULL : 0);
}

TEST(a_bringup_reply_still_waits_for_a_full_inbox_and_does_not_queue) {
    uint64_t s[2][2];

    setup();
    polls = 0;
    f.on_read = not_full_on_third_look;
    CHECK_EQ(agx_rtkit_handle(&dev, SYSLOG_ENTRY(7), AGX_RTKIT_EP_SYSLOG), AGX_OK); /* PASSIVE_LEVEL path: owner is bring-up */
    CHECK_EQ(polls, 3);
    CHECK_EQ(f.udelays, 2);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(s[0][0], SYSLOG_REPLY(7));
    CHECK_EQ(rk.tx_count, 0);
}

TEST(every_inbox_write_is_under_the_tx_lock_and_the_lock_is_never_held_across_a_wait) {
    setup();
    f.tx_guard[0] = R(AGX_ASC_INBOX0_DATA0);
    f.tx_guard[1] = R(AGX_ASC_INBOX0_DATA1);
    polls = 0;
    f.on_read = not_full_on_third_look;
    rk.gfx_ready = 1;
    CHECK_EQ(agx_rtkit_handle(&dev, SYSLOG_ENTRY(7), AGX_RTKIT_EP_SYSLOG), AGX_OK); /* bring-up send, waited for the inbox */
    CHECK_EQ(agx_rtkit_send_kick(&dev, 0, 0x83000000000015ULL), AGX_OK);            /* kick */
    rk.rx_owner = AGX_RX_DPC;
    inbox_full = 1;
    script(1);
    fw[0] = (typeof(fw[0])){SYSLOG_ENTRY(8), AGX_RTKIT_EP_SYSLOG, 0};
    f.on_read = inbox_gate_and_firmware;
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);                                 /* DPC reply, queued */
    inbox_full = 0;
    CHECK_EQ(isr_and_dpc(NULL), AGX_OK);                                 /* DPC flush */
    CHECK_EQ(f.unguarded_writes, 0);
    CHECK_EQ(f.udelays_under_tx_lock, 0);
    CHECK_EQ(f.tx_nested, 0);
    CHECK(f.tx_locks > 3);
    CHECK_EQ(f.tx_locks, f.tx_unlocks);
    CHECK_EQ(f.tx_held, 0);
}

struct kick_thread { uint64_t tag; unsigned n; };

static void *kick_loop(void *p)
{
    struct kick_thread *t = p;

    for (unsigned i = 0; i < t->n; i++)
        agx_rtkit_send_kick(&dev, 0, t->tag | i);
    return NULL;
}

TEST(concurrent_senders_are_serialised_one_item_at_a_time) {
    struct kick_thread a = {0xa00000ULL, 150}, b = {0xb00000ULL, 150};
    pthread_t ta, tb;
    size_t n;
    const struct fake_os_write *w;
    uint64_t last[2] = {0xffffffffULL, 0xffffffffULL};

    setup();
    rk.gfx_ready = 1;
    fake_os_set32(&f, R(AGX_ASC_INBOX0_CTRL), 0); /* every register exists before the threads start: the fake's table is not thread-safe */
    fake_os_set64(&f, R(AGX_ASC_INBOX0_DATA0), 0);
    fake_os_set64(&f, R(AGX_ASC_INBOX0_DATA1), 0);
    f.tx_guard[0] = R(AGX_ASC_INBOX0_DATA0);
    f.tx_guard[1] = R(AGX_ASC_INBOX0_DATA1);
    f.slow_guard_write = 1; /* a gap between the two data writes of one item, which an unserialised second sender fills */
    pthread_create(&ta, NULL, kick_loop, &a);
    pthread_create(&tb, NULL, kick_loop, &b);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 600);
    CHECK_EQ(f.unguarded_writes, 0);
    for (size_t i = 0; i + 1 < n; i += 2) { /* word0 then word1, never two word0 in a row */
        unsigned who = (w[i].value >> 20) == 0xb ? 1 : 0;

        CHECK_EQ(w[i].addr, R(AGX_ASC_INBOX0_DATA0));
        CHECK_EQ(w[i + 1].addr, R(AGX_ASC_INBOX0_DATA1));
        CHECK_EQ(w[i + 1].value, AGX_RTKIT_EP_GFX_NOTES);
        CHECK(last[who] == 0xffffffffULL ? (w[i].value & 0xfffff) == 0 : (w[i].value & 0xfffff) == last[who] + 1); /* each thread's own order holds */
        last[who] = w[i].value & 0xfffff;
    }
    CHECK_EQ(last[0], 149);
    CHECK_EQ(last[1], 149);
}

TEST(an_interrupt_before_the_ready_word_is_counted_and_touches_no_register_and_queues_no_dpc) {
    setup();
    f.on_read = count_outbox_reads;
    outbox_reads = 0;
    CHECK(!agx_rtkit_isr_gate(&dev));
    CHECK(!agx_rtkit_isr_gate(&dev));
    CHECK(!agx_rtkit_isr_gate(&dev));
    CHECK_EQ(agx_rtkit_early_isr_count(&dev), 3);
    CHECK_EQ(outbox_reads, 0);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.syncs, 0);
    CHECK_EQ(f.queued_dpcs, 0);
    rk.rx_owner = AGX_RX_DPC; /* after ready the gate opens and stops counting */
    CHECK(agx_rtkit_isr_gate(&dev));
    CHECK_EQ(agx_rtkit_early_isr_count(&dev), 3);
}

TEST(the_early_interrupt_count_saturates) {
    setup();
    rk.early_isr = UINT32_MAX - 1;
    agx_rtkit_isr_gate(&dev);
    agx_rtkit_isr_gate(&dev);
    agx_rtkit_isr_gate(&dev);
    CHECK_EQ(agx_rtkit_early_isr_count(&dev), UINT32_MAX);
}

/* ---- OUTBOX0_CTRL bit 0, the hardware enable of the outbox-not-empty line -------- */

#define OVERFLOW_BIT (1u << 18) /* OUTBOX0_CTRL OVERFLOW, a status bit whose W1C-ness is UNRESOLVED: it must go back as read */

static unsigned ctrl_writes, ctrl_write_in_sync, ctrl_write_owner;

/* records, at the moment of each write to OUTBOX0_CTRL: that it happened, whether the interrupt lock was held, who owned the outbox */
static void note_ctrl_write(fake_os *os, uint64_t addr)
{
    if (addr != R(AGX_ASC_OUTBOX0_CTRL))
        return;
    ctrl_writes++;
    ctrl_write_in_sync = os->in_sync;
    ctrl_write_owner = rk.rx_owner;
}

static void watch_ctrl_writes(void)
{
    ctrl_writes = ctrl_write_in_sync = 0;
    ctrl_write_owner = 99;
    f.on_write = note_ctrl_write;
}

TEST(asc_start_in_late_mode_clears_outbox_bit0_by_rmw_and_keeps_the_other_bits) {
    size_t n;

    setup();
    dev.asc_outbox_late = 1;
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), AGX_ASC_OUTBOX0_CTRL_ENABLE | AGX_ASC_OUTBOX0_CTRL_EMPTY | OVERFLOW_BIT);
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(w[0].addr, R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(w[0].value, AGX_ASC_OUTBOX0_CTRL_EMPTY | OVERFLOW_BIT); /* bit 0 clear, the rest as read */
    CHECK_EQ(w[1].addr, R(AGX_ASC_CPU_CONTROL));
    CHECK(dev.asc_started);
}

TEST(outbox_gate_is_a_read_modify_write_of_bit_0_only_and_never_touches_the_inbox_ctrl) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), 0x00250f00u | OVERFLOW_BIT);
    agx_asc_outbox_gate(&dev, 1);
    agx_asc_outbox_gate(&dev, 0);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(w[0].addr, R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(w[0].value, 0x00250f00u | OVERFLOW_BIT | AGX_ASC_OUTBOX0_CTRL_ENABLE);
    CHECK_EQ(w[1].addr, R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(w[1].value, 0x00250f00u | OVERFLOW_BIT);
}

TEST(handoff_enables_outbox_bit0_inside_the_interrupt_lock_after_a_late_start) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    dev.asc_outbox_late = 1;
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    CHECK_EQ(fake_os_get32(&f, R(AGX_ASC_OUTBOX0_CTRL)) & AGX_ASC_OUTBOX0_CTRL_ENABLE, 0); /* off through bring-up */
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    script(1);
    f.on_read = firmware;
    watch_ctrl_writes();
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(ctrl_writes, 1);       /* one write, none during the polling */
    CHECK_EQ(ctrl_write_in_sync, 1); /* made inside agx_sync_isr */
    CHECK_EQ(ctrl_write_owner, AGX_RX_DPC); /* the ISR that the line may raise next already sees the DPC as the owner */
    /* the scripted firmware rewrites OUTBOX0_CTRL on every read, so the value is taken from the write log */
    for (size_t i = n; i-- > 0;)
        if (w[i].addr == R(AGX_ASC_OUTBOX0_CTRL)) {
            CHECK_EQ(w[i].value & AGX_ASC_OUTBOX0_CTRL_ENABLE, AGX_ASC_OUTBOX0_CTRL_ENABLE);
            break;
        }
}

TEST(handoff_in_macos_order_writes_no_outbox_ctrl_since_agx_asc_start_already_set_bit0) {
    setup();
    CHECK_EQ(agx_asc_start(&dev), AGX_OK); /* macOS order: the bit is set here, as in startCPUWithOptions */
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    script(1);
    f.on_read = firmware;
    watch_ctrl_writes();
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK_EQ(rk.rx_owner, AGX_RX_DPC);
    CHECK_EQ(ctrl_writes, 0); /* macOS writes 0x8114 at start and stop only */
}

TEST(a_failed_gfx_init_never_enables_the_outbox_line_in_late_mode) {
    setup();
    dev.asc_outbox_late = 1;
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    script(0);
    f.on_read = firmware; /* the ready word never comes */
    watch_ctrl_writes();
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_ETIMEDOUT);
    CHECK_EQ(ctrl_writes, 0);
    CHECK_EQ(fake_os_get32(&f, R(AGX_ASC_OUTBOX0_CTRL)) & AGX_ASC_OUTBOX0_CTRL_ENABLE, 0);
}

TEST(handoff_writes_no_register_of_the_outbox_gate_when_the_asc_was_never_started) {
    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    script(1);
    f.on_read = firmware;
    watch_ctrl_writes();
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);
    CHECK_EQ(ctrl_writes, 0);
}

TEST(disarm_clears_outbox_bit0_first_inside_the_interrupt_lock_before_the_owner_changes) {
    setup();
    CHECK_EQ(agx_asc_start(&dev), AGX_OK); /* macOS order: the bit is set */
    rk.rx_owner = AGX_RX_DPC;
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), 0x00250f00u | OVERFLOW_BIT | AGX_ASC_OUTBOX0_CTRL_ENABLE);
    watch_ctrl_writes();
    agx_rtkit_rx_disarm(&dev);
    CHECK_EQ(ctrl_writes, 1);
    CHECK_EQ(ctrl_write_in_sync, 1);
    CHECK_EQ(ctrl_write_owner, AGX_RX_DPC); /* the line goes down while the ISR still claims */
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
    CHECK_EQ(fake_os_get32(&f, R(AGX_ASC_OUTBOX0_CTRL)), 0x00250f00u | OVERFLOW_BIT); /* RMW: only bit 0 changed */
}

TEST(a_second_disarm_does_not_write_the_outbox_gate_again) {
    setup();
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    rk.rx_owner = AGX_RX_DPC;
    watch_ctrl_writes();
    agx_rtkit_rx_disarm(&dev);
    agx_rtkit_rx_disarm(&dev);
    CHECK_EQ(ctrl_writes, 1);
    CHECK(!dev.asc_started);
}

TEST(disarm_writes_no_register_when_the_asc_was_never_started) {
    setup();
    rk.rx_owner = AGX_RX_DPC;
    agx_rtkit_rx_disarm(&dev);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
}

/* ---- the ISR pops the outbox FIFO into the receive ring (: the level line follows the FIFO, there is no ack) ---- */

#define PENDING_MASK 0x00f00000u
#define FIFO_MAX 80
#define EVENT_WORD(i) (0x0042000000000000ULL | (i)) /* ep 0x20 firmware event: counted by the DPC, no reply */

static uint64_t fifo_w0[FIFO_MAX];
static uint64_t fifo_w1; /* word1 of every FIFO word: the endpoint */
static unsigned fifo_n, fifo_next;
static uint64_t fifo_reads[16];
static unsigned fifo_nreads;

/* A FIFO of fifo_n words. OUTBOX0_CTRL reads show it non-empty or empty; every other CTRL bit (ENABLE, OVERFLOW) is what the
 * last write left; the read of OUTBOX0_DATA0 (the second of the pair) pops. */
static void fifo_hook(fake_os *os, uint64_t addr)
{
    if (fifo_nreads < 16 && (addr == R(AGX_ASC_OUTBOX0_CTRL) || addr == R(AGX_ASC_OUTBOX0_DATA0) || addr == R(AGX_ASC_OUTBOX0_DATA1)))
        fifo_reads[fifo_nreads++] = addr;
    if (addr == R(AGX_ASC_OUTBOX0_CTRL)) {
        uint32_t cur = fake_os_get32(os, addr) & ~PENDING_MASK;

        fake_os_set32(os, addr, cur | (fifo_next < fifo_n ? PENDING_ONE : 0));
    } else if (addr == R(AGX_ASC_OUTBOX0_DATA0) && fifo_next < fifo_n) {
        fake_os_set64(os, R(AGX_ASC_OUTBOX0_DATA1), fifo_w1);
        fake_os_set64(os, addr, fifo_w0[fifo_next]);
    } else if (addr == R(AGX_ASC_OUTBOX0_DATA1) && fifo_next < fifo_n) {
        fake_os_set64(os, addr, fifo_w1);
        fake_os_set64(os, R(AGX_ASC_OUTBOX0_DATA0), fifo_w0[fifo_next]);
    }
    if (addr == R(AGX_ASC_OUTBOX0_DATA0) && fifo_next < fifo_n)
        fifo_next++; /* the pop; the value was staged above, so this read returns the word at the old index */
}

/* the level of AIC 2800: the FIFO is non-empty and OUTBOX0_CTRL bit 0 enables the line */
static int line_2800_up(void)
{
    return fifo_next < fifo_n && (fake_os_get32(&f, R(AGX_ASC_OUTBOX0_CTRL)) & AGX_ASC_OUTBOX0_CTRL_ENABLE);
}

/* armed as after the hand-off in macOS order: the DPC owns the outbox, the ASC was started, the line is enabled, `n` event words wait in the FIFO */
static void isr_setup(unsigned n)
{
    setup();
    rk.rx_owner = AGX_RX_DPC;
    rk.gfx_ready = 1;
    dev.asc_started = 1;
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), AGX_ASC_OUTBOX0_CTRL_ENABLE | OVERFLOW_BIT);
    fifo_n = n;
    fifo_next = 0;
    fifo_w1 = AGX_RTKIT_EP_GFX_CMD;
    fifo_nreads = 0;
    for (unsigned i = 0; i < n; i++)
        fifo_w0[i] = EVENT_WORD(i);
    f.on_read = fifo_hook;
}

TEST(the_isr_pops_the_whole_fifo_so_the_level_line_drops_and_queues_the_dpc) {
    uint64_t s[2][2];

    isr_setup(3);
    CHECK(line_2800_up());
    CHECK(agx_rtkit_isr_pull(&dev));
    CHECK(!line_2800_up());
    CHECK_EQ(fifo_next, 3);
    CHECK_EQ(rk.rx_count, 3);
    for (unsigned i = 0; i < 3; i++) {
        CHECK_EQ(rk.rxq[i].w0, EVENT_WORD(i)); /* arrival order */
        CHECK_EQ(rk.rxq[i].w1, AGX_RTKIT_EP_GFX_CMD);
    }
    CHECK_EQ(fifo_reads[0], R(AGX_ASC_OUTBOX0_CTRL)); /* per word: the pending check, then word0, then word1 (hardware run gpu-real-m1) */
    CHECK_EQ(fifo_reads[1], R(AGX_ASC_OUTBOX0_DATA0));
    CHECK_EQ(fifo_reads[2], R(AGX_ASC_OUTBOX0_DATA1));
    CHECK_EQ(f.queued_dpcs, 1);
    CHECK_EQ(f.nwrites, 0);                           /* a drained FIFO needs no register write */
    CHECK_EQ(f.syncs, 0);                             /* the ISR already holds the interrupt lock and takes none */
    CHECK_EQ(rk.gfx_events, 0);                       /* nothing is handled at DIRQL */
    CHECK_EQ(sends(s, 2), 0);
    CHECK(!agx_rtkit_isr_pull(&dev));                 /* a second look: empty, nothing claimed, no second DPC */
    CHECK_EQ(f.queued_dpcs, 1);
}

TEST(a_full_ring_stops_the_isr_after_64_pops_gates_the_line_by_rmw_and_the_dpc_loses_nothing) {
    uint32_t ev;
    size_t n;
    const struct fake_os_write *w;

    isr_setup(70);
    CHECK(agx_rtkit_isr_pull(&dev));
    CHECK_EQ(fifo_next, AGX_RTKIT_RXQ_LEN);           /* bounded: exactly one ring's worth */
    CHECK_EQ(rk.rx_count, AGX_RTKIT_RXQ_LEN);
    CHECK_EQ(rk.rx_overflow, 1);
    CHECK(rk.rx_gated);
    CHECK(!line_2800_up());                           /* words are left in the FIFO, the line is down at the device */
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(w[0].addr, R(AGX_ASC_OUTBOX0_CTRL));
    CHECK_EQ(w[0].value & AGX_ASC_OUTBOX0_CTRL_ENABLE, 0);
    CHECK_EQ(w[0].value & OVERFLOW_BIT, OVERFLOW_BIT); /* RMW: every other bit goes back as read */
    CHECK_EQ(f.queued_dpcs, 1);
    CHECK(!agx_rtkit_isr_pull(&dev));                 /* a spurious second ISR: no pops, no second gate write, no second DPC */
    CHECK_EQ(fifo_next, AGX_RTKIT_RXQ_LEN);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(rk.rx_overflow, 1);
    CHECK_EQ(f.queued_dpcs, 1);
    /* the DPC empties the ring and, with the ring empty, enables the line again (RMW, under the interrupt lock) */
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, AGX_RTKIT_RXQ_LEN);
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!rk.rx_gated);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(w[1].value & AGX_ASC_OUTBOX0_CTRL_ENABLE, AGX_ASC_OUTBOX0_CTRL_ENABLE);
    CHECK_EQ(w[1].value & OVERFLOW_BIT, OVERFLOW_BIT);
    CHECK(line_2800_up());                            /* the 6 words left in the FIFO raise it again ... */
    CHECK(agx_rtkit_isr_pull(&dev));                  /* ... and the ISR pops them */
    CHECK_EQ(fifo_next, 70);
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 6);
    CHECK_EQ(rk.gfx_events, 70);                      /* all 70 words reached the DPC: nothing was dropped */
    CHECK_EQ(rk.rx_overflow, 1);
}

TEST(the_dpc_consumes_the_ring_in_arrival_order_and_never_reads_the_outbox) {
    uint64_t s[4][2];

    isr_setup(3);
    fifo_w0[0] = SYSLOG_ENTRY(7);
    fifo_w0[1] = SYSLOG_ENTRY(8);
    fifo_w0[2] = SYSLOG_ENTRY(9);
    fifo_w1 = AGX_RTKIT_EP_SYSLOG;
    CHECK(agx_rtkit_isr_pull(&dev));
    f.on_read = count_outbox_reads;
    outbox_reads = 0;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, NULL), AGX_OK);
    CHECK_EQ(outbox_reads, 0);
    CHECK_EQ(sends(s, 4), 3);
    CHECK_EQ(s[0][0], SYSLOG_REPLY(7));
    CHECK_EQ(s[1][0], SYSLOG_REPLY(8));
    CHECK_EQ(s[2][0], SYSLOG_REPLY(9));
    CHECK_EQ(rk.rx_count, 0);
}

TEST(a_disarm_empties_the_ring_and_the_isr_then_pops_nothing) {
    isr_setup(2);
    CHECK(agx_rtkit_isr_pull(&dev));
    CHECK_EQ(rk.rx_count, 2);
    rk.rx_gated = 1; /* as after an overflow */
    agx_rtkit_rx_disarm(&dev);
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!rk.rx_gated);
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
    fifo_n = 4; /* words still in the FIFO */
    f.on_read = count_outbox_reads;
    outbox_reads = 0;
    CHECK(!agx_rtkit_isr_pull(&dev));
    CHECK_EQ(outbox_reads, 0);
    CHECK_EQ(rk.rx_count, 0);
}

/* ---- agx_os.sync_isr can refuse (returns 0, the callback did not run): the callers must not act on a result it never set ---- */

TEST(a_refused_hand_off_fails_gfx_init_and_leaves_the_owner_with_bringup) {
    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    script(1);
    f.on_read = firmware;
    f.sync_refuse = 1;
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_EIO);
    CHECK_EQ(f.sync_refused, 1);
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP); /* cb_handoff did not run */
    CHECK_EQ(f.queued_dpcs, 0);
    CHECK(agx_rtkit_sync_fn_arms(f.last_sync_fn)); /* the glue must not run this callback unsynchronized */
}

TEST(only_the_hand_off_callback_counts_as_arming) {
    setup();
    rk.rx_owner = AGX_RX_DPC;
    CHECK_EQ(agx_rtkit_rx_disarm(&dev), AGX_OK);
    CHECK(f.last_sync_fn != NULL);
    CHECK(!agx_rtkit_sync_fn_arms(f.last_sync_fn)); /* cb_idle */
    CHECK(!agx_rtkit_sync_fn_arms(NULL));
}

TEST(a_refused_claim_makes_the_drain_return_eio_and_leaves_the_ring_alone) {
    uint32_t ev = 99;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    fw[0] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    script(2);
    f.on_read = firmware;
    CHECK(agx_rtkit_isr_pull(&dev));
    f.sync_refuse = 1;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_EIO);
    CHECK_EQ(ev, 0);
    CHECK_EQ(rk.rx_count, 2);
    CHECK_EQ(rk.gfx_events, 0);
    CHECK(!rk.rx_dpc_active);
}

static void refuse_at_the_second_pop(fake_os *os, unsigned n)
{
    if (n == 3) /* call 1 = claim, call 2 = first pop, call 3 = second pop */
        os->sync_refuse = 1;
}

TEST(a_refused_pop_stops_the_drain_and_does_not_replay_the_last_entry) {
    uint32_t ev = 99;

    setup();
    rk.rx_owner = AGX_RX_DPC;
    fw[0] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){0x0042000000000000ULL, AGX_RTKIT_EP_GFX_CMD, 0};
    script(2);
    f.on_read = firmware;
    CHECK(agx_rtkit_isr_pull(&dev));
    f.on_sync = refuse_at_the_second_pop;
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev), AGX_EIO); /* returns at all: the stale c.result of the first pop is not looped on */
    CHECK_EQ(f.syncs, 3);
    CHECK_EQ(ev, 1);              /* the first entry handled once, not twice */
    CHECK_EQ(rk.gfx_events, 1);
    CHECK_EQ(rk.rx_count, 1);     /* the second entry stays in the ring for the next DPC */
    CHECK(rk.rx_dpc_active);      /* the release needs the lock too: the claim is left held and the disarm's idle wait reports it */
}

TEST(a_refused_disarm_reports_eio_and_disarms_nothing) {
    setup();
    rk.rx_owner = AGX_RX_DPC;
    f.sync_refuse = 1;
    CHECK_EQ(agx_rtkit_rx_disarm(&dev), AGX_EIO);
    CHECK(agx_rtkit_rx_armed(&dev)); /* cb_disarm did not run */
    CHECK_EQ(f.udelays, 0);
}

TEST(disarm_returns_ok_when_the_lock_is_taken_and_no_dpc_runs) {
    setup();
    rk.rx_owner = AGX_RX_DPC;
    CHECK_EQ(agx_rtkit_rx_disarm(&dev), AGX_OK);
    CHECK(!agx_rtkit_rx_armed(&dev));
}

TEST(disarm_returns_etimedout_when_a_dpc_never_leaves) {
    setup();
    rk.rx_owner = AGX_RX_DPC;
    rk.rx_dpc_active = 1;
    CHECK_EQ(agx_rtkit_rx_disarm(&dev), AGX_ETIMEDOUT);
    CHECK(!agx_rtkit_rx_armed(&dev)); /* disarmed all the same */
}

/* ---- poll mode (Ruling D-14, design 6.5): a 1 ms timer DPC runs the ISR pull under the interrupt lock, then the DPC drain ---- */

static unsigned outbox_reads_unlocked;
static unsigned outbox_reads_any; /* every OUTBOX0 read, inside or outside a sync callback */

/* the scripted firmware, plus a count of OUTBOX0 reads made outside a sync_isr callback (the ISR pull must run inside one) */
static void firmware_counting_unlocked_reads(fake_os *os, uint64_t addr)
{
    if (addr == R(AGX_ASC_OUTBOX0_CTRL) || addr == R(AGX_ASC_OUTBOX0_DATA0) || addr == R(AGX_ASC_OUTBOX0_DATA1)) {
        outbox_reads_any++;
        if (!os->in_sync)
            outbox_reads_unlocked++;
    }
    firmware(os, addr);
}

#define POLL_EVENT_WORD 0x0042000000000000ULL /* ep 0x20 firmware event */
#define POLL_SYSLOG_REQ CRASH_REQ(1)          /* ep 2 buffer request: cmd 0, 4 KiB x 1, address 0 (the layout) */

/* after the ready word, as the hand-off leaves it in macOS order: an event word on 0x20 and a buffer request on ep 2 wait in the FIFO */
static void poll_setup(void)
{
    setup();
    rk.rx_owner = AGX_RX_DPC;
    rk.gfx_ready = 1;
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){POLL_EVENT_WORD, AGX_RTKIT_EP_GFX_CMD, 0};
    fw[1] = (typeof(fw[0])){POLL_SYSLOG_REQ, AGX_RTKIT_EP_SYSLOG, 0};
    script(2);
    outbox_reads_unlocked = 0;
    outbox_reads_any = 0;
    f.on_read = firmware_counting_unlocked_reads;
}

TEST(poll_before_ready_touches_neither_mailbox_nor_state) {
    uint64_t s[2][2];
    uint32_t ev = 99;

    setup();
    pend_a_word();
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(outbox_reads, 0);         /* no register was looked at or popped */
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(f.syncs, 0);              /* not even the interrupt lock: bring-up owns the outbox */
    CHECK_EQ(f.queued_dpcs, 0);
    CHECK_EQ(rk.state, AGX_RTKIT_IDLE);
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!rk.rx_dpc_active);
    CHECK(!rk.tx_nowait);
    /* a timer that fires before agx_rtkit_init (no rtkit at all) is the same zero state */
    dev.rtkit = NULL;
    ev = 99;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(outbox_reads, 0);
    CHECK_EQ(f.syncs, 0);
    /* and after a disarm (teardown) the owner is bring-up again: nothing is touched */
    dev.rtkit = &rk;
    rk.rx_owner = AGX_RX_DPC;
    CHECK_EQ(agx_rtkit_rx_disarm(&dev), AGX_OK);
    f.syncs = 0;
    outbox_reads = 0;
    CHECK_EQ(agx_rtkit_poll(&dev, NULL), AGX_OK);
    CHECK_EQ(outbox_reads, 0);
    CHECK_EQ(f.syncs, 0);
}

TEST(poll_mode_drains_like_isr_plus_dpc) {
    uint64_t sp[4][2], si[4][2];
    uint32_t ev = 99, ev_isr = 99;
    size_t np, ni;

    /* reference: the interrupt path, ISR pull then DPC drain */
    poll_setup();
    CHECK(agx_rtkit_isr_pull(&dev));
    CHECK_EQ(agx_rtkit_dpc_drain(&dev, &ev_isr), AGX_OK);
    ni = sends(si, 4);
    CHECK_EQ(ev_isr, 1);

    /* poll mode: one call handles both words */
    poll_setup();
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 1);                               /* the event word, counted once */
    CHECK_EQ(rk.gfx_events, 1);
    CHECK_EQ(fw_next, 2);                          /* each FIFO word popped once */
    CHECK_EQ(rk.rx_count, 0);                      /* receive ring empty */
    CHECK(rk.shmem[AGX_RTKIT_EP_SYSLOG].va != NULL);
    np = sends(sp, 4);
    CHECK_EQ(np, 1);                               /* one reply: the buffer request's, on ep 2 */
    CHECK_EQ(sp[0][1], AGX_RTKIT_EP_SYSLOG);
    CHECK_EQ(sp[0][0], (1ULL << AGX_RTKIT_BUF_UNIT_SHIFT) | (1ULL << AGX_RTKIT_BUF_COUNT_SHIFT) | (AGX_RTKIT_BUF_VA_BASE & AGX_RTKIT_BUF_ADDR_MASK)); /* AU4-4: the 44-bit field of the slot-2 VA */
    CHECK_EQ(np, ni);                              /* the same words as the interrupt path sent */
    CHECK_MEM(sp, si, sizeof sp[0] * np);
    CHECK_EQ(outbox_reads_unlocked, 0);            /* every OUTBOX0 read was inside the interrupt lock (the ISR rules) */
    CHECK_EQ(f.queued_dpcs_outside_sync, 0);
    CHECK(!rk.rx_dpc_active);                      /* the claim was let go */
    CHECK(!rk.tx_nowait);
    CHECK_EQ(rk.rx_owner, AGX_RX_DPC);
    /* nothing left: a second poll pops and sends nothing */
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(fw_next, 2);
    CHECK_EQ(sends(sp, 4), 1);
}

TEST(poll_with_a_refused_lock_returns_eio_and_pops_nothing) {
    uint64_t s[2][2];
    uint32_t ev = 99;

    poll_setup();
    f.sync_refuse = 1;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_EIO);
    CHECK_EQ(ev, 0);
    CHECK_EQ(f.sync_refused, 1);       /* it stops at the first refusal: no drain behind it */
    CHECK_EQ(fw_next, 0);              /* nothing popped from the FIFO */
    CHECK_EQ(outbox_reads_unlocked, 0); /* and no unlocked look at the outbox instead */
    CHECK_EQ(rk.rx_count, 0);
    CHECK_EQ(rk.gfx_events, 0);
    CHECK_EQ(sends(s, 2), 0);
    CHECK(!rk.rx_dpc_active);
    CHECK_EQ(f.queued_dpcs, 0);
    /* the lock comes back: the next tick does the work */
    f.sync_refuse = 0;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 1);
    CHECK_EQ(fw_next, 2);
}

static uint32_t other_dpc_events;
static unsigned other_dpc_calls;

/* poll's sync call 1 = the ISR pull, call 2 = its drain's claim: a DPC on another CPU has claimed just before */
static void other_dpc_claims_first(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 2)
        rk.rx_dpc_active = 1;
}

/* poll's sync call 3 = its drain's first pop, with the claim held: a DPC on another CPU runs the drain there */
static void other_dpc_while_the_poll_drains(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 3) {
        other_dpc_calls++;
        CHECK_EQ(agx_rtkit_dpc_drain(&dev, &other_dpc_events), AGX_OK);
    }
}

TEST(poll_and_a_concurrent_dpc_never_both_consume) {
    uint64_t s[4][2];
    uint32_t ev = 99;

    /* another DPC holds the claim: the poll's pull fills the ring, its drain returns without popping */
    poll_setup();
    f.on_sync = other_dpc_claims_first;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(fw_next, 2);              /* the pull ran (under the lock) ... */
    CHECK_EQ(rk.rx_count, 2);          /* ... and the ring was left to the claim's holder */
    CHECK_EQ(rk.gfx_events, 0);
    CHECK_EQ(sends(s, 4), 0);
    CHECK(rk.rx_dpc_active);           /* the other DPC's claim is not taken over or cleared */
    /* that DPC's claim ends (its release), and the next poll consumes each word once */
    rk.rx_dpc_active = 0;
    rk.tx_nowait = 0;
    f.on_sync = NULL;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 1);
    CHECK_EQ(rk.gfx_events, 1);
    CHECK_EQ(sends(s, 4), 1);
    CHECK_EQ(rk.rx_count, 0);

    /* the other way round: the poll holds the claim and a DPC fires on another CPU: it consumes nothing */
    poll_setup();
    other_dpc_calls = 0;
    other_dpc_events = 99;
    f.on_sync = other_dpc_while_the_poll_drains;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(other_dpc_calls, 1);
    CHECK_EQ(other_dpc_events, 0);
    CHECK_EQ(ev, 1);
    CHECK_EQ(rk.gfx_events, 1);        /* the event word handled once, not twice */
    CHECK_EQ(sends(s, 4), 1);          /* the buffer reply sent once */
    CHECK_EQ(rk.rx_count, 0);
    CHECK(!rk.rx_dpc_active);
}

/* poll's sync call 1 = the ISR pull: a disarm on another CPU won the interrupt lock after the caller's unlocked peek */
static void disarm_wins_the_lock_before_the_pull(fake_os *os, unsigned n)
{
    (void)os;
    if (n == 1)
        rk.rx_owner = AGX_RX_BRINGUP;
}

TEST(poll_after_a_disarm_that_wins_the_lock_touches_nothing) {
    uint64_t s[4][2];
    uint32_t ev = 99;

    poll_setup();
    f.on_sync = disarm_wins_the_lock_before_the_pull;
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    CHECK_EQ(ev, 0);
    CHECK_EQ(fw_next, 0);                /* no firmware word was popped */
    CHECK_EQ(outbox_reads_any, 0);       /* no OUTBOX0 register was read, inside or outside the lock: the windows may be unmapped */
    CHECK_EQ(outbox_reads_unlocked, 0);
    CHECK_EQ(f.nwrites, 0);              /* and no register was written (no OUTBOX0_CTRL gate RMW) */
    CHECK_EQ(rk.rx_count, 0);
    CHECK_EQ(f.queued_dpcs, 0);
    CHECK_EQ(sends(s, 4), 0);
    CHECK(!rk.rx_dpc_active);            /* the drain's claim refuses for the bring-up owner */
}

/* ---- FR2-R1 (T14 review M-1): the buffers this module maps itself are recorded in agx_mm (band RTKIT) before they are mapped, when the glue set
 * dev.mm; a later agx_mm_map in the band goes around them. */
static struct agx_mm mm;

static void setup_mm(void)
{
    setup();
    CHECK_EQ(agx_mm_init(&mm, &f.os, &uat), AGX_OK);
    dev.mm = &mm;
}

TEST(buffer_is_recorded_in_agx_mm_and_a_later_agx_mm_map_goes_around_it) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];
    uint64_t va;

    setup_mm();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_OK); /* 5 x 4 KiB: two 16 KiB pages */
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(mm.ext[0].va, b->gpu_va);
    CHECK_EQ(mm.ext[0].pa, b->pa);
    CHECK_EQ(mm.ext[0].len, 0x8000);
    CHECK_EQ(mm.ext[0].band, AGX_MM_BAND_FW9); /* AU4-4: range 9 (was AGX_MM_BAND_RTKIT) */
    CHECK_EQ(mm.ext[0].cls, AGX_UAT_CLASS_SHARED_RW); /* AU4-4: the class of buf_flags 0x3 (was AGX_UAT_CLASS_FW) */
    CHECK_EQ(mm.ext[0].owner, AGX_MM_OWNER_RTKIT);
    /* A8-MM: agx_mm_map's first fit in range 9 only runs in [AGX_MM_FW9_MAP_BASE, AGX_MM_FW9_RTKIT_BASE), so it never reaches the RTKit buffers at all
     * (the old expectation, a VA right behind the buffer, was the L-2 bug: it was the rtkit bump allocator's next VA) */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, b->pa + 0x10000, 0x4000, AGX_UAT_CLASS_SHARED_RW, 7, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE);
    CHECK(va + 0x4000 <= AGX_RTKIT_BUF_VA_BASE);
    CHECK_EQ(leaf_pte(b->gpu_va) & AGX_UAT_PA_MASK, b->pa & AGX_UAT_PA_MASK); /* the buffer's leaf is intact */
    /* and the next buffer request still gets rtkit's next VA, recorded without a clash */
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG + 0), AGX_EINVAL); /* the endpoint still holds its buffer: refused, nothing moves */
    CHECK_EQ(rk.buf_va_next, b->gpu_va + 0x8000);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, rk.buf_va_next, 0x800008000ULL, 0x4000, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_RTKIT), AGX_OK);
}

TEST(buffer_is_refused_before_the_alloc_when_agx_mm_cannot_record_it) {
    uint64_t s[2][2];
    unsigned before;

    setup_mm();
    /* an extent already sits on the VA the next buffer would take (a stand-in for a double-booked band) */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_RTKIT_BUF_VA_BASE, 0x800004000ULL, 0x4000, AGX_UAT_CLASS_SHARED_RW, 99), AGX_OK);
    before = f.live_allocs;
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_EINVAL);
    CHECK_EQ(f.live_allocs, before); /* nothing left allocated */
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(leaf_pte(AGX_RTKIT_BUF_VA_BASE), 0); /* nothing mapped */
    CHECK_EQ(rk.buf_va_next, AGX_RTKIT_BUF_VA_BASE); /* the VA was not consumed */
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(sends(s, 2), 0); /* and no reply */
}

TEST(buffer_is_refused_when_the_agx_mm_extent_table_is_full) {
    uint64_t s[2][2];
    unsigned before;

    setup_mm();
    for (unsigned i = 0; i < AGX_MM_MAX_EXT; i++)
        CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, AGX_MM_SEGMENT_BASE + (uint64_t)i * 0x4000, 0x800004000ULL, 0x4000, AGX_UAT_CLASS_FW, 1), AGX_OK);
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(leaf_pte(AGX_RTKIT_BUF_VA_BASE), 0);
    CHECK_EQ(sends(s, 2), 0);
}

TEST(a_failed_buffer_map_before_live_forgets_its_extent) {
    setup_mm();
    spy_allocs();
    fail_from_alloc = 2; /* the buffer is call 1, the first UAT table of the map (a shared-L2 mirror page, AU4-4) is call 2 */
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(mm.n, 0); /* the VA is free again: the unmap cleared the leaves, so the record goes too */
    fail_from_alloc = 0;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(mm.n, 1);
}

TEST(a_part_way_buffer_map_while_live_keeps_its_extent_marked_leaked) {
    uint64_t va = AGX_RTKIT_BUF_VA_BASE + 0x2000000 - 0x4000;

    setup_mm();
    uat.fw_live = true;
    rk.buf_va_next = va;
    spy_allocs();
    fail_from_alloc = 5;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_ENOMEM);
    CHECK_EQ(rk.buf_leaked, 1);
    CHECK_EQ(mm.n, 1); /* the unmap is refused while live (D-11), so the block is kept and its VA range stays taken in agx_mm as well (AU4-4: the
                        * slot-2 map itself wrote no leaf) */
    CHECK_EQ(mm.ext[0].va, va);
    CHECK_EQ(mm.ext[0].len, 0x8000);
    CHECK_EQ(mm.ext[0].owner, AGX_MM_OWNER_LEAKED);
}

TEST(release_buffers_forgets_the_extents_it_unmapped_and_keeps_them_while_live) {
    struct agx_rtkit_shmem *b = &rk.shmem[AGX_RTKIT_EP_CRASHLOG];

    setup_mm();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(mm.n, 1);
    uat.gptbat[0] = agx_uat_ttb(&uat, 0);
    uat.gptbat[1] = agx_uat_ttb1(&uat, 0);
    uat.fw_live = true;
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_EUNRESOLVED); /* grow-only: the page and its record stay */
    CHECK_EQ(mm.n, 1);
    CHECK(b->va != NULL);
    uat.fw_live = false;
    CHECK_EQ(agx_rtkit_release_buffers(&dev), AGX_OK);
    CHECK_EQ(mm.n, 0);
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK); /* the band is reopened and recorded again */
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(mm.ext[0].va, AGX_RTKIT_BUF_VA_BASE);
}

TEST(buffers_without_agx_mm_behave_as_before) {
    setup(); /* dev.mm is NULL */
    CHECK(dev.mm == NULL);
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(rk.shmem[AGX_RTKIT_EP_CRASHLOG].gpu_va, AGX_RTKIT_BUF_VA_BASE);
}

/* ---- Plan AU4-1: the init-word guard (U-13b) ---- */

TEST(init_word_checked_slot2_ok_roundtrip) {
    static const uint64_t ok[] = {AGX_FWCPU_SLOT2_BASE, 0xfffffc2000004000ULL, 0xfffffc20c0004000ULL, AGX_FWCPU_SLOT2_END - 0x4000};
    uint64_t word = 0xdeadULL;

    for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        word = 0xdeadULL;
        CHECK_EQ(agx_rtkit_gfx_init_word_checked(ok[i], &word), AGX_OK);
        CHECK_EQ(word, agx_rtkit_gfx_init_word(ok[i]));
        CHECK_EQ(agx_fwcpu_init_va(word), ok[i]);
        CHECK(agx_fwcpu_va_ok(agx_fwcpu_init_va(word), 0x4000));
    }
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0xfffffc2000004000ULL, &word), AGX_OK);
    CHECK_EQ(word, 0x0081000000000000ULL | 0xc2000004000ULL);
}

TEST(init_word_checked_refuses_bank0_unaligned_and_root1) {
    uint64_t word = 0xdeadULL;

    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0x0f00000000ULL, &word), AGX_EINVAL);              /* bank 0 */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0x0f0001c000ULL, &word), AGX_EINVAL);              /* the observation example VA */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0xfffffc2000004800ULL, &word), AGX_EINVAL);        /* inside slot 2, not 16 KiB aligned */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0xfffffc2000000001ULL, &word), AGX_EINVAL);
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0xfffffc1000000000ULL, &word), AGX_EINVAL);        /* root entry 1 (private window) */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0xfffffc3000000000ULL, &word), AGX_EINVAL);        /* root entry 3 */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(AGX_FWCPU_SLOT2_END - 0x2000, &word), AGX_EINVAL); /* the block would cross the end of the slot */
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(0, &word), AGX_EINVAL);
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(AGX_FWCPU_SLOT2_BASE, NULL), AGX_EINVAL);
    CHECK_EQ(word, 0xdeadULL); /* nothing is written on a refusal */
}

TEST(gfx_init_refuses_bank0_block_sends_nothing) {
    uint64_t s[3][2];

    setup();
    rk.state = AGX_RTKIT_ROLLCALL_DONE;
    fw[0] = (typeof(fw[0])){AGX_RTKIT_GFX_READY_WORD, AGX_RTKIT_EP_GFX_CMD, 1};
    fw_n = 1;
    fw_next = 0;
    f.on_read = firmware;
    CHECK_EQ(agx_rtkit_gfx_init(&dev, 0x0f00000000ULL), AGX_EINVAL); /* a bank-0 init block: TTBR0 walks are disabled on the firmware CPU */
    CHECK_EQ(sends(s, 3), 0);                                        /* no word posted, not even a partial one */
    CHECK(!rk.gfx_ready);
    CHECK_EQ(rk.rx_owner, AGX_RX_BRINGUP);                           /* the outbox stays with bring-up */
    CHECK_EQ(f.syncs, 0);
    CHECK_EQ(fw_next, 0);                                            /* and nothing was read: the ready word is still in the firmware */
    CHECK_EQ(agx_rtkit_gfx_init(&dev, 0xfffffc2000004800ULL), AGX_EINVAL); /* unaligned slot-2 VA */
    CHECK_EQ(sends(s, 3), 0);
    CHECK_EQ(agx_rtkit_gfx_init(&dev, SLOT2_BLK), AGX_OK);           /* the same state still reaches ready with a slot-2 block */
    CHECK_EQ(sends(s, 3), 2);
}

/* ---- Plan AU4-4: the RTKit buffer class is UNRESOLVED (flags 0x3 or 0x1, HWQ-A18 add. 6 item 3 (unk-Q3-r4)), and a reply VA must be in slot 2 ---- */

TEST(buffer_request_class_unresolved_no_alloc_no_reply) {
    uint64_t s[2][2];
    unsigned before;

    setup();
    agx_rtkit_init(&rk, &dev);
    CHECK_EQ(rk.buf_flags, 0); /* the driver's default: no class decided */
    before = f.live_allocs;
    spy_allocs();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "agx rtkit: ep 1 buffer class UNRESOLVED (0x3 or 0x1, HWQ-A18 add. 6 item 3, unk-Q3-r4), no reply") != NULL);
    rk.buf_flags = 0x1; /* the other candidate has no leaf class here either */
    CHECK_EQ(agx_rtkit_handle(&dev, UNIT_REQ(2, 1), AGX_RTKIT_EP_SYSLOG), AGX_EUNRESOLVED);
    CHECK_EQ(nallocs, 0);
    CHECK_EQ(f.live_allocs, before);
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL && rk.shmem[AGX_RTKIT_EP_SYSLOG].va == NULL);
    CHECK_EQ(rk.buf_va_next, 0);
    CHECK_EQ(sends(s, 2), 0);
    CHECK_EQ(leaf_pte(AGX_RTKIT_BUF_VA_BASE), 0);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);
}

TEST(reply_guard_refuses_non_slot2_va) {
    static const uint64_t bad[] = {0xe00000000ULL /* the old bank-0 band */, 0xfffffc1000000000ULL /* root entry 1 */,
                                   AGX_FWCPU_SLOT2_END - 0x4000 /* the 0x8000 buffer would leave slot 2 */};
    uint64_t s[2][2];
    unsigned before;

    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        setup();
        rk.buf_va_next = bad[i];
        before = f.live_allocs;
        spy_allocs();
        CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(5), AGX_RTKIT_EP_CRASHLOG), AGX_EINVAL);
        CHECK(strstr(f.last_log, "outside firmware slot 2, no reply") != NULL);
        CHECK_EQ(nallocs, 0);
        CHECK_EQ(f.live_allocs, before);
        CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
        CHECK_EQ(rk.buf_va_next, bad[i]);
        CHECK_EQ(sends(s, 2), 0);
    }
    /* the accepted reply is the 44-bit field the firmware sign-extends back to the slot-2 VA (armfw 0x382fc [PROVEN]) */
    setup();
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_OK);
    CHECK_EQ(sends(s, 2), 1);
    CHECK_EQ(agx_fwcpu_reply_va(s[0][0] & AGX_RTKIT_BUF_ADDR_MASK), rk.shmem[AGX_RTKIT_EP_CRASHLOG].gpu_va);
    CHECK(agx_fwcpu_va_ok(rk.shmem[AGX_RTKIT_EP_CRASHLOG].gpu_va, rk.shmem[AGX_RTKIT_EP_CRASHLOG].map_bytes));
}

/* S1-B: a dynamic RTKit buffer the allocator places at or above the Windows-owned-RAM top (a
 * carve-out page, which the invariant forbids) is refused AFTER the allocation and BEFORE the UAT
 * map and the reply word: no map, no reply (the firmware never gets a pointer into the page),
 * nothing is kept. */
TEST(buffer_request_above_the_winram_top_is_refused_before_any_map_or_reply) {
    uint64_t s[1][2];
    unsigned before;

    setup();
    dev.winram_top = 0x1000; /* every coherent PA is above this */
    before = f.live_allocs;
    CHECK_EQ(agx_rtkit_handle(&dev, CRASH_REQ(4), AGX_RTKIT_EP_CRASHLOG), AGX_EPOLICY);
    CHECK_EQ(f.live_allocs, before); /* the block was freed again */
    CHECK(rk.shmem[AGX_RTKIT_EP_CRASHLOG].va == NULL);
    CHECK_EQ(sends(s, 1), 0); /* no reply word */
}
