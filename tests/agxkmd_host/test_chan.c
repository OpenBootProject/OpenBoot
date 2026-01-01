// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stddef.h>
#include <string.h>
#include "agx_test.h"
#include "agx_vendor_data.h"
#include "fake_os.h"
#include "agx_chan.h"
#include "agx_irq.h"
#include "agx_rtkit.h"
#include "agx_asc_mbox.h"
#include "agx_fwinit.h"
#include "fake_fw.h"
#include "fake_uat_walk.h"
#include "agx_store_mirror.h"
#if __has_include("kernel_vectors.h")
#include "kernel_vectors.h"
#define HAVE_KERNEL_VECTORS 1
#endif
/* M3C-21 addk: out[tid] = tid + 0x1000, assembled by tools/agx3asm from kernels/addk.s (a kernel the vendor driver never compiled) */
static const __attribute__((unused)) uint8_t kv_addk_shader[40] = {
    0x1c, 0xa0, 0x10, 0x06, 0x2c, 0x80, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x27, 0x06, 0x04, 0x1a, 0x21, 0x00, 0xa3, 0x02,
    0x08, 0x81, 0x00, 0x00, 0x0f, 0x04, 0x03, 0x02, 0x01, 0x06, 0x10, 0xc0, 0x00, 0x20, 0x06, 0x00, 0x0e, 0x00, 0x00, 0x00,
};
/* M3C-22 mulk: out[tid] = tid * 3 + 7, assembled by tools/agx3asm from kernels/mulk.s through the MC layer (imadd32 is inferred) */
static const __attribute__((unused)) uint8_t kv_mulk_shader[68] = {
    0x1c, 0xa0, 0x10, 0x06, 0x2c, 0x83, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x80, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x27, 0x06, 0x04, 0x1a, 0x21, 0x00, 0xa1, 0x12, 0x08, 0x81, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x87, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x27, 0x04, 0x04, 0x5a, 0x21, 0x00, 0xa3, 0x02, 0x88, 0x81, 0x01, 0x00, 0x0f, 0x04, 0x03, 0x02, 0x01, 0x06,
    0x10, 0xc0, 0x00, 0x20, 0x0e, 0x00, 0x00, 0x00,
};

#define GFX 0x204000000ULL

static fake_os f;
static agx_dev dev;
static struct agx_chans chans;

static void setup(void)
{
    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    CHECK_EQ(agx_chan_init(&dev, &chans), AGX_OK);
}

TEST(entry_layouts_match_kb) {
    CHECK_EQ(offsetof(agx_dm_entry, channel), 0x08);
    CHECK_EQ(offsetof(agx_dm_entry, type), 0x10);
    CHECK_EQ(offsetof(agx_dm_entry, stamp), 0x14);
    CHECK_EQ(offsetof(agx_dm_entry, slot), 0x16);
    CHECK_EQ(offsetof(agx_dm_entry, flags), 0x17);
    CHECK_EQ(offsetof(agx_devctl_entry, payload), 0x04);
    CHECK_EQ(offsetof(agx_chan_record, read), 0x00);
    CHECK_EQ(offsetof(agx_chan_record, cfi), 0x10);
    CHECK_EQ(offsetof(agx_chan_record, write), 0x20);
}

TEST(push_dm_writes_at_write_index_and_advances) {
    agx_dm_entry e = { .channel = 0x1234, .type = AGX_DM_CL, .stamp = 0xbeef, .slot = 3, .flags = 1 };
    unsigned ring = AGX_CHAN_RING_DM(AGX_DM_CL, 1);

    setup();
    struct agx_chan_ring *r = &chans.ring[ring];
    r->hdr->write = 0xff;
    r->hdr->read = 0x10;
    CHECK_EQ(agx_chan_push_dm(&chans, ring, &e), AGX_OK);
    CHECK_MEM(r->entries + 0xff * 24, &e, 24);
    CHECK_EQ(r->hdr->write, 0);
    CHECK_EQ(chans.ring[AGX_CHAN_RING_DM(AGX_DM_CL, 0)].hdr->write, 0);

    r->hdr->read = 1; /* (write+1) & 0xff == read: full */
    CHECK_EQ(agx_chan_push_dm(&chans, ring, &e), AGX_EIO);
    CHECK_EQ(r->hdr->write, 0);
    agx_chan_fini(&dev, &chans);
}

TEST(push_devctl_routes_by_opcode_role) {
    agx_devctl_entry gfx = { .opcode = AGX_DC_GPU_IDLE_POWER_OFF, .payload = { 1 } };
    agx_devctl_entry gfx1 = { .opcode = AGX_DC_SET_AFR_PERF_STATE, .payload = { 2 } };
    agx_devctl_entry unresolved = { .opcode = 0x3d };

    setup();
    CHECK_EQ(agx_chan_push_devctl(&chans, &gfx), AGX_OK);
    CHECK_EQ(agx_chan_push_devctl(&chans, &gfx1), AGX_OK);
    struct agx_chan_ring *r0 = &chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    struct agx_chan_ring *r1 = &chans.ring[AGX_CHAN_RING_DEVCTL(1)];
    CHECK_MEM(r0->entries, &gfx, 64);
    CHECK_EQ(r0->hdr->write, 1);
    CHECK_MEM(r1->entries, &gfx1, 64);
    CHECK_EQ(r1->hdr->write, 1);
    CHECK_EQ(agx_chan_push_devctl(&chans, &unresolved), AGX_EUNRESOLVED);
    CHECK_EQ(r0->hdr->write, 1);
    CHECK_EQ(r1->hdr->write, 1);
    agx_chan_fini(&dev, &chans);
}

static struct { unsigned role; uint64_t word; } sent[4];
static size_t nsent;

static agx_status capture_kick(agx_dev *d, unsigned role, uint64_t word)
{
    sent[nsent].role = role;
    sent[nsent].word = word;
    nsent++;
    return AGX_OK;
}

TEST(kick_sends_kb_mailbox_words) {
    agx_dm_entry e = { .type = AGX_DM_3D, .slot = 5 };
    agx_devctl_entry gfx1 = { .opcode = AGX_DC_SET_AFR_PERF_STATE };

    setup();
    nsent = 0;
    CHECK_EQ(agx_chan_push_dm(&chans, AGX_CHAN_RING_DM(AGX_DM_3D, 0), &e), AGX_OK);
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DM(AGX_DM_3D, 0)), AGX_EINVAL); /* submission disabled */
    chans.submission_enabled = 1;
    chans.send_kick = NULL;
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DM(AGX_DM_3D, 0)), AGX_EUNRESOLVED); /* no transport */
    chans.send_kick = capture_kick;
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DM(AGX_DM_3D, 0)), AGX_OK);
    CHECK_EQ(nsent, 1);
    CHECK_EQ(sent[0].role, 0);
    CHECK_EQ(sent[0].word, 0x83000000000015ULL); /* 0x83<<48 | 5<<2 | 3D */

    CHECK_EQ(agx_chan_push_devctl(&chans, &gfx1), AGX_OK);
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DEVCTL(1)), AGX_OK);
    CHECK_EQ(nsent, 3); /* role of the opcode, then role 0 for a masked opcode */
    CHECK_EQ(sent[1].role, 1);
    CHECK_EQ(sent[1].word, 0x84000000000011ULL);
    CHECK_EQ(sent[2].role, 0);
    CHECK_EQ(sent[2].word, 0x84000000000011ULL);
    agx_chan_fini(&dev, &chans);
}

static enum agx_irq_src events[8];
static size_t nevents;

static void record_event(agx_dev *d, enum agx_irq_src src) { events[nevents++] = src; }

TEST(irq_dispatch_maps_bits_and_acks_them) {
    size_t n;

    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, GFX + AGX_GFX_GPC_HOST_IRQ_STATUS, 0x5);
    fake_os_set32(&f, GFX + AGX_MMU_MCW_IRQ_PEND, AGX_MMU_MCW_IRQ_PEND_DSID_CLEAR);
    fake_os_set32(&f, GFX + AGX_MMU_MCW_DSID_INFO, 0x2a << 8);
    uint32_t status = agx_irq_read_status(&dev);
    CHECK_EQ(status, AGX_IRQ_BIT(AGX_IRQ_MCW_DSID)); /* GPC lines are not created (has-kf = 1): not claimed */

    nevents = 0;
    /* a GPC bit is still acked if a caller passes it; the handler is decoded */
    CHECK_EQ(agx_irq_dispatch(&dev, status | AGX_IRQ_BIT(AGX_IRQ_GPC_A) | AGX_IRQ_BIT(AGX_IRQ_RING_DRAIN), record_event), AGX_OK);
    CHECK_EQ(nevents, 3);
    CHECK_EQ(events[0], AGX_IRQ_GPC_A);
    CHECK_EQ(events[1], AGX_IRQ_RING_DRAIN);
    CHECK_EQ(events[2], AGX_IRQ_MCW_DSID);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(w[0].addr, GFX + AGX_GFX_GPC_HOST_IRQ_STATUS);
    CHECK_EQ(w[0].value, 0x5);
    CHECK_EQ(w[1].addr, GFX + AGX_MMU_MCW_DSID_ACK(0x2a));
    CHECK_EQ(w[1].value, AGX_MMU_MCW_DSID_ACK_VALUE);

    CHECK_EQ(agx_irq_dispatch(&dev, AGX_IRQ_BIT(AGX_IRQ_INVALID_5), record_event), AGX_EUNRESOLVED);
    CHECK_EQ(agx_irq_dispatch(&dev, AGX_IRQ_BIT(AGX_IRQ_SAPT), record_event), AGX_EIO);
    CHECK_EQ(agx_irq_dispatch(&dev, 1u << 8, record_event), AGX_EINVAL);
    CHECK_EQ(fake_os_writes(&f, &n), w);
    CHECK_EQ(n, 2);
}

#define ASC 0x2302600000ULL

TEST(chan_init_installs_the_rtkit_kick_sender_on_ep_0x21) {
    static struct agx_rtkit rk;
    size_t n;
    int found = 0;

    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX, .asc_base = ASC };
    agx_rtkit_init(&rk, &dev);
    CHECK_EQ(agx_chan_init(&dev, &chans), AGX_OK);
    CHECK(chans.send_kick == agx_rtkit_send_kick);
    chans.submission_enabled = 1;
    agx_dm_entry e = { .type = AGX_DM_3D, .slot = 5 };
    CHECK_EQ(agx_chan_push_dm(&chans, AGX_CHAN_RING_DM(AGX_DM_3D, 0), &e), AGX_OK);
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DM(AGX_DM_3D, 0)), AGX_EINVAL); /* ready word not seen yet */
    rk.gfx_ready = 1;
    CHECK_EQ(agx_chan_kick(&dev, AGX_CHAN_RING_DM(AGX_DM_3D, 0)), AGX_OK);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    for (size_t i = 0; i + 1 < n; i++)
        if (w[i].addr == ASC + AGX_ASC_INBOX0_DATA0 && w[i + 1].addr == ASC + AGX_ASC_INBOX0_DATA1) {
            CHECK_EQ(w[i].value, 0x83000000000015ULL);
            CHECK_EQ(w[i + 1].value, 0x21); /* */
            found++;
        }
    CHECK_EQ(found, 1);
    agx_chan_fini(&dev, &chans);
}

TEST(irq_created_sources_and_line_roles_follow_has_kf_and_interrupts_valid) {
    /*: only idx 4, 6, 7 are created */
    CHECK_EQ(AGX_IRQ_CREATED_MASK, 0xd0);
    CHECK_EQ(agx_irq_line_role(450), AGX_IRQ_LINE_SGX_RING_DRAIN);
    CHECK_EQ(agx_irq_line_role(2463), AGX_IRQ_LINE_SGX_MCW_DSID);
    CHECK_EQ(agx_irq_line_role(2465), AGX_IRQ_LINE_SGX_SAPT);
    CHECK_EQ(agx_irq_line_role(2797), AGX_IRQ_LINE_ASC_INBOX_EMPTY);
    CHECK_EQ(agx_irq_line_role(2800), AGX_IRQ_LINE_ASC_OUTBOX);
    for (uint32_t line = 2448; line <= 2451; line++)
        CHECK_EQ(agx_irq_line_role(line), AGX_IRQ_LINE_NOT_CREATED);
    CHECK_EQ(agx_irq_line_role(2806), AGX_IRQ_LINE_NOT_CREATED);
    CHECK_EQ(agx_irq_line_role(2798), AGX_IRQ_LINE_NONE); /* gfx-asc idx 0 and 3: no role in the observation */
    CHECK_EQ(agx_irq_line_role(2799), AGX_IRQ_LINE_NONE);
}

/* R-1 (FR2-R1): SsdtAgx.c emits the vectors 140 / 141 / 142, so a role map keyed on the AIC numbers 2800 / 2463 / 2465 found none of them
 * (irq_roles 0, "interrupt roles found 0x0"). The roles come from the index among the _CRS interrupt descriptors. */
TEST(irq_crs_roles_follow_the_descriptor_index_not_the_vector_value) {
    uint32_t roles = 0;
    static const uint32_t ssdt_vectors[3] = {140, 141, 142}; /* uefi/tests/test_ssdt_agx.c: outbox, MCW, SAPT, in record order (Ruling D-7) */

    CHECK_EQ(agx_irq_crs_role(0), AGX_IRQ_LINE_ASC_OUTBOX);
    CHECK_EQ(agx_irq_crs_role(1), AGX_IRQ_LINE_SGX_MCW_DSID);
    CHECK_EQ(agx_irq_crs_role(2), AGX_IRQ_LINE_SGX_SAPT);
    CHECK_EQ(agx_irq_crs_role(3), AGX_IRQ_LINE_NONE); /* no fourth row: 450 is not listed (Ruling D-8) */
    CHECK_EQ(agx_irq_crs_role(~0u), AGX_IRQ_LINE_NONE);
    CHECK_EQ(agx_irq_crs_classify(0, 140), AGX_IRQ_LINE_ASC_OUTBOX);
    CHECK_EQ(agx_irq_crs_classify(1, 141), AGX_IRQ_LINE_SGX_MCW_DSID);
    CHECK_EQ(agx_irq_crs_classify(2, 142), AGX_IRQ_LINE_SGX_SAPT);
    CHECK_EQ(agx_irq_crs_classify(3, 143), AGX_IRQ_LINE_NONE);
    for (unsigned i = 0; i < 3; i++)
        roles |= 1u << agx_irq_crs_classify(i, ssdt_vectors[i]);
    CHECK_EQ(roles, AGX_IRQ_ROLES_WANTED); /* all three wanted roles found: the old AIC-number map found none */
    CHECK_EQ(agx_irq_line_role(140) == AGX_IRQ_LINE_NONE && agx_irq_line_role(141) == AGX_IRQ_LINE_NONE && agx_irq_line_role(142) == AGX_IRQ_LINE_NONE, 1);
    /* the index decides a wanted role even when the vector equals another wanted AIC number */
    CHECK_EQ(agx_irq_crs_classify(0, 2463), AGX_IRQ_LINE_ASC_OUTBOX);
    CHECK_EQ(agx_irq_crs_classify(1, 2800), AGX_IRQ_LINE_SGX_MCW_DSID);
    /* a vector that is an AIC line that must not be wired is reported as that line, whatever its index, so the glue warns and credits nothing */
    CHECK_EQ(agx_irq_crs_classify(0, 450), AGX_IRQ_LINE_SGX_RING_DRAIN);
    CHECK_EQ(agx_irq_crs_classify(1, 2797), AGX_IRQ_LINE_ASC_INBOX_EMPTY);
    CHECK_EQ(agx_irq_crs_classify(2, 2448), AGX_IRQ_LINE_NOT_CREATED);
    CHECK_EQ(agx_irq_crs_classify(2, 2806), AGX_IRQ_LINE_NOT_CREATED);
    CHECK_EQ(agx_irq_crs_classify(7, 2797), AGX_IRQ_LINE_ASC_INBOX_EMPTY);
}

TEST(irq_status_does_not_claim_the_uncreated_gpc_lines) {
    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, GFX + AGX_GFX_GPC_HOST_IRQ_STATUS, 0x5);
    CHECK_EQ(agx_irq_read_status(&dev), 0);
    fake_os_set32(&f, GFX + AGX_MMU_MCW_IRQ_PEND, AGX_MMU_MCW_IRQ_PEND_DSID_CLEAR);
    CHECK_EQ(agx_irq_read_status(&dev), AGX_IRQ_BIT(AGX_IRQ_MCW_DSID));
}

#define SAPT_STATUS (GFX + AGX_MMU_SAPT_ERR_STATUS_0)
static unsigned sapt_reads;
static void count_sapt_reads(fake_os *os, uint64_t addr)
{
    if (addr >= SAPT_STATUS && addr <= GFX + AGX_MMU_SAPT_FIELD_3)
        sapt_reads++;
}

TEST(sapt_violation_is_claimed_once_with_the_fault_block_latched_and_nothing_written) {
    size_t n;

    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, SAPT_STATUS, AGX_MMU_SAPT_ERR_STATUS_0_VIOLATION | 0x5);
    fake_os_set32(&f, GFX + AGX_MMU_SAPT_FIELD_1, 0x11);
    fake_os_set32(&f, GFX + AGX_MMU_SAPT_FIELD_2, 0x22);
    fake_os_set32(&f, GFX + AGX_MMU_SAPT_FIELD_3, 0x33);
    sapt_reads = 0;
    f.on_read = count_sapt_reads;
    CHECK_EQ(agx_irq_read_status(&dev), AGX_IRQ_BIT(AGX_IRQ_SAPT));
    f.on_read = NULL;
    CHECK_EQ(sapt_reads, 4); /*: the handler's four reads, 0xd24044 once */
    CHECK(dev.sapt_fatal);
    CHECK_EQ(dev.sapt_fault.status, AGX_MMU_SAPT_ERR_STATUS_0_VIOLATION | 0x5);
    CHECK_EQ(dev.sapt_fault.err_status, 0x11);
    CHECK_EQ(dev.sapt_fault.axi_req, 0x22);
    CHECK_EQ(dev.sapt_fault.info, 0x33);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0); /*: handleSAPTInterrupt only reads; no register is ever written to clear it */
}

TEST(sapt_is_not_claimed_and_its_registers_not_read_again_once_latched) {
    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, SAPT_STATUS, AGX_MMU_SAPT_ERR_STATUS_0_VIOLATION);
    CHECK_EQ(agx_irq_read_status(&dev), AGX_IRQ_BIT(AGX_IRQ_SAPT));
    sapt_reads = 0;
    f.on_read = count_sapt_reads;
    CHECK_EQ(agx_irq_read_status(&dev), 0); /* the line stays up (no ack exists), the driver stops claiming it */
    CHECK_EQ(sapt_reads, 0);
}

TEST(sapt_status_without_the_violation_bit_is_not_a_fault) {
    fake_os_init(&f);
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, SAPT_STATUS, 0x7fffffff);
    CHECK_EQ(agx_irq_read_status(&dev), 0);
    CHECK(!dev.sapt_fatal);
}

TEST(ringtab_write_fills_only_the_six_slots_at_0x1a0_to_0x1c8_of_the_state_block) {
    uint64_t blk[AGX_CHAN_STATE_BLOCK_BYTES / 8];
    struct agx_chan_ringtab t = {0x1000, 0x1010, 0x1020, 0x2000, 0x3000, 0x4000};

    for (size_t i = 0; i < sizeof blk / 8; i++)
        blk[i] = 0xdeadbeefULL;
    CHECK_EQ(agx_chan_ringtab_write(blk, &t), AGX_OK);
    CHECK_EQ(blk[0x1a0 / 8], 0x1000); /* consumer pointer, observation firmware/ */
    CHECK_EQ(blk[0x1a8 / 8], 0x1010); /* cfi pointer (hdrFW+0x10), G-2 sec 2 */
    CHECK_EQ(blk[0x1b0 / 8], 0x1020); /* tail pointer */
    CHECK_EQ(blk[0x1b8 / 8], 0x2000); /* command record base */
    CHECK_EQ(blk[0x1c0 / 8], 0x3000); /* event ring header */
    CHECK_EQ(blk[0x1c8 / 8], 0x4000); /* event ring base */
    CHECK_EQ(blk[0x198 / 8], 0xdeadbeefULL);
    CHECK_EQ(blk[0x1d0 / 8], 0xdeadbeefULL);
    CHECK_EQ(agx_chan_ringtab_write(NULL, &t), AGX_EINVAL);
}

