// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The "ichprobe" reply: one line per row, name, result and detail. The rows are produced by the
 * hardware probe; only the pure register model and the formatter are
 * host-tested. The expected LR/VMCR/SGI values are the plan's pinned encodings, hand-composed. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "el2_guest.h" /* EL2_RUN_ERR_BOUND and ICH_PROBE_WFI_MARKER: the run-return ABI under test */
#include "ich_probe.h"

TEST(ichprobe_lr_pending_encodes_state_group_eoi_priority_and_intid) {
    /* INTID 30, priority 0x80, Group 1, EOI, state Pending: 0x508002000000001e */
    CHECK_EQ(ich_probe_lr_pending(30, 0x80, true),
             (1ULL << 62) | BIT(60) | BIT(41) | (0x80ULL << 48) | 30);
    CHECK_EQ(ich_probe_lr_pending(30, 0x80, true), 0x508002000000001eULL);
    /* without the optional EOI the bit is clear */
    CHECK_EQ(ich_probe_lr_pending(30, 0x80, false),
             (1ULL << 62) | BIT(60) | (0x80ULL << 48) | 30);
}

TEST(ichprobe_lr_state_is_bits_63_62_pending_one_active_two) {
    u64 lr = ich_probe_lr_pending(30, 0x80, true);

    CHECK_EQ(ich_probe_lr_state(lr), 1); /* Pending */
    CHECK_EQ(ich_probe_lr_state(2ULL << 62), 2); /* Active */
    CHECK_EQ(ich_probe_lr_state(3ULL << 62), 3); /* Pending and active */
    CHECK_EQ(ich_probe_lr_state(0), 0); /* Invalid */
}

TEST(ichprobe_vmcr_sets_veng1_and_vpmr) {
    CHECK_EQ(ich_probe_vmcr(0xf0), BIT(1) | (0xf0ULL << 24));
    CHECK_EQ(ich_probe_vmcr(0xf0), 0xf0000002ULL);
    CHECK_EQ(ich_probe_vmcr(0), BIT(1));
}

TEST(ichprobe_vmcr_vpmr_reads_back_the_priority) {
    CHECK_EQ(ich_probe_vmcr_vpmr(ich_probe_vmcr(0xf0)), 0xf0);
    CHECK_EQ(ich_probe_vmcr_vpmr(ich_probe_vmcr(0)), 0);
}

TEST(ichprobe_initial_vmcr_unmasks_the_row_priority) {
    /* the harness installs this VMCR around every row: VENG1 with VPMR 0xf0, so a priority-0x80
     * LR passes the virtual priority mask (VPMR 0 masks every interrupt and IAR1 reads 1023) */
    CHECK_EQ(ich_probe_initial_vmcr(), BIT(1) | (0xf0ULL << 24));
    CHECK_EQ(ich_probe_initial_vmcr(), 0xf0000002ULL);
    CHECK_EQ(ich_probe_vmcr_vpmr(ich_probe_initial_vmcr()), 0xf0);
    CHECK(ich_probe_vmcr_vpmr(ich_probe_initial_vmcr()) > 0x80);
}

TEST(ichprobe_sgi1r_targets_the_boot_core_affinity) {
    /* MPIDR_EL1 0x80040000: Aff0 = 0, Aff1 = 0, Aff2 = 4, Aff3 = 0; INTID 1 */
    u64 out = 0;

    CHECK(ich_probe_sgi1r(0x80040000, 1, &out));
    CHECK_EQ(out, (4ULL << 32) | (1ULL << 24) | 1);
    CHECK_EQ(out, 0x401000001ULL);
    CHECK_EQ((out >> 32) & 0xff, 4);  /* Aff2 */
    CHECK_EQ((out >> 16) & 0xff, 0);  /* Aff1 */
    CHECK_EQ(out & 0xffff, 1);        /* TargetList */
    CHECK_EQ((out >> 48) & 0xff, 0);  /* Aff3 */
    /* Aff0 selects the target-list bit: the second boot-cluster core is bit 1 */
    CHECK(ich_probe_sgi1r(0x80040001, 15, &out));
    CHECK_EQ(out, (4ULL << 32) | (15ULL << 24) | 2);
}

TEST(ichprobe_sgi1r_rejects_what_the_target_list_cannot_name) {
    u64 out = 0xdeadbeef;

    /* INTID above the SGI range */
    CHECK(!ich_probe_sgi1r(0x80040000, 16, &out));
    /* Aff0 above the 16 target-list bits */
    CHECK(!ich_probe_sgi1r(0x80040010, 1, &out));
    /* a nonzero Aff3 is not routable on this implementation (spec 6.2) */
    CHECK(!ich_probe_sgi1r(0x80040000 | (1ULL << 32), 1, &out));
    /* a rejection leaves the caller's value alone */
    CHECK_EQ(out, 0xdeadbeefULL);
}

