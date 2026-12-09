// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* BYSTANDER: core/agx_flushspan.h, the bytes a dcache hook flushes for a request inside a coherent block (exact = the asked range clipped to the block, else the whole block) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_flushspan.h"

static uint8_t blk[0x20000];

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

TEST(coarse_is_the_whole_block_whatever_was_asked)
{
    const void *v = NULL;
    size_t n = 0;

    agx_flush_span(blk, sizeof blk, blk + 0x1000, 0x10000, 0, &v, &n);
    CHECK(v == blk);
    CHECK_EQ(n, sizeof blk);
    agx_flush_span(blk, sizeof blk, blk, 1, 0, &v, &n);
    CHECK(v == blk);
    CHECK_EQ(n, sizeof blk);
}

TEST(exact_is_the_asked_range)
{
    const void *v = NULL;
    size_t n = 0;

    agx_flush_span(blk, sizeof blk, blk + 0x1000, 0x10000, 1, &v, &n);
    CHECK(v == blk + 0x1000);
    CHECK_EQ(n, 0x10000);
    agx_flush_span(blk, sizeof blk, blk, sizeof blk, 1, &v, &n);
    CHECK(v == blk);
    CHECK_EQ(n, sizeof blk);
}

TEST(exact_is_clipped_to_the_block)
{
    const void *v = NULL;
    size_t n = 0;

    /* ends past the block: the part inside */
    agx_flush_span(blk, sizeof blk, blk + 0x1f000, 0x10000, 1, &v, &n);
    CHECK(v == blk + 0x1f000);
    CHECK_EQ(n, 0x1000);
    /* starts before the block (cannot happen through the hook: the block was found by va): the part inside */
    agx_flush_span(blk + 0x1000, 0x2000, blk, 0x2000, 1, &v, &n);
    CHECK(v == blk + 0x1000);
    CHECK_EQ(n, 0x1000);
    /* a range that wraps the address space ends at the block's end */
    agx_flush_span(blk, sizeof blk, blk + 0x100, (size_t)-1, 1, &v, &n);
    CHECK(v == blk + 0x100);
    CHECK_EQ(n, sizeof blk - 0x100);
}

TEST(exact_of_nothing_is_nothing)
{
    const void *v = NULL;
    size_t n = 7;

    agx_flush_span(blk, sizeof blk, blk + 0x40, 0, 1, &v, &n);
    CHECK_EQ(n, 0);
    agx_flush_span(blk, 0x1000, blk + 0x1000, 0x40, 1, &v, &n); /* starts at the block's end */
    CHECK_EQ(n, 0);
}

TEST(exact_never_exceeds_the_whole_block_and_always_lies_inside_it)
{
    for (size_t off = 0; off < sizeof blk; off += 0x1c00)
        for (size_t len = 0; len < 3 * sizeof blk; len += 0x7f00) {
            const void *v = NULL;
            size_t n = 0;

            agx_flush_span(blk, sizeof blk, blk + off, len, 1, &v, &n);
            CHECK(n <= sizeof blk);
            if (n != 0) {
                CHECK((const uint8_t *)v >= blk);
                CHECK((const uint8_t *)v + n <= blk + sizeof blk);
                CHECK((const uint8_t *)v == blk + off);
            }
        }
}

/* the glue: the hook asks agx_flush_span only with the knob on (default 0 = the old whole-block MDL flush, byte-identical), the registry name and the runtime copy are wired */
TEST(glue_wiring_text_guards)
{
    char *os = slurp(AGX_CORE_DIR "/../wddm/agx_os_wdm.c"), *aux = slurp(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c"), *w = slurp(AGX_CORE_DIR "/../wddm/agx_wddm.c");
    const char *p;

    CHECK(os != NULL && aux != NULL && w != NULL);
    if (os == NULL || aux == NULL || w == NULL)
        return;
    p = strstr(os, "if (w->flush_exact) {");
    CHECK(p != NULL);
    CHECK(p != NULL && strstr(p, "agx_flush_span(blk_va, blk_bytes, va, bytes, 1,") != NULL);
    CHECK(strstr(os, "KeFlushIoBuffers((PMDL)mdl, FALSE, TRUE)") > p); /* the whole-block flush stays below it, reached with the knob clear */
    CHECK(strstr(aux, "L\"FlushExact\"") != NULL);
    CHECK(strstr(aux, "p->flush_exact = 1;") != NULL);
    CHECK(strstr(w, "t.flush_exact = &a->os.flush_exact;") != NULL);
    CHECK(strstr(w, "a->os.flush_exact = (uint32_t)a->prm.flush_exact;") != NULL);
    CHECK(strstr(w, "case AGX_KNOB_FLUSH_EXACT: a->prm.flush_exact = io->value; break;") != NULL);
    free(os);
    free(aux);
    free(w);
}
