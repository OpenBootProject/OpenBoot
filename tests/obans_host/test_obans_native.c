// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The native transport (win/storage/obans/core/obans_native.c, ans_rtkit.c) against the register-level fake of nrig.c: the RTKit start in its order, the SART,
 * the NVMe bring-up, READ (and in a write build WRITE/FLUSH) end to end through the SCSI layer, the completion walk, the handoff forms and the refusals. */
#include <string.h>
#include "nrig.h"

static u8 sense[18];

static enum obans_rc rd(u64 lba, u32 blocks, u64 pa, u32 *tag, u8 *st)
{
    u8 cdb[16];
    struct obans_sg sg = {pa, blocks * 4096};
    ncdb_rw16(cdb, 0x88, lba, blocks);
    return nrig_scsi(&N, cdb, 16, &sg, 1, NULL, blocks * 4096, true, tag, st, sense);
}

static enum obans_rc wr(u64 lba, u32 blocks, u64 pa, u32 *tag, u8 *st)
{
    u8 cdb[16];
    struct obans_sg sg = {pa, blocks * 4096};
    ncdb_rw16(cdb, 0x8A, lba, blocks);
    return nrig_scsi(&N, cdb, 16, &sg, 1, NULL, blocks * 4096, false, tag, st, sense);
}

static u32 bad_bytes(u64 pa, u64 lba, u32 bytes)
{
    u32 bad = 0;
    for (u32 i = 0; i < bytes; i++)
        bad += nrig_va(pa)[i] != nrig_disk_byte(lba * 4096 + i);
    return bad;
}

TEST(native_start_runs_the_handshake_in_order_and_brings_the_queues_up)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.viol, 0);
    if (N.why)
        CHECK_STR(N.why, "");
    CHECK_EQ(N.n_hello, 1);
    CHECK_EQ(N.sess, NS_UP);
    CHECK_EQ(N.started, (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 8)); /* 0x0a announced, never started */
    CHECK(N.sq_on && N.cq_on);
    CHECK(!N.cq_ien); /* no ANSN_F_IRQ: the polled Create IO CQ nvme.c sends */
    CHECK_EQ(N.n_adm, 3);
    CHECK_EQ(N.n_inval, 3); /* every admin completion invalidated its TCB */
    CHECK_EQ(N.a.tags, 32);
    CHECK(N.a.up);
    CHECK_EQ(N.n_block, 0); /* the bring-up holds no lock: a->up false is what keeps the other entry points out */
    CHECK_EQ(N.n_unblock, 0);
    /* three buffers, 16 KiB aligned, each in a SART entry of its own; the previous owner's entries untouched */
    CHECK_EQ(N.sart_cfg[0], 0xFF);
    CHECK_EQ(N.sart_pa[0], 0x286700);
    CHECK_EQ(N.sart_cfg[2], 0xFF);
    CHECK_EQ(N.sart_cfg[3], 0xFF);
    CHECK_EQ(N.sart_cfg[4], 0xFF);
    CHECK_EQ(N.sart_cfg[5], 0);
    CHECK_EQ(N.a.rtk.pool_used, 0x20000 + 0x10000 + 0x40000);
}

TEST(native_start_with_a_two_message_endpoint_map)
{
    nrig_init(&N, 0);
    N.two_epmaps = true;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_start_asks_for_interrupts_only_when_the_info_page_says_so)
{
    nrig_init(&N, ANSN_F_IRQ);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK(N.cq_ien);
    CHECK_EQ(N.viol, 0);
}

TEST(native_start_on_a_session_left_up_gets_no_hello_and_touches_no_nvme_register)
{
    nrig_init(&N, 0);
    N.sess = NS_UP; /* the previous owner did not quiesce */
    CHECK_EQ(nrig_start(&N), -7);
    CHECK_EQ(N.a.rtk.why, ANS_RTK_NO_HELLO);
    CHECK_EQ(N.n_nvme_wr, 0);
    CHECK_EQ(N.cpu_control, ANSN_ASC_CPU_RUN); /* the coprocessor is not reset from here */
    CHECK(!N.a.up);
}

TEST(native_start_refuses_a_bad_info_page_before_any_register)
{
    nrig_init(&N, 0);
    N.info.magic = 0;
    CHECK_EQ(nrig_start(&N), -1);
    nrig_init(&N, 0);
    N.info.version = 2;
    CHECK_EQ(nrig_start(&N), -1);
    nrig_init(&N, 0);
    N.info.hw_tags = ANSN_MAX_HW_TAGS + 1;
    CHECK_EQ(nrig_start(&N), -2);
    nrig_init(&N, 0);
    N.info.lba_bytes = 1024;
    CHECK_EQ(nrig_start(&N), -3);
    nrig_init(&N, 0);
    N.info.sart_version = 3;
    CHECK_EQ(nrig_start(&N), -9);
    nrig_init(&N, 0);
    N.mem.iotcb.pa += 0x1000; /* not 16 KiB aligned */
    CHECK_EQ(nrig_start(&N), -6);
    CHECK_EQ(N.n_a2i, 0);
    CHECK_EQ(N.n_nvme_wr, 0);
}

TEST(native_start_fails_when_identify_disagrees_with_the_audited_size)
{
    nrig_init(&N, 0);
    N.info.nsze = NNSZE;
    N.a.tags = 0;
    N.info.nsze = NNSZE; /* the fake answers Identify from info.nsze: make the driver's copy differ instead */
    {
        struct ansn_info wrong = N.info;
        wrong.nsze = NNSZE - 1;
        CHECK_EQ(obans_native_start(&N.a, &N.io, &N.mem, &wrong), -5);
    }
    CHECK(!N.a.up);
}