TEST(ichprobe_rows_are_the_documented_list) {
    char names[256] = "";

    for (u32 i = 0; i < ICH_PROBE_NROWS; i++) {
        strcat(names, i ? " " : "");
        strcat(names, ich_probe_rows[i]);
    }
    CHECK_EQ(ICH_PROBE_NROWS, 7);
    CHECK_STR(names, "ich-hcr-rw ich-lr-iar ich-eoi-maint ich-pmr-vmcr ich-sgi-self ich-tall1-iar "
                     "ich-cntp-fiq");
}

TEST(ichprobe_rows_print_name_result_and_detail) {
    const struct ich_probe_row t[] = {
        {"ich-hcr-rw", EL1PROBE_OK, "hcr=0x3c01"},
        {"ich-lr-iar", EL1PROBE_OK, "iar=30 lr=0x4000000000000000"},
        {"ich-eoi-maint", EL1PROBE_OK, "maintenance=0 misr=0x0"},
        {"ich-pmr-vmcr", EL1PROBE_FAIL, "pmr=0xf0 vpmr=0x0"},
        {"ich-sgi-self", EL1PROBE_UNDEF, ""},
        {"ich-tall1-iar", EL1PROBE_FAIL, "iar=0x3ff ec=0x18"},
        {"ich-cntp-fiq", EL1PROBE_OK, "cntp=1 other=0"},
    };
    char buf[512];

    ich_probe_format(buf, sizeof buf, t, 7);
    CHECK_STR(buf, "ich-hcr-rw OK hcr=0x3c01\n"
                   "ich-lr-iar OK iar=30 lr=0x4000000000000000\n"
                   "ich-eoi-maint OK maintenance=0 misr=0x0\n"
                   "ich-pmr-vmcr FAIL pmr=0xf0 vpmr=0x0\n"
                   "ich-sgi-self UNDEF\n"
                   "ich-tall1-iar FAIL iar=0x3ff ec=0x18\n"
                   "ich-cntp-fiq OK cntp=1 other=0");
}

TEST(ichprobe_eoi_row_prints_a_zero_maintenance_verbatim) {
    const struct ich_probe_row t[] = {{"ich-eoi-maint", EL1PROBE_OK, "maintenance=0"}};
    char buf[128];

    ich_probe_format(buf, sizeof buf, t, 1);
    CHECK_STR(buf, "ich-eoi-maint OK maintenance=0");
}

TEST(ichprobe_format_truncates_cleanly_at_max) {
    const struct ich_probe_row t[] = {
        {"ich-hcr-rw", EL1PROBE_OK, "hcr=0x3c01"},
        {"ich-lr-iar", EL1PROBE_OK, "iar=30"},
    };
    char buf[16];
    u32 len = ich_probe_format(buf, sizeof buf, t, 2);

    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK_STR(buf, "ich-hcr-rw OK h");
}

TEST(ichprobe_run_is_the_single_core_entry) {
    char buf[8] = {0};

    /* ich_probe_run is declared in ich_probe.h with the single-core signature, independently of the
     * SMP entry of the SMP probe (that one is its own monitor command); on the host there is no EL2
     * harness behind it, so the stub refuses the run. */
    CHECK_EQ(ich_probe_run(buf, sizeof buf), -1);
    CHECK_EQ(buf[0], 0);
}

TEST(ichprobe_eoi_row_carries_raw_misr_lr_and_hcr_evidence_untruncated) {
    const struct ich_probe_row t[] = {{"ich-eoi-maint", EL1PROBE_OK,
                                       "maint=0 misr=0x0 eoi=0 lr_pre=0x508002000000001e "
                                       "lr_post=0x0 hcr=0x8000001"}};
    char buf[256];

    ich_probe_format(buf, sizeof buf, t, 1);
    CHECK_STR(buf, "ich-eoi-maint OK maint=0 misr=0x0 eoi=0 lr_pre=0x508002000000001e lr_post=0x0 "
                   "hcr=0x8000001");
}