TEST(line_450_is_decoded_but_not_wanted_and_the_status_never_names_it) {
    setup();
    CHECK_EQ(agx_irq_line_role(450), AGX_IRQ_LINE_SGX_RING_DRAIN); /* still decoded: the _CRS check warns about it */
    CHECK(!agx_irq_line_wanted(450));  /* no status register and no ack in the observation: an enabled 450 the ISR cannot lower would storm */
    CHECK(agx_irq_line_wanted(2800));
    CHECK(agx_irq_line_wanted(2463));
    CHECK(agx_irq_line_wanted(2465));
    CHECK(!agx_irq_line_wanted(2797)); /* the other lines that must not be in _CRS */
    CHECK(!agx_irq_line_wanted(2798));
    CHECK(!agx_irq_line_wanted(2799));
    CHECK(!agx_irq_line_wanted(2806));
    CHECK(!agx_irq_line_wanted(2448));
    CHECK(!agx_irq_line_wanted(0));
    CHECK_EQ(AGX_IRQ_ROLES_WANTED & (1u << AGX_IRQ_LINE_SGX_RING_DRAIN), 0);
    /* every status register zero: the ISR reads no ring-drain bit, so 450 can never be claimed by it */
    CHECK_EQ(agx_irq_read_status(&dev) & AGX_IRQ_BIT(AGX_IRQ_RING_DRAIN), 0);
    CHECK_EQ(agx_irq_read_status(&dev), 0);
}

/* ---- rings inside the fwinit tables (gap G-2) ---- */

static struct agx_fwinit fw;

static void setup_fw(void)
{
    fake_os_init(&f);
    f.low_pa = 1;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fw = (struct agx_fwinit){ .role = 0 }; /* AU4-4: slot-2 VAs from the gart record bases (was gpu_va_base 0xf00000000) */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
}

static uint8_t *t1p(unsigned e) { return (uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[e]; }
static uint8_t *t2p(unsigned e) { return (uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[e]; }

/* FWREC.md: the last submitted HW timestamp table (table 1 entry 6) the firmware's host-requested recovery walk reads (F:0xfc98): {u32 valid, u64 TS} per queue,
 * written and cleaned by every doorbell; nothing without the table or for a queue past 127 */
TEST(lsub_note_writes_valid_and_the_ts_of_the_queue_entry_cleans_it_and_ignores_what_is_out_of_range) {
    uint32_t v = 9;
    uint64_t ts = 9;
    unsigned c0;
    uint8_t *e;

    setup();
    agx_ksm_lsub_note(&dev, 3, 7); /* no dev->fw: nothing, no crash */
    CHECK_EQ(agx_ksm_lsub_get(&dev, 3, &v, &ts), 0);
    setup_fw();
    dev.fw = &fw;
    CHECK_EQ(agx_fwinit_t1_bytes(AGX_FWINIT_T1_LSUB, 0), AGX_FWINIT_LSUB_QUEUES * AGX_FWINIT_LSUB_ENTRY); /* 0x800: 128 queues of 16 bytes */
    e = t1p(AGX_FWINIT_T1_LSUB);
    CHECK(agx_ksm_lsub_get(&dev, 3, &v, &ts));
    CHECK_EQ(v, 0); /* zero-filled at the allocation, as the kext's bzero (initFirmwareData kext) */
    CHECK_EQ(ts, 0);
    c0 = f.cleans;
    memset(e + 3 * 16 + 4, 0xa5, 4); /* +4 is not the kext's: it stays as it was */
    agx_ksm_lsub_note(&dev, 3, 0x123456789aull);
    CHECK_EQ(f.cleans, c0 + 1);
    CHECK(agx_ksm_lsub_get(&dev, 3, &v, &ts));
    CHECK_EQ(v, 1);
    CHECK_EQ(ts, 0x123456789aull);
    CHECK_EQ(*(uint32_t *)(e + 3 * 16), 1);
    CHECK_EQ(*(uint32_t *)(e + 3 * 16 + 4), 0xa5a5a5a5u);
    CHECK_EQ(*(uint64_t *)(e + 3 * 16 + 8), 0x123456789aull);
    CHECK_EQ(*(uint64_t *)(e + 2 * 16 + 8), 0); /* the neighbours are untouched */
    CHECK_EQ(*(uint64_t *)(e + 4 * 16 + 8), 0);
    agx_ksm_lsub_note(&dev, 127, 5);
    CHECK_EQ(*(uint64_t *)(e + 127 * 16 + 8), 5);
    c0 = f.cleans;
    agx_ksm_lsub_note(&dev, 128, 5); /* past the table */
    CHECK_EQ(agx_ksm_lsub_get(&dev, 128, &v, &ts), 0);
    CHECK_EQ(f.cleans, c0);
    agx_ksm_lsub_sync(&dev);
    CHECK_EQ(f.cleans, c0 + 1);
    agx_fwinit_free(&dev, &fw);
}

TEST(ringtab_from_fw_points_at_read_cfi_write_of_the_devctl_header) {
    struct agx_chan_ringtab t;
    uint64_t hdr, t1, t2;

    setup_fw();
    t1 = fw.res[AGX_FWRES_T1].fwva;
    t2 = fw.res[AGX_FWRES_T2].fwva;
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, &t), AGX_OK);
    hdr = t2 + fw.t2_off[12]; /* G-2 sec 2: role-0 devctl header = table 2 entry 12 (CPU slot 0xac0) */
    CHECK_EQ(t.consumer_ptr, hdr + 0x00);
    CHECK_EQ(t.cfi_ptr, hdr + 0x10);
    CHECK_EQ(t.tail_ptr, hdr + 0x20);
    CHECK_EQ(t.cmd_base, t1 + fw.t1_off[22]);   /* devctl records = table 1 entry 22 */
    CHECK_EQ(t.event_hdr, t2 + fw.t2_off[16]);  /* event header = table 2 entry 16 */
    CHECK_EQ(t.event_base, t2 + fw.t2_off[20]); /* event records = table 2 entry 20 */
    CHECK(AGX_CHAN_RINGTAB_MAPPING_PROVEN);
    CHECK_EQ(agx_chan_ringtab_from_fw(NULL, &t), AGX_EINVAL);
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, NULL), AGX_EINVAL);
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, &t), AGX_EINVAL); /* not allocated */
}

TEST(ringtab_from_fw_written_into_the_state_block_has_the_six_slots) {
    struct agx_chan_ringtab t;
    uint64_t *blk;

    setup_fw();
    blk = (uint64_t *)t1p(AGX_FWINIT_T1_STATE_ROLE0);
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, &t), AGX_OK);
    CHECK_EQ(agx_chan_ringtab_write(blk, &t), AGX_OK);
    CHECK_EQ(blk[AGX_CHAN_RINGTAB_CFI_PTR / 8], t.cfi_ptr);
    CHECK_EQ(blk[AGX_CHAN_RINGTAB_CFI_PTR / 8], blk[AGX_CHAN_RINGTAB_CONSUMER_PTR / 8] + 0x10);
    CHECK_EQ(blk[AGX_CHAN_RINGTAB_TAIL_PTR / 8], blk[AGX_CHAN_RINGTAB_CONSUMER_PTR / 8] + 0x20);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_fw_binds_devctl_and_event_rings_to_their_table_entries) {
    struct agx_chan_ring *r0, *r1;
    struct agx_chan_ringtab t;

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    CHECK(dev.chans == &chans);
    CHECK(chans.send_kick == agx_rtkit_send_kick);
    r0 = &chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    r1 = &chans.ring[AGX_CHAN_RING_DEVCTL(1)];
    CHECK(!r0->owned);
    CHECK(!r1->owned);
    CHECK((uint8_t *)r0->hdr == t2p(12));
    CHECK(r0->entries == t1p(22));
    CHECK_EQ(r0->entry_size, 64);
    CHECK_EQ(r0->entries_bytes, 256 * 64);
    CHECK_EQ(r0->role, 0);
    CHECK_EQ(r0->hdr_pa, fw.res[AGX_FWRES_T2].pa + fw.t2_off[12]);
    CHECK_EQ(r0->entries_pa, fw.res[AGX_FWRES_T1].pa + fw.t1_off[22]);
    CHECK_EQ(r0->hdr_gpu, fw.res[AGX_FWRES_T2].fwva + fw.t2_off[12]);
    CHECK_EQ(r0->entries_gpu, fw.res[AGX_FWRES_T1].fwva + fw.t1_off[22]);
    CHECK((uint8_t *)r1->hdr == t2p(35)); /* role 1: table 2 entry 35 / table 1 entry 24 (INFERRED, same rule) */
    CHECK(r1->entries == t1p(24));
    CHECK_EQ(r1->role, 1);
    /* the ring table slots and the bound ring agree */
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, &t), AGX_OK);
    CHECK_EQ(t.consumer_ptr, r0->hdr_gpu);
    CHECK_EQ(t.cmd_base, r0->entries_gpu);
    /* a DataMaster ring is 24-byte entries */
    CHECK_EQ(chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].entry_size, 24);
    CHECK_EQ(chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].entries_bytes, 256 * 24);
    /* a push lands in the table memory the firmware reads */
    agx_devctl_entry e = { .opcode = AGX_DC_GPU_IDLE_POWER_OFF, .payload = { 7 } };
    CHECK_EQ(agx_chan_push_devctl(&chans, &e), AGX_OK);
    CHECK_MEM(t1p(22), &e, 64);
    CHECK_EQ(*(uint32_t *)(t2p(12) + 0x20), 1);
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_fw_dm_rings_use_the_cpu_slot_rule) {
    static const struct { unsigned type, k, t2, t1; } want[] = {
        { AGX_DM_TA, 0, 3, 12 }, { AGX_DM_TA, 1, 2, 11 }, { AGX_DM_TA, 3, 0, 9 },
        { AGX_DM_3D, 0, 7, 16 }, { AGX_DM_3D, 1, 6, 15 }, { AGX_DM_3D, 3, 4, 13 },
        { AGX_DM_CL, 0, 11, 20 }, { AGX_DM_CL, 2, 9, 18 }, { AGX_DM_CL, 3, 8, 17 },
    };

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        struct agx_chan_ring *r = &chans.ring[AGX_CHAN_RING_DM(want[i].type, want[i].k)];
        CHECK((uint8_t *)r->hdr == t2p(want[i].t2));
        CHECK(r->entries == t1p(want[i].t1));
        CHECK_EQ(r->entry_size, 24);
        CHECK_EQ(r->role, 0);
        CHECK(!r->owned);
        /* the rule itself: ring object = {0x3a8, 0x448, 0x4e8}[type] + 0x28*k, header at obj+8, records at obj+0x18 (D:302) */
        unsigned obj = (unsigned[]){ 0x3a8, 0x448, 0x4e8 }[want[i].type] + 0x28 * want[i].k;
        CHECK_EQ(agx_fwinit_t2[want[i].t2].cpu_slot, obj + 8);
        CHECK_EQ(agx_fwinit_t1[want[i].t1].cpu_slot, obj + 0x18);
        CHECK_EQ(agx_fwinit_t1[want[i].t1].size, 256 * 24);
    }
    /* every ring (twelve DataMaster, two device-control) has its own header and its own records */
    for (unsigned a = 0; a < AGX_CHAN_RINGS; a++)
        for (unsigned b = a + 1; b < AGX_CHAN_RINGS; b++) {
            CHECK(chans.ring[a].hdr != chans.ring[b].hdr);
            CHECK(chans.ring[a].entries != chans.ring[b].entries);
        }
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_fw_refuses_null_and_an_unallocated_fwinit) {
    struct agx_fwinit none = { 0 };

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(NULL, &chans, &fw), AGX_EINVAL);
    CHECK_EQ(agx_chan_init_fw(&dev, NULL, &fw), AGX_EINVAL);
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, NULL), AGX_EINVAL);
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &none), AGX_EINVAL);
    CHECK(dev.chans == NULL);
    agx_fwinit_free(&dev, &fw);
}

TEST(devctl_reset_fresh_boot_zeroes_write_and_read_and_cfi_follow) {
    struct agx_chan_ring *r0, *r1;

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    r0 = &chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    r1 = &chans.ring[AGX_CHAN_RING_DEVCTL(1)];
    r0->hdr->write = 7; r0->hdr->read = 3; r0->hdr->cfi = 5;
    r1->hdr->write = 9; r1->hdr->read = 1; r1->hdr->cfi = 2;
    agx_chan_devctl_reset(&chans, 1);
    CHECK_EQ(r0->hdr->write, 0);
    CHECK_EQ(r0->hdr->read, 0);
    CHECK_EQ(r0->hdr->cfi, 0);
    CHECK_EQ(r1->hdr->write, 0);
    CHECK_EQ(r1->hdr->read, 0);
    CHECK_EQ(r1->hdr->cfi, 0);
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(devctl_reset_recovery_keeps_write) {
    struct agx_chan_ring *r0, *r1;

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    r0 = &chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    r1 = &chans.ring[AGX_CHAN_RING_DEVCTL(1)];
    r0->hdr->write = 7; r0->hdr->read = 3; r0->hdr->cfi = 5;
    r1->hdr->write = 9; r1->hdr->read = 1; r1->hdr->cfi = 2;
    agx_chan_devctl_reset(&chans, 0);
    CHECK_EQ(r0->hdr->write, 7);
    CHECK_EQ(r0->hdr->read, 7);
    CHECK_EQ(r0->hdr->cfi, 7);
    CHECK_EQ(r1->hdr->write, 9);
    CHECK_EQ(r1->hdr->read, 9);
    CHECK_EQ(r1->hdr->cfi, 9);
    /* the DataMaster headers are not touched by this call */
    chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr->write = 4;
    agx_chan_devctl_reset(&chans, 1);
    CHECK_EQ(chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr->write, 4);
    agx_chan_devctl_reset(NULL, 1); /* no crash */
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(fini_frees_nothing_bound_to_the_tables) {
    unsigned before;

    setup_fw();
    before = f.live_allocs;
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    CHECK_EQ(f.live_allocs, before); /* binding allocates nothing */
    agx_chan_fini(&dev, &chans);
    CHECK_EQ(f.live_allocs, before); /* and fini frees nothing of the tables */
    CHECK(dev.chans == NULL);
    for (unsigned i = 0; i < AGX_CHAN_RINGS; i++) {
        CHECK(chans.ring[i].hdr == NULL);
        CHECK(chans.ring[i].entries == NULL);
    }
    CHECK(t2p(12) != NULL); /* the table memory is still valid: free of the tables is agx_fwinit_free */
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(f.live_allocs, 0);
}

TEST(fini_after_owned_init_still_frees_what_init_allocated) {
    setup();
    CHECK(chans.ring[0].owned);
    CHECK(f.live_allocs > 0);
    agx_chan_fini(&dev, &chans);
    CHECK_EQ(f.live_allocs, 0);
}

/* ---- Task AU1-1: the 12 DataMaster descriptors at state +0x20..+0x19f and the DataMaster read/cfi reset (VR 2 T-2 [PROVEN], U-12) ---- */

TEST(dm_desc_from_chans_uses_the_bound_headers_and_entries) {
    static const struct { unsigned i, t2, t1; } want[] = {
        { 0, 3, 12 },  /* i = 3k + j: TA k0 */
        { 1, 7, 16 },  /* 3D k0 */
        { 2, 11, 20 }, /* CL k0 */
        { 3, 2, 11 },  /* TA k1 */
        { 6, 1, 10 },  /* TA k2 */
        { 9, 0, 9 },   /* TA k3 */
        { 10, 4, 13 }, /* 3D k3 */
        { 11, 8, 17 }, /* CL k3 */
    };
    struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT];

    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, d), AGX_OK);
    for (size_t n = 0; n < sizeof want / sizeof want[0]; n++) {
        uint64_t hdr = fw.res[AGX_FWRES_T2].fwva + fw.t2_off[want[n].t2];

        CHECK_EQ(d[want[n].i].read_ptr, hdr + 0x00);
        CHECK_EQ(d[want[n].i].cfi_ptr, hdr + 0x10);
        CHECK_EQ(d[want[n].i].write_ptr, hdr + 0x20);
        CHECK_EQ(d[want[n].i].entries, fw.res[AGX_FWRES_T1].fwva + fw.t1_off[want[n].t1]);
    }
    /* all twelve are the bound rings' own headers, i = 3k + j <-> ring AGX_CHAN_RING_DM(j, k) */
    for (unsigned k = 0; k < AGX_CHAN_DM_RINGS_PER_TYPE; k++)
        for (unsigned j = 0; j < AGX_DM_TYPES; j++) {
            const struct agx_chan_ring *r = &chans.ring[AGX_CHAN_RING_DM(j, k)];
            const struct agx_chan_dm_desc *e = &d[3 * k + j];

            CHECK(r->hdr_gpu != 0);
            CHECK_EQ(e->read_ptr, r->hdr_gpu);
            CHECK_EQ(e->cfi_ptr, r->hdr_gpu + 0x10);
            CHECK_EQ(e->write_ptr, r->hdr_gpu + 0x20);
            CHECK_EQ(e->entries, r->entries_gpu);
        }
    CHECK_EQ(agx_chan_dm_desc_from_chans(NULL, d), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, NULL), AGX_EINVAL);
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(dm_desc_write_fills_only_0x20_to_0x19f) {
    uint64_t blk[AGX_CHAN_STATE_BLOCK_BYTES / 8];
    struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT];

    for (unsigned i = 0; i < AGX_CHAN_DM_DESC_COUNT; i++)
        d[i] = (struct agx_chan_dm_desc){ 0x1000 + 0x100 * i, 0x1010 + 0x100 * i, 0x1020 + 0x100 * i, 0x9000 + 0x100 * i };
    memset(blk, 0xa5, sizeof blk);
    CHECK_EQ(agx_chan_dm_desc_write(blk, d), AGX_OK);
    for (size_t o = 0; o < AGX_CHAN_STATE_BLOCK_BYTES; o++) {
        const uint8_t *p = (const uint8_t *)blk + o;

        if (o < AGX_CHAN_DM_DESC_BASE || o >= AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_COUNT * AGX_CHAN_DM_DESC_STRIDE)
            CHECK_EQ(*p, 0xa5);
    }
    CHECK_EQ(AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_COUNT * AGX_CHAN_DM_DESC_STRIDE, AGX_CHAN_RINGTAB_CONSUMER_PTR);
    for (unsigned i = 0; i < AGX_CHAN_DM_DESC_COUNT; i++) {
        size_t o = (AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_STRIDE * i) / 8;

        CHECK_EQ(blk[o + 0], d[i].read_ptr);  /* +0x00 read word */
        CHECK_EQ(blk[o + 1], d[i].cfi_ptr);   /* +0x08 cfi word */
        CHECK_EQ(blk[o + 2], d[i].write_ptr); /* +0x10 write word */
        CHECK_EQ(blk[o + 3], d[i].entries);   /* +0x18 records */
    }
    CHECK_EQ(agx_chan_dm_desc_write(NULL, d), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_desc_write(blk, NULL), AGX_EINVAL);
}

TEST(dm_desc_from_unbound_chans_is_einval) {
    struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT];
    struct agx_chans none;

    memset(&none, 0, sizeof none);
    memset(d, 0x5a, sizeof d);
    CHECK_EQ(agx_chan_dm_desc_from_chans(&none, d), AGX_EINVAL); /* nothing bound at all */
    setup(); /* agx_chan_init rings own coherent memory that is not GPU-mapped: hdr_gpu == 0 */
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, d), AGX_EINVAL);
    agx_chan_fini(&dev, &chans);
    /* one bound ring short of a header or of records is enough to refuse, and the output is not half-filled */
    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 2)].entries_gpu = 0;
    memset(d, 0x5a, sizeof d);
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, d), AGX_EINVAL);
    CHECK_EQ(((uint8_t *)d)[0], 0x5a);
    chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 2)].entries_gpu = 1;
    chans.ring[AGX_CHAN_RING_DM(AGX_DM_CL, 3)].hdr_gpu = 0;
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, d), AGX_EINVAL);
    agx_chan_fini(&dev, &chans);
    agx_fwinit_free(&dev, &fw);
}