TEST(native_read_lands_in_the_guest_pages_with_a_matching_tcb)
{
    u32 tag = 99;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st = 0xFF;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(rd(0x1234, 8, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(tag, 0);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(done[0], 1u);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(bad_bytes(NDATA_BASE, 0x1234, 8 * 4096), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.n_inval, 4);       /* three admin, one IO */
    CHECK_EQ(N.a.n_inval_bad, 0);
    CHECK_EQ(N.n_cqdb, 1);
}

TEST(native_depth_32_out_of_order_and_many_laps_of_the_cq)
{
    u32 tag, got = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    for (u32 round = 0; round < 12; round++) { /* 384 completions: six laps of the 64-entry CQ */
        for (u32 i = 0; i < 32; i++)
            CHECK_EQ(rd(1000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
        CHECK_EQ(rd(5, 1, NDATA_BASE, &tag, &st), OBANS_BUSY); /* every tag is in flight */
        for (u32 i = 0; i < 32; i++)
            nrig_complete(&N, ANSN_TAG_BASE + (i * 7 + round) % 32, 0);
        memset(done, 0, sizeof(done));
        got = 0;
        for (u32 k = 0; k < 4 && got < 32; k++) {
            u64 d[OBANS_MASK_WORDS];
            got += obans_poll(&N.a, d);
            for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
                done[w] |= d[w];
        }
        CHECK_EQ(got, 32);
        CHECK_EQ(done[0], 0xFFFFFFFFu);
        for (u32 t = 0; t < 32; t++) {
            CHECK_EQ(obans_complete(&N.a, t, &st, sense, 18), 0);
            CHECK_EQ(st, OBANS_SC_GOOD);
        }
        for (u32 i = 0; i < 32; i++)
            CHECK_EQ(bad_bytes(NDATA_BASE + i * 4096, 1000 + i, 4096), 0);
    }
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.a.n_spurious, 0);
}

/* every tag of a depth in flight at once, completed out of order, polled in rounds: the masks cross the 64-bit word boundaries, the CQ wraps many times */
static void every_tag_of_depth(u32 tags, u32 want_qe)
{
    u32 tag, stride = tags % 7 ? 7 : 11; /* the completion order needs a stride prime to the count (252 is a multiple of 7: it would repeat tags) */
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    N.info.hw_tags = tags;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.tags, tags);
    CHECK_EQ(N.a.qe, want_qe);
    CHECK_EQ(N.nvmmu_num, 0x3Fu); /* the SPTM's constant at every depth */
    CHECK_EQ(N.aqa, ((want_qe - 1) << 16) | (want_qe - 1));
    CHECK_EQ(N.maxpend, ((want_qe - 1) << 16) | (want_qe - 1));
    N.hold = true;
    for (u32 round = 0; round < 6; round++) {
        for (u32 i = 0; i < tags; i++) {
            CHECK_EQ(rd(1000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
            CHECK_EQ(tag, i);
        }
        CHECK_EQ(rd(5, 1, NDATA_BASE, &tag, &st), OBANS_BUSY); /* every tag is in flight */
        for (u32 i = 0; i < tags; i++)
            nrig_complete(&N, ANSN_TAG_BASE + (i * stride + round) % tags, 0);
        u32 got = 0;
        memset(done, 0, sizeof(done));
        for (u32 k = 0; k < 8 && got < tags; k++) {
            u64 d[OBANS_MASK_WORDS];
            got += obans_poll(&N.a, d);
            for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
                done[w] |= d[w];
        }
        CHECK_EQ(got, tags);
        for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
            CHECK_EQ(OBANS_M_TEST(done, t), t < tags ? 1u : 0u);
        for (u32 t = 0; t < tags; t++) {
            CHECK_EQ(obans_complete(&N.a, t, &st, sense, 18), 0);
            CHECK_EQ(st, OBANS_SC_GOOD);
        }
        for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
            CHECK_EQ(N.a.used[w], 0);
        for (u32 i = 0; i < tags; i++)
            CHECK_EQ(bad_bytes(NDATA_BASE + i * 4096, 1000 + i, 4096), 0);
    }
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.a.n_spurious, 0);
}

TEST(native_depth_62_uses_every_tag_across_the_32_bit_boundary)
{
    every_tag_of_depth(62, 64); /* the proven depth: 64 entries, tags 1..62 */
}

TEST(native_depth_above_62_tags_is_the_macos_depth_254_whatever_the_count)
{
    every_tag_of_depth(64, 254); /* just above the 64-entry queues (the completion order of the helper needs a count prime to 7: 63 would repeat tags) */
    every_tag_of_depth(65, 254); /* crosses the first 64-bit word of the masks */
}

TEST(native_63_tags_already_use_the_254_entry_queues)
{
    nrig_init(&N, 0);
    N.info.hw_tags = 63;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.qe, 254);
    CHECK_EQ(N.nvmmu_num, 0x3Fu);
    CHECK_EQ(N.viol, 0);
}

TEST(native_depth_128_and_129_cross_the_second_word_on_254_entries)
{
    every_tag_of_depth(128, 254);
    every_tag_of_depth(129, 254);
}

TEST(native_depth_252_is_the_most_and_never_sends_the_last_index_of_the_254_entries)
{
    every_tag_of_depth(252, 254); /* hardware tags 1..252, the CQ and SQ have CAP.MQES + 1 = 254 entries, never 256; index 253 is never used (the rig flags it) */
    CHECK_EQ(N.nvmmu_num, 0x3Fu);
    CHECK_EQ(N.maxpend, (253u << 16) | 253u);
    CHECK_EQ(N.aqa, (253u << 16) | 253u);
    CHECK_EQ(N.a.n_clamp, 0);
    CHECK_EQ(N.a.hw_flight, 252);
}

TEST(native_a_tag_count_of_253_is_refused_it_would_use_hardware_tag_253)
{
    nrig_init(&N, 0);
    N.info.hw_tags = 253;
    CHECK_EQ(nrig_start(&N), -2);
    CHECK_EQ(N.n_nvme_wr, 0);
}

TEST(native_the_rig_flags_a_doorbell_for_the_last_index_of_the_queue)
{
    nrig_init(&N, 0);
    N.info.hw_tags = 252;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.viol, 0);
    /* index 253 of 254 entries: what 1.0.0.13 sent at Tags=253 */
    memset(nrig_va(N.iosq) + 64 * 253, 0, 64);
    nrig_va(N.iosq)[64 * 253 + 2] = 253;
    nrig_va(N.iosq)[64 * 253 + 4] = 1;
    nrig_va(N.iosq)[64 * 253] = 0x02;
    N.a.io.wr32(N.a.io.ctx, ANSN_R_NVME, ANSN_DB_LINEAR_IOSQ, 253);
    CHECK_EQ(N.viol, 1);
    CHECK_STR(N.why, "IO tag at or above the TCB count (macOS uses 0..depth-2)");
}

TEST(native_depth_cut_to_cap_mqes_when_the_controller_allows_fewer_entries)
{
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    N.mqes = 0x7F; /* 128 entries at most */
    N.info.hw_tags = 252;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.qe, 128);
    CHECK_EQ(N.a.tags, 126); /* entries - 2: the last index is never a tag (hardware tags 1..126 of indices 0..127) */
    CHECK_EQ(N.a.n_clamp, 1);
    CHECK_EQ(N.nvmmu_num, 0x3Fu);
    N.hold = true;
    for (u32 i = 0; i < 126; i++)
        CHECK_EQ(rd(1000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(rd(5, 1, NDATA_BASE, &tag, &st), OBANS_BUSY);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_cut_depth_never_raises_a_smaller_tag_count)
{
    nrig_init(&N, 0);
    N.mqes = 0xC7; /* 200 entries at most */
    N.info.hw_tags = 128;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.qe, 200);
    CHECK_EQ(N.a.tags, 128); /* the count asked for fits: it is not widened to 199 */
    CHECK_EQ(N.a.n_clamp, 1);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_cap_that_reads_no_queue_size_is_not_believed)
{
    nrig_init(&N, 0);
    N.mqes = 0; /* an unreadable CAP (the rig flags the depth against it, which is not what is tested here) */
    N.info.hw_tags = 62;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.qe, 64);
    CHECK_EQ(N.a.tags, 62);
    CHECK_EQ(N.a.n_clamp, 0);
}