TEST(ichprobe_full_report_with_raw_trap_and_timer_values_fits_the_mailbox) {
    const struct ich_probe_row t[ICH_PROBE_NROWS] = {
        {"ich-hcr-rw", EL1PROBE_OK, "hcr=0x3c01 tdir=0x4000"},
        {"ich-lr-iar", EL1PROBE_OK,
         "iar=30 lr_pre=0x500080000000001e lr_post=0x800080000000001e elrsr=0xfc "
         "vmcr=0xf0000002 vpmr=0xf0"},
        {"ich-eoi-maint", EL1PROBE_OK,
         "maint=1 misr=0x1 eoi=1 lr_pre=0x508002000000001e lr_post=0x0 hcr=0x8000021 "
         "vmcr=0xf0000002 vpmr=0xf0"},
        {"ich-pmr-vmcr", EL1PROBE_OK, "pmr=0xf0 vpmr=0xf0"},
        {"ich-sgi-self", EL1PROBE_OK, "esr=0x3e120005 lr=0x0"},
        {"ich-tall1-iar", EL1PROBE_OK,
         "ec=0x18 iss=0xe0001001 esr=0x3e120001 lr_post=0x500080000000001e"},
        {"ich-cntp-fiq", EL1PROBE_OK,
         "class_ok=1 class=0x4 cntp=1 cntv=0 cnthp=0 maint=0 ipi=0 other=0"},
    };
    char buf[sizeof((struct dbg_mbox *)0)->rsp_text];
    u32 len;

    len = ich_probe_format(buf, sizeof buf, t, ICH_PROBE_NROWS);
    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    /* the IAR/EOI rows carry the installed VMCR/VPMR raw, so a masked-by-configuration result
     * cannot read as a hardware failure */
    CHECK(strstr(buf, "ich-lr-iar OK iar=30 lr_pre=0x500080000000001e lr_post=0x800080000000001e "
                      "elrsr=0xfc vmcr=0xf0000002 vpmr=0xf0"));
    CHECK(strstr(buf, "ich-eoi-maint OK maint=1 misr=0x1 eoi=1"));
    CHECK(strstr(buf, "vmcr=0xf0000002 vpmr=0xf0"));
    CHECK(strstr(buf, "ich-cntp-fiq OK class_ok=1 class=0x4 cntp=1"));
}

TEST(ichprobe_full_report_with_maxed_details_fits_the_mailbox) {
    char detail[sizeof ((struct ich_probe_row *)0)->detail];
    struct ich_probe_row t[ICH_PROBE_NROWS];
    char buf[sizeof((struct dbg_mbox *)0)->rsp_text];
    u32 len;

    memset(detail, 'x', sizeof detail - 1);
    detail[sizeof detail - 1] = 0;
    for (u32 i = 0; i < ICH_PROBE_NROWS; i++)
        t[i] = (struct ich_probe_row){.name = ich_probe_rows[i], .result = EL1PROBE_OK,
                                      .detail = ""};
    memcpy(t[0].detail, detail, sizeof t[0].detail);
    memcpy(t[3].detail, detail, sizeof t[3].detail);
    memcpy(t[6].detail, detail, sizeof t[6].detail);

    len = ich_probe_format(buf, sizeof buf, t, ICH_PROBE_NROWS);
    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK(strstr(buf, "ich-cntp-fiq OK "));
}

TEST(ichprobe_smp_rows_carry_raw_ipi_misr_timer_and_class_evidence) {
    /* the two rows of "ichprobe smp": the no-IPI row bounds out at the CNTHP bound
     * (ret carries EL2_RUN_ERR_BOUND raw) and the doorbell row returns the WFI forward-progress
     * marker with exactly one acknowledged IPI; both print the raw IPI status, MISR, every source
     * count and the FIQ class register, so a maintenance or timer source cannot masquerade as the
     * doorbell */
    const struct ich_probe_row t[] = {
        {"ich-ipi-bound", EL1PROBE_OK,
         "ret=0xe12e000000000101 esr=0x0 elr=0x0 hpfar=0x0 ipi_sr=0x0 misr=0x0 class_ok=1 "
         "class=0x4 ready=0 cntp=0 cntv=0 cnthp=1 maint=0 ipi=0 other=0"},
        {"ich-ipi-doorbell", EL1PROBE_OK,
         "ret=0x51 esr=0x0 elr=0x0 hpfar=0x0 ipi_sr=0x0 misr=0x0 class_ok=1 class=0x4 ready=1 "
         "cntp=0 cntv=0 cnthp=0 maint=0 ipi=1 other=0"},
    };
    char buf[768];

    ich_probe_format(buf, sizeof buf, t, 2);
    CHECK(strstr(buf, "ich-ipi-bound OK ret=0xe12e000000000101 esr=0x0 elr=0x0"));
    CHECK(strstr(buf, "hpfar=0x0 ipi_sr=0x0 misr=0x0 class_ok=1 class=0x4"));
    CHECK(strstr(buf, "cntp=0 cntv=0 cnthp=1 maint=0 ipi=0 other=0"));
    CHECK(strstr(buf, "ich-ipi-doorbell OK ret=0x51"));
    CHECK(strstr(buf, "class=0x4 ready=1"));
    CHECK(strstr(buf, "cnthp=0 maint=0 ipi=1 other=0"));
}

