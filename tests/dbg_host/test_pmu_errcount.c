// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* pmu_errcount_core.c: which ADT node is the primary SPMI PMU (a synthetic ADT shaped like the M5 Pro's, the variations that must refuse, and the real runtime
 * ADT of the M5 Pro, OPENBOOT_RUNTIME_ADT, default <repo>/out/adt.runtime.bin, SKIP without it), and the read, write and
 * read-back of the counter over a fake bus. The SPMI driver and the stable points are hardware glue (pmu_errcount.c): proven on the hardware, not here. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "pmu_errcount.h"

extern u32 adt_shim_size;
void *adt;

/* ---- a tiny ADT builder: node(name, extra properties, children), then its properties, then its children, in that order ---- */

static u8 blob[16384];
static u32 blen;

static void w32(u32 v)
{
    memcpy(blob + blen, &v, 4);
    blen += 4;
}

static void prop(const char *name, const void *val, u32 len)
{
    char nm[32] = {0};

    snprintf(nm, sizeof nm, "%s", name);
    memcpy(blob + blen, nm, 32);
    blen += 32;
    w32(len);
    memcpy(blob + blen, val, len);
    blen += (len + 3) & ~3u;
}

static void prop_u32(const char *name, u32 v)
{
    prop(name, &v, 4);
}

static void prop_str(const char *name, const char *s)
{
    prop(name, s, (u32)strlen(s) + 1);
}

static void node(const char *name, u32 nprops, u32 nkids)
{
    w32(nprops + 1);
    w32(nkids);
    prop_str("name", name);
}

static void begin(void)
{
    memset(blob, 0, sizeof blob);
    blen = 0;
}

static const u8 reg_e[24] = {0x0e, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}; /* the M5 Pro PMU's reg: SID 0xe */

static void pmu_node(const char *name, const char *compat, int primary, int scrpad, u32 sid)
{
    u8 reg[24];
    u32 nprops = 2 + (primary >= 0) + (scrpad >= 0);

    memcpy(reg, reg_e, sizeof reg);
    memcpy(reg, &sid, 4);
    node(name, nprops, 0);
    prop("compatible", compat, (u32)strlen(compat) + 1 + (u32)strlen(compat + strlen(compat) + 1) + 1); /* two NUL-separated strings */
    prop("reg", reg, sizeof reg);
    if (primary >= 0)
        prop_u32("is-primary", (u32)primary);
    if (scrpad >= 0)
        prop_u32("info-leg_scrpad", (u32)scrpad);
}

#define SPMI2 "pmu,spmi\0pmu,abbey"
#define MOSQ  "pmu,spmi\0pmu,mosquito"

/* the M5 Pro's /arm-io, in its order: hpm2 on nub-spmi-a1, the primary abbeyL1 (with mosquito and btm) on nub-spmi0, abbeyF1 and abbeyF2 (not primary) */
static void m5_arm_io(void)
{
    node("arm-io", 0, 4);
    node("nub-spmi-a1", 0, 1);
    pmu_node("hpm2", "usbc,sn201202x,spmi\0x", -1, -1, 0xc);
    node("nub-spmi0", 0, 3);
    pmu_node("spmi-abbeyL1", SPMI2, 1, 0xf800, 0xe);
    pmu_node("spmi-mosquitoM0", MOSQ, -1, -1, 9);
    pmu_node("btm", "btm\0x", -1, -1, 0xb);
    node("nub-spmi2", 0, 1);
    pmu_node("spmi-abbeyF1", SPMI2, -1, 0xf800, 0xe);
    node("nub-spmi3", 0, 1);
    pmu_node("spmi-abbeyF2", SPMI2, -1, 0xf800, 0xe);
}

static void root_with_arm_io(void (*arm_io)(void))
{
    begin();
    node("device-tree", 1, 1);
    prop_str("model", "Mac17,8");
    arm_io();
    adt_shim_size = blen;
}

static int sel(struct pmu_ec_target *t, char *why)
{
    memset(t, 0, sizeof *t);
    why[0] = 0;
    return pmu_ec_select(blob, t, why, 160);
}

TEST(m5_pro_shaped_adt_selects_the_abbeyL1_on_nub_spmi0_at_0xf802) {
    struct pmu_ec_target t;
    char why[160];

    root_with_arm_io(m5_arm_io);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_STR(t.bus, "nub-spmi0");
    CHECK_STR(t.node, "spmi-abbeyL1");
    CHECK_EQ(t.sid, 0xe);
    CHECK_EQ(t.scrpad, 0xf800);
    CHECK_EQ(t.addr, 0xf802);
}