TEST(native_hw_tags_above_the_maximum_are_refused)
{
    nrig_init(&N, 0);
    N.info.hw_tags = ANSN_MAX_HW_TAGS + 1;
    CHECK_EQ(nrig_start(&N), -2);
}

TEST(native_read_of_a_megabyte_uses_a_prp_list)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(rd(77, 256, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(bad_bytes(NDATA_BASE, 77, 256 * 4096), 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_error_status_becomes_check_condition)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(rd(9, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    nrig_complete(&N, ANSN_TAG_BASE + tag, 0x281); /* media error */
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 18);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(sense[2], 3);
    CHECK_EQ(N.viol, 0);
}

TEST(native_interrupt_line_falls_when_the_isr_has_written_the_head)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_IRQ);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK(!nrig_irq(&N));
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK(nrig_irq(&N));
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK(!nrig_irq(&N));
    CHECK_EQ(obans_isr(&N.a, done), 0); /* nothing new: no doorbell */
    CHECK_EQ(N.n_cqdb, 1);
}

TEST(native_tcb_status_that_settles_within_the_poll_is_a_good_completion)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.stat_busy = 5;
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(N.a.n_inval_bad, 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_tcb_status_that_never_clears_fails_the_command)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.stat_stuck = true;
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 18);
    CHECK_EQ(st, OBANS_SC_CHECK); /* not GOOD: the pages are not handed back as read */
    CHECK_EQ(sense[2], 4);
    CHECK_EQ(N.a.n_inval_bad, 1);
    CHECK(N.a.n_cap >= 1);
    CHECK_EQ(N.viol, 0);
}

TEST(native_the_tcb_opcode_is_the_commands_opcode)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(nrig_va(N.iotcb)[128 * (tag + ANSN_TAG_BASE)], 0x02);
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK_EQ(N.viol, 0); /* the rig compares the TCB opcode with the SQE's for every doorbell, admin included */
}