TEST(ichprobe_smp_report_with_maxed_details_fits_the_mailbox) {
    char detail[sizeof ((struct ich_probe_row *)0)->detail];
    const struct ich_probe_row names[] = {{"ich-ipi-bound", EL1PROBE_OK, ""},
                                          {"ich-ipi-doorbell", EL1PROBE_OK, ""}};
    struct ich_probe_row t[2];
    char buf[sizeof((struct dbg_mbox *)0)->rsp_text];
    u32 len;

    memset(detail, 'x', sizeof detail - 1);
    detail[sizeof detail - 1] = 0;
    for (u32 i = 0; i < 2; i++)
        t[i] = (struct ich_probe_row){.name = names[i].name, .result = EL1PROBE_OK};
    memcpy(t[0].detail, detail, sizeof t[0].detail);
    memcpy(t[1].detail, detail, sizeof t[1].detail);

    len = ich_probe_format(buf, sizeof buf, t, 2);
    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
    CHECK(strstr(buf, "ich-ipi-doorbell OK "));
}

TEST(ichprobe_smp_is_its_own_entry) {
    char buf[8] = {0};

    /* ich_probe_smp is declared in ich_probe.h with its own signature, independently of the
     * single-core ich_probe_run; on the host there is no EL2 harness or SMP behind it, so the
     * stub refuses the run like the single-core one */
    CHECK_EQ(ich_probe_smp(-1, buf, sizeof buf), -1);
    CHECK_EQ(ich_probe_smp(3, buf, sizeof buf), -1);
    CHECK_EQ(buf[0], 0);
}

TEST(ichprobe_doorbell_ok_requires_exactly_one_ipi_and_no_other_source) {
    /* the run-4 doorbell row: the WFI marker behind one acknowledged IPI, nothing else */
    struct ich_probe_seen s = {.ret = ICH_PROBE_WFI_MARKER, .ipi = 1};

    CHECK(ich_probe_doorbell_ok(true, &s));
    /* an unidentified FIQ alongside the IPI must fail the row, not pass silently */
    s.other = 1;
    CHECK(!ich_probe_doorbell_ok(true, &s));
    s.other = 0;
    s.ipi = 2;
    CHECK(!ich_probe_doorbell_ok(true, &s));
    s.ipi = 1;
    s.maint = 1;
    CHECK(!ich_probe_doorbell_ok(true, &s));
    s.maint = 0;
    s.cntp = 1;
    CHECK(!ich_probe_doorbell_ok(true, &s));
    s.cntp = 0;
    s.cntv = 1;
    CHECK(!ich_probe_doorbell_ok(true, &s));
    s.cntv = 0;
    CHECK(!ich_probe_doorbell_ok(false, &s)); /* the guest never published ready */
    s.ret = EL2_RUN_ERR_UNEXPECTED;
    CHECK(!ich_probe_doorbell_ok(true, &s)); /* the guest died instead of resuming */
}

TEST(ichprobe_bound_ok_requires_the_cnthp_bound_and_nothing_else) {
    /* the run-4 no-IPI row: termination exactly at the CNTHP bound, ipi/maint/other zero */
    struct ich_probe_seen s = {.ret = EL2_RUN_ERR_BOUND, .cnthp = 1};

    CHECK(ich_probe_bound_ok(&s));
    /* the bound never fired (a guest that died early is not a bounded WFI) */
    s.cnthp = 0;
    CHECK(!ich_probe_bound_ok(&s));
    s.cnthp = 1;
    s.other = 1;
    CHECK(!ich_probe_bound_ok(&s));
    s.other = 0;
    s.ipi = 1;
    CHECK(!ich_probe_bound_ok(&s));
    s.ipi = 0;
    s.maint = 1;
    CHECK(!ich_probe_bound_ok(&s));
    s.maint = 0;
    s.ret = ICH_PROBE_WFI_MARKER;
    CHECK(!ich_probe_bound_ok(&s));
}