TEST(dm_reset_sets_read_and_cfi_to_write_on_all_twelve) {
    setup_fw();
    CHECK_EQ(agx_chan_init_fw(&dev, &chans, &fw), AGX_OK);
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
        chans.ring[r].hdr->write = 3 + 4 * r; /* 3, 7, 11, ... */
        chans.ring[r].hdr->read = 0x11;
        chans.ring[r].hdr->cfi = 0x22;
    }
    for (unsigned role = 0; role < 2; role++) {
        struct agx_chan_ring *r = &chans.ring[AGX_CHAN_RING_DEVCTL(role)];

        r->hdr->write = 9; r->hdr->read = 1; r->hdr->cfi = 2;
    }
    agx_chan_dm_reset(&chans);
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
        CHECK_EQ(chans.ring[r].hdr->write, 3 + 4 * r); /* write is the reference and is not changed */
        CHECK_EQ(chans.ring[r].hdr->read, 3 + 4 * r);
        CHECK_EQ(chans.ring[r].hdr->cfi, 3 + 4 * r);
    }
    for (unsigned role = 0; role < 2; role++) { /* the devctl headers are agx_chan_devctl_reset's */
        struct agx_chan_ring *r = &chans.ring[AGX_CHAN_RING_DEVCTL(role)];

        CHECK_EQ(r->hdr->write, 9);
        CHECK_EQ(r->hdr->read, 1);
        CHECK_EQ(r->hdr->cfi, 2);
    }
    agx_chan_dm_reset(NULL); /* no crash */
    agx_chan_fini(&dev, &chans);
    agx_chan_dm_reset(&chans); /* closed rings (hdr NULL) are skipped, no crash */
    agx_fwinit_free(&dev, &fw);
}

/* AU1-2 (VR 2 T-3 [PROVEN]): state +0x1d0..+0x1f8 = FW VAs of table 2 entries 17, 21, 18, 23, 19, 24 */
TEST(auxtab_from_fw_is_t2_entries_17_21_18_23_19_24) {
    struct agx_chan_auxtab a;
    uint64_t t2;

    setup_fw();
    t2 = fw.res[AGX_FWRES_T2].fwva;
    CHECK_EQ(agx_chan_auxtab_from_fw(&fw, &a), AGX_OK);
    CHECK_EQ(a.log_hdr, t2 + fw.t2_off[17]);
    CHECK_EQ(a.log_rec, t2 + fw.t2_off[21]);
    CHECK_EQ(a.trace_hdr, t2 + fw.t2_off[18]);
    CHECK_EQ(a.trace_rec, t2 + fw.t2_off[23]);
    CHECK_EQ(a.stat_hdr, t2 + fw.t2_off[19]);
    CHECK_EQ(a.stat_rec, t2 + fw.t2_off[24]);
    CHECK(a.log_hdr != 0 && a.log_rec != 0 && a.trace_hdr != 0 && a.trace_rec != 0 && a.stat_hdr != 0 && a.stat_rec != 0);
    CHECK_EQ(agx_chan_auxtab_from_fw(NULL, &a), AGX_EINVAL);
    CHECK_EQ(agx_chan_auxtab_from_fw(&fw, NULL), AGX_EINVAL);
    agx_fwinit_free(&dev, &fw);
}

TEST(auxtab_write_fills_only_0x1d0_to_0x1ff) {
    uint64_t blk[AGX_CHAN_STATE_BLOCK_BYTES / 8];
    struct agx_chan_auxtab a = {0x1000, 0x2000, 0x3000, 0x4000, 0x5000, 0x6000};

    CHECK_EQ(AGX_CHAN_AUXTAB_BASE, AGX_CHAN_RINGTAB_EVENT_BASE + 8);
    memset(blk, 0xa5, sizeof blk);
    CHECK_EQ(agx_chan_auxtab_write(blk, &a), AGX_OK);
    for (size_t o = 0; o < AGX_CHAN_STATE_BLOCK_BYTES; o++) {
        const uint8_t *p = (const uint8_t *)blk + o;

        if (o < AGX_CHAN_AUXTAB_BASE || o >= AGX_CHAN_AUXTAB_BASE + 8 * AGX_CHAN_AUXTAB_QWORDS)
            CHECK_EQ(*p, 0xa5);
    }
    CHECK_EQ(blk[0x1d0 / 8], 0x1000);
    CHECK_EQ(blk[0x1d8 / 8], 0x2000);
    CHECK_EQ(blk[0x1e0 / 8], 0x3000);
    CHECK_EQ(blk[0x1e8 / 8], 0x4000);
    CHECK_EQ(blk[0x1f0 / 8], 0x5000);
    CHECK_EQ(blk[0x1f8 / 8], 0x6000);
    CHECK_EQ(agx_chan_auxtab_write(NULL, &a), AGX_EINVAL);
    CHECK_EQ(agx_chan_auxtab_write(blk, NULL), AGX_EINVAL);
}

TEST(auxtab_from_unallocated_fw_is_einval) {
    struct agx_fwinit none;
    struct agx_chan_auxtab a;

    memset(&none, 0, sizeof none);
    memset(&a, 0x5a, sizeof a);
    CHECK_EQ(agx_chan_auxtab_from_fw(&none, &a), AGX_EINVAL);
    CHECK_EQ(((uint8_t *)&a)[0], 0x5a);
    setup_fw();
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(agx_chan_auxtab_from_fw(&fw, &a), AGX_EINVAL);
}

TEST(dm_entry_check_requires_type_equal_to_the_sub_ring) {
    for (unsigned j = 0; j < 3; j++)
        for (unsigned t = 0; t < 4; t++) {
            agx_dm_entry e = { .channel = 0x1000, .type = t, .stamp = 1 };

            CHECK_EQ(agx_dm_entry_check(&e, j, 4), t == j ? AGX_OK : AGX_EINVAL);
        }
}

TEST(dm_entry_check_requires_stamp_below_n) {
    agx_dm_entry e = { .channel = 0x1000, .type = AGX_DM_3D, .stamp = 3 };

    CHECK_EQ(agx_dm_entry_check(&e, 1, 4), AGX_OK);
    e.stamp = 4;
    CHECK_EQ(agx_dm_entry_check(&e, 1, 4), AGX_EINVAL);
    e.stamp = 0;
    CHECK_EQ(agx_dm_entry_check(&e, 1, 0), AGX_EINVAL);
    e.stamp = 0xffff;
    CHECK_EQ(agx_dm_entry_check(&e, 1, 0x800), AGX_EINVAL);
}

TEST(dm_entry_check_rejects_a_null_channel_and_j_3) {
    agx_dm_entry e = { .channel = 0, .type = AGX_DM_CL, .stamp = 0 };

    CHECK_EQ(agx_dm_entry_check(&e, 2, 4), AGX_EINVAL);
    e.channel = 0x1000;
    CHECK_EQ(agx_dm_entry_check(&e, 2, 4), AGX_OK);
    e.type = 3;
    CHECK_EQ(agx_dm_entry_check(&e, 3, 4), AGX_EINVAL);
    CHECK_EQ(agx_dm_entry_check(NULL, 0, 4), AGX_EINVAL);
}

TEST(kick_dm_word_decodes_as_the_firmware_does) {
    for (unsigned slot = 0; slot < 8; slot++)
        for (unsigned type = 0; type < 3; type++) {
            uint64_t w = AGX_KICK_DM(slot, type);

            CHECK_EQ((w >> 48) & 0x3f, 3);
            CHECK_EQ(w & 3, type);
            CHECK_EQ((w >> 2) & 7, slot);
        }
}

/* ---- AU2-6: DataMaster channel state P (0x80) and header H as resetChannelState writes them (VR2 Q6 [PROVEN]) ---- */

static uint32_t rd32(const uint8_t *b, size_t off) { uint32_t v; memcpy(&v, b + off, 4); return v; }
static uint64_t rd64(const uint8_t *b, size_t off) { uint64_t v; memcpy(&v, b + off, 8); return v; }
static void wr32(uint8_t *b, size_t off, uint32_t v) { memcpy(b + off, &v, 4); }

TEST(dm_state_init_matches_reset_channel_state) {
    uint8_t p[AGX_CHAN_STATE_BYTES + 8], h[0x80];
    uint8_t expect_p[AGX_CHAN_STATE_BYTES] = { 0 };

    memset(p, 0xa5, sizeof(p));
    memset(h, 0xa5, sizeof(h));
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0xf80001000ULL, 0xf80002000ULL, 0x1122334455667788ULL, 0x8877665544332211ULL, 0x77, 8), AGX_OK);
    /* P: 0x80 bytes, all not listed are 0; the 8 bytes after it are not touched */
    for (size_t i = AGX_CHAN_STATE_BYTES; i < sizeof(p); i++)
        CHECK_EQ(p[i], 0xa5);
    memcpy(expect_p + 0x00, &(uint64_t){ 0xf80001000ULL }, 8);
    memcpy(expect_p + 0x08, &(uint64_t){ 0xf80002000ULL }, 8);
    memcpy(expect_p + 0x10, &(uint64_t){ 0x1122334455667788ULL }, 8);
    wr32(expect_p, 0x24, 0xffffffffu);
    wr32(expect_p, 0x28, 4);
    wr32(expect_p, 0x40, 0xffffffffu);
    wr32(expect_p, 0x44, 0x77);
    memcpy(expect_p + 0x70, &(uint64_t){ 0x8877665544332211ULL }, 8);
    CHECK(memcmp(p, expect_p, AGX_CHAN_STATE_BYTES) == 0);
    CHECK_EQ(rd32(p, 0x18), 0);
    CHECK_EQ(rd32(p, 0x1c), 0);
    CHECK_EQ(rd32(p, 0x20), 0);
    CHECK_EQ(rd32(p, 0x58), 0);
    /* H: the seven words resetChannelState writes; every other byte is not touched */
    uint8_t expect_h[0x80];
    memset(expect_h, 0xa5, sizeof(expect_h));
    wr32(expect_h, 0x00, 0);
    wr32(expect_h, 0x10, 0);
    wr32(expect_h, 0x20, 0);
    wr32(expect_h, 0x30, 0);
    wr32(expect_h, 0x40, 0);
    wr32(expect_h, 0x50, 0xffffffffu);
    wr32(expect_h, AGX_CHAN_HDR_N, 8);
    CHECK(memcmp(h, expect_h, sizeof(h)) == 0);
    CHECK_EQ(rd64(p, 0x00), 0xf80001000ULL);
    CHECK_EQ(AGX_CHAN_ELEM_BYTES_G17X, 0x2870);
}

TEST(dm_state_init_rejects_n_0_and_n_above_0x800_and_n_beyond_the_element) {
    uint8_t p[AGX_CHAN_STATE_BYTES], h[0x80];

    memset(p, 0xa5, sizeof(p));
    memset(h, 0xa5, sizeof(h));
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 0), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 0x801), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 0x800), AGX_EINVAL); /* 0x800 * 8 > 0x2870 */
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 0x50f), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(NULL, h, 0x1000, 0x2000, 1, 2, 3, 4), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(p, NULL, 0x1000, 0x2000, 1, 2, 3, 4), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0, 0x2000, 1, 2, 3, 4), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0, 1, 2, 3, 4), AGX_EINVAL);
    /* nothing written by any refusal */
    for (size_t i = 0; i < sizeof(p); i++)
        CHECK_EQ(p[i], 0xa5);
    for (size_t i = 0; i < sizeof(h); i++)
        CHECK_EQ(h[i], 0xa5);
    /* the largest N the element holds: 0x2870 / 8 = 0x50e */
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 0x50e), AGX_OK);
    CHECK_EQ(rd32(h, AGX_CHAN_HDR_N), 0x50e);
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 1, 2, 3, 1), AGX_OK);
}

static void push_snapshot(const void *h, const uint64_t *arr, size_t na, uint8_t *hs, uint64_t *as)
{
    memcpy(hs, h, 0x80);
    memcpy(as, arr, na * 8);
}

TEST(dm_push_wraps_modulo_n_and_reports_full) {
    uint8_t p[AGX_CHAN_STATE_BYTES], h[0x80], hs[0x80];
    uint64_t array[4], as[4];

    memset(array, 0, sizeof(array));
    CHECK_EQ(agx_chan_dm_state_init(p, h, 0x1000, 0x2000, 0, 0, 1, 4), AGX_OK);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa000), AGX_OK);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa001), AGX_OK);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa002), AGX_OK);
    CHECK_EQ(rd32(h, 0x40), 3);
    CHECK_EQ(array[0], 0xa000);
    CHECK_EQ(array[1], 0xa001);
    CHECK_EQ(array[2], 0xa002);
    /* (3 + 1) % 4 == head 0: full, nothing changes */
    push_snapshot(h, array, 4, hs, as);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa003), AGX_EAGAIN);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    CHECK_EQ(array[3], 0);
    /* the firmware consumed one: head 1 */
    wr32(h, 0x00, 1);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa003), AGX_OK);
    CHECK_EQ(array[3], 0xa003);
    CHECK_EQ(rd32(h, 0x40), 0);

    /* every refusal below leaves the header and the array untouched */
    wr32(h, 0x00, 1);
    wr32(h, 0x40, 0);
    wr32(h, AGX_CHAN_HDR_N, 4);
    /* rec_fwva == 0 alone, with an otherwise valid H (M-5) */
    push_snapshot(h, array, 4, hs, as);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0), AGX_EINVAL);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    CHECK_EQ(agx_chan_dm_push(NULL, array, 4, 0xa004), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_push(h, NULL, 4, 0xa004), AGX_EINVAL);
    /* host-private n: 0, and one beyond the element (M-2) */
    CHECK_EQ(agx_chan_dm_push(h, array, 0, 0xa004), AGX_EINVAL);
    CHECK_EQ(agx_chan_dm_push(h, array, 0x50f, 0xa004), AGX_EINVAL);
    /* H+0x60 disagrees with n */
    CHECK_EQ(agx_chan_dm_push(h, array, 3, 0xa004), AGX_EINVAL);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    /* a corrupt N in the shared header (0x800, 0x801, 0) is refused by a caller whose n is 4 */
    uint32_t bad_n[] = { 0x800, 0x801, 0 };
    for (unsigned i = 0; i < 3; i++) {
        wr32(h, AGX_CHAN_HDR_N, bad_n[i]);
        wr32(h, 0x40, 0x600);
        push_snapshot(h, array, 4, hs, as);
        CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa004), AGX_EINVAL);
        CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    }
    /* the same corrupt N, matched by a caller n of 0x800: refused by the element bound */
    wr32(h, AGX_CHAN_HDR_N, 0x800);
    push_snapshot(h, array, 4, hs, as);
    CHECK_EQ(agx_chan_dm_push(h, array, 0x800, 0xa004), AGX_EINVAL);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    /* producer index >= n */
    wr32(h, AGX_CHAN_HDR_N, 4);
    wr32(h, 0x40, 4);
    push_snapshot(h, array, 4, hs, as);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa004), AGX_EINVAL);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    /* head >= n: the full test would never fire */
    wr32(h, 0x40, 0);
    wr32(h, 0x00, 4);
    push_snapshot(h, array, 4, hs, as);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa004), AGX_EINVAL);
    CHECK(memcmp(h, hs, sizeof(hs)) == 0 && memcmp(array, as, sizeof(as)) == 0);
    wr32(h, 0x00, 0xffffffffu);
    CHECK_EQ(agx_chan_dm_push(h, array, 4, 0xa004), AGX_EINVAL);
    CHECK(memcmp(array, as, sizeof(as)) == 0);
}

TEST(dm_record_bytes_per_type) {
    /* FUN_12450 jump table 0xfffffc0000013810 [PROVEN]; 0 = fatal in the firmware */
    static const uint32_t want[0x14] = {
        0x9a0, 0x2240, 0x9e0, 0x1040, 0x48, 0x18, 0, 0x60, 0, 0x88,
        0, 0, 0x18, 0, 0x18, 0x88, 0x18, 0, 0x48, 0
    };
    for (uint32_t t = 0; t < 0x14; t++)
        CHECK_EQ(agx_chan_dm_record_bytes(t), want[t]);
    CHECK_EQ(agx_chan_dm_record_bytes(0xffffffffu), 0);
    CHECK_EQ(agx_chan_dm_record_bytes(0x13), 0);
}

/* ---- AU3-5: type-4 barrier record (VR3 Q5 [PROVEN]) ---- */

static const struct agx_chan_barrier_in bin = { .stamp_base_fwva = 0xffffff8000100000ULL, .ksm_ts = 0x1122334455667788ULL, .param = 0xa1b2c3d4e5f60718ULL,
                                                .queue_id = 0x21, .value = 0x77, .slot = 5, .x = 0x99 };

TEST(barrier_build_matches_setup_barrier_command) {
    uint8_t r[0x48];
    memset(r, 0xa5, sizeof r);
    CHECK_EQ(agx_chan_barrier_build(&bin, r), AGX_OK);
    CHECK_EQ(rd32(r, 0x00), 4u);
    CHECK_EQ(rd64(r, 0x04), 0xffffff8000100000ULL + 4 * 5);
    CHECK_EQ(rd64(r, 0x0c), 0x1122334455667788ULL);
    CHECK_EQ(rd32(r, 0x14), 0x21u);
    CHECK_EQ(rd32(r, 0x18), 0x77u);
    CHECK_EQ(rd32(r, 0x24), 5u);
    CHECK_EQ(rd32(r, 0x28), 0x99u);
    CHECK_EQ(rd64(r, 0x2c), 0xa1b2c3d4e5f60718ULL);
    CHECK_EQ(rd32(r, 0x34), 1u);
    CHECK_EQ(rd32(r, 0x3c), 0u);
    CHECK_EQ(rd32(r, 0x40), 0u);
    static const struct { size_t a, b; } z[] = { {0x1c, 0x24}, {0x38, 0x3c}, {0x44, 0x48} };
    for (unsigned k = 0; k < 3; k++)
        for (size_t i = z[k].a; i < z[k].b; i++)
            CHECK_EQ(r[i], 0);
    CHECK_EQ(AGX_CHAN_BARRIER_BYTES, 0x48u);
    CHECK_EQ(agx_chan_dm_record_bytes(AGX_CHAN_REC_BARRIER), AGX_CHAN_BARRIER_BYTES);
}

TEST(barrier_stamp_fwva_is_base_plus_4_slot) {
    uint8_t r[0x48];
    struct agx_chan_barrier_in in = bin;
    for (uint32_t s = 0; s < 4; s++) {
        in.slot = s;
        CHECK_EQ(agx_chan_barrier_build(&in, r), AGX_OK);
        CHECK_EQ(rd64(r, 0x04), in.stamp_base_fwva + 4ull * s);
    }
    in.slot = 0x1fffffffu;   /* largest slot whose 4 * slot fits a signed 32-bit int (kext <kext address>-0xb50bf8) */
    CHECK_EQ(agx_chan_barrier_build(&in, r), AGX_OK);
    CHECK_EQ(rd64(r, 0x04), in.stamp_base_fwva + 0x7ffffffcULL);
    static const uint32_t bad[] = { 0x20000000u, 0xffffffffu }; /* refused by policy, not a kext trap (negative int32) */
    for (unsigned k = 0; k < 2; k++) {
        memset(r, 0xa5, sizeof r);
        in.slot = bad[k];
        CHECK_EQ(agx_chan_barrier_build(&in, r), AGX_EINVAL);
        for (unsigned i = 0; i < sizeof r; i++)
            CHECK_EQ(r[i], 0xa5);
    }
}

TEST(barrier_build_rejects_null_and_zero_base) {
    uint8_t r[0x48];
    struct agx_chan_barrier_in in = bin;
    memset(r, 0xa5, sizeof r);
    CHECK_EQ(agx_chan_barrier_build(NULL, r), AGX_EINVAL);
    CHECK_EQ(agx_chan_barrier_build(&in, NULL), AGX_EINVAL);
    in.stamp_base_fwva = 0;
    CHECK_EQ(agx_chan_barrier_build(&in, r), AGX_EINVAL);
    for (unsigned i = 0; i < sizeof r; i++)
        CHECK_EQ(r[i], 0xa5);
}

static void mkrec(uint8_t *r, uint32_t value, uint32_t slot, uint64_t ts)
{
    struct agx_chan_barrier_in in = bin;
    in.value = value; in.slot = slot; in.ksm_ts = ts;
    CHECK_EQ(agx_chan_barrier_build(&in, r), AGX_OK);
}