static u8 *real_adt(void)
{
    const char *path = getenv("OPENBOOT_RUNTIME_ADT");
    FILE *f;
    u8 *b;
    long n;

    if (!path)
        path = "<repo>/out/adt.runtime.bin";
    f = fopen(path, "rb");
    if (!f) {
        printf("SKIP real ADT: %s not readable\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    adt_shim_size = (u32)n;
    return b;
}

TEST(real_m5_pro_runtime_adt_selects_the_same_node) {
    struct pmu_ec_target t = {0};
    char why[160] = "";
    u8 *a = real_adt();

    if (!a) {
        CHECK(1);
        return;
    }
    CHECK_EQ(pmu_ec_select(a, &t, why, sizeof why), 0);
    CHECK_STR(t.bus, "nub-spmi0");
    CHECK_STR(t.node, "spmi-abbeyL1");
    CHECK_EQ(t.sid, 0xe);
    CHECK_EQ(t.scrpad, 0xf800);
    CHECK_EQ(t.addr, 0xf802);
    free(a);
}

static void one_pmu(const char *compat, int primary, int scrpad, u32 sid)
{
    node("arm-io", 0, 1);
    node("nub-spmi0", 0, 1);
    pmu_node("spmi-x", compat, primary, scrpad, sid);
}
static void p_ok(void) { one_pmu(SPMI2, 1, 0xf800, 0xe); }
static void p_not_primary(void) { one_pmu(SPMI2, 0, 0xf800, 0xe); }
static void p_no_primary_prop(void) { one_pmu(SPMI2, -1, 0xf800, 0xe); }
static void p_primary_2(void) { one_pmu(SPMI2, 2, 0xf800, 0xe); }
static void p_no_scrpad(void) { one_pmu(SPMI2, 1, -1, 0xe); }
static void p_other_compat(void) { one_pmu("pmu,abbey\0pmu,spmi", 1, 0xf800, 0xe); } /* only compatible[0] counts, as in m1n1 */
static void p_d2422(void) { one_pmu("pmu,d2422\0x", 1, 0xf800, 0x3); }
static void p_d2449(void) { one_pmu("pmu,d2449\0x", 1, 0x1000, 0xf); }
static void p_sid_16(void) { one_pmu(SPMI2, 1, 0xf800, 0x10); }
static void p_scrpad_top(void) { one_pmu(SPMI2, 1, 0xfffd, 0xe); }
static void p_scrpad_past(void) { one_pmu(SPMI2, 1, 0xfffe, 0xe); }
static void p_compat_prefix_only(void) { one_pmu("pmu,spmi2\0x", 1, 0xf800, 0xe); } /* a longer string that starts with a family name is not that family */

#define REFUSES(fn, needle)                          \
    do {                                             \
        struct pmu_ec_target t;                      \
        char why[160];                               \
        root_with_arm_io(fn);                        \
        CHECK_EQ(sel(&t, why), -1);                  \
        CHECK(strstr(why, needle) != NULL);          \
        CHECK_EQ(t.addr, 0);                         \
        CHECK_EQ(t.node[0], 0);                      \
    } while (0)

TEST(a_primary_pmu_with_the_scratchpad_is_selected) {
    struct pmu_ec_target t;
    char why[160];

    root_with_arm_io(p_ok);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_EQ(t.addr, 0xf802);
    root_with_arm_io(p_d2422);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_EQ(t.sid, 3);
    root_with_arm_io(p_d2449);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_EQ(t.sid, 0xf);
    CHECK_EQ(t.addr, 0x1002);
    root_with_arm_io(p_scrpad_top);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_EQ(t.addr, 0xffff);
}

TEST(no_primary_is_refused_with_the_reason_and_the_target_untouched) {
    REFUSES(p_not_primary, "no primary SPMI PMU");
    REFUSES(p_no_primary_prop, "no primary SPMI PMU");
    REFUSES(p_primary_2, "no primary SPMI PMU");
    REFUSES(p_other_compat, "no primary SPMI PMU");
    REFUSES(p_compat_prefix_only, "no primary SPMI PMU");
}

TEST(a_primary_without_the_scratchpad_or_with_an_impossible_one_is_refused) {
    REFUSES(p_no_scrpad, "no info-leg_scrpad");
    REFUSES(p_scrpad_past, "info-leg_scrpad 0xfffe");
    REFUSES(p_sid_16, "not an SPMI slave id");
}

static void i2c_only(void)
{
    node("arm-io", 0, 2);
    node("i2c0", 0, 1);
    node("pmu", 1, 0);
    prop_str("compatible", "pmu,d2255");
    node("nub-spmi0", 0, 1);
    pmu_node("spmi-x", SPMI2, 0, 0xf800, 0xe);
}

TEST(a_pmu_on_i2c_is_refused_naming_the_bus) {
    REFUSES(i2c_only, "on i2c (i2c0/pmu)");
}

static void spmi_beats_i2c(void)
{
    node("arm-io", 0, 2);
    node("i2c0", 0, 1);
    node("pmu", 0, 0);
    node("spmi0", 0, 1);
    pmu_node("spmi-x", SPMI2, 1, 0xf800, 0xe);
}

TEST(an_spmi_primary_wins_over_an_i2c_pmu_and_spmi0_is_a_bus_name) {
    struct pmu_ec_target t;
    char why[160];

    root_with_arm_io(spmi_beats_i2c);
    CHECK_EQ(sel(&t, why), 0);
    CHECK_STR(t.bus, "spmi0");
}

static void wrong_bus(void)
{
    node("arm-io", 0, 1);
    node("uart0", 0, 1);
    pmu_node("spmi-x", SPMI2, 1, 0xf800, 0xe); /* looks primary, but not under an SPMI bus */
}

TEST(a_node_that_is_not_under_an_spmi_bus_is_not_a_pmu) {
    REFUSES(wrong_bus, "no primary SPMI PMU");
}

static void empty_arm_io(void) { node("arm-io", 0, 0); }

TEST(an_empty_arm_io_is_refused) {
    REFUSES(empty_arm_io, "no primary SPMI PMU");
}

TEST(no_arm_io_is_refused) {
    struct pmu_ec_target t;
    char why[160];

    begin();
    node("device-tree", 0, 0);
    adt_shim_size = blen;
    CHECK_EQ(sel(&t, why), -1);
    CHECK(strstr(why, "no /arm-io") != NULL);
}

TEST(the_reason_is_cut_to_the_buffer_and_always_terminated) {
    struct pmu_ec_target t;
    char why[16];

    root_with_arm_io(p_no_scrpad);
    memset(why, 'x', sizeof why);
    CHECK_EQ(pmu_ec_select(blob, &t, why, sizeof why), -1);
    CHECK_EQ(strlen(why), sizeof why - 1);
}

TEST(kernel_vbar_is_the_ttbr1_half) {
    CHECK(pmu_ec_kernel_vbar(0xfffff802baa36800ULL)); /* the Windows kernel's table of hardware-results.md */
    CHECK(pmu_ec_kernel_vbar(0xffff000000000000ULL));
    CHECK(pmu_ec_kernel_vbar(0xffffffffffffffffULL));
    CHECK(!pmu_ec_kernel_vbar(0x10110000800ULL));      /* the firmware's */
    CHECK(!pmu_ec_kernel_vbar(0x0000ffff00000000ULL));
    CHECK(!pmu_ec_kernel_vbar(0xfffe000000000000ULL));
    CHECK(!pmu_ec_kernel_vbar(0));
}

/* ---- the counter over a fake bus ---- */

struct bus {
    u8 reg;
    u32 addr;           /* the only register that exists */
    int read_fail;      /* the next n reads fail */
    int write_fail;     /* the next n writes fail */
    bool stuck;         /* a write is acknowledged and changes nothing */
    bool dead_after_write; /* every read after the first write fails */
    int reads, writes, pauses;
    u32 bad_addr;       /* an access to any other register */
    u32 written_val;
};

static int b_read(void *c, u32 addr, u8 *v)
{
    struct bus *b = c;

    b->reads++;
    if (addr != b->addr) {
        b->bad_addr++;
        return -1;
    }
    if (b->read_fail > 0 || (b->dead_after_write && b->writes)) {
        if (b->read_fail > 0)
            b->read_fail--;
        return -1;
    }
    *v = b->reg;
    return 0;
}

static int b_write(void *c, u32 addr, u8 v)
{
    struct bus *b = c;

    b->writes++;
    if (addr != b->addr) {
        b->bad_addr++;
        return -1;
    }
    if (b->write_fail > 0) {
        b->write_fail--;
        return -1;
    }
    b->written_val = v;
    if (!b->stuck)
        b->reg = v;
    return 0;
}

static void b_pause(void *c) { ((struct bus *)c)->pauses++; }

static struct pmu_ec_result run(struct bus *b)
{
    struct pmu_ec_ops ops = {b_read, b_write, b_pause, b};
    struct pmu_ec_result r;

    pmu_ec_reset(&ops, b->addr, &r);
    return r;
}

TEST(a_counter_of_three_is_read_written_zero_and_read_back) {
    struct bus b = {.reg = 3, .addr = 0xf802};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(r.before, 3);
    CHECK_EQ(r.after, 0);
    CHECK_EQ(b.reg, 0);
    CHECK_EQ(b.writes, 1);
    CHECK_EQ(b.reads, 2);
    CHECK_EQ(b.pauses, 0);
    CHECK_EQ(b.bad_addr, 0);
}

TEST(a_counter_that_is_already_zero_is_still_written) {
    struct bus b = {.reg = 0, .addr = 0xf802};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(r.before, 0);
    CHECK_EQ(b.writes, 1);
}

TEST(only_the_zero_byte_goes_to_the_counter_register) {
    struct bus b = {.reg = 0xff, .addr = 0xf802, .written_val = 0x55};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.before, 255);
    CHECK_EQ(b.written_val, 0);
    CHECK_EQ(b.bad_addr, 0);
}

TEST(a_failed_read_does_not_stop_the_reset_and_the_old_value_is_unread) {
    struct bus b = {.reg = 4, .addr = 0xf802, .read_fail = PMU_EC_TRIES}; /* every attempt of the first read fails, the read-back works */
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(r.before, -1);
    CHECK_EQ(r.after, 0);
    CHECK_EQ(b.writes, 1);
    CHECK_EQ(b.pauses, PMU_EC_TRIES);
}

TEST(a_read_that_succeeds_on_the_last_try_gives_the_value) {
    struct bus b = {.reg = 6, .addr = 0xf802, .read_fail = PMU_EC_TRIES - 1};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.before, 6);
    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(b.pauses, PMU_EC_TRIES - 1);
}