TEST(ichprobe_format_with_max_zero_writes_nothing) {
    const struct ich_probe_row t[] = {{"ich-hcr-rw", EL1PROBE_OK, "hcr=0x3c01"}};
    char sentinel = (char)0x7f;
    u32 len = ich_probe_format(&sentinel, 0, t, 1);

    CHECK_EQ(len, 0);
    CHECK_EQ(sentinel, (char)0x7f); /* a zero-sized buffer must not take even the NUL */
}

/* ---- the target of "ichprobe smp [cpu]" ---- */

#define SMP_N 8

static void smp_cpus(struct ich_probe_smp_cpu c[SMP_N])
{
    for (u32 i = 0; i < SMP_N; i++)
        c[i] = (struct ich_probe_smp_cpu){.valid = true, .alive = true};
}

TEST(ichprobe_smp_without_a_cpu_takes_the_first_alive_free_core) {
    struct ich_probe_smp_cpu c[SMP_N];
    char why[96] = "";

    smp_cpus(c);
    CHECK_EQ(ich_probe_smp_pick(-1, 0, c, SMP_N, why, sizeof why), 1);
    c[1].held = true; /* the debug or service core */
    c[2].alive = false;
    c[3].valid = false;
    CHECK_EQ(ich_probe_smp_pick(-1, 0, c, SMP_N, why, sizeof why), 4);
    CHECK_EQ(ich_probe_smp_pick(-1, 1, c, SMP_N, why, sizeof why), 0); /* the boot core is not the target */
    for (u32 i = 4; i < SMP_N; i++)
        c[i].alive = false;
    CHECK_EQ(ich_probe_smp_pick(-1, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(strstr(why, "no alive valid non-boot non-held CPU"));
}

TEST(ichprobe_smp_takes_an_explicit_cpu_that_passes_the_checks) {
    struct ich_probe_smp_cpu c[SMP_N];
    char why[96] = "";

    smp_cpus(c);
    CHECK_EQ(ich_probe_smp_pick(5, 0, c, SMP_N, why, sizeof why), 5);
    CHECK_EQ(ich_probe_smp_pick(1, 0, c, SMP_N, why, sizeof why), 1);
    CHECK_EQ(ich_probe_smp_pick(0, 1, c, SMP_N, why, sizeof why), 0);
}

TEST(ichprobe_smp_refuses_an_explicit_cpu_that_is_held_dead_the_boot_core_or_unknown) {
    struct ich_probe_smp_cpu c[SMP_N];
    char why[96];

    smp_cpus(c);
    c[3].held = true;
    c[4].alive = false;
    c[6].valid = false;
    c[6].alive = false;
    why[0] = 0;
    CHECK_EQ(ich_probe_smp_pick(3, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(!strcmp(why, "cpu3 is held (debug or service core)"));
    CHECK_EQ(ich_probe_smp_pick(4, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(!strcmp(why, "cpu4 is not alive"));
    CHECK_EQ(ich_probe_smp_pick(0, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(!strcmp(why, "cpu0 is the main core"));
    CHECK_EQ(ich_probe_smp_pick(6, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(!strcmp(why, "cpu6 does not exist"));
    CHECK_EQ(ich_probe_smp_pick(SMP_N, 0, c, SMP_N, why, sizeof why), -1);
    CHECK(!strcmp(why, "cpu8 does not exist"));
}

TEST(ichprobe_smp_refusal_is_two_undef_rows) {
    char buf[256];
    u32 len = ich_probe_smp_refusal(buf, sizeof buf, "cpu3 is held (debug or service core)");

    CHECK_EQ(len, strlen(buf));
    CHECK(!strcmp(buf, "ich-ipi-bound UNDEF cpu3 is held (debug or service core)\n"
                       "ich-ipi-doorbell UNDEF cpu3 is held (debug or service core)"));
}

TEST(ichprobe_smp_tail_keeps_splits_retry_and_appends_the_vcpu_record) {
    char buf[128] = "head";
    u32 len = ich_probe_smp_tail(buf, sizeof buf, 4, 1, 2, 3, 0x10005273000ULL, 0x82000006ULL);

    CHECK_EQ(len, strlen(buf));
    /* the old text, byte for byte, then the target vCPU's own split count and the last split */
    CHECK(!strcmp(buf, "head splits=1 retry=2 vsplits=3 ipa=0x10005273000 esr=0x82000006"));
    CHECK(strstr(buf, " splits=1 retry=2"));
}

TEST(ichprobe_smp_tail_is_cut_to_the_buffer) {
    char buf[16] = "head";
    u32 len = ich_probe_smp_tail(buf, sizeof buf, 4, 1, 2, 3, 4, 5);

    CHECK_EQ(len, strlen(buf));
    CHECK(len < sizeof buf);
}