TEST(fake_barrier_done_when_stamp_reached) {
    uint8_t r[0x48];
    int32_t c = 7; uint64_t dm = 0; int emitted = 0;
    mkrec(r, 10, 3, 1000);
    /* queue not reached (last < ts: bit 39 of last - ts set), no waiter */
    CHECK_EQ(fake_fw_barrier_eval(r, 10, 1, 500, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(fake_fw_barrier_eval(r, 11, 1, 500, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, 7);          /* done by stamp: C untouched */
    CHECK_EQ(emitted, 0);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 500, 0, &c, 0, 0, &dm, &emitted), 0);
}

TEST(fake_barrier_signed_wrap) {
    uint8_t r[0x48];
    int32_t c = 7; uint64_t dm = 0; int emitted = 0;
    mkrec(r, 1, 3, 1000);
    CHECK_EQ(fake_fw_barrier_eval(r, 0xffffffffu, 1, 500, 0, &c, 0, 0, &dm, &emitted), 0);   /* (int32)(1 - 0xffffffff) = 2 */
    CHECK_EQ(fake_fw_barrier_eval(r, 0, 1, 500, 0, &c, 0, 0, &dm, &emitted), 0);            /* 1 - 0 = 1, not < 1 */
}

TEST(fake_barrier_queue_reached_swaps_slot_and_emits_dm_word) {
    uint8_t r[0x48];
    int32_t c = 7; uint64_t dm = 0; int emitted = 0;
    mkrec(r, 10, 3, 1000);
    /* stamp not reached; q_state 1: last = q_last_key = 2000 >= ts */
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 2000, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, -2);
    CHECK_EQ(emitted, 1);
    CHECK_EQ(dm, 0x00000047000d0000ULL);
    /* second time: C already -2 -> done, no dm word */
    dm = 0; emitted = 99;
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 2000, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, -2);
    CHECK_EQ(emitted, 0);
    CHECK_EQ(dm, 0);
    /* q_state != 1: last = default_time + 0xffffffffff */
    c = 3;
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 0, 0, 1001, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, -2);
    CHECK_EQ(emitted, 1);
}

TEST(fake_barrier_bit39_and_constant) {
    uint8_t r[0x48];
    int32_t c = 7; uint64_t dm = 0; int emitted = 0;
    /* (a) last - ts = 2^39 (bit 39 set, sign clear): not reached, parked */
    mkrec(r, 10, 3, 0);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 1ULL << 39, 0, &c, 0, 0, &dm, &emitted), 0);
    CHECK_EQ(c, 7);
    CHECK_EQ(emitted, 0);
    /* (b) last - ts = 0xffffff0000000000 (bit 39 clear, sign set): reached */
    mkrec(r, 10, 3, 1ULL << 40);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 0, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, -2);
    CHECK_EQ(emitted, 1);
    /* (c) q_state 0: last = 0 + 0xffffffffff, difference 0x7fffffffff: reached only with the constant */
    c = 7; emitted = 0;
    mkrec(r, 10, 3, 1ULL << 39);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 0, 0, 0, &c, 0, 0, &dm, &emitted), 1);
    CHECK_EQ(c, -2);
}

TEST(fake_barrier_parks_without_waiter) {
    uint8_t r[0x48];
    int32_t c = 7; uint64_t dm = 0; int emitted = 0;
    mkrec(r, 10, 3, 1000);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 500, 0, &c, 0, 0, &dm, &emitted), 0);   /* no waiter -> 0 */
    CHECK_EQ(c, 7);
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 500, 0, &c, 1, 0, &dm, &emitted), 0);   /* waiter, +0x34 == 0 */
    CHECK_EQ(fake_fw_barrier_eval(r, 9, 1, 500, 0, &c, 1, 5, &dm, &emitted), 1);   /* waiter, +0x34 != 0 */
    CHECK_EQ(c, 7);
}

/* ---- AU4-5: SKSM kick-queue entry, doorbell words, records 0xf and 0xe (VR4 Q5 [PROVEN]) ---- */

static uint8_t ksm_slot[AGX_KSM_ENTRY_BYTES];

static struct agx_ksm_q ksm_q(uint32_t q, uint32_t x, uint32_t dm, uint64_t prod)
{
    struct agx_ksm_q k = { .q = q, .x = x, .dm = dm, .prod = prod, .inflight = 0, .k80 = 0xfffffc2000123460ULL, .k88 = 0xfffffc2000123000ULL };
    return k;
}

static struct agx_ksm_kick_in ksm_in(void)
{
    struct agx_ksm_kick_in in = { .rec_fwva = 0xfffffc2000456000ULL, .chan_p_fwva = 0xfffffc2000789080ULL };
    return in;
}

static void ksm_expect_zero(const uint8_t *s, size_t a, size_t b)
{
    for (size_t i = a; i < b; i++)
        CHECK_EQ(s[i], 0);
}

TEST(ksm_word0_fields) {
    struct agx_ksm_q k = ksm_q(5, 2, 1, 0x307);
    struct agx_ksm_kick_in in = ksm_in();
    in.sig_flag = true;
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    /* field by field: bit 1 sig, bits 2..41 prod, bits 42..48 q, bits 59..60 x; no mcache (bit 58 clear), flags 61/63 clear */
    CHECK_EQ(rd64(ksm_slot, 0), (0x307ULL << 2) | (5ULL << 42) | (2ULL << 59) | 2ULL);
    /* sig clear, flags 61 and 63 set, x = 3, q = 0x7f */
    k = ksm_q(0x7f, 3, 0, 0);
    in.sig_flag = false; in.flag61 = true; in.flag63 = true;
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(rd64(ksm_slot, 0), (0x7fULL << 42) | (3ULL << 59) | (1ULL << 61) | (1ULL << 63));
    /* the wrap counter (bits 8..39 of prod) lands in bits 10..41 */
    k = ksm_q(0, 0, 0, 0xffffffff00ULL | 0x2a);
    in = ksm_in();
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(rd64(ksm_slot, 0), 0xffffffff2aULL << 2);
}

TEST(ksm_word1_only_with_mcache) {
    struct agx_ksm_q k = ksm_q(1, 0, 0, 0);
    struct agx_ksm_kick_in in = ksm_in();
    in.m8 = 0xffffffc5u; in.m0 = 0x123456789abcdef0ULL;
    /* count 0: word 1 stays 0 whatever m0/m8 are, bit 58 clear */
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(rd64(ksm_slot, 8), 0);
    CHECK_EQ((rd64(ksm_slot, 0) >> 58) & 1, 0);
    /* count c != 0: bit 58 set; word 1 = (m8 & 0x3f) | ((m0 >> 5) & (2^38 - 1)) << 6 | ((c - 1) & 0x3f) << 54 */
    k = ksm_q(1, 0, 0, 0);
    in.mcache_count = 7;
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ((rd64(ksm_slot, 0) >> 58) & 1, 1);
    uint64_t w1 = (0xffffffc5u & 0x3fULL) | (((0x123456789abcdef0ULL >> 5) & ((1ULL << 38) - 1)) << 6) | (6ULL << 54);
    CHECK_EQ(rd64(ksm_slot, 8), w1);
    CHECK_EQ(w1 & (0xfULL << 60), 0);          /* bits 60..63 never set */
    CHECK_EQ((w1 >> 44) & 0x3ff, 0);           /* bits 44..53 stay 0 */
    /* the largest count (64) encodes as 63 in bits 54..59; 65 would alias 1 and is refused */
    k = ksm_q(1, 0, 0, 0);
    in.mcache_count = 64;
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ((rd64(ksm_slot, 8) >> 54) & 0x3f, 63);
    k = ksm_q(1, 0, 0, 0);
    in.mcache_count = 65;
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    CHECK_EQ(ksm_slot[0], 0xa5);
    CHECK_EQ(k.prod, 0);
    CHECK_EQ(k.inflight, 0);
    in.mcache_count = 1;                       /* count 1: bits 54..59 = 0 */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ((rd64(ksm_slot, 8) >> 54) & 0x3f, 0);
}

TEST(ksm_words_2_3_record_and_p) {
    struct agx_ksm_q k = ksm_q(9, 1, 0, 0x12);
    struct agx_ksm_kick_in in = ksm_in();
    in.mcache_count = 3; in.m0 = 0x4000; in.m8 = 5; in.sig_flag = true;
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(rd64(ksm_slot, 0x10), 0xfffffc2000456000ULL);
    CHECK_EQ(rd64(ksm_slot, 0x18), 0xfffffc2000789080ULL);
    /* the whole 0x200-byte slot is written: everything else is 0 (dependency part out of scope) */
    ksm_expect_zero(ksm_slot, 0x20, AGX_KSM_ENTRY_BYTES);
    /* P may be 0: the plan refuses only a zero record VA */
    k = ksm_q(9, 1, 0, 0);
    in.chan_p_fwva = 0;
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(rd64(ksm_slot, 0x18), 0);
    CHECK_EQ(AGX_KSM_ENTRY_BYTES, 0x200u);
}

TEST(ksm_advance_wraps_at_256_and_bumps_counter) {
    struct agx_ksm_kick_in in = ksm_in();
    struct agx_ksm_q k = ksm_q(2, 0, 0, 0);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(k.prod, 1);
    CHECK_EQ(k.inflight, 1);
    k = ksm_q(2, 0, 0, 0xfe);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(k.prod, 0xff);
    /* the entry carries the producer value before the advance */
    CHECK_EQ((rd64(ksm_slot, 0) >> 2) & ((1ULL << 40) - 1), 0xfe);
    k = ksm_q(2, 0, 0, 0xff);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(k.prod, 0x100);                   /* idx 0xff + 1 == N: idx 0, counter += 0x100 */
    CHECK_EQ(k.inflight, 1);
    k = ksm_q(2, 0, 0, 0x1ff);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(k.prod, 0x200);
    /* counter at its top (bits 8..39 all set): the carry into bit 40 is refused, nothing written */
    k = ksm_q(2, 0, 0, 0xffffffffffULL);
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    CHECK_EQ(k.prod, 0xffffffffffULL);
    CHECK_EQ(k.inflight, 0);
    CHECK_EQ(ksm_slot[0], 0xa5);
    CHECK_EQ(AGX_KSM_N, 0x100u);
}

TEST(ksm_full_is_eagain_nothing_written) {
    struct agx_ksm_kick_in in = ksm_in();
    struct agx_ksm_q k = ksm_q(2, 1, 0, 0x105);
    k.inflight = AGX_KSM_N - 1;                /* one free slot: still accepted */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    CHECK_EQ(k.inflight, AGX_KSM_N);
    CHECK_EQ(k.prod, 0x106);
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EAGAIN);   /* inflight == N: the kext panics, the driver refuses */
    CHECK_EQ(k.inflight, AGX_KSM_N);
    CHECK_EQ(k.prod, 0x106);
    for (unsigned i = 0; i < sizeof ksm_slot; i++)
        CHECK_EQ(ksm_slot[i], 0xa5);
    k.inflight = AGX_KSM_N + 1;                /* impossible state: fail closed, EINVAL */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    CHECK_EQ(ksm_slot[0], 0xa5);
}

TEST(ksm_rejects_bad_q_x_prod_rec) {
    struct agx_ksm_kick_in in = ksm_in();
    struct agx_ksm_q k = ksm_q(2, 1, 0, 0);
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    CHECK_EQ(agx_ksm_kick_encode(NULL, &in, ksm_slot), AGX_EINVAL);
    CHECK_EQ(agx_ksm_kick_encode(&k, NULL, ksm_slot), AGX_EINVAL);
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, NULL), AGX_EINVAL);
    k = ksm_q(128, 1, 0, 0);                   /* q > 127 */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    k = ksm_q(127, 1, 0, 0);                   /* q == 127 is the last queue */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_OK);
    memset(ksm_slot, 0xa5, sizeof ksm_slot);
    k = ksm_q(2, 4, 0, 0);                     /* x > 3 */
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    for (unsigned b = 40; b < 64; b++) {       /* every prod bit 40..63 */
        k = ksm_q(2, 1, 0, 1ULL << b);
        CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
        CHECK_EQ(k.prod, 1ULL << b);
    }
    k = ksm_q(2, 1, 0, 0);
    in.rec_fwva = 0;
    CHECK_EQ(agx_ksm_kick_encode(&k, &in, ksm_slot), AGX_EINVAL);
    CHECK_EQ(k.prod, 0);
    CHECK_EQ(k.inflight, 0);
    for (unsigned i = 0; i < sizeof ksm_slot; i++)
        CHECK_EQ(ksm_slot[i], 0xa5);
}

TEST(ksm_doorbell_words) {
    uint64_t a = 0, b = 0;
    struct agx_ksm_q k = ksm_q(3, 0, 1, 0);
    k.k80 = 0xfffffc2000123460ULL;
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_OK);
    CHECK_EQ(a, 0x0020380000021008ULL);        /* 3 << 44 | 0x20080000021008 (corrected vector, plan "Corrections to the round-4 task text") */
    CHECK_EQ(b, 0x2280042000123460ULL);        /* 2 << 60 | (k80 & 0x7ffffffffe0) | 10 << 54 */
    /* x = 0..3 gives 10, 7, 4, 1 at bits 54..57 (bits 58..59 are 0; 60..61 are dm + 1); the other word B fields do not move */
    static const unsigned want[4] = { 10, 7, 4, 1 };
    for (uint32_t x = 0; x < 4; x++) {
        k = ksm_q(3, x, 1, 0);
        CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_OK);
        CHECK_EQ((b >> 54) & 0xf, want[x]);
        CHECK_EQ(b & ~(0xfULL << 54), 0x2000042000123460ULL);
        CHECK_EQ(a, 0x0020380000021008ULL);
    }
    /* dm 0..2 -> (dm + 1) << 60; q moves word A only; k80 low 5 bits and bits above 42 are masked */
    for (uint32_t dm = 0; dm < 3; dm++) {
        k = ksm_q(70, 1, dm, 0);
        k.k80 = 0xffffffffffffffffULL;
        CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_OK);
        CHECK_EQ(a, (70ULL << 44) | 0x20080000021008ULL);
        CHECK_EQ(b, ((uint64_t)(dm + 1) << 60) | 0x7ffffffffe0ULL | (7ULL << 54));
    }
    /* offsets and the kick-vector registers (constants only; no MMIO is issued here) */
    CHECK_EQ(AGX_KSM_DOORBELL_A_OFF, 0x4000u + 9 * 0x10u);
    CHECK_EQ(AGX_KSM_DOORBELL_B_OFF, 0x4008u + 9 * 0x10u);
    CHECK_EQ(AGX_KSM_PIO_KICK_SET, 0x21068u);
    CHECK_EQ(AGX_KSM_PIO_KICK_CLEAR, 0x21078u);
    /* refusals leave the outputs alone */
    a = 0x11; b = 0x22;
    k = ksm_q(128, 0, 0, 0);
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    k = ksm_q(3, 4, 0, 0);
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    k = ksm_q(3, 0, 0, 0);
    k.k80 = 0;
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    /* AU4-5 review L-2: a k80 whose doorbell field masks to 0 would name queue address 0 */
    k.k80 = 0xfffff80000000000ULL;
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    k.k80 = 0x1f;
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    k = ksm_q(3, 0, 0, 0);
    CHECK_EQ(agx_ksm_doorbell_words(NULL, &a, &b), AGX_EINVAL);
    CHECK_EQ(agx_ksm_doorbell_words(&k, NULL, &b), AGX_EINVAL);
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, NULL), AGX_EINVAL);
    CHECK_EQ(a, 0x11);
    CHECK_EQ(b, 0x22);
}

TEST(ksm_doorbell_refuses_dm_above_2) {
    uint64_t a = 0x11, b = 0x22;
    for (uint32_t dm = 3; dm < 8; dm++) {      /* the kext panics "Invalid DataMaster %u" */
        struct agx_ksm_q k = ksm_q(3, 1, dm, 0);
        CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    }
    struct agx_ksm_q k = ksm_q(3, 1, 0xffffffffu, 0);
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_EINVAL);
    CHECK_EQ(a, 0x11);
    CHECK_EQ(b, 0x22);
    k = ksm_q(3, 1, 2, 0);                     /* dm 2 is the last valid value */
    CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_OK);
    CHECK_EQ(b >> 60, 3);
}

