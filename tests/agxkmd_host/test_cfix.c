// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Regression tests for initialisation and bounds defects of the KMD C code that a second implementation of the same code made visible.
 * The Windows-only glue (wddm/) does not build on the host: its tests are text guards on the body of one function. Each test fails on the code before its fix. */
#include "agx_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* the text of the function whose definition starts with `head` (at the start of a line), up to the closing brace at the start of a line; malloc'd, NULL when absent */
static char *fn_body(const char *path, const char *head)
{
    char *s = slurp(path), *p, *e, *r;
    size_t hl = strlen(head);

    if (!s)
        return NULL;
    for (p = s; (p = strstr(p, head)) != NULL; p += hl)
        if (p == s || p[-1] == '\n')
            break;
    if (!p) {
        free(s);
        return NULL;
    }
    e = strstr(p, "\n}\n");
    if (!e)
        e = p + strlen(p);
    r = malloc((size_t)(e - p) + 1);
    if (r) {
        memcpy(r, p, (size_t)(e - p));
        r[e - p] = 0;
    }
    free(s);
    return r;
}

#define WDDM "../../win/gpu/agxkmd/wddm/"

TEST(the_avd_cache_maintenance_extent_starts_zeroed)
{
    char *b = fn_body(WDDM "agx_wddm.c", "static void agx_wddm_avd_cmo(void *ctx, uint64_t pa, uint64_t bytes)\n{");

    CHECK(b != NULL);
    if (!b)
        return;
    CHECK(strstr(b, "struct agx_vmap_ext e = {0};") != NULL);   /* nocpu was never set: stack garbage could send the AVD invalidate to the deferred list */
    free(b);
}

TEST(the_orphan_detach_clears_each_link_that_matched)
{
    char *b = fn_body(WDDM "agx_wddm.c", "static AGX_CONTEXT *agx_wddm_ctx_detach_next(");

    CHECK(b != NULL);
    if (!b)
        return;
    CHECK(strstr(b, "if (d != NULL && c->dev == d)\n            c->dev = NULL;") != NULL);
    CHECK(strstr(b, "if (p != NULL && c->proc == p)\n            c->proc = NULL;") != NULL);
    CHECK(strstr(b, "if (d != NULL)\n            c->dev = NULL;") == NULL);   /* the old form: cleared dev whenever a device was given, whatever matched */
    free(b);
}

TEST(the_process_name_buffer_is_zeroed_before_it_is_copied_whole)
{
    char *b = fn_body(WDDM "agx_wddm.c", "static void agx_wddm_proc_fill_name(AGX_ADAPTER *a, AGX_PROCESS *p, unsigned char src)\n{");

    CHECK(b != NULL);
    if (!b)
        return;
    CHECK(strstr(b, "char nm[AGX_CHURN_NAME] = {0};") != NULL);
    CHECK(strstr(b, "RtlCopyMemory(p->img, nm, sizeof p->img);") != NULL);   /* the copy is of the whole array */
    free(b);
}

TEST(the_interrupt_ring_line_buffer_is_zeroed_before_it_is_copied_whole)
{
    char *b = fn_body(WDDM "agx_crumb.c", "void agx_crumb_isr(const char *what, unsigned long a, unsigned long b)\n{");

    CHECK(b != NULL);
    if (!b)
        return;
    CHECK(strstr(b, "char text[AGX_CRUMB_ISR_SLOT - 8] = {0};") != NULL);
    CHECK(strstr(b, "RtlCopyMemory(slot + 8, text, sizeof text);") != NULL);
    free(b);
}

TEST(the_vp9_reference_slot_is_checked_before_the_dva_table_is_read)
{
    char *s = slurp("../../win/gpu/agxkmd/avd/core/avd_vp9.c");
    const char *chk, *rd;

    CHECK(s != NULL);
    if (!s)
        return;
    chk = strstr(s, "if (s >= p->nslots)");
    rd = strstr(s, "dva[AVD_V9_PIC(s, AVD_V9_PIC_REF)]");
    CHECK(chk != NULL && rd != NULL && chk < rd);
    CHECK(strstr(s, "u64 base = dva[AVD_V9_PIC(s, AVD_V9_PIC_REF)];") == NULL);
    free(s);
}