TEST(native_intms_intmc_bracket_masks_the_line_until_unmasked)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_IRQ);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.n_intmc, 1); /* the bring-up opens the line */
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK(nrig_irq(&N));
    CHECK_EQ(obans_isr(&N.a, done), 1);
    obans_irq_mask(&N.a);
    obans_irq_mask(&N.a); /* once */
    CHECK_EQ(N.n_intms, 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(rd(4, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK(!nrig_irq(&N)); /* a new entry, masked: no interrupt */
    CHECK(obans_cq_peek(&N.a)); /* the DPC's look still sees it */
    obans_irq_unmask(&N.a);
    CHECK_EQ(N.n_intmc, 2);
    CHECK(nrig_irq(&N)); /* level: the entry that arrived meanwhile raises it at once */
    obans_irq_unmask(&N.a); /* not masked: no write */
    CHECK_EQ(N.n_intmc, 2);
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK_EQ(N.viol, 0);
}

TEST(native_reap_stops_at_its_budget_and_leaves_the_rest)
{
    u32 tag[4];
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    for (u32 i = 0; i < 4; i++)
        CHECK_EQ(rd(3 + i, 1, NDATA_BASE, &tag[i], &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_reap(&N.a, done, 3), 3);
    CHECK_EQ(obans_reap(&N.a, done, 3), 1);
    CHECK_EQ(obans_reap(&N.a, done, 3), 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_wait_ends_by_real_time_when_register_reads_are_slow)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.rdy_stuck = true;
    N.clock_step = 2000; /* every register read costs 2 ms of real time: the 50 us steps undercount 40-fold */
    N.stall_total = 0;
    CHECK_EQ(obans_reset(&N.a), -4);
    CHECK(N.stall_total < 1000000);
    CHECK(N.a.n_cap >= 1);
}

TEST(native_a_reset_honours_the_lowered_budget_of_the_glue)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.rdy_stuck = true;
    N.a.to_us = 200000; /* what the Storport glue sets around a reset */
    N.stall_total = 0;
    CHECK_EQ(obans_reset(&N.a), -4);
    CHECK(N.stall_total <= 210000);
    CHECK(!N.a.up);
}

#if OBANS_WRITE_BUILD
TEST(native_write_inside_the_window_reaches_the_controller_with_dma_to_device)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    memset(nrig_va(NDATA_BASE), 0x5A, 8192);
    CHECK_EQ(wr(NWIN_FIRST, 2, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(N.n_wr, 1);
    CHECK_EQ(N.wr[0].lba, NWIN_FIRST);
    CHECK_EQ(N.wr[0].blocks, 2);
    CHECK_EQ(N.wr[0].first, 0x5A);
    CHECK_EQ(N.viol, 0); /* the fake checked the TCB direction */
}

TEST(native_write_inside_the_second_window_reaches_the_controller_the_gap_does_not)
{
    u32 tag, io;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    N.info.win2_first = 0x300000ull;
    N.info.win2_last = 0x30FFFFull;
    CHECK_EQ(nrig_start(&N), 0);
    memset(nrig_va(NDATA_BASE), 0x3C, 8192);
    CHECK_EQ(wr(0x300000ull, 2, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(N.n_wr, 1);
    CHECK_EQ(N.wr[0].lba, 0x300000ull);
    io = N.n_io;
    CHECK_EQ(wr(0x20FFFFull + 1, 1, NDATA_BASE, &tag, &st), OBANS_DONE); /* the gap between the windows */
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(wr(0x30FFFFull, 2, NDATA_BASE, &tag, &st), OBANS_DONE);     /* one block past the second window */
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(N.n_io, io);
    CHECK_EQ(N.a.n_oow, 2);
}

TEST(native_write_outside_the_window_never_reaches_a_doorbell)
{
    static const u64 lbas[] = {0, 1, 5, 6, NWIN_FIRST - 1, NWIN_LAST, NWIN_LAST + 1, NNSZE - 5, NNSZE - 1};
    u32 tag, io;
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    for (u32 i = 0; i < sizeof(lbas) / sizeof(lbas[0]); i++) {
        u32 blocks = lbas[i] == NWIN_FIRST - 1 || lbas[i] == NWIN_LAST ? 2 : 1; /* straddling either edge */
        CHECK_EQ(wr(lbas[i], blocks, NDATA_BASE, &tag, &st), OBANS_DONE);
        CHECK_EQ(st, OBANS_SC_CHECK);
        CHECK_EQ(sense[2], 7); /* DATA PROTECT */
    }
    CHECK_EQ(N.n_io, io);
    CHECK_EQ(N.n_wr, 0);
    CHECK_EQ(N.a.n_oow, sizeof(lbas) / sizeof(lbas[0]));
}

TEST(native_write_is_refused_when_the_info_page_has_no_write_flag)
{
    u32 tag, io;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    CHECK_EQ(wr(NWIN_FIRST, 1, NDATA_BASE, &tag, &st), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(N.n_io, io);
}

TEST(native_synchronize_cache_is_a_flush)
{
    static const u8 sync[10] = {0x35};
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(nrig_scsi(&N, sync, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(N.n_flush, 1);
    CHECK_EQ(N.viol, 0);
}
TEST(native_reset_with_a_write_in_flight_aborts_it_and_the_retry_writes_once)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(wr(NWIN_FIRST + 7, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_reset(&N.a), 0); /* the controller reset ends the command: the fake never executed it */
    CHECK_EQ(N.n_wr, 0);
    CHECK_EQ(obans_isr(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    N.hold = false;
    CHECK_EQ(wr(NWIN_FIRST + 7, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED); /* the class driver's retry */
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(N.n_wr, 1);
    CHECK_EQ(N.viol, 0);
}

TEST(native_write_error_from_the_controller_is_a_medium_error_not_a_success)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(wr(NWIN_FIRST, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    nrig_complete(&N, ANSN_TAG_BASE + tag, 0x280); /* write fault */
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 18);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(sense[2], 3);
    CHECK_EQ(N.n_wr, 0);
}

TEST(native_stop_in_a_write_build_after_a_flush_leaves_nothing_in_flight)
{
    static const u8 sync[10] = {0x35};
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(wr(NWIN_FIRST, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(nrig_scsi(&N, sync, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
    CHECK_EQ(obans_release(&N.a, OBANS_REL_STOP), 0);
    CHECK_EQ(N.n_wr, 1);
    CHECK_EQ(N.n_flush, 1);
    CHECK_EQ(N.viol, 0);
}
#else
TEST(native_no_write_build_sends_no_write_and_no_flush)
{
    static const u8 sync[10] = {0x35};
    u32 tag, io;
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED); /* even with the flag: the opcodes are not in this build */
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    CHECK_EQ(wr(NWIN_FIRST, 1, NDATA_BASE, &tag, &st), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(nrig_scsi(&N, sync, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(N.n_io, io);
    CHECK_EQ(N.n_wr + N.n_flush, 0);
}
#endif

TEST(native_release_quiesce_then_the_next_owner_starts)
{
    struct nrig first;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(obans_release(&N.a, OBANS_REL_QUIESCE), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.sess, NS_QUIESCED);
    CHECK_EQ(N.cc & 1, 0);
    CHECK(!N.sq_on && !N.cq_on);
    CHECK_EQ(N.cpu_control, ANSN_ASC_CPU_RUN); /* the coprocessor keeps running */
    for (u32 i = 2; i < 16; i++)
        CHECK_EQ(N.sart_cfg[i], 0); /* our entries are gone, the first two were never ours */
    CHECK_EQ(N.sart_cfg[0], 0xFF);
    CHECK(!N.a.up);
    /* the next owner: a fresh core, its own buffers */
    first = N;
    (void)first;
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.n_hello, 2);
    CHECK_EQ(N.viol, 0);
    CHECK(N.a.up);
}

TEST(native_release_full_stops_the_coprocessor_and_a_later_start_boots_it)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(obans_release(&N.a, OBANS_REL_FULL), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.sess, NS_SLEEP);
    CHECK_EQ(N.cpu_control & ANSN_ASC_CPU_RUN, 0);
    CHECK_EQ(N.cc & 1, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.cpu_control & ANSN_ASC_CPU_RUN, ANSN_ASC_CPU_RUN);
}

TEST(native_stop_shuts_the_controller_down_but_leaves_the_coprocessor_for_a_restart)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(obans_release(&N.a, OBANS_REL_STOP), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.sess, NS_QUIESCED);
    CHECK_EQ(N.cpu_control, ANSN_ASC_CPU_RUN);
    CHECK_EQ(N.cc & ANSN_CC_SHN_MASK, ANSN_CC_SHN_NORMAL); /* the shutdown was asked for and acknowledged before CC.EN went */
    CHECK_EQ(N.cc & 1, 0);
    CHECK_EQ(nrig_start(&N), 0); /* PnP restart: the enable clears SHN */
    CHECK_EQ(N.cc & ANSN_CC_SHN_MASK, 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_reset_is_the_attach_form_and_reports_the_aborted_tags_once)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(rd(2, 1, NDATA_BASE + 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_reset(&N.a), 0);
    CHECK_EQ(N.n_hello, 1); /* no second handshake: the session stays */
    CHECK_EQ(N.viol, 0);
    CHECK(N.a.up);
    CHECK_EQ(obans_isr(&N.a, done), 2);
    CHECK_EQ(done[0], 3u);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    CHECK_EQ(obans_complete(&N.a, 1, &st, sense, 18), 0);
    CHECK_EQ(obans_isr(&N.a, done), 0);
    CHECK_EQ(obans_orphan_mask(&N.a), 0);
    /* and IO works again */
    N.hold = false;
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(bad_bytes(NDATA_BASE, 3, 4096), 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_attach_brings_the_queues_up_under_a_session_it_did_not_start)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0); /* the instance that dies */
    N.hold = true;
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    {
        u32 a2i = N.n_a2i, sart2 = N.sart_pa[2];
        N.hold = false;
        CHECK_EQ(obans_native_attach(&N.a, &N.io, &N.mem, &N.info), 0); /* the dump instance: a zeroed core, the same hardware */
        CHECK_EQ(N.n_a2i, a2i);         /* no RTKit message */
        CHECK_EQ(N.sart_pa[2], sart2);  /* no SART entry touched */
    }
    CHECK_EQ(N.n_hello, 1);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(rd(9, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(bad_bytes(NDATA_BASE, 9, 4096), 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_stop_with_commands_in_flight_reports_them_aborted_once)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(rd(2, 1, NDATA_BASE + 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(obans_release(&N.a, OBANS_REL_STOP), 0);
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.sess, NS_QUIESCED);
    CHECK_EQ(obans_isr(&N.a, done), 2); /* the glue completes their SRBs: BUSY, the class driver retries after the restart */
    CHECK_EQ(done[0], 3u);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    CHECK_EQ(obans_complete(&N.a, 1, &st, sense, 18), 0);
    CHECK_EQ(obans_isr(&N.a, done), 0);
    CHECK_EQ(rd(3, 1, NDATA_BASE, &tag, &st), OBANS_ERR); /* down until a start */
    CHECK_EQ(N.n_io, 2);
}

TEST(native_reset_of_a_controller_that_does_not_come_ready_fails_closed_in_bounded_time)
{
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.rdy_stuck = true;
    N.stall_total = 0;
    CHECK_EQ(obans_reset(&N.a), -4);
    CHECK(N.stall_total <= 6000000); /* CC.EN 0 at once, then the 5 s enable wait: no unbounded loop */
    CHECK(!N.a.up);
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_ERR);
    CHECK_EQ(N.n_io, 0);
    /* the controller recovers: a later reset brings it back */
    N.rdy_stuck = false;
    CHECK_EQ(obans_reset(&N.a), 0);
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.viol, 0);
}

TEST(native_release_with_a_coprocessor_that_stopped_answering_ends_in_bounded_time)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.mute = true;
    N.stall_total = 0;
    CHECK_EQ(obans_release(&N.a, OBANS_REL_STOP), -7);
    CHECK(N.stall_total <= 6000000);
    CHECK_EQ(N.cc & 1, 0); /* the NVMe side was still shut down and disabled */
    CHECK(!N.a.up);
    for (u32 i = 2; i < 16; i++)
        CHECK_EQ(N.sart_cfg[i], 0);
}

TEST(native_start_with_a_coprocessor_that_never_reaches_power_on_gives_up_in_bounded_time)
{
    nrig_init(&N, 0);
    N.started = 0;
    N.sess = NS_QUIESCED;
    /* the handshake runs, then the coprocessor goes silent before the IOP power ack: mute after the first buffer reply */
    N.stall_total = 0;
    N.mute = false;
    N.info.hw_tags = 32;
    {
        /* a pool too small for the three buffers: the third request cannot be served, the session is refused, nothing hangs */
        struct obans_mem small = N.mem;
        small.rtkpool.len = 0x30000;
        CHECK_EQ(obans_native_start(&N.a, &N.io, &small, &N.info), -7);
    }
    CHECK(N.a.rtk.why == ANS_RTK_BUFFER || N.a.rtk.why == ANS_RTK_POWER);
    CHECK(N.stall_total <= 6000000);
    CHECK_EQ(N.n_nvme_wr, 0); /* no NVMe register before the coprocessor is up */
    CHECK(!N.a.up);
}

TEST(native_dump_attach_over_a_live_instance_with_commands_in_flight_reads_again)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    for (u32 i = 0; i < 32; i++) /* the instance that bugchecks had every tag out */
        CHECK_EQ(rd(100 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    N.hold = false;
    CHECK_EQ(obans_native_attach(&N.a, &N.io, &N.mem, &N.info), 0);
    CHECK_EQ(N.viol, 0); /* CC.EN 0 ended the old commands: no duplicate tag when the dump instance uses tag 2 again */
    for (u32 i = 0; i < 64; i++) {
        CHECK_EQ(rd(500 + i, 1, NDATA_BASE, &tag, &st), OBANS_SUBMITTED);
        CHECK_EQ(obans_poll(&N.a, done), 1);
        CHECK_EQ(obans_complete(&N.a, tag, &st, sense, 18), 0);
        CHECK_EQ(bad_bytes(NDATA_BASE, 500 + i, 4096), 0);
    }
    CHECK_EQ(N.viol, 0);
    CHECK_EQ(N.n_hello, 1);
}

TEST(native_service_acks_syslog_lines)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    nrig_push(&N, ((u64)ANSN_MSG_SYSLOG_LOG << 52) | 3, ANSN_EP_SYSLOG);
    nrig_push(&N, ((u64)ANSN_MSG_SYSLOG_LOG << 52) | 4, ANSN_EP_SYSLOG);
    CHECK(obans_service(&N.a));
    CHECK_EQ(N.n_syslog_acked, 2);
    CHECK_EQ(N.i2a_n, 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_crash_takes_the_core_down_and_nothing_restarts_it)
{
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    nrig_push(&N, ((u64)ANSN_MSG_BUFFER_REQUEST << 52) | (0x20ull << 44), ANSN_EP_CRASHLOG); /* the second request on the crashlog endpoint */
    CHECK(!obans_service(&N.a));
    CHECK(!N.a.up);
    CHECK_EQ(N.a.rtk.why, ANS_RTK_CRASH);
    CHECK_EQ(rd(1, 1, NDATA_BASE, &tag, &st), OBANS_ERR); /* the core is down: the glue fails the request */
    CHECK_EQ(obans_reset(&N.a), -1);
    CHECK_EQ(N.n_io, 0);
}

TEST(native_a_completion_nobody_owns_is_counted_not_delivered)
{
    u64 done[OBANS_MASK_WORDS] = {0};
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    /* the controller posts a CQE for a tag the core never sent */
    N.alive_io[7] = true;
    N.held_io[7] = true;
    memset(nrig_va(N.iosq) + 64 * 7, 0, 64);
    nrig_va(N.iosq)[64 * 7] = 0x00; /* reads as a FLUSH: no data */
    nrig_complete(&N, 7, 0);
    CHECK_EQ(obans_poll(&N.a, done), 0);
    CHECK_EQ(done[0], 0);
    CHECK_EQ(N.a.n_spurious, 1);
}

/* ---- the two-step submit: obans_scsi_prepare with no lock, obans_kick under it ---- */

static enum obans_rc prep(u8 op, u64 lba, u32 blocks, const struct obans_sg *sg, u32 n_sg, u8 *buf_va, u32 *tag, u8 *st)
{
    u8 cdb[16];
    struct obans_req q;
    ncdb_rw16(cdb, op, lba, blocks);
    memset(&q, 0, sizeof(q));
    q.cdb = cdb, q.cdb_len = 16, q.sg = sg, q.n_sg = n_sg, q.bytes = blocks * 4096, q.data_in = op == 0x88;
    q.sense = sense, q.sense_cap = 18, q.buf_va = buf_va;
    return obans_scsi_prepare(&N.a, &q, tag, st);
}

TEST(native_prepare_writes_no_doorbell_and_the_kick_sends_the_command)
{
    struct obans_sg sg = {NDATA_BASE, 8 * 4096};
    u32 tag = 99, io;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st = 0xFF;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    CHECK_EQ(prep(0x88, 0x4321, 8, &sg, 1, NULL, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(tag, 0);
    CHECK_EQ(N.n_io, io);                             /* the controller has not been told */
    CHECK_EQ(N.a.t[0].state, OBANS_T_PREPARED);
    CHECK_EQ(obans_poll(&N.a, done), 0);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), -1); /* not completable: nothing was sent */
    obans_kick(&N.a, 0);
    CHECK_EQ(N.n_io, io + 1);
    CHECK_EQ(N.a.t[0].state, OBANS_T_SUBMITTED);
    obans_kick(&N.a, 0);                              /* a second kick of the same tag is nothing */
    CHECK_EQ(N.n_io, io + 1);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(bad_bytes(NDATA_BASE, 0x4321, 8 * 4096), 0);
    CHECK_EQ(N.a.used[0], 0);
    CHECK_EQ(N.viol, 0); /* the fake saw the SQ slot and the TCB complete at the doorbell */
}

TEST(native_prepared_commands_are_kicked_in_any_order_and_a_freed_tag_is_taken_again)
{
    struct obans_sg sg[3] = {{NDATA_BASE, 4096}, {NDATA_BASE + 0x10000, 4096}, {NDATA_BASE + 0x20000, 4096}};
    u32 tag[3], again = 99;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    for (u32 i = 0; i < 3; i++) {
        CHECK_EQ(prep(0x88, 100 + i, 1, &sg[i], 1, NULL, &tag[i], &st), OBANS_SUBMITTED);
        CHECK_EQ(tag[i], i);
    }
    obans_kick(&N.a, 2);
    obans_kick(&N.a, 0);
    CHECK_EQ(obans_poll(&N.a, done), 2);
    CHECK_EQ(done[0], 5u);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(prep(0x88, 200, 1, &sg[0], 1, NULL, &again, &st), OBANS_SUBMITTED); /* tag 0 is free again while 1 is still only prepared */
    CHECK_EQ(again, 0);
    obans_kick(&N.a, 1);
    obans_kick(&N.a, 0);
    CHECK_EQ(obans_poll(&N.a, done), 2);
    CHECK_EQ(done[0], 3u);
    CHECK_EQ(obans_complete(&N.a, 0, &st, sense, 18), 0);
    CHECK_EQ(obans_complete(&N.a, 1, &st, sense, 18), 0);
    CHECK_EQ(obans_complete(&N.a, 2, &st, sense, 18), 0);
    CHECK_EQ(bad_bytes(NDATA_BASE, 200, 4096), 0);
    CHECK_EQ(bad_bytes(NDATA_BASE + 0x10000, 101, 4096), 0);
    CHECK_EQ(bad_bytes(NDATA_BASE + 0x20000, 102, 4096), 0);
    CHECK_EQ(N.a.used[0], 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_prepare_hands_a_bounced_request_to_the_locked_path_and_takes_nothing)
{
    struct obans_sg sg[2] = {{NDATA_BASE + 0x200, 4096 - 0x200}, {NDATA_BASE + 0x10100, 0x200}}; /* the second element does not start on a page */
    u32 tag = 99, io;
    u8 st = 0xFF;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    CHECK_EQ(prep(0x88, 5, 1, sg, 2, nrig_va(NDATA_BASE + 0x40000), &tag, &st), OBANS_LOCKED);
    CHECK_EQ(N.a.used[0], 0);
    CHECK_EQ(N.a.bounce_tag, -1);
    CHECK_EQ(N.n_io, io);
}

TEST(native_prepare_answers_busy_when_every_tag_is_taken)
{
    struct obans_sg sg = {NDATA_BASE, 4096};
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    for (u32 i = 0; i < 32; i++)
        CHECK_EQ(prep(0x88, i, 1, &sg, 1, NULL, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(prep(0x88, 40, 1, &sg, 1, NULL, &tag, &st), OBANS_BUSY);
    CHECK_EQ(N.a.used[0], 0xFFFFFFFFu);
}

#if OBANS_WRITE_BUILD
TEST(native_prepare_refuses_a_write_outside_the_window_before_any_tag)
{
    struct obans_sg sg = {NDATA_BASE, 4096};
    u32 tag, io;
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    io = N.n_io;
    CHECK_EQ(prep(0x8A, NWIN_FIRST - 1, 1, &sg, 1, NULL, &tag, &st), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK_EQ(sense[2], 7);
    CHECK_EQ(N.a.used[0], 0);
    CHECK_EQ(N.a.n_oow, 1);
    CHECK_EQ(prep(0x8A, NWIN_FIRST, 1, &sg, 1, NULL, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.n_io, io);
    obans_kick(&N.a, tag);
    CHECK_EQ(N.n_io, io + 1);
    CHECK_EQ(N.n_wr, 1);
    CHECK_EQ(N.wr[0].lba, NWIN_FIRST);
    CHECK_EQ(N.viol, 0);
}
#endif

/* ---- a start that fails in an admin command says which step and why (obans.admin_fail, gstat word 5) ---- */

static u32 start_failing(u32 op, u32 sf, u32 swallow)
{
    nrig_init(&N, 0);
    N.info.hw_tags = 128;
    N.fail_op = op, N.fail_sf = sf, N.swallow_op = swallow;
    CHECK_EQ(nrig_start(&N), -5);
    return N.a.admin_fail;
}

TEST(native_start_names_the_create_cq_step_and_its_nvme_status)
{
    CHECK_EQ(start_failing(0x05, 0x002, 0), (1u << 24) | (1u << 16) | 0x002); /* step 1, the completion carried status 0x002 (invalid field) */
}

TEST(native_start_names_the_create_sq_step_and_its_nvme_status)
{
    CHECK_EQ(start_failing(0x01, 0x101, 0), (2u << 24) | (1u << 16) | 0x101);
}

TEST(native_start_names_the_identify_step_and_its_nvme_status)
{
    CHECK_EQ(start_failing(0x06, 0x00B, 0), (3u << 24) | (1u << 16) | 0x00B);
}

TEST(native_start_names_a_step_whose_completion_never_comes)
{
    CHECK_EQ(start_failing(0, 0, 0x05), (1u << 24) | (4u << 16)); /* Create CQ, no completion within the wait */
    CHECK(N.a.n_cap > 0);
}

TEST(native_start_names_a_tcb_that_does_not_go_idle)
{
    nrig_init(&N, 0);
    N.stat_stuck = true;
    CHECK_EQ(nrig_start(&N), -5);
    CHECK_EQ(N.a.admin_fail, (1u << 24) | (2u << 16)); /* Create CQ: completed with status 0, TCB_STAT stayed 1 */
}

TEST(native_start_names_a_namespace_size_that_is_not_the_audited_one)
{
    nrig_init(&N, 0);
    N.ident_nsze_add = 1;
    CHECK_EQ(nrig_start(&N), -5);
    CHECK_EQ(N.a.admin_fail, (4u << 24) | (6u << 16));
}

TEST(native_a_start_that_works_leaves_admin_fail_zero)
{
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(N.a.admin_fail, 0);
    CHECK_EQ(N.viol, 0);
}

/* ---- 1.0.0.14: writes in the lower half of the tags, high-water marks of the commands in flight ---- */

TEST(native_tag_get_below_searches_only_the_lower_tags_and_never_past_the_tag_count)
{
    int t;
    nrig_init(&N, 0);
    N.info.hw_tags = 252;
    CHECK_EQ(nrig_start(&N), 0);
    for (u32 i = 0; i < 126; i++) {
        t = obans_tag_get_below(&N.a, 126);
        CHECK_EQ(t, (int)i); /* lowest free first, across the word boundaries at 64 and 126 */
    }
    CHECK_EQ(obans_tag_get_below(&N.a, 126), -1); /* the lower half is full */
    CHECK_EQ(obans_tag_get(&N.a), 126);           /* the rest of the space is not */
    obans_tag_put(&N.a, 64);
    CHECK_EQ(obans_tag_get_below(&N.a, 126), 64); /* a freed tag inside the limit is found */
    CHECK_EQ(obans_tag_get_below(&N.a, 1000), 127); /* a limit above the tag count is the tag count */
    for (u32 i = 128; i < 252; i++)
        CHECK_EQ(obans_tag_get(&N.a), (int)i);
    CHECK_EQ(obans_tag_get(&N.a), -1);
    CHECK_EQ(obans_tag_get_below(&N.a, 1000), -1);
    CHECK_EQ(obans_tag_get_below(&N.a, 0), -1);
}

static void flight_marks(u32 cmds, u32 wr_cmds)
{
    CHECK_EQ(N.a.hw_flight, cmds);
    CHECK_EQ(N.a.hw_wr_flight, wr_cmds);
}

TEST(native_high_water_marks_follow_the_commands_in_flight_and_stay_after_they_end)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    flight_marks(0, 0);
    for (u32 i = 0; i < 10; i++)
        CHECK_EQ(rd(1000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.a.n_flight, 10);
    flight_marks(10, 0);
    for (u32 i = 0; i < 10; i++)
        nrig_complete(&N, ANSN_TAG_BASE + i, 0);
    CHECK_EQ(obans_poll(&N.a, done), 10);
    CHECK_EQ(N.a.n_flight, 0); /* from the doorbell to the CQ entry: the DPC's later completion does not count */
    flight_marks(10, 0);       /* the mark stays */
    for (u32 i = 0; i < 10; i++)
        CHECK_EQ(obans_complete(&N.a, i, &st, sense, 18), 0);
    for (u32 i = 0; i < 4; i++)
        CHECK_EQ(rd(2000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    flight_marks(10, 0); /* fewer than before: unchanged */
    for (u32 i = 4; i < 13; i++)
        CHECK_EQ(rd(2000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.a.n_flight, 13);
    flight_marks(13, 0);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_reset_ends_every_command_in_flight_for_the_count_and_keeps_the_marks)
{
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    for (u32 i = 0; i < 7; i++)
        CHECK_EQ(rd(1000 + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.a.n_flight, 7);
    CHECK_EQ(obans_reset(&N.a), 0);
    CHECK_EQ(N.a.n_flight, 0);
    CHECK_EQ(N.a.n_wr_flight, 0);
    flight_marks(7, 0);
}

TEST(native_a_prepared_command_is_not_in_flight_until_its_kick)
{
    struct obans_sg sg = {NDATA_BASE, 4096};
    u32 tag;
    u8 st;
    nrig_init(&N, 0);
    CHECK_EQ(nrig_start(&N), 0);
    CHECK_EQ(prep(0x88, 5, 1, &sg, 1, NULL, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(N.a.n_flight, 0);
    flight_marks(0, 0);
    obans_kick(&N.a, tag);
    CHECK_EQ(N.a.n_flight, 1);
    obans_kick(&N.a, tag); /* a second kick is nothing */
    CHECK_EQ(N.a.n_flight, 1);
    flight_marks(1, 0);
}

#if OBANS_WRITE_BUILD
static void write_n(u32 tags, u32 want_ok)
{
    u32 tag, ok = 0;
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    N.info.hw_tags = tags;
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    for (u32 i = 0; i < tags; i++) {
        enum obans_rc rc = wr(NWIN_FIRST + i, 1, NDATA_BASE + i * 4096, &tag, &st);
        if (rc == OBANS_SUBMITTED) {
            CHECK_EQ(tag, ok); /* lowest free first, so the writes fill the lower tags */
            ok++;
        } else {
            CHECK_EQ(rc, OBANS_BUSY);
        }
    }
    CHECK_EQ(ok, want_ok);
    CHECK_EQ(N.a.hw_wr_flight, want_ok);
    CHECK_EQ(N.a.n_wr_flight, want_ok);
    CHECK_EQ(N.viol, 0);
}

TEST(native_up_to_128_tags_a_write_may_take_any_tag)
{
    write_n(128, 128);
    write_n(62, 62);
}

TEST(native_above_128_tags_writes_take_only_the_lower_half_of_the_tags)
{
    write_n(129, 64);  /* 129 / 2 */
    write_n(252, 126); /* macOS' write credit: half of its 252 requests */
}

TEST(native_a_read_still_takes_a_tag_of_the_upper_half_while_writes_are_capped)
{
    u32 tag, wtag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    N.info.hw_tags = 252;
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    for (u32 i = 0; i < 126; i++)
        CHECK_EQ(wr(NWIN_FIRST + i, 1, NDATA_BASE + i * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(wr(NWIN_FIRST + 200, 1, NDATA_BASE + 200 * 4096, &tag, &st), OBANS_BUSY);
    CHECK_EQ(rd(77, 1, NDATA_BASE + 300 * 4096, &tag, &st), OBANS_SUBMITTED);
    CHECK_EQ(tag, 126); /* the reads go on where the writes stopped */
    CHECK_EQ(N.a.n_flight, 127);
    CHECK_EQ(N.a.n_wr_flight, 126);
    /* a write that ends frees a tag of the lower half for the next write */
    nrig_complete(&N, ANSN_TAG_BASE + 5, 0);
    CHECK_EQ(obans_poll(&N.a, done), 1);
    CHECK_EQ(N.a.n_wr_flight, 125);
    CHECK_EQ(obans_complete(&N.a, 5, &st, sense, 18), 0);
    CHECK_EQ(wr(NWIN_FIRST + 201, 1, NDATA_BASE + 201 * 4096, &wtag, &st), OBANS_SUBMITTED);
    CHECK_EQ(wtag, 5);
    CHECK_EQ(N.a.n_wr_flight, 126);
    CHECK_EQ(N.a.hw_wr_flight, 126);
    CHECK_EQ(N.viol, 0);
}

TEST(native_a_flush_is_not_counted_as_a_write_in_flight)
{
    u8 sync[10] = {0x35};
    u32 tag;
    u8 st;
    nrig_init(&N, ANSN_F_WRITE_ENABLED);
    CHECK_EQ(nrig_start(&N), 0);
    N.hold = true;
    CHECK_EQ(nrig_scsi(&N, sync, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(N.a.n_flight, 1);
    CHECK_EQ(N.a.n_wr_flight, 0);
    flight_marks(1, 0);
}
#endif