TEST(ksm_cfg_record_every_byte) {
    uint8_t r[0x88];
    struct agx_ksm_q k = ksm_q(0x2b, 2, 1, 0);
    k.k80 = 0x1122334455667788ULL; k.k88 = 0x99aabbccddeeff00ULL;
    memset(r, 0xa5, sizeof r);
    /* in_191 / in_190 are masked to bit 0 */
    CHECK_EQ(agx_ksm_cfg_record(&k, 0xffffffffu, 0xa1a2a3a4u, 0xb1b2b3b4u, 0xc2u, 0xd1d2d3d4u, r), AGX_OK);
    uint8_t want[0x88];
    memset(want, 0, sizeof want);
#define W16(o, v) do { for (unsigned i_ = 0; i_ < 2; i_++) want[(o) + i_] = (uint8_t)((uint64_t)(v) >> (8 * i_)); } while (0)
#define W32(o, v) do { for (unsigned i_ = 0; i_ < 4; i_++) want[(o) + i_] = (uint8_t)((uint64_t)(v) >> (8 * i_)); } while (0)
#define W64(o, v) do { for (unsigned i_ = 0; i_ < 8; i_++) want[(o) + i_] = (uint8_t)((uint64_t)(v) >> (8 * i_)); } while (0)
    W64(0x00, 0xfULL);                          /* kext __TEXT file 0x4770 = 0f00000000000000 */
    W64(0x08, 0x1122334455667788ULL);
    W64(0x10, 0x99aabbccddeeff00ULL);
    W16(0x18, 0x2b);
    W32(0x1a, 1);
    W32(0x1e, 2);
    W32(0x22, 0xa1a2a3a4u);
    W32(0x26, 0);
    W64(0x2a, 0);
    W32(0x32, 0xb1b2b3b4u);
    W64(0x36, 0);
    W64(0x3e, ~0ULL);
    W32(0x46, 0xffffffffu);
    W64(0x4a, 0); W64(0x52, 0); W64(0x5a, 0);
    W32(0x62, 0);                               /* in_190 = 0xc2 is even */
    W32(0x66, 0xd1d2d3d4u);
    W32(0x6a, 0);
    W64(0x6e, 0);
    W64(0x76, ~0ULL);
    W64(0x7e, ~0ULL);
    /* +0x86..+0x87: not written by the kext, 0 by driver policy */
#undef W16
#undef W32
#undef W64
    CHECK_MEM(r, want, sizeof r);
    CHECK_EQ(sizeof r, agx_chan_dm_record_bytes(AGX_KSM_REC_CFG));
    /* opposite parities: in_191 even / in_190 odd must give +0x1a = 0, +0x62 = 1 (catches swapped sources) */
    CHECK_EQ(agx_ksm_cfg_record(&k, 0xfffffffeu, 0xa1a2a3a4u, 0xb1b2b3b4u, 0xc3u, 0xd1d2d3d4u, r), AGX_OK);
    want[0x1a] = 0; want[0x1b] = want[0x1c] = want[0x1d] = 0;
    want[0x62] = 1; want[0x63] = want[0x64] = want[0x65] = 0;
    CHECK_MEM(r, want, sizeof r);
    /* in_191 = 2 and in_190 = 2 are even: bit 0 clear */
    CHECK_EQ(agx_ksm_cfg_record(&k, 2, 0, 0, 2, 0, r), AGX_OK);
    CHECK_EQ(rd32(r, 0x1a), 0);
    CHECK_EQ(rd32(r, 0x62), 0);
    /* refusals write nothing */
    memset(r, 0xa5, sizeof r);
    struct agx_ksm_q bad = ksm_q(128, 2, 1, 0);
    CHECK_EQ(agx_ksm_cfg_record(&bad, 0, 0, 0, 0, 0, r), AGX_EINVAL);
    bad = ksm_q(1, 4, 1, 0);
    CHECK_EQ(agx_ksm_cfg_record(&bad, 0, 0, 0, 0, 0, r), AGX_EINVAL);
    bad = ksm_q(1, 1, 1, 0); bad.k80 = 0;
    CHECK_EQ(agx_ksm_cfg_record(&bad, 0, 0, 0, 0, 0, r), AGX_EINVAL);
    bad = ksm_q(1, 1, 1, 0); bad.k88 = 0;
    CHECK_EQ(agx_ksm_cfg_record(&bad, 0, 0, 0, 0, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_cfg_record(NULL, 0, 0, 0, 0, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_cfg_record(&k, 0, 0, 0, 0, 0, NULL), AGX_EINVAL);
    for (unsigned i = 0; i < sizeof r; i++)
        CHECK_EQ(r[i], 0xa5);
}

TEST(ksm_count_record_every_byte) {
    uint8_t r[0x18];
    memset(r, 0xa5, sizeof r);
    CHECK_EQ(agx_ksm_count_record(0x2b, 0x1234, 3, 0x1122334455667788ULL, 0xa1a2a3a4u, r), AGX_OK);
    uint8_t want[0x18] = {
        0x0e, 0, 0, 0,                          /* +0x00 u32 0xe */
        0x2b, 0x00,                             /* +0x04 u16 q */
        0x34, 0x12,                             /* +0x06 u16 count */
        0x03,                                   /* +0x08 u8 x */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,   /* +0x09 u64 value */
        0xa4, 0xa3, 0xa2, 0xa1,                 /* +0x11 u32 v190 */
        0, 0, 0,                                /* +0x15..+0x17: 0 by policy */
    };
    CHECK_MEM(r, want, sizeof r);
    CHECK_EQ(sizeof r, agx_chan_dm_record_bytes(AGX_KSM_REC_COUNT));
    memset(r, 0xa5, sizeof r);
    CHECK_EQ(agx_ksm_count_record(128, 1, 0, 0, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_count_record(1, 1, 4, 0, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_count_record(1, 1, 0, 0, 0, NULL), AGX_EINVAL);
    for (unsigned i = 0; i < sizeof r; i++)
        CHECK_EQ(r[i], 0xa5);
    CHECK_EQ(agx_ksm_count_record(127, 0xffff, 0, ~0ULL, ~0u, r), AGX_OK);   /* q 127 and count 0xffff are accepted */
    CHECK_EQ(rd32(r, 0x11), 0xffffffffu);
}

TEST(ksm_cfg_record_fw_view) {
    /* decode as vendor function case 0xf does (:194-233): queue u16 +0x18, B94C0[q] = u64 +0x10, B94C8[q] = u64 +0x08,
     * B94D4 = (4 - u32 +0x1e) * 3 - 2 */
    static const unsigned want[4] = { 10, 7, 4, 1 };
    for (uint32_t x = 0; x < 4; x++) {
        uint8_t r[0x88];
        struct agx_ksm_q k = ksm_q(0x55, x, 2, 0);
        k.k80 = 0xfffffc2000aa5560ULL; k.k88 = 0xfffffc2000aa5000ULL;
        CHECK_EQ(agx_ksm_cfg_record(&k, 1, 0, 0, 0, 0, r), AGX_OK);
        uint32_t fx = rd32(r, 0x1e);
        CHECK_EQ(r[0x18] | ((unsigned)r[0x19] << 8), 0x55);
        CHECK_EQ(rd64(r, 0x10), 0xfffffc2000aa5000ULL);
        CHECK_EQ(rd64(r, 0x08), 0xfffffc2000aa5560ULL);
        CHECK_EQ((4 - fx) * 3 - 2, want[x]);
        /* the same value as the doorbell word B field minus the 0x3fe bias: (4-x)*3 - 2 = ((4-x)*3 + 0x3fe) - 0x400 */
        uint64_t a, b;
        CHECK_EQ(agx_ksm_doorbell_words(&k, &a, &b), AGX_OK);
        CHECK_EQ((b >> 54) & 0xf, (uint64_t)((4 - fx) * 3 - 2));
    }
}

/* ---- FR3-LOWS L-5 (final-review L-5, T18 I-4): the poll-mode DPC logged "irq sources" on every run, up to 1 kHz ---- */

TEST(irq_log_memo_logs_the_first_call_and_every_change_and_counts_the_repeats) {
    struct agx_irq_logmemo m;
    uint32_t rep = 99;

    memset(&m, 0, sizeof m);
    CHECK(agx_irq_log_changed(&m, 0x100, 0, &rep)); /* first call always logs, nothing suppressed before it */
    CHECK_EQ(rep, 0);
    for (unsigned i = 0; i < 1000; i++) {
        rep = 99;
        CHECK(!agx_irq_log_changed(&m, 0x100, 0, &rep)); /* 1 kHz of the same outbox pull: silent */
    }
    CHECK(agx_irq_log_changed(&m, 0x110, 0, &rep)); /* a new source bit */
    CHECK_EQ(rep, 1000);                            /* the line says how many identical runs it stands for */
    CHECK(!agx_irq_log_changed(&m, 0x110, 0, &rep));
    CHECK(agx_irq_log_changed(&m, 0x110, 1, &rep)); /* an overflow counted: a change even with the same sources */
    CHECK_EQ(rep, 1);
    CHECK(agx_irq_log_changed(&m, 0x100, 1, &rep)); /* back to an earlier source set is still a change from the last logged */
    CHECK_EQ(rep, 0);
    CHECK(agx_irq_log_changed(&m, 0, 1, &rep));     /* pending 0 is a value like any other */
    CHECK(!agx_irq_log_changed(&m, 0, 1, &rep));
}

/* 154b: a DPC that flips between two source sets changed the pair on every run (2542 lines in 6 minutes) */
TEST(irq_log_memo_caps_the_lines_of_an_alternating_source_set_but_not_an_overflow_change) {
    struct agx_irq_logmemo m;
    uint32_t rep = 0, lines = 0;

    memset(&m, 0, sizeof m);
    for (unsigned i = 0; i < 10000; i++)
        lines += agx_irq_log_changed(&m, (i & 1) ? 0x110 : 0x0, 0, &rep);
    CHECK(lines >= AGX_IRQ_LOG_LINES);
    CHECK(lines <= AGX_IRQ_LOG_LINES + 10000 / AGX_IRQ_LOG_EVERY + 1); /* the cap, plus a line every AGX_IRQ_LOG_EVERY runs */
    CHECK(agx_irq_log_changed(&m, 0x110, 5, &rep)); /* an overflow count is always a line */
    CHECK(rep > 0);                                 /* and says how many runs it stands for */
}

TEST(irq_log_memo_zeroed_struct_is_fresh_and_a_null_argument_is_not_a_change) {
    struct agx_irq_logmemo m;
    uint32_t rep = 7;

    memset(&m, 0, sizeof m);
    CHECK(agx_irq_log_changed(&m, 0, 0, &rep)); /* the all-zero first call still logs: the memo starts empty, not at (0, 0) */
    CHECK(!agx_irq_log_changed(&m, 0, 0, &rep));
    CHECK(agx_irq_log_changed(&m, 1, 0, NULL)); /* repeats out-pointer is optional */
    CHECK(!agx_irq_log_changed(NULL, 1, 0, &rep)); /* a NULL memo logs nothing (a log helper must not fault) */
}

/* ---- G17X minimal job path (WORK-SUBMISSION-RE.md 2026-11-17, sections 1, 2, 6) ---- */

TEST(ksm_nop_record_is_the_0x28_byte_type_0x11_layout) {
    uint8_t r[AGX_KSM_NOP_BYTES + 8];

    memset(r, 0xa5, sizeof r);
    CHECK_EQ(agx_ksm_nop_record(0xfffffc20c4004008ULL, 0xfffffc20c4006008ULL, 0x5a5a0001u, 2, 0x77, r), AGX_OK);
    CHECK_EQ(rd32(r, 0x00), 0x11u);
    CHECK_EQ(rd64(r, 0x04), 0xfffffc20c4004008ULL);
    CHECK_EQ(rd64(r, 0x0c), 0xfffffc20c4006008ULL);
    CHECK_EQ(rd32(r, 0x14), 0x5a5a0001u);
    CHECK_EQ(rd32(r, 0x18), 2u);
    CHECK_EQ(rd32(r, 0x1c), 0x77u);
    CHECK_EQ(rd32(r, 0x20), 1u);
    CHECK_EQ(rd32(r, 0x24), 0u);                 /* not written by the kext: 0 */
    CHECK_EQ(r[AGX_KSM_NOP_BYTES], 0xa5);        /* nothing past 0x28 */
    CHECK_EQ(agx_ksm_nop_record(0, 1, 1, 0, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_record(1, 1, 1, 128, 0, r), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_record(1, 1, 1, 0, 0, NULL), AGX_EINVAL);
    CHECK_EQ(rd32(r, 0x18), 2u);                 /* refusals wrote nothing */
}

TEST(ksm_nop_kick_entry_words_and_zero_rest) {
    static uint8_t s[AGX_KSM_ENTRY_BYTES];

    memset(s, 0xa5, sizeof s);
    CHECK_EQ(agx_ksm_nop_kick(1, 0, 5, 2, 0xfffffc20c4008300ULL, 0xfffffc20c4008000ULL, s), AGX_OK);
    CHECK_EQ(rd64(s, 0x000), 2ULL | 1ULL << 2 | 5ULL << 42 | 2ULL << 59);
    CHECK_EQ(rd64(s, 0x000), 0x1000140000000006ULL);
    CHECK_EQ(rd64(s, 0x010), 0xfffffc20c4008300ULL);
    CHECK_EQ(rd64(s, 0x018), 0xfffffc20c4008000ULL);
    CHECK_EQ(rd64(s, 0x020), 1u);
    CHECK_EQ(rd64(s, 0x028), 0x50000000000ULL);  /* prevTS 0 | q << 40 */
    CHECK_EQ(rd64(s, 0x180), 1u);
    for (unsigned o = 0; o < AGX_KSM_ENTRY_BYTES; o++) {
        if (o < 0x08 || (o >= 0x10 && o < 0x30) || (o >= 0x180 && o < 0x188))
            continue;
        if (s[o] != 0) {
            CHECK_EQ(o, 0xffffffffu);
            break;
        }
    }
    /* the TS and prevTS fields move; q 0 x 0 TS 0x101 prev 0x100 */
    CHECK_EQ(agx_ksm_nop_kick(0x101, 0x100, 0, 0, 8, 0, s), AGX_OK);
    CHECK_EQ(rd64(s, 0x000), 2ULL | 0x101ULL << 2);
    CHECK_EQ(rd64(s, 0x028), 0x100u);
    CHECK_EQ(agx_ksm_nop_kick(1, 0, 128, 0, 8, 0, s), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_kick(1, 0, 0, 4, 8, 0, s), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_kick(1, 0, 0, 0, 0, 0, s), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_kick(1ULL << 40, 0, 0, 0, 8, 0, s), AGX_EINVAL);
    CHECK_EQ(agx_ksm_nop_kick(1, 1ULL << 40, 0, 0, 8, 0, s), AGX_EINVAL);
    CHECK_EQ(rd64(s, 0x028), 0x100u);
}

TEST(ksm_addkicks_pair_and_wake_kick) {
    uint64_t a = 0;
    uint32_t b = 0;

    CHECK_EQ(agx_ksm_addkicks_words(0, 1, &a, &b), AGX_OK);
    CHECK_EQ(a, 0x20080000021018ULL);
    CHECK_EQ(b, 1u);
    CHECK_EQ(agx_ksm_addkicks_words(3, 2, &a, &b), AGX_OK);
    CHECK_EQ(a, 0x0020380000021018ULL);          /* 3 << 44 | 0x20080000021018 */
    CHECK_EQ(b, 2u);
    CHECK_EQ(agx_ksm_addkicks_words(128, 1, &a, &b), AGX_EINVAL);
    CHECK_EQ(agx_ksm_addkicks_words(0, 0, &a, &b), AGX_EINVAL);
    CHECK_EQ(a, 0x0020380000021018ULL);
    CHECK_EQ(AGX_KICK_KSM_WAKE, 0x0083000000000010ULL);
    CHECK_EQ(AGX_KICK_DM(0, AGX_DM_CL), 0x0083000000000002ULL); /* Stage A kick, k = 0 */
}

static uint64_t ksm_shl2[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000)));

TEST(ksm_alloc_maps_every_buffer_with_a_fw_va_and_the_queues_with_a_gpu_va) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k;
    agx_fwinit_ksm_in in;
    uint64_t pa;
    const uint8_t *p;

    fake_os_init(&f);
    f.low_pa = 2;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    u.gptbat[0] = agx_uat_ttb(&u, 0);
    u.gptbat[1] = agx_uat_ttb1(&u, 0);
    memset(ksm_shl2, 0, sizeof ksm_shl2);
    u.shl2 = ksm_shl2;
    u.shl2_pa = 0x10bfff24000ULL;
    CHECK_EQ(agx_mm_init(&mm, &f.os, &u), AGX_OK);
    CHECK_EQ(agx_ksm_alloc(&dev, NULL, &k), AGX_EINVAL);
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    for (unsigned i = 0; i < AGX_KSM_B_CTX; i++) {
        CHECK(k.b[i].va != NULL);
        CHECK(k.b[i].fwva >= AGX_MM_FW9_MAP_BASE && k.b[i].fwva < AGX_MM_FW9_RTKIT_BASE);
        CHECK(fake_uat_walk(&u, 0, k.b[i].fwva, &pa, NULL));
        CHECK_EQ(pa, k.b[i].pa);
        CHECK_EQ(k.b[i].bytes, i < AGX_KSM_B_QUEUE ? 0x20000u : i == AGX_KSM_B_QUEUE ? 0x20000u : 0x4000u);
        if (i <= AGX_KSM_B_QUEUE) {
            CHECK(k.b[i].gpu >= AGX_MM_SEGMENT_BASE && k.b[i].gpu < AGX_MM_SEGMENT_BASE + AGX_MM_SEGMENT_SIZE);
            CHECK(fake_uat_walk(&u, 0, k.b[i].gpu + 0x1c000, &pa, NULL));
            CHECK_EQ(pa, k.b[i].pa + 0x1c000);
        } else {
            CHECK_EQ(k.b[i].gpu, 0u);
        }
    }
    /* P and H as resetChannelState leaves them, N = 16, priority 0 */
    p = k.b[AGX_KSM_B_REC].va;
    CHECK_EQ(rd64(p, 0x00), k.b[AGX_KSM_B_REC].fwva + AGX_KSM_PG_H);
    CHECK_EQ(rd64(p, 0x08), k.b[AGX_KSM_B_REC].fwva + AGX_KSM_PG_ARRAY);
    CHECK_EQ(rd32(p, 0x28), 0u);
    CHECK_EQ(rd32(p, 0x24), 0xffffffffu);
    CHECK_EQ(rd32(p, AGX_KSM_PG_H + 0x60), AGX_KSM_CHAN_N);
    CHECK_EQ(rd32(p, AGX_KSM_PG_H + 0x50), 0xffffffffu);
    agx_ksm_fwinit_in(&k, &in);
    CHECK(in.present);
    for (unsigned i = 0; i < AGX_FWINIT_KSM_CQS; i++) {
        CHECK_EQ(in.cq_gpu[i], k.b[i].gpu);
        CHECK_EQ(in.cq_fwva[i], k.b[i].fwva);
    }
    CHECK_EQ(in.shared_fwva, k.b[AGX_KSM_B_SHARED].fwva);
    /* before live everything goes back; live keeps everything (Ruling D-11) */
    u.fw_live = 1;
    agx_ksm_free(&dev, &mm, &k);
    CHECK(k.b[0].va != NULL);
    u.fw_live = 0;
    agx_ksm_free(&dev, &mm, &k);
    CHECK_EQ(mm.n, 0u);
    CHECK(k.b[0].va == NULL);
    CHECK(!fake_uat_walk(&u, 0, in.cq_fwva[0], NULL, NULL));
}

/* G1: the role-1 state block's ring slots, kext 363.3.1 kext (fw+0xbf0 ring, fw+0xc10 records, GPU-out slots
 * 0xc58..0xc90 = table 2 entries 26, 30, 27, 31, 28, 33, 29, 34) */
TEST(role1_ring_and_aux_slots_come_from_the_role1_entries) {
    struct agx_chan_ringtab t;
    struct agx_chan_auxtab a;
    uint64_t t1, t2;

    setup_fw();
    t1 = fw.res[AGX_FWRES_T1].fwva;
    t2 = fw.res[AGX_FWRES_T2].fwva;
    CHECK_EQ(agx_chan_ringtab_from_fw1(&fw, &t), AGX_OK);
    CHECK_EQ(t.consumer_ptr, t2 + fw.t2_off[35]);
    CHECK_EQ(t.cfi_ptr, t2 + fw.t2_off[35] + 0x10);
    CHECK_EQ(t.tail_ptr, t2 + fw.t2_off[35] + 0x20);
    CHECK_EQ(t.cmd_base, t1 + fw.t1_off[24]);
    CHECK_EQ(t.event_hdr, t2 + fw.t2_off[26]);
    CHECK_EQ(t.event_base, t2 + fw.t2_off[30]);
    CHECK_EQ(agx_chan_auxtab_from_fw1(&fw, &a), AGX_OK);
    CHECK_EQ(a.log_hdr, t2 + fw.t2_off[27]);
    CHECK_EQ(a.log_rec, t2 + fw.t2_off[31]);
    CHECK_EQ(a.trace_hdr, t2 + fw.t2_off[28]);
    CHECK_EQ(a.trace_rec, t2 + fw.t2_off[33]);
    CHECK_EQ(a.stat_hdr, t2 + fw.t2_off[29]);
    CHECK_EQ(a.stat_rec, t2 + fw.t2_off[34]);
    CHECK_EQ(agx_fwinit_t2_bytes(26, 1), 0x30); /* the same header / record sizes as role 0's 16 / 20 */
    CHECK_EQ(agx_fwinit_t2_bytes(30, 1), agx_fwinit_t2_bytes(20, 1));
    CHECK_EQ(agx_chan_ringtab_from_fw1(NULL, &t), AGX_EINVAL);
    CHECK_EQ(agx_chan_auxtab_from_fw1(&fw, NULL), AGX_EINVAL);
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(agx_chan_ringtab_from_fw1(&fw, &t), AGX_EINVAL);
}

static uint8_t clrec[0x1040];
static uint8_t clslot[AGX_KSM_ENTRY_BYTES];

TEST(cl_reglist_pins_section_a2) {
    struct agx_cl_regs_in in = { .chan178 = 0x7200100000ull, .chan180 = 0x7200200000ull, .chan188 = 0x7200300040ull, .chan190 = 0x7200400040ull,
                                 .hwmetrics_gva = 0x1100000000ull, .ctx_id = 1, .flush_id = 2, .uma_pool = 3, .job_id = 0x1234, .accel_4a8 = 2 };
    const uint8_t *l0 = clrec + 0x40;

    in.user[0] = 0xabc000;
    in.user[0xb] = 7;
    CHECK_EQ(agx_ksm_cl_reglist(NULL, 0, clrec), AGX_EINVAL);
    in.ctx_id = 64;
    CHECK_EQ(agx_ksm_cl_reglist(&in, 0x7000000000ull, clrec), AGX_EINVAL);
    in.ctx_id = 1;
    CHECK_EQ(agx_ksm_cl_reglist(&in, 0x7000000000ull, clrec), AGX_OK);
    CHECK_EQ(rd32(l0, 0), 0x1a510); CHECK_EQ(rd64(l0, 4), 7);
    CHECK_EQ(rd32(l0, 12), 0x1a420); CHECK_EQ(rd64(l0, 16), 0xabc000);
    CHECK_EQ(rd32(l0, 6 * 12), 0x1a440); CHECK_EQ(rd64(l0, 6 * 12 + 4), 0x154004201ull);
    CHECK_EQ(rd32(l0, 7 * 12), 0x0d4a0 | 1);
    CHECK_EQ(rd32(l0, 27 * 12), 0x10200 | 1); CHECK_EQ(rd64(l0, 27 * 12 + 4), 0x102);
    CHECK_EQ(rd32(l0, 28 * 12), 0x10428);
    CHECK_EQ(rd64(l0, 30 * 12 + 4), 0x1100000001ull);
    CHECK_EQ(rd32(l0, 33 * 12), 0x10098 | 1); CHECK_EQ(rd64(l0, 33 * 12 + 4), 0x7200100000ull | 5);
    CHECK_EQ(rd64(l0, 34 * 12 + 4), 0x7200100000ull + 2 * 0x1800);
    CHECK_EQ(rd32(l0, 35 * 12), 0x0a5c0 | 1); CHECK_EQ(rd64(l0, 35 * 12 + 4), 0x7200200000ull | 5);
    CHECK_EQ(rd32(l0, 36 * 12), 0x0a5c8 | 1);
    CHECK_EQ(rd32(l0, 38 * 12), 0x1a440); CHECK_EQ(rd64(l0, 38 * 12 + 4), 0x154004209ull);
    CHECK_EQ(clrec[0x18], 37); CHECK_EQ(clrec[0x1a], 39); CHECK_EQ(clrec[0x1c], 39); CHECK_EQ(clrec[0x1e], 40);
    CHECK_EQ(rd64(clrec, 0x740), 0x7000000040ull); CHECK_EQ(clrec[0x748], 40); CHECK_EQ(clrec[0x749], 0);
    CHECK_EQ(rd64(clrec, 0xe60), 0x7000000760ull); CHECK_EQ(clrec[0xe68], 4);
    CHECK_EQ(rd32(clrec + 0x760, 0), 0x10098 | 1); CHECK_EQ(rd64(clrec + 0x760, 4), 0x7200200000ull | 5);
    CHECK_EQ(agx_ksm_cl_kick_lists(clrec, 0x7000000000ull, clslot), AGX_OK);
    CHECK_EQ(rd64(clslot, 0x150), (0x7000000040ull >> 5) | 37ull << 43);
    CHECK_EQ(rd64(clslot, 0x158), (0x7000000760ull >> 5) | 4ull << 43);
}

TEST(cl_reglist_ray_tracing_user_words_add_the_rt_registers) {
    /* user words of scenes3/r_rt's intersect block (open3c-report.md; kext kext): user[0x30] != 0 = desc+0x5d8 */
    struct agx_cl_regs_in in = { .chan178 = 0x7200100000ull, .chan180 = 0x7200200000ull, .chan188 = 0x7200300040ull, .chan190 = 0x7200400040ull,
                                 .hwmetrics_gva = 0x1100000000ull, .ctx_id = 1, .flush_id = 2, .uma_pool = 3, .job_id = 0x1234, .accel_4a8 = 2 };
    const uint8_t *l0 = clrec + 0x40;
    unsigned n = 0, found = 0;

    in.user[0x30] = 0x400000327ull;
    in.user[0x31] = 0x40740000000eull;
    in.user[0x3f] = 0x8010000160080ull;
    in.user[0x45] = 0x326000ull;
    in.user[0x46] = 0x7000000060ull;
    CHECK_EQ(agx_ksm_cl_reglist(&in, 0x7000000000ull, clrec), AGX_OK);
    CHECK_EQ(rd32(l0, 0), 0x17e0 | 1); CHECK_EQ(rd64(l0, 4), 1); /* the RT mode register leads the list */
    for (n = 0; n < clrec[0x18]; n++) {
        const uint32_t reg = rd32(l0, n * 12) & 0x3fff8, flag = rd32(l0, n * 12) & 1;
        const uint64_t v = rd64(l0, n * 12 + 4);

        if (reg == 0x1a088) { CHECK_EQ(v, 0x8010000160080ull); found++; }
        if (reg == 0x101d0) { CHECK_EQ(v, 0x40327ull); found++; }
        if (reg == 0x0d478) { CHECK_EQ(v, 0xeull); found++; }
        if (reg == 0x1a140) { CHECK_EQ(v, 0x326000ull); found++; }
        if (reg == 0x1a0e8) { CHECK_EQ(v, 0x70ull); found++; }
        if (reg == 0x107a0) { CHECK_EQ(v, 0x1600000ull); found++; }
        if (reg == 0x017d8) { CHECK_EQ(v, 1ull); CHECK_EQ(flag, 1u); found++; }
    }
    CHECK_EQ(found, 7u);
}

TEST(cl_reglist_ptc_max_is_the_first_a598_entry) { /* the analysis notes (not published): desc+0x558 (kext) -> kext `desc+0x558 << 32 | 0x400020`, 0 = 0x60 */
    struct agx_cl_regs_in in = { .chan178 = 0x7200100000ull, .chan180 = 0x7200200000ull, .ctx_id = 1 };
    const uint8_t *l0 = clrec + 0x40;
    unsigned seen = 0;

    for (unsigned pass = 0; pass < 2; pass++) {
        in.ptc_max = pass ? 0x200 : 0;
        CHECK_EQ(agx_ksm_cl_reglist(&in, 0x7000000000ull, clrec), AGX_OK);
        for (unsigned n = 0; n < clrec[0x18]; n++)
            if ((rd32(l0, n * 12) & 0x3fff8) == 0x0a598) {
                CHECK_EQ(rd64(l0, n * 12 + 4), pass ? 0x20000400020ull : 0x6000400020ull);
                seen++;
            }
        CHECK_EQ(rd64(l0, (clrec[0x748] - 1u) * 12 + 4), 0x6000400020ull); /* the closing 0xa598 entry keeps the accelerator default */
    }
    CHECK_EQ(seen, 2u);
}

/* word +0x10 high half of a UMA pool state: the ring capacity with AGX_UMA_RING (the macOS form), else the old block size in pages */
static uint32_t uma_ring_cap(void) { return AGX_UMA_RING ? AGX_KSM_UMA_RING_ENTRIES : 0x400u; }

TEST(ksm_alloc_with_range6_adds_the_cl_context_and_hw_metrics_buffers) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k = {0};
    uint64_t pa;
    uint32_t s;

    fake_os_init(&f);
    f.low_pa = 2;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    u.gptbat[0] = agx_uat_ttb(&u, 0);
    u.gptbat[1] = agx_uat_ttb1(&u, 0);
    memset(ksm_shl2, 0, sizeof ksm_shl2);
    u.shl2 = ksm_shl2;
    u.shl2_pa = 0x10bfff24000ULL;
    k.gpu_r6 = 1;
    k.cs_user = 1;
    k.gpu_r6 = 1;
    k.cl_n = 2;
    k.cl_x = 3;
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    s = agx_ksm_cl_ctx_s(2, 3);
    CHECK_EQ(s, (2 * 0x40 + (3 + 20 - 10) * 0x1800 + 0x3ff) & ~0x3ffu);
    CHECK_EQ(k.cl_m, AGX_KSM_CL_M_DEFAULT);
    CHECK(k.b[AGX_KSM_B_CTX].bytes >= ((2ull * s + 2 * 0x800) | 0x400));
    CHECK_EQ(k.b[AGX_KSM_B_CTX].bytes % AGX_UAT_PAGE, 0u);
    for (unsigned i = AGX_KSM_B_CTX; i < AGX_KSM_BUFS; i++) {
        CHECK(k.b[i].va != NULL);
        CHECK((i == AGX_KSM_B_BIG && k.b[i].gpu == k.b[AGX_KSM_B_OUT].gpu + AGX_KSM_BIG_OFF) || (i == AGX_KSM_B_OUT && k.b[i].gpu == AGX_KSM_OUT_VA) || (i == AGX_KSM_B_SCR && k.b[i].gpu == AGX_KSM_SCR_VA) || (i == AGX_KSM_B_ABI && k.b[i].gpu == AGX_KSM_ABI_VA) || (i == AGX_KSM_B_Z58 && k.b[i].gpu == AGX_KSM_Z58_VA) || (i == AGX_KSM_B_HEAP && k.b[i].gpu == AGX_KSM_HEAP_VA) || (i == AGX_KSM_B_CS && k.b[i].gpu == AGX_KSM_CS_USER_VA) || (k.b[i].gpu >= AGX_KSM_GPU_R6_BASE && k.b[i].gpu < AGX_KSM_GPU_R6_BASE + 0x10000000ull) || (i == AGX_KSM_B_UMAB && k.b[i].gpu == AGX_KSM_UMAB_FAR_VA)); /* a pool of more than 8 blocks (the default 32) sits 1 GiB into range 6 */
        CHECK(fake_uat_walk(&u, 0, k.b[i].gpu, &pa, NULL));
        CHECK_EQ(pa, k.b[i].pa);
    }
    CHECK(k.b[AGX_KSM_B_HWM].gpu >= k.b[AGX_KSM_B_CTX].gpu + k.b[AGX_KSM_B_CTX].bytes);
    { /* the UMA pool descriptor table: slots 0 and 1 point at the two list pages, the fwinit input carries the table VAs */
        const uint8_t *t = k.b[AGX_KSM_B_UMA].va;
        agx_fwinit_ksm_in in = {0};

        CHECK_EQ(k.b[AGX_KSM_B_UMA].bytes, AGX_UMA_TABLE_BYTES);
        const uint64_t *pl = k.b[AGX_KSM_B_UMAL].va;
        const uint64_t *bl = (const uint64_t *)((const uint8_t *)k.b[AGX_KSM_B_UMAL].va + AGX_KSM_UMAL_LIST_BYTES);
        uint64_t blk = k.b[AGX_KSM_B_UMAB].gpu;

        CHECK_EQ(k.b[AGX_KSM_B_UMAB].bytes, 0x400000u * AGX_KSM_UMA_BLOCKS); /* default 4 blocks (uma-pool-hw-report.md) */
        CHECK_EQ(blk & 0x3fffff, 0u);
        CHECK(fake_uat_walk(&u, 0, blk + 0x400000ull * AGX_KSM_UMA_BLOCKS - 0x4000, &pa, NULL));
        CHECK_EQ(pa, k.b[AGX_KSM_B_UMAB].pa + 0x400000ull * AGX_KSM_UMA_BLOCKS - 0x4000);
        for (unsigned b = 0; b < AGX_KSM_UMA_BLOCKS; b++)
            CHECK_EQ(bl[b], blk + 0x400000ull * b);
        CHECK_EQ(bl[AGX_KSM_UMA_BLOCKS], 0u);
        for (unsigned i = 0; i < 1024 * AGX_KSM_UMA_BLOCKS; i++)
            CHECK_EQ(pl[i], blk + 0x1000ull * i);
        for (unsigned s = 0; s < 2; s++) {
            uint64_t e[8];

            memcpy(e, t + s * 0x40, sizeof e);
            CHECK_EQ(e[0], k.b[AGX_KSM_B_UMAL].gpu >> 7); /* empty bit clear */
            CHECK_EQ(e[2], (uint64_t)uma_ring_cap() << 32 | 1024u * AGX_KSM_UMA_BLOCKS); /* +0x1c: the ring capacity (default, AGX_UMA_RING=1) or the old block size 0x400 */
            CHECK_EQ(e[4], 0x400ULL << 44 | (k.b[AGX_KSM_B_UMAL].gpu + AGX_KSM_UMAL_LIST_BYTES) >> 6);
            CHECK_EQ(e[5], AGX_KSM_UMA_BLOCKS); /* block count */
            CHECK_EQ(e[7], AGX_KSM_UMA_BLOCKS);
        }
        agx_ksm_fwinit_in(&k, &in);
        CHECK_EQ(in.uma_gpu, k.b[AGX_KSM_B_UMA].gpu);
        CHECK_EQ(in.uma_fwva, k.b[AGX_KSM_B_UMA].fwva);
        /* the PB descriptor table (ta-zero-report.md): one zeroed page, its VAs go to state block +0x2d8 / +0x2e0 */
        CHECK_EQ(k.b[AGX_KSM_B_PBD].bytes, AGX_PBD_TABLE_BYTES);
        CHECK(k.b[AGX_KSM_B_PBD].gpu != 0 && k.b[AGX_KSM_B_PBD].fwva != 0);
        CHECK_EQ(in.pbd_gpu, k.b[AGX_KSM_B_PBD].gpu);
        CHECK_EQ(in.pbd_fwva, k.b[AGX_KSM_B_PBD].fwva);
    }
    agx_ksm_free(&dev, &mm, &k);
    CHECK_EQ(mm.n, 0u);
}

TEST(ksm_alloc_gen_layout_maps_the_store_buffers_at_our_own_vas) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k = {0};
    uint64_t pa;

    fake_os_init(&f);
    f.low_pa = 2;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    u.gptbat[0] = agx_uat_ttb(&u, 0);
    u.gptbat[1] = agx_uat_ttb1(&u, 0);
    memset(ksm_shl2, 0, sizeof ksm_shl2);
    u.shl2 = ksm_shl2;
    u.shl2_pa = 0x10bfff24000ULL;
    CHECK_EQ(agx_mm_init(&mm, &f.os, &u), AGX_OK);
    k.gpu_r6 = 1;
    k.gen_layout = 1;
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    CHECK(k.gen_layout);
    CHECK_EQ(k.b[AGX_KSM_B_ABI].gpu, AGX_KSM_GEN_ABI_VA);
    CHECK_EQ(k.b[AGX_KSM_B_SCR].gpu, AGX_KSM_GEN_SCR_VA);
    CHECK_EQ(k.b[AGX_KSM_B_OUT].gpu, AGX_KSM_GEN_OUT_VA);
    CHECK_EQ(k.b[AGX_KSM_B_Z58].gpu, AGX_KSM_GEN_Z58_VA);
    CHECK(fake_uat_walk(&u, 0, AGX_KSM_GEN_SCR_VA, &pa, NULL));
    CHECK_EQ(pa, k.b[AGX_KSM_B_SCR].pa);
    CHECK_EQ(AGX_KSM_GEN_SCR_TABLE + 8 <= k.b[AGX_KSM_B_SCR].bytes, 1);
    CHECK_EQ(AGX_STORE_DESC_BYTES <= k.b[AGX_KSM_B_OUT].bytes, 1);
    CHECK_EQ(AGX_STORE_ABI_BYTES <= k.b[AGX_KSM_B_ABI].bytes, 1);
    agx_ksm_free(&dev, &mm, &k);
}

