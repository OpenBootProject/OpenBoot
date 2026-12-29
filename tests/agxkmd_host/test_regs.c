// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_test.h"
#include <string.h>
#include <stdio.h>
#include "fake_os.h"
#include "agx_asc_mbox.h"

#define ASC AGX_ASC_GFX_BASE
#define R(off) (ASC + (off))

static fake_os f;
static agx_dev dev;
static uint64_t reads[64];
static unsigned nreads;

static void log_read(fake_os *os, uint64_t addr)
{
    if (nreads < 64)
        reads[nreads++] = addr;
}

static void setup(uint64_t rvbar)
{
    fake_os_init(&f);
    nreads = 0;
    dev = (agx_dev){.os = &f.os, .gfx_base = AGX_GFX_WIN_BASE, .asc_base = AGX_ASC_GFX_BASE};
    fake_os_set64(&f, AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX_RVBAR, rvbar);
    f.on_read = log_read;
}

TEST(regs_windows_lie_inside_the_gpu_window) {
    CHECK(AGX_OFF_FENDER + AGX_GFX_FENDER_WIN_LEN <= AGX_GFX_WIN_LEN);
    CHECK(AGX_OFF_ASC_GFX + AGX_ASC_GFX_LEN <= AGX_GFX_WIN_LEN);
    CHECK(AGX_OFF_ASC_GFX_RVBAR + AGX_ASC_GFX_RVBAR_LEN <= AGX_GFX_WIN_LEN);
    CHECK(AGX_OFF_ASC_GFX1 + AGX_ASC_GFX1_LEN <= AGX_GFX_WIN_LEN);
    CHECK(AGX_OFF_ASC_GFX1_REG1 + AGX_ASC_GFX1_REG1_LEN <= AGX_GFX_WIN_LEN);
    CHECK(AGX_OFF_PMGR_GPX + 4u <= AGX_GFX_WIN_LEN);
}

TEST(regs_offsets_match_the_absolute_bases) {
    CHECK_EQ(AGX_GFX_WIN_BASE + AGX_OFF_FENDER, AGX_GFX_FENDER_WIN_BASE);
    CHECK_EQ(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX, AGX_ASC_GFX_BASE);
    CHECK_EQ(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX_RVBAR, AGX_ASC_GFX_RVBAR_BASE);
    CHECK_EQ(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX1, AGX_ASC_GFX1_BASE);
    CHECK_EQ(AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX1_REG1, 0x2302850000ull);
    CHECK_EQ(AGX_ASC_GFX1_REG1_LEN, 0x60000ull);
    CHECK_EQ(AGX_OFF_PMGR_GPX, AGX_PMGR_PS_OFF_GPX);
}

TEST(asc_state_reads_three_words_and_rvbar_and_writes_nothing) {
    struct agx_asc_state st;
    size_t n;

    setup(1);
    fake_os_set32(&f, R(AGX_ASC_CPU_CONTROL), 0x10);
    fake_os_set32(&f, R(AGX_ASC_IDLE_STATUS), 3);
    fake_os_set32(&f, R(AGX_ASC_OUTBOX0_CTRL), 0x20001);
    CHECK_EQ(agx_asc_state_read(&dev, &st), AGX_OK);
    CHECK_EQ(st.cpu_control, 0x10);
    CHECK_EQ(st.idle_status, 3);
    CHECK_EQ(st.outbox_ctrl, 0x20001);
    CHECK_EQ(st.rvbar, 1);
    (void)fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(nreads, 4);
    for (unsigned i = 0; i < nreads; i++)
        CHECK(!(reads[i] >= R(0x8800) && reads[i] <= R(0x8838)));
    CHECK_EQ(agx_asc_state_read(&dev, NULL), AGX_EINVAL);
}

TEST(asc_start_refuses_when_rvbar_bit0_is_clear_and_writes_nothing) {
    size_t n;

    setup(0x2);
    CHECK_EQ(agx_asc_start(&dev), AGX_EUNRESOLVED);
    (void)fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(dev.asc_started, 0);
    CHECK(strstr(f.last_log, "fw-not-loaded rvbar=0x2") != NULL);
}

TEST(asc_start_does_not_rewrite_run_when_the_asc_already_runs) {
    size_t n;

    setup(1);
    fake_os_set32(&f, R(AGX_ASC_CPU_CONTROL), 0x10);
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    for (size_t i = 0; i < n; i++)
        CHECK(w[i].addr != R(AGX_ASC_CPU_CONTROL));
    CHECK_EQ(dev.asc_started, 1);
}

static int file_has(const char *name, const char *needle) {
    char path[256];
    static char buf[1 << 17];
    snprintf(path, sizeof path, "%s/%s", AGX_CORE_DIR, name);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(path, sizeof path, "%s/%s", AGX_SHARED_DIR, name);
        fp = fopen(path, "r");
    }
    if (!fp) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return strstr(buf, needle) != NULL;
}

TEST(rvbar_provenance_labels_are_split_and_offset0_is_marked_inferred) {
    CHECK(file_has("agx_regs.h", "[PROVEN registry]"));
    CHECK(file_has("agx_regs.h", "[INFERRED-strong]"));
    CHECK(file_has("agx_regs.h", "[PROVEN code]"));
    CHECK(file_has("agx_regs.h", "HWQ-A6"));
    CHECK(file_has("agx_regs.h", "offset 0 INFERRED-strong (U18-a)"));
    CHECK(file_has("agx_asc_mbox.c", "INFERRED-strong (U18-a)"));
}