TEST(a_write_that_succeeds_on_the_last_try_resets) {
    struct bus b = {.reg = 2, .addr = 0xf802, .write_fail = PMU_EC_TRIES - 1};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(b.writes, PMU_EC_TRIES);
}

TEST(a_write_that_is_never_acknowledged_fails_without_a_read_back) {
    struct bus b = {.reg = 2, .addr = 0xf802, .write_fail = 100};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_WRITE_FAILED);
    CHECK_EQ(r.before, 2);
    CHECK_EQ(r.after, -1);
    CHECK_EQ(b.writes, PMU_EC_TRIES);
    CHECK_EQ(b.reads, 1); /* the old value only */
    CHECK_EQ(b.reg, 2);
}

TEST(a_register_that_ignores_the_write_is_reported_with_what_it_reads) {
    struct bus b = {.reg = 5, .addr = 0xf802, .stuck = true};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_NOT_ZERO);
    CHECK_EQ(r.before, 5);
    CHECK_EQ(r.after, 5);
    CHECK_EQ(b.writes, 1); /* acknowledged: not repeated */
}

TEST(a_read_back_that_fails_is_unverified_not_failed) {
    struct bus b = {.reg = 1, .addr = 0xf802, .dead_after_write = true};
    struct pmu_ec_result r = run(&b);

    CHECK_EQ(r.outcome, PMU_EC_UNVERIFIED);
    CHECK_EQ(r.before, 1);
    CHECK_EQ(r.after, -1);
    CHECK_EQ(b.writes, 1);
    CHECK_EQ(b.pauses, PMU_EC_TRIES);
}

/* ---- the platform restart's one PMU write: the boot_stage byte next to the counter (pmu_errcount_clear_boot_stage) ---- */

TEST(the_boot_stage_is_the_byte_below_the_counter_and_the_same_routine_clears_it) {
    struct bus b = {.reg = 0x30, .addr = 0xf800 + PMU_BS_REG_OFF}; /* scrpad 0xf800 of the M5 Pro: the stage the OS leaves is 0x30 */
    struct pmu_ec_ops ops = {b_read, b_write, b_pause, &b};
    struct pmu_ec_result r;

    CHECK_EQ(PMU_BS_REG_OFF, 1);
    CHECK_EQ(PMU_EC_REG_OFF, 2); /* and it is not the counter */
    pmu_ec_reset(&ops, b.addr, &r);
    CHECK_EQ(r.outcome, PMU_EC_RESET);
    CHECK_EQ(r.before, 0x30);
    CHECK_EQ(r.after, 0);
    CHECK_EQ(b.writes, 1);        /* one write, of 0, to that one register: no other byte of the scratchpad is touched */
    CHECK_EQ(b.written_val, 0);
    CHECK_EQ(b.bad_addr, 0);
}