static void valloc_setup(struct agx_uat *u, struct agx_mm *mm)
{
    fake_os_init(&f);
    f.low_pa = 2;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    CHECK_EQ(agx_uat_init(u, &f.os), AGX_OK);
    u->gptbat[0] = agx_uat_ttb(u, 0);
    u->gptbat[1] = agx_uat_ttb1(u, 0);
    memset(ksm_shl2, 0, sizeof ksm_shl2);
    u->shl2 = ksm_shl2;
    u->shl2_pa = 0x10bfff24000ULL;
    CHECK_EQ(agx_mm_init(mm, &f.os, u), AGX_OK);
}

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(ksm_alloc_gen_valloc_takes_the_five_user_buffers_from_the_window_with_unmapped_guards) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k = {0};
    static const unsigned order[5] = {AGX_KSM_B_OUT, AGX_KSM_B_SCR, AGX_KSM_B_ABI, AGX_KSM_B_Z58, AGX_KSM_B_HEAP};
    static const uint64_t fixed[5] = {AGX_KSM_GEN_OUT_VA, AGX_KSM_GEN_SCR_VA, AGX_KSM_GEN_ABI_VA, AGX_KSM_GEN_Z58_VA, AGX_KSM_GEN_HEAP_VA};
    uint64_t pa, end = AGX_KSM_VAWIN_BASE;
    uint8_t blk[AGX_ESL_STORE_BYTES];

    valloc_setup(&u, &mm);
    k.gpu_r6 = 1;
    k.gen_layout = 1;
    k.gen_valloc = 1;
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    CHECK(k.gen_layout && k.gen_valloc);
    for (unsigned i = 0; i < 5; i++) {
        const struct agx_ksm_buf *b = &k.b[order[i]];

        CHECK(b->gpu >= end);                                    /* walks up in buffer order; end = the previous range + its guard, so no overlap */
        CHECK_EQ(b->gpu & (AGX_KSM_VA_ALIGN - 1), 0u);
        CHECK(b->gpu + b->bytes <= AGX_KSM_VAWIN_BASE + AGX_KSM_VAWIN_BYTES);
        CHECK(b->gpu != fixed[i]);                               /* it is the allocator's answer, not the AGX_KSM_GEN_* constant */
        for (uint64_t o = 0; o < b->bytes; o += AGX_UAT_PAGE) {  /* every page of the buffer is mapped to its own backing */
            CHECK(fake_uat_walk(&u, 0, b->gpu + o, &pa, NULL));
            CHECK_EQ(pa, b->pa + o);
        }
        CHECK(!fake_uat_walk(&u, 0, b->gpu + b->bytes, &pa, NULL)); /* the guard after it is not */
        CHECK(!fake_uat_walk(&u, 0, b->gpu + b->bytes + AGX_KSM_VA_GUARD - AGX_UAT_PAGE, &pa, NULL));
        end = b->gpu + b->bytes + AGX_KSM_VA_GUARD;
    }
    CHECK_EQ(k.va_next, end);
    CHECK_EQ(k.b[AGX_KSM_B_OUT].gpu, AGX_KSM_VAWIN_BASE);        /* the first range is the window base */
    CHECK_EQ(k.b[AGX_KSM_B_SCR].gpu, AGX_KSM_VAWIN_BASE + 0x30000);
    CHECK_EQ(k.b[AGX_KSM_B_ABI].gpu, AGX_KSM_VAWIN_BASE + 0x50000);
    CHECK_EQ(k.b[AGX_KSM_B_Z58].gpu, AGX_KSM_VAWIN_BASE + 0x70000);
    CHECK_EQ(k.b[AGX_KSM_B_HEAP].gpu, AGX_KSM_VAWIN_BASE + 0xa0000);
    /* the generators accept the allocated VAs: the two absolute-VA pairs are encodable (a bit >= 39, a bit >= 7 in the low half) for every kernel */
    for (enum agx_kernel kind = AGX_KERNEL_STORE; kind < AGX_KERNEL_N; kind++)
        CHECK_EQ(agx_esl_kernel_block(blk, kind, k.b[AGX_KSM_B_CS].gpu + AGX_CS_CODE, 64, k.b[AGX_KSM_B_SCR].gpu + AGX_KSM_GEN_SCR_TABLE, k.b[AGX_KSM_B_ABI].gpu, 1), AGX_OK);
    CHECK_EQ(AGX_KSM_GEN_SCR_TABLE + 16 <= k.b[AGX_KSM_B_SCR].bytes, 1);
    CHECK_EQ(AGX_KERNEL_WORDS * 4 + AGX_KERNEL_IN_OFF <= k.b[AGX_KSM_B_OUT].bytes, 1); /* out words and copy's in words (+0x1000) fit the out buffer */
    agx_ksm_free(&dev, &mm, &k);
    CHECK_EQ(mm.n, 0u);
}
#endif

TEST(ksm_alloc_gen_valloc_needs_the_generated_layout_and_the_other_layouts_keep_their_vas) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k = {0};

    valloc_setup(&u, &mm);
    k.gpu_r6 = 1;
    k.gen_valloc = 1; /* without gen_layout: refused before anything is allocated or mapped */
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_EINVAL);
    CHECK(k.b[AGX_KSM_B_OUT].va == NULL);
    CHECK_EQ(mm.n, 0u);
    k.gen_valloc = 0; /* the mirror layout: the macOS VAs */
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    CHECK_EQ(k.b[AGX_KSM_B_OUT].gpu, AGX_KSM_OUT_VA);
    CHECK_EQ(k.b[AGX_KSM_B_SCR].gpu, AGX_KSM_SCR_VA);
    CHECK_EQ(k.b[AGX_KSM_B_ABI].gpu, AGX_KSM_ABI_VA);
    CHECK_EQ(k.b[AGX_KSM_B_Z58].gpu, AGX_KSM_Z58_VA);
    CHECK_EQ(k.b[AGX_KSM_B_HEAP].gpu, AGX_KSM_HEAP_VA);
    agx_ksm_free(&dev, &mm, &k);
    k.gen_layout = 1; /* the fixed own layout (EL2 `agxfw boot 78`, runs gpu-real-m3c19c / m3c20): the AGX_KSM_GEN_* constants */
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    CHECK(!k.gen_valloc);
    CHECK_EQ(k.b[AGX_KSM_B_ABI].gpu, AGX_KSM_GEN_ABI_VA);
    CHECK_EQ(k.b[AGX_KSM_B_SCR].gpu, AGX_KSM_GEN_SCR_VA);
    CHECK_EQ(k.b[AGX_KSM_B_OUT].gpu, AGX_KSM_GEN_OUT_VA);
    CHECK_EQ(k.b[AGX_KSM_B_Z58].gpu, AGX_KSM_GEN_Z58_VA);
    CHECK_EQ(k.b[AGX_KSM_B_HEAP].gpu, AGX_KSM_GEN_HEAP_VA);
    agx_ksm_free(&dev, &mm, &k);
}

