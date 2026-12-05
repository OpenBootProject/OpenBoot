// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Task Manager perf data (core/agx_perfdata.c) and text guards of the QueryAdapterInfo 24 / 25 / 26 and node metadata glue in wddm/agx_wddm.c (no host build of the glue). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_perfdata.h"

#define GLUE "../../win/gpu/agxkmd/wddm/agx_wddm.c"

static const uint32_t run13[13] = {338, 450, 560, 796, 888, 988, 1084, 1180, 1280, 1374, 1450, 1540, 1620}; /* state 1..13 at [0..12] */
static const uint32_t with0[14] = {0, 338, 450, 560, 796, 888, 988, 1084, 1180, 1280, 1374, 1450, 1540, 1620};

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

TEST(state_to_mhz_both_table_layouts) {
    struct agx_perf_src a = {.n = 13, .mhz = run13}, b = {.n = 14, .mhz = with0};

    CHECK_EQ(agx_perf_state_mhz(&a, 0), 0);
    CHECK_EQ(agx_perf_state_mhz(&a, 1), 338);
    CHECK_EQ(agx_perf_state_mhz(&a, 13), 1620);
    CHECK_EQ(agx_perf_state_mhz(&a, 14), 0);
    CHECK_EQ(agx_perf_state_mhz(&b, 0), 0);
    CHECK_EQ(agx_perf_state_mhz(&b, 1), 338);
    CHECK_EQ(agx_perf_state_mhz(&b, 13), 1620);
    CHECK_EQ(agx_perf_state_mhz(&b, 14), 0);
    CHECK_EQ(agx_perf_max_mhz(&a), 1620);
    CHECK_EQ(agx_perf_max_mhz(&b), 1620);
}

TEST(unknown_table_reports_zero) {
    struct agx_perf_src z = {0};
    struct agx_perf_node n;

    CHECK_EQ(agx_perf_state_mhz(&z, 5), 0);
    CHECK_EQ(agx_perf_max_mhz(&z), 0);
    z.state = 5;
    z.state_valid = 1;
    agx_perf_node_fill(&z, &n);
    CHECK_EQ(n.freq_hz, 0);
    CHECK_EQ(n.max_freq_hz, 0);
}

TEST(node_frequency_follows_the_state_and_idle_is_zero) {
    struct agx_perf_src s = {.n = 13, .mhz = run13, .state = 13, .state_valid = 1};
    struct agx_perf_node n;

    agx_perf_node_fill(&s, &n);
    CHECK_EQ(n.freq_hz, 1620000000ull);
    CHECK_EQ(n.max_freq_hz, 1620000000ull);
    CHECK_EQ(n.max_freq_oc_hz, 1620000000ull);
    CHECK_EQ(n.mv, 0);
    s.state = 1;
    agx_perf_node_fill(&s, &n);
    CHECK_EQ(n.freq_hz, 338000000ull);
    s.state = 0; /* idle power-off */
    agx_perf_node_fill(&s, &n);
    CHECK_EQ(n.freq_hz, 0);
    CHECK_EQ(n.max_freq_hz, 1620000000ull);
    s.state = 7;
    s.state_valid = 0; /* could not be read */
    agx_perf_node_fill(&s, &n);
    CHECK_EQ(n.freq_hz, 0);
}

TEST(adapter_temperature_is_passed_when_sane_and_dropped_otherwise) {
    struct agx_perf_src s = {.temp_dc = 452, .power_pm = 125};
    struct agx_perf_adapter a;

    agx_perf_adapter_fill(&s, &a);
    CHECK_EQ(a.temperature_dc, 452);
    CHECK_EQ(a.power, 125);
    CHECK_EQ(a.fan_rpm, 0);
    CHECK_EQ(a.mem_freq_hz, 0);
    s.temp_dc = 0;
    agx_perf_adapter_fill(&s, &a);
    CHECK_EQ(a.temperature_dc, 0);
    s.temp_dc = 60000; /* a raw word, not deci-C */
    agx_perf_adapter_fill(&s, &a);
    CHECK_EQ(a.temperature_dc, 0);
}

TEST(caps_carry_the_static_limits) {
    struct agx_perf_src s = {0};
    struct agx_perf_caps c;

    agx_perf_caps_fill(&s, &c);
    CHECK_EQ(c.max_mem_bandwidth, 307000000000ull);
    CHECK_EQ(c.temperature_warn_dc, 1050);
    CHECK_EQ(c.temperature_max_dc, 1100);
    CHECK(c.temperature_warn_dc < c.temperature_max_dc);
    CHECK_EQ(c.max_fan_rpm, 0);
}

/* ---- text guards of the glue ---- */
static char *func_body(const char *src, const char *head)
{
    const char *p = strstr(src, head), *q;
    char *out;

    if (!p)
        return NULL;
    q = strstr(p + 1, "\nstatic ");
    if (!q)
        q = p + strlen(p);
    out = malloc((size_t)(q - p) + 1);
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = 0;
    return out;
}

TEST(glue_answers_the_three_perf_types_with_the_sizes_dxgkrnl_uses) {
    char *src = slurp(GLUE);

    CHECK(src != NULL);
    if (!src)
        return;
    /* the cases exist, are gated by the PerfData parameter and copy through the one min(OutputDataSize, sizeof) helper (dxgkrnl passes 0x2c / 0x35 / 0x1c byte buffers) */
    CHECK(strstr(src, "case DXGKQAITYPE_NODEPERFDATA:") != NULL);
    CHECK(strstr(src, "case DXGKQAITYPE_ADAPTERPERFDATA:") != NULL);
    CHECK(strstr(src, "case DXGKQAITYPE_ADAPTERPERFDATA_CAPS:") != NULL);
    CHECK(strstr(src, "a->prm.perf_data") != NULL);
    {
        char *b = func_body(src, "static NTSTATUS agx_wddm_query_perfdata(");
        CHECK(b != NULL);
        if (b) {
            CHECK(strstr(b, "agx_perf_node_fill") != NULL && strstr(b, "agx_perf_adapter_fill") != NULL && strstr(b, "agx_perf_caps_fill") != NULL);
            CHECK(strstr(b, "agx_wddm_qai_copy(") != NULL);
            CHECK(strstr(b, "WRITE_REGISTER") == NULL);
            free(b);
        }
    }
    free(src);
}

TEST(glue_node_metadata_names_a_3d_engine) {
    char *src = slurp(GLUE);
    char *b = src ? func_body(src, "static NTSTATUS AgxDdiGetNodeMetadata(") : NULL;

    CHECK(b != NULL);
    CHECK(b && strstr(b, "DXGK_ENGINE_TYPE_3D") != NULL);
    CHECK(b && strstr(b, "RtlCopyMemory(pGetNodeMetadata, &md, AGX_NODEMETADATA_DXGKRNL_BYTES);") != NULL);
    CHECK(b && strstr(b, "->Flags") == NULL); /* no node capability bit (UMS / hardware scheduling) */
    free(b);
    free(src);
}

TEST(glue_reports_dma_completed_with_the_submission_fence) {
    char *src = slurp(GLUE);

    CHECK(src != NULL);
    if (!src)
        return;
    CHECK(strstr(src, "notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;") != NULL);
    CHECK(strstr(src, "notify.DmaCompleted.SubmissionFenceId = f->id;") != NULL);
    CHECK(strstr(src, "agx_wddm_report(a, rq.fence, rq.node, rq.engine);") != NULL);
    free(src);
}