TEST(ksm_alloc_derives_n_x_m_from_the_core_config_register) {
    struct agx_uat u = {0}; /* agx_uat_init keeps a winram_top installed before it: never leave it to stack residue */
    struct agx_mm mm;
    struct agx_ksm k = {0};

    fake_os_init(&f);
    f.low_pa = 2;
    dev = (agx_dev){ .os = &f.os, .gfx_base = GFX };
    fake_os_set32(&f, GFX + AGX_GFX_CORE_CFG, 0x0011020a);
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    u.gptbat[0] = agx_uat_ttb(&u, 0);
    u.gptbat[1] = agx_uat_ttb1(&u, 0);
    memset(ksm_shl2, 0, sizeof ksm_shl2);
    u.shl2 = ksm_shl2;
    u.shl2_pa = 0x10bfff24000ULL;
    CHECK_EQ(agx_mm_init(&mm, &f.os, &u), AGX_OK);
    k.gpu_r6 = 1;
    CHECK_EQ(agx_ksm_alloc(&dev, &mm, &k), AGX_OK);
    CHECK_EQ(k.cl_n, 2u);
    CHECK_EQ(k.cl_x, 10u);
    CHECK_EQ(k.cl_m, 20u);
    CHECK_EQ(agx_ksm_cl_ctx_s(k.cl_n, k.cl_x), 0x1e400u);
    CHECK_EQ(k.b[AGX_KSM_B_CTX].bytes, 0x40000u); /* 0x3dc00 page-rounded */
    agx_ksm_free(&dev, &mm, &k);
}

TEST(compute_send_resets_every_probe_knob_and_selects_the_store_kernel) {
    struct agx_ksm k = {0};
    agx_dev d = { .os = &f.os, .gfx_base = GFX };
    uint8_t out[16] = {0};

    k.cl_scratch = 1; k.cl_tail = 1; k.cl_ubase = 5; k.cl_uma = 1; k.cl_state0 = 0xe; k.cl_zero = 1; k.cl_store = 2;
    CHECK_EQ(agx_ksm_compute_send(NULL, NULL, 1, true), AGX_EINVAL);
    CHECK_EQ(agx_ksm_compute_send(&d, &k, 1, true), AGX_EINVAL); /* no queue buffers: refused before anything is sent */
    CHECK_EQ(k.cl_store, 1u);
    CHECK(!k.cl_scratch && !k.cl_tail && !k.cl_ubase && !k.cl_uma && !k.cl_state0 && !k.cl_zero);
    CHECK_EQ(agx_ksm_compute_send(&d, &k, 2, false), AGX_EINVAL);
    CHECK_EQ(k.cl_store, 0u);
    CHECK_EQ(agx_ksm_store_out(&k, 0), 0xdeadbeefu); /* no out buffer */
    k.b[AGX_KSM_B_OUT].va = out;
    out[0] = 0x78; out[1] = 0x56; out[2] = 0x34; out[3] = 0x12; out[12] = 7;
    CHECK_EQ(agx_ksm_store_out(&k, 0), 0x12345678u);
    CHECK_EQ(agx_ksm_store_out(&k, 3), 7u);
    CHECK_EQ(agx_ksm_store_out(&k, 4), 0xdeadbeefu);
}

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(cdm_launch_page_matches_the_g17x_layout) {
    static uint8_t pg[AGX_UAT_PAGE];
    const uint8_t stop[2] = {0x88, 0x00};
    const uint64_t gpu = 0x0000112233440000ULL, sva = gpu + AGX_CS_USC;

    CHECK_EQ(agx_cdm_build_launch(pg, gpu, NULL, 2), AGX_EINVAL);
    CHECK_EQ(agx_cdm_build_launch(pg, gpu, stop, sizeof stop), AGX_OK);
    CHECK_EQ(rd32(pg, 0), AGX_CS_N15C << 3);
    CHECK_EQ(rd32(pg, 4), (uint32_t)(sva >> 38 & 0x3ff) << 22 | AGX_CS_N158 << 3);
    CHECK_EQ(rd32(pg, 8), (uint32_t)(sva >> 6));
    CHECK_EQ(rd32(pg, 12), 0x40000001u);
    CHECK_EQ(rd32(pg, 16), 1u); CHECK_EQ(rd32(pg, 20), 1u); CHECK_EQ(rd32(pg, 24), 1u); /* thread counts */
    CHECK_EQ(rd32(pg, 28), 1u); CHECK_EQ(rd32(pg, 32), 1u); CHECK_EQ(rd32(pg, 36), 1u); /* local */
    CHECK_EQ(rd32(pg, 40), 0x60000160u);         /* barrier */
    CHECK_EQ(rd32(pg, 44), 0x40000000u);         /* end of stream */
    CHECK_EQ(pg[AGX_CS_CODE], 0x88u);
    CHECK_EQ(pg[AGX_CS_USC + 8], (uint8_t)(((gpu + AGX_CS_CODE) & 0xffc0) | 7)); /* the state block loads the shader at AGX_CS_CODE */
    CHECK_EQ(pg[AGX_CS_USC + 0x50], 0x0eu); /* end instruction */
    CHECK_EQ(pg[AGX_CS_USC + 0x53], 0u);
    CHECK_EQ(agx_cdm_build_launch(pg, gpu + 0x20, stop, sizeof stop), AGX_EINVAL); /* unaligned state VA */
}
#endif

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(esl_min_block_is_the_real_encoder_output_for_a_64_aligned_shader) {
    uint8_t b[AGX_ESL_MIN_BYTES];
    /* the analysis notes = 0x1122334455c0 */
    static const uint8_t want[84] = { 0 };

    CHECK_EQ(agx_esl_min_block(b, 0x1122334455c0ULL, 2), AGX_OK);
    CHECK(memcmp(b, want, 84) == 0);
    CHECK_EQ(agx_esl_min_block(b, 0x1122334455c1ULL, 2), AGX_EINVAL);
    CHECK_EQ(agx_esl_min_block(b, 1ULL << 48, 2), AGX_EINVAL);
    CHECK_EQ(agx_esl_min_block(NULL, 0x40, 2), AGX_EINVAL);
    CHECK_EQ(agx_esl_min_block(b, 0x40, 0x1000), AGX_OK); /* cls = min(size >> 7, 3) */
    CHECK_EQ(b[10], 0x40u | 3u << 3);
}
#endif

TEST(uma_desc_load_follows_halLoadUMADesc) {
    uint8_t t[AGX_UMA_TABLE_BYTES];
    struct agx_uma_state st;
    uint64_t e[8];

    memset(t, 0, sizeof t);
    CHECK_EQ(agx_uma_state_empty(&st, 0x7200100000ULL, 0x7200104000ULL, 0x400, 4), AGX_OK);
    CHECK_EQ(agx_uma_state_empty(&st, 0, 0x7200104000ULL, 0x400, 4), AGX_EINVAL);
    CHECK_EQ(agx_uma_state_empty(&st, 0x7200100040ULL, 0x7200104000ULL, 0x400, 4), AGX_EINVAL); /* list A is >> 7 */
    CHECK_EQ(agx_uma_state_empty(&st, 0x7200100000ULL, 0x7200104000ULL, 0x400, 4), AGX_OK);
    CHECK_EQ(agx_uma_desc_load(t, 256, &st), AGX_EINVAL);
    CHECK_EQ(agx_uma_desc_load(t, 3, &st), AGX_OK);
    memcpy(e, t + 3 * 0x40, sizeof e);
    CHECK_EQ(e[0], 0x7200100000ULL >> 7 | 1ULL << 61); /* kext: state+0x14 >> 7 | state+0x28 << 61 */
    CHECK_EQ(e[1], 0u);
    CHECK_EQ(e[2], 0x400ULL << 32);                    /* state+0x1c << 32 | state+0x2c */
    CHECK_EQ(e[4], 4ULL << 44 | 0x7200104000ULL >> 6); /* state+0x40 << 44 | state+0x30 >> 6 */
    CHECK_EQ(e[5] | e[6] | e[7] | e[3], 0u);
    for (unsigned i = 0; i < 0x40 * 3; i++)
        CHECK_EQ(t[i], 0u); /* other slots untouched */
}

TEST(uma_ring_form_is_the_macos_page_list_ring) { /* the analysis notes (not published): +0x1c = the capacity of the page list, +0x24 = pages % capacity (kext) */
    uint8_t t[AGX_UMA_TABLE_BYTES];
    struct agx_uma_state st;
    uint64_t e[8];

    memset(t, 0, sizeof t);
    CHECK_EQ(agx_uma_state_filled(&st, 0x7200100000ULL, 0x7200180000ULL, 0x400000, 32), AGX_OK);
    CHECK_EQ(agx_uma_state_ring(&st, 0x7fff), AGX_EINVAL); /* a ring smaller than the pool */
    CHECK_EQ(agx_uma_state_ring(NULL, 0x10000), AGX_EINVAL);
    CHECK_EQ(agx_uma_state_ring(&st, 0x10000), AGX_OK);
    CHECK_EQ(agx_uma_desc_load(t, 0, &st), AGX_OK);
    memcpy(e, t, sizeof e);
    CHECK_EQ(e[1], 0x8000ULL << 32);            /* head 0, tail = the pool's 0x8000 pages */
    CHECK_EQ(e[2], 0x10000ULL << 32 | 0x8000);  /* capacity | pages */
    CHECK_EQ(e[4], 0x400ULL << 44 | 0x7200180000ULL >> 6); /* the block size stays 0x400 pages */
    CHECK_EQ(e[5], 32u);
    CHECK_EQ(agx_uma_state_ring(&st, 0x8000), AGX_OK); /* a full ring: tail wraps to the head, as the kext computes it */
    CHECK_EQ(st.v24, 0u);
    CHECK_EQ(agx_uma_state_empty(&st, 0x7200100000ULL, 0x7200180000ULL, 0x400, 4), AGX_OK);
    CHECK_EQ(agx_uma_state_ring(&st, 0x10000), AGX_EINVAL); /* not a filled pool */
}

TEST(uma_filled_pool_follows_halLoadUMADesc) {
    uint8_t t[AGX_UMA_TABLE_BYTES], pl[8192], bl[64];
    struct agx_uma_state st;
    uint64_t e[8], q;

    memset(t, 0, sizeof t);
    CHECK_EQ(agx_uma_state_filled(&st, 0x7200100000ULL, 0x7200104000ULL, 0x400000, 1), AGX_OK);
    CHECK_EQ(agx_uma_state_filled(&st, 0x7200100000ULL, 0x7200104000ULL, 0x400000, 0), AGX_EINVAL);
    CHECK_EQ(agx_uma_state_filled(&st, 0x7200100040ULL, 0x7200104000ULL, 0x400000, 1), AGX_EINVAL);
    CHECK_EQ(agx_uma_state_filled(&st, 0x7200100000ULL, 0x7200104000ULL, 0x400000, 1), AGX_OK);
    CHECK_EQ(agx_uma_desc_load(t, 0, &st), AGX_OK);
    memcpy(e, t, sizeof e);
    CHECK_EQ(e[0], 0x7200100000ULL >> 7);
    CHECK_EQ(e[1], 0u);
    CHECK_EQ(e[2], 0x400ULL << 32 | 0x400);
    CHECK_EQ(e[4], 0x400ULL << 44 | 0x7200104000ULL >> 6);
    CHECK_EQ(e[5], 1u);
    CHECK_EQ(e[3] | e[6], 0u);
    CHECK_EQ(e[7], 1u);
    memset(pl, 0xff, sizeof pl);
    memset(bl, 0xff, sizeof bl);
    CHECK_EQ(agx_uma_fill_lists(pl, 4096, bl, 64, 0x7200400000ULL, 0x400000, 1), AGX_EINVAL); /* 1024 qwords do not fit 4096 bytes */
    CHECK_EQ(agx_uma_fill_lists(pl, 8192, bl, 64, 0x7200400000ULL, 0x400000, 1), AGX_OK);
    memcpy(&q, pl + 8 * 1023, 8);
    CHECK_EQ(q, 0x7200400000ULL + 0x3ff000);
    memcpy(&q, bl, 8);
    CHECK_EQ(q, 0x7200400000ULL);
}

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(esl_helper_is_relocated_in_the_tail_immediates) {
    uint8_t b[AGX_ESL_MIN_BYTES], h[AGX_CS_HELPER_BYTES];
    uint32_t lo, hi;

    CHECK_EQ(agx_esl_min_block(b, 0x72000d8400ULL, 2), AGX_OK);
    memcpy(&lo, b + 0x30, 4);
    memcpy(&hi, b + 0x44, 4);
    CHECK_EQ(lo, 8u); /* the macOS constant: VA 0x10000000200 */
    CHECK_EQ(hi, 4u);
    CHECK_EQ(agx_esl_set_helper(b, 0x10000000200ULL), AGX_OK); /* the macOS constant re-encodes to the captured bytes */
    CHECK_EQ(b[0x2d], 0x80);
    CHECK_EQ(b[0x41], 0x80);
    memcpy(&lo, b + 0x30, 4);
    memcpy(&hi, b + 0x44, 4);
    CHECK_EQ(lo, 8u);
    CHECK_EQ(hi, 4u);
    /* groups-capture-report.md: the immediates are LoadImmediate32 (agx_esl_patch_va_pair's encoder), not VA >> 6 words: 0x72000d8800 -> r0 = 0x000d8800, r1 = 0x72 */
    CHECK_EQ(agx_esl_set_helper(b, 0x72000d8800ULL), AGX_OK);
    memcpy(&lo, b + 0x30, 4);
    memcpy(&hi, b + 0x44, 4);
    CHECK_EQ(lo, 0x006c0400u);
    CHECK_EQ(b[0x2d], 0x80);
    CHECK_EQ(b[0x2f], 0x00);
    CHECK_EQ(hi, 0u);
    CHECK_EQ(b[0x41], 0xf2);
    CHECK_EQ(b[0x2c], 0x0c); /* destination registers kept */
    CHECK_EQ(b[0x40], 0x1c);
    CHECK_EQ(agx_esl_set_helper(b, 0x72000d8820ULL), AGX_EINVAL);
    CHECK_EQ(agx_esl_set_helper(NULL, 0x40), AGX_EINVAL);
    agx_esl_helper_copy(h); /* four copies of the table (SR_CLUSTER 0..0x3f) */
    CHECK_EQ(h[0], 0x5e);
    CHECK_EQ(h[0xa0], 0x07);
    CHECK_EQ(h[0xff], 0x00);
    for (unsigned i = 0; i < 0x100; i++)
        CHECK(h[0x100 + i] == h[i] && h[0x200 + i] == h[i] && h[0x300 + i] == h[i]);
}
#endif

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
#if AGX_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
TEST(esl_store_block_follows_the_macos_store_capture) {
    uint8_t b[AGX_ESL_STORE_BYTES], sh[AGX_STORE_SHADER_BYTES];
    /* capture/cap-store STATE at 0x10000090000 with the shader S = 0x100000006c0 and out buffer 0x10000030000 */
    static const uint8_t want[0x30] = { 0 };
    static const uint8_t mid[0x1c] = { 0 };

    CHECK_EQ(agx_esl_store_block(b, 0x100000006c0ULL, 20, AGX_KSM_SCR_VA + AGX_KSM_SCR_TABLE, AGX_KSM_ABI_VA, 1), AGX_OK);
    CHECK_EQ(memcmp(b, want, 0x30), 0);
    CHECK_EQ(memcmp(b + 0x30, mid, 0x1c), 0);
    CHECK_EQ(b[0x4c], 0x0b);
    CHECK_EQ(b[0x5b], 0x04);
    CHECK_EQ(b[0x5c], 0x0e);
    CHECK_EQ(agx_esl_store_block(b, 0x100000006c0ULL, 20, AGX_KSM_SCR_VA + AGX_KSM_SCR_TABLE, AGX_KSM_ABI_VA, 0), AGX_OK);
    CHECK_EQ(b[0x4c], 0x0e);
    CHECK_EQ(agx_esl_store_block(b, 0x100000006c0ULL, 20, 0x72000d8800ULL, AGX_KSM_ABI_VA, 0), AGX_EINVAL); /* range 6: bit < 39 only, short form */
    CHECK_EQ(agx_esl_store_block(b, 0x100000006c0ULL, 20, AGX_KSM_SCR_VA + AGX_KSM_SCR_TABLE, 0x72000d8000ULL, 0), AGX_EINVAL);
    agx_store_shader_copy(sh);
    CHECK_EQ(sh[0], 0x0c);
    CHECK_EQ(sh[16], 0x0e);
}
#endif
#endif

/* ---- M3C-20: iota and copy against the macOS captures (kernel_vectors.h, tools/agxcap/gen_kernel_vectors.py) ---- */
#ifdef HAVE_KERNEL_VECTORS
#define KV_STATE_VA 0x10000090000ULL
#define KV_S 0x100000006c0ULL
#define KV_SLOT 0x100000e1ba0ULL
#define KV_ABI 0x10000018000ULL

static const uint8_t *kv_block(enum agx_kernel k, size_t *n)
{
    *n = k == AGX_KERNEL_STORE ? sizeof kv_store_block : k == AGX_KERNEL_IOTA ? sizeof kv_iota_block : sizeof kv_copy_block;
    return k == AGX_KERNEL_STORE ? kv_store_block : k == AGX_KERNEL_IOTA ? kv_iota_block : kv_copy_block;
}
#endif

TEST(esl_rld_is_the_encoders_load_for_count_1_to_4) {
    uint8_t i[8];
    /* the real encoder, register counter 0 (tools/agxcap/esl_va.py --check-rld): count 1..4 */
    static const uint8_t want[4][8] = {{0x0f, 0, 3, 0, 0x88, 0x04, 0, 0x40}, {0x0f, 0, 3, 0, 0xa8, 0x0c, 0, 0x40}, {0x0f, 0, 3, 0, 0xc8, 0x0c, 0, 0x40}, {0x0f, 0, 3, 0, 0xe8, 0x0c, 0, 0x40}};

    for (unsigned c = 1; c <= 4; c++) {
        CHECK_EQ(agx_esl_rld(i, 0, 0, c), AGX_OK);
        CHECK_EQ(memcmp(i, want[c - 1], 8), 0);
    }
    CHECK_EQ(agx_esl_rld(i, 10, 2, 2), AGX_OK); /* capture: af 04 03 00 a8 0c 00 40 */
    CHECK_EQ(i[0], 0xaf); CHECK_EQ(i[1], 0x04);
    CHECK_EQ(agx_esl_rld(i, 12, 12, 2), AGX_OK); /* cf 18 03 00 a8 0c 00 40 */
    CHECK_EQ(i[0], 0xcf); CHECK_EQ(i[1], 0x18);
    CHECK_EQ(agx_esl_rld(i, 16, 0, 2), AGX_EINVAL);
    CHECK_EQ(agx_esl_rld(i, 0, 0, 0), AGX_EINVAL);
    CHECK_EQ(agx_esl_rld(i, 0, 0, 5), AGX_EINVAL);
    CHECK_EQ(agx_esl_rld(NULL, 0, 0, 2), AGX_EINVAL);
}

#ifdef HAVE_KERNEL_VECTORS
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(kernel_state_blocks_are_the_macos_captures_without_the_tail) {
    uint8_t b[AGX_ESL_STORE_BYTES];

    for (enum agx_kernel k = AGX_KERNEL_STORE; k < AGX_KERNEL_N; k++) {
        size_t n;
        const uint8_t *want = kv_block(k, &n);

        CHECK_EQ(agx_esl_kernel_block(b, k, KV_S, 64, KV_SLOT, KV_ABI, 1), AGX_OK);
        CHECK_EQ(memcmp(b, want, n), 0);
        for (size_t i = n; i < sizeof b; i++)
            CHECK_EQ(b[i], 0); /* nothing after the end instruction */
    }
    /* store: the old entry point is the same block */
    CHECK_EQ(agx_esl_store_block(b, KV_S, 64, KV_SLOT, KV_ABI, 1), AGX_OK);
    CHECK_EQ(memcmp(b, kv_store_block, sizeof kv_store_block), 0);
    /* iota == store byte for byte (the capture's state blocks are identical) */
    CHECK_EQ(sizeof kv_iota_block, sizeof kv_store_block);
    CHECK_EQ(memcmp(kv_iota_block, kv_store_block, sizeof kv_store_block), 0);
    /* copy refuses the negative control and a bad VA, ignores the table VA */
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_COPY, KV_S, 64, KV_SLOT, KV_ABI, 0), AGX_EINVAL);
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_IOTA, KV_S, 64, KV_SLOT, KV_ABI, 0), AGX_EINVAL);
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_COPY, KV_S, 64, 0x72000d8800ULL, 0, 1), AGX_EINVAL);
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_COPY, KV_S, 64, KV_SLOT, 0, 1), AGX_OK);
    CHECK_EQ(memcmp(b, kv_copy_block, sizeof kv_copy_block), 0);
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_ALL, KV_S, 64, KV_SLOT, KV_ABI, 1), AGX_EINVAL);
    CHECK_EQ(agx_esl_kernel_block(b, AGX_KERNEL_IOTA, KV_S, 64, KV_SLOT, 0x72000d8000ULL, 1), AGX_EINVAL);
}
#endif
#endif

#ifdef HAVE_KERNEL_VECTORS
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(kernel_state_blocks_on_our_own_vas_differ_from_the_captures_only_in_the_va_pairs) {
    uint8_t m[AGX_ESL_STORE_BYTES], g[AGX_ESL_STORE_BYTES];
    const uint64_t gslot = AGX_KSM_GEN_SCR_VA + AGX_KSM_GEN_SCR_TABLE, gabi = AGX_KSM_GEN_ABI_VA;

    for (enum agx_kernel k = AGX_KERNEL_STORE; k < AGX_KERNEL_N; k++) {
        size_t n;
        const unsigned pairs = agx_kernel_uses_abi(k) ? 0x20u : 0x10u;

        (void)kv_block(k, &n);
        CHECK_EQ(agx_esl_kernel_block(m, k, KV_S, 64, KV_SLOT, KV_ABI, 1), AGX_OK);
        CHECK_EQ(agx_esl_kernel_block(g, k, KV_S, 64, gslot, gabi, 1), AGX_OK);
        CHECK(memcmp(g, m, pairs) != 0);
        CHECK_EQ(memcmp(g + pairs, m + pairs, n - pairs), 0); /* the loads, SPECLM, LDSHDR, sizes, moves, constant program, end */
        CHECK_EQ(g[0], 0x2c); /* the op bytes (registers) are kept */
        /* patching the capture VAs into our block gives the capture block's pairs back */
        CHECK_EQ(agx_esl_patch_va_pair(g, KV_SLOT), AGX_OK);
        if (agx_kernel_uses_abi(k))
            CHECK_EQ(agx_esl_patch_va_pair(g + 0x10, KV_ABI + AGX_STORE_ABI_SLOT), AGX_OK);
        CHECK_EQ(memcmp(g, m, pairs), 0);
        /* a different shader VA changes the LDSHDR bytes and nothing else */
        CHECK_EQ(agx_esl_kernel_block(g, k, KV_S + 0x10000, 64, KV_SLOT, KV_ABI, 1), AGX_OK);
        CHECK(memcmp(g, m, n) != 0);
        CHECK_EQ(memcmp(g, m, pairs + 8 * (agx_kernel_uses_abi(k) ? 2u : 1u) + 8), 0); /* up to and incl. SPECLM */
    }
}
#endif
#endif

#ifdef HAVE_KERNEL_VECTORS
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(kernel_shaders_and_constant_programs_are_the_captured_bytes) {
    uint8_t sh[AGX_KERNEL_SHADER_MAX], cp[8];

    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_STORE, sh), sizeof kv_store_shader);
    CHECK_EQ(memcmp(sh, kv_store_shader, sizeof kv_store_shader), 0);
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_IOTA, sh), sizeof kv_iota_shader);
    CHECK_EQ(memcmp(sh, kv_iota_shader, sizeof kv_iota_shader), 0);
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_COPY, sh), sizeof kv_copy_shader);
    CHECK_EQ(memcmp(sh, kv_copy_shader, sizeof kv_copy_shader), 0);
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_ALL, sh), 0u);
    /* M3C-21 addk: assembled by tools/agx3asm (tests/agx3asm/test_agx3asm.py checks the same array against the assembler output) */
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_ADDK, sh), sizeof kv_addk_shader);
    CHECK_EQ(memcmp(sh, kv_addk_shader, sizeof kv_addk_shader), 0);
    CHECK_EQ(agx_kernel_cprog(AGX_KERNEL_ADDK, cp), 8u);        /* the copy job configuration: copy's constant program, two bindings, no pair 1 */
    CHECK_EQ(memcmp(cp, kv_copy_cprog, 8), 0);
    CHECK_EQ(agx_kernel_nbuf(AGX_KERNEL_ADDK), 2u);
    CHECK_EQ(agx_kernel_uses_abi(AGX_KERNEL_ADDK), 0);
    CHECK_EQ(sizeof kv_addk_shader <= AGX_KERNEL_SHADER_MAX, 1);
    CHECK_EQ(sizeof kv_addk_shader % 4, 0u);
    CHECK_EQ(memcmp(kv_addk_shader, kv_copy_shader, 4), 0);                           /* rld r1, sr23: copy's first instruction */
    CHECK_EQ(memcmp(kv_addk_shader + 24, kv_copy_shader + 18, 10), 0);                /* copy's store, verbatim */
    CHECK_EQ(memcmp(kv_addk_shader + sizeof kv_addk_shader - 4, kv_copy_shader + sizeof kv_copy_shader - 4, 4), 0); /* end */
    /* M3C-22 mulk: the copy job configuration again, 68 bytes, the plain iadd32 and the imadd32 form after the two ldimm */
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_MULK, sh), sizeof kv_mulk_shader);
    CHECK_EQ(memcmp(sh, kv_mulk_shader, sizeof kv_mulk_shader), 0);
    CHECK_EQ(agx_kernel_cprog(AGX_KERNEL_MULK, cp), 8u);
    CHECK_EQ(memcmp(cp, kv_copy_cprog, 8), 0);
    CHECK_EQ(agx_kernel_nbuf(AGX_KERNEL_MULK), 2u);
    CHECK_EQ(agx_kernel_uses_abi(AGX_KERNEL_MULK), 0);
    CHECK_EQ(sizeof kv_mulk_shader <= AGX_KERNEL_SHADER_MAX, 1);
    CHECK_EQ(sizeof kv_mulk_shader % 4, 0u);
    CHECK_EQ(memcmp(kv_mulk_shader, kv_copy_shader, 4), 0);                           /* rld r1, sr23: copy's first instruction */
    CHECK_EQ(memcmp(kv_mulk_shader + 54, kv_copy_shader + 18, 10), 0);                /* copy's store, verbatim */
    CHECK_EQ(memcmp(kv_mulk_shader + sizeof kv_mulk_shader - 4, kv_copy_shader + sizeof kv_copy_shader - 4, 4), 0); /* end */
    CHECK_EQ(kv_mulk_shader[42 + 8], 0x88);                                           /* the plain add: the shift field of the captured form (0x81 / 0x08 bytes) ... */
    CHECK_EQ(kv_mulk_shader[42 + 10], 0x01);                                          /* ... is the code 0 (bit 80 set), not the captured x16 */
    CHECK_EQ(agx_kernel_cprog(AGX_KERNEL_STORE, cp), (unsigned)KV_STORE_CPROG);
    CHECK_EQ(agx_kernel_cprog(AGX_KERNEL_IOTA, cp), (unsigned)KV_IOTA_CPROG);
    CHECK_EQ(agx_kernel_cprog(AGX_KERNEL_COPY, cp), (unsigned)KV_COPY_CPROG);
    CHECK_EQ(memcmp(cp, kv_copy_cprog, KV_COPY_CPROG), 0);
    CHECK_EQ(kv_store_cprog[0] | kv_iota_cprog[0], 0);
    CHECK_EQ(agx_kernel_nbuf(AGX_KERNEL_COPY), 2u);
    CHECK_EQ(agx_kernel_nbuf(AGX_KERNEL_IOTA), 1u);
}
#endif
#endif

#ifdef HAVE_KERNEL_VECTORS
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(kernel_launch_words_are_the_captured_ones) {
    static uint8_t pg[AGX_UAT_PAGE];
    uint8_t code[64] = {0x0e};
    static const uint32_t one[3] = {1, 1, 1}, l64[3] = {AGX_KERNEL_THREADS, 1, 1};
    const uint64_t gpu = KV_STATE_VA - AGX_CS_USC;

    for (enum agx_kernel k = AGX_KERNEL_STORE; k < AGX_KERNEL_N; k++) {
        const uint32_t *want = k == AGX_KERNEL_STORE ? kv_store_launch : k == AGX_KERNEL_IOTA ? kv_iota_launch : kv_copy_launch;

        CHECK_EQ(agx_cdm_build_launch(pg, gpu, code, sizeof code), AGX_OK);
        if (k != AGX_KERNEL_STORE)
            CHECK_EQ(agx_cdm_set_dims(pg, one, l64), AGX_OK);
        for (unsigned w = 0; w < 12; w++)
            CHECK_EQ(rd32(pg, 4 * w), want[w]);
    }
}
#endif
#endif

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(cdm_set_dims_is_groups_times_local_and_refuses_what_is_not_decoded) {
    static uint8_t pg[AGX_UAT_PAGE];
    uint8_t code[64] = {0x0e};
    static const uint32_t g2[3] = {2, 1, 1}, l64[3] = {64, 1, 1}, one[3] = {1, 1, 1}, g2y[3] = {1, 2, 1}, zero[3] = {0, 1, 1}, big[3] = {0x800, 1, 1}, huge[3] = {0x80000000u, 1, 1};

    CHECK_EQ(agx_cdm_build_launch(pg, 0x10000090000ULL - AGX_CS_USC, code, sizeof code), AGX_OK);
    CHECK_EQ(agx_cdm_set_dims(pg, g2, l64), AGX_OK);
    CHECK_EQ(rd32(pg, 16), 128u); CHECK_EQ(rd32(pg, 20), 1u); CHECK_EQ(rd32(pg, 24), 1u);
    CHECK_EQ(rd32(pg, 28), 64u); CHECK_EQ(rd32(pg, 32), 1u); CHECK_EQ(rd32(pg, 36), 1u);
    CHECK_EQ(agx_cdm_set_dims(pg, g2y, l64), AGX_EINVAL); /* Y count 2: word-0 bits 19:17 not decoded */
    CHECK_EQ(agx_cdm_set_dims(pg, one, zero), AGX_EINVAL);
    CHECK_EQ(agx_cdm_set_dims(pg, zero, l64), AGX_EINVAL);
    CHECK_EQ(agx_cdm_set_dims(pg, one, big), AGX_EINVAL); /* local size field is 11 bits */
    CHECK_EQ(agx_cdm_set_dims(pg, huge, l64), AGX_EINVAL); /* 2^31 * 64 overflows 32 bits */
    CHECK_EQ(agx_cdm_set_dims(NULL, one, l64), AGX_EINVAL);
    CHECK_EQ(rd32(pg, 16), 128u); /* refusals changed nothing */
}
#endif

#ifdef HAVE_KERNEL_VECTORS
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(kernel_place_puts_the_shader_at_the_code_slot_and_the_constant_program_line_before_it) {
    static uint8_t pg[AGX_UAT_PAGE];
    uint8_t sh[AGX_KERNEL_SHADER_MAX];

    memset(pg, 0xa5, sizeof pg);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_STORE), sizeof kv_store_shader);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE, kv_store_shader, sizeof kv_store_shader), 0);
    CHECK_EQ(pg[AGX_CS_CODE - 1], 0xa5); /* store: nothing before S (the proven config) */
    memset(pg, 0xa5, sizeof pg);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_IOTA), sizeof kv_iota_shader);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE, kv_iota_shader, sizeof kv_iota_shader), 0);
    CHECK_EQ(pg[AGX_CS_CODE - 0x40], 0x0e);       /* the empty constant program: end, 3 zero, then the 06 00 filler (capture heap +0x680) */
    CHECK_EQ(pg[AGX_CS_CODE - 0x3c], 0x06); CHECK_EQ(pg[AGX_CS_CODE - 0x3b], 0x00); CHECK_EQ(pg[AGX_CS_CODE - 1], 0x00);
    CHECK_EQ(pg[AGX_CS_CODE - 0x41], 0xa5);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_COPY), sizeof kv_copy_shader);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE, kv_copy_shader, sizeof kv_copy_shader), 0);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE - 0x40, kv_copy_cprog, 8), 0);
    CHECK_EQ(pg[AGX_CS_CODE - 0x38], 0x0e);
    memset(pg, 0xa5, sizeof pg);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_ADDK), sizeof kv_addk_shader);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE, kv_addk_shader, sizeof kv_addk_shader), 0);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE - 0x40, kv_copy_cprog, 8), 0);   /* copy's constant program line */
    memset(pg, 0xa5, sizeof pg);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_MULK), sizeof kv_mulk_shader);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE, kv_mulk_shader, sizeof kv_mulk_shader), 0);
    CHECK_EQ(memcmp(pg + AGX_CS_CODE - 0x40, kv_copy_cprog, 8), 0);
    CHECK_EQ(agx_kernel_place(pg, AGX_KERNEL_ALL), 0u);
    CHECK_EQ(agx_kernel_shader(AGX_KERNEL_COPY, sh), sizeof kv_copy_shader);
}
#endif
#endif

TEST(kernel_data_slot_and_verdict) {
    static uint8_t area[AGX_KSM_OUT_BYTES];
    uint8_t slot[16];
    uint32_t stray = 9, v;
    const uint64_t gva = AGX_KSM_GEN_OUT_VA;

    /* iota: [out], untouched buffer = 64 wrong words and no stray */
    memset(slot, 0, sizeof slot);
    agx_kernel_data_fill(AGX_KERNEL_IOTA, area, gva, AGX_KSM_GEN_Z58_VA, slot);
    CHECK_EQ(rd32(slot, 0), (uint32_t)gva); CHECK_EQ(rd32(slot, 4), (uint32_t)(gva >> 32)); CHECK_EQ(rd32(slot, 8), 0u);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_IOTA, area, &stray), 64u);
    CHECK_EQ(stray, 0u);
    for (uint32_t i = 0; i < 64; i++) { v = i; memcpy(area + 4 * i, &v, 4); }
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_IOTA, area, &stray), 0u);
    CHECK_EQ(stray, 0u);
    v = 5; memcpy(area + 4 * 64, &v, 4);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_IOTA, area, &stray), 0u);
    CHECK_EQ(stray, 1u); /* a write past the 64th thread */
    v = 7; memcpy(area + 4 * 10, &v, 4);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_IOTA, area, NULL), 1u);
    /* the descriptor hedge sits where macOS had it: 0x1000.. for iota */
    CHECK_EQ(rd32(area, 0x1000), 0x0b6d0019u);
    /* copy: [in, out], in = 0x1000 + i at +0x1000, hedge shifted to 0x2000 */
    memset(area, 0, sizeof area);
    agx_kernel_data_fill(AGX_KERNEL_COPY, area, gva, AGX_KSM_GEN_Z58_VA, slot);
    CHECK_EQ(rd32(slot, 0), (uint32_t)(gva + AGX_KERNEL_IN_OFF)); CHECK_EQ(rd32(slot, 8), (uint32_t)gva);
    CHECK_EQ(rd32(slot, 4), (uint32_t)((gva + AGX_KERNEL_IN_OFF) >> 32)); CHECK_EQ(rd32(slot, 12), (uint32_t)(gva >> 32));
    CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF), 0x1000u); CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF + 4 * 63), 0x103fu);
    CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF + 4 * 1023), 0x13ffu);
    CHECK_EQ(rd32(area, 0x2000), 0x0b6d0019u);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_COPY, area, &stray), 64u);
    memcpy(area, area + AGX_KERNEL_IN_OFF, 4 * 64); /* the GPU copies in to out */
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_COPY, area, &stray), 0u);
    CHECK_EQ(stray, 0u);
    /* addk: the copy job configuration ([in, out], in at +0x1000 but never read: AGX_KERNEL_ADDK_IN + i, not 0x1000 + i), out[i] == i + 0x1000, nothing else written */
    memset(area, 0, sizeof area);
    memset(slot, 0, sizeof slot);
    agx_kernel_data_fill(AGX_KERNEL_ADDK, area, gva, AGX_KSM_GEN_Z58_VA, slot);
    CHECK_EQ(rd32(slot, 0), (uint32_t)(gva + AGX_KERNEL_IN_OFF)); CHECK_EQ(rd32(slot, 8), (uint32_t)gva);
    CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF), AGX_KERNEL_ADDK_IN); CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF + 4 * 63), AGX_KERNEL_ADDK_IN + 63);
    CHECK_EQ(rd32(area, 0x2000), 0x0b6d0019u);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_ADDK, area, &stray), 64u);
    CHECK_EQ(stray, 0u);
    for (uint32_t i = 0; i < 64; i++) { v = i + AGX_KERNEL_ADDK_K; memcpy(area + 4 * i, &v, 4); }
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_ADDK, area, &stray), 0u);
    CHECK_EQ(stray, 0u);
    v = 63; memcpy(area + 4 * 63, &v, 4); /* iota's value in an addk job is wrong */
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_ADDK, area, NULL), 1u);
    /* mulk: the copy job configuration, in words AGX_KERNEL_MULK_IN + i never read, out[i] == i * 3 + 7 */
    memset(area, 0, sizeof area);
    memset(slot, 0, sizeof slot);
    agx_kernel_data_fill(AGX_KERNEL_MULK, area, gva, AGX_KSM_GEN_Z58_VA, slot);
    CHECK_EQ(rd32(slot, 0), (uint32_t)(gva + AGX_KERNEL_IN_OFF)); CHECK_EQ(rd32(slot, 8), (uint32_t)gva);
    CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF), AGX_KERNEL_MULK_IN); CHECK_EQ(rd32(area, AGX_KERNEL_IN_OFF + 4 * 63), AGX_KERNEL_MULK_IN + 63);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_MULK, area, &stray), 64u);
    CHECK_EQ(stray, 0u);
    for (uint32_t i = 0; i < 64; i++) { v = i * AGX_KERNEL_MULK_A + AGX_KERNEL_MULK_B; memcpy(area + 4 * i, &v, 4); }
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_MULK, area, &stray), 0u);
    CHECK_EQ(stray, 0u);
    v = 10; memcpy(area, &v, 4); /* out[0] = 3 + 7: what swapped roles of the multiply would write (a constant 10), expected 7 */
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_MULK, area, NULL), 1u);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_ALL, area, &stray), 0xffffffffu);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_IOTA, NULL, &stray), 0xffffffffu);
    /* store: out[0] = 0x12345678, the rest untouched */
    v = 0x12345678; memcpy(area, &v, 4);
    v = AGX_KERNEL_SENTINEL; for (unsigned i = 1; i < 1024; i++) memcpy(area + 4 * i, &v, 4);
    CHECK_EQ(agx_kernel_check(AGX_KERNEL_STORE, area, &stray), 0u);
    CHECK_EQ(stray, 0u);
}

TEST(kernel_send_needs_the_generated_layout_and_resets_the_probe_knobs) {
    struct agx_ksm k = {0};
    agx_dev d = { .os = &f.os, .gfx_base = GFX };

    k.cl_scratch = 1; k.cl_tail = 1; k.cl_ubase = 5; k.cl_uma = 1; k.cl_state0 = 0xe; k.cl_zero = 1;
    CHECK_EQ(agx_ksm_kernel_send(NULL, NULL, 1, AGX_KERNEL_IOTA), AGX_EINVAL);
    CHECK_EQ(agx_ksm_kernel_send(&d, &k, 1, AGX_KERNEL_IOTA), AGX_EINVAL); /* mirror layout: refused before anything is built */
    CHECK_EQ(k.cl_store, 0u);
    k.gen_layout = 1;
    CHECK_EQ(agx_ksm_kernel_send(&d, &k, 1, AGX_KERNEL_STORE), AGX_EINVAL); /* store goes through agx_ksm_compute_send */
    CHECK_EQ(agx_ksm_kernel_send(&d, &k, 1, AGX_KERNEL_IOTA), AGX_EINVAL); /* no queue buffers */
    CHECK_EQ(k.cl_store, 3u);
    CHECK(!k.cl_scratch && !k.cl_tail && !k.cl_ubase && !k.cl_uma && !k.cl_state0 && !k.cl_zero);
    CHECK_EQ(agx_ksm_kernel_send(&d, &k, 1, AGX_KERNEL_COPY), AGX_EINVAL);
    CHECK_EQ(k.cl_store, 4u);
    CHECK_EQ(agx_ksm_kernel_send(&d, &k, 1, AGX_KERNEL_ADDK), AGX_EINVAL);
    CHECK_EQ(k.cl_store, 5u);
    CHECK_EQ(agx_ksm_kernel_check(&k, AGX_KERNEL_IOTA, NULL), 0xffffffffu); /* no out buffer */
}
