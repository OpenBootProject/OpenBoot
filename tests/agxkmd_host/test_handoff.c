// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_handoff.h"

#define PA 0x10bff20000ULL /* the ADT gfx-handoff-base of Mac17,8 */

static fake_os f;
static agx_dev dev;
static uint64_t page[AGX_HANDOFF_PAGE / 8] __attribute__((aligned(16384)));
static unsigned maps, unmaps;
static uint64_t last_map_pa;
static size_t last_map_bytes;
static int map_fails;

static void *map_page(agx_os *os, uint64_t pa, size_t bytes)
{
    maps++;
    last_map_pa = pa;
    last_map_bytes = bytes;
    return map_fails ? NULL : (char *)page + (pa - PA);
}

static void unmap_page(agx_os *os, void *va, size_t bytes) { unmaps++; }

static struct agx_handoff h;

static void setup(void)
{
    fake_os_init(&f);
    dev = (agx_dev){.os = &f.os};
    memset(page, 0, sizeof page);
    h = (struct agx_handoff){.pa = PA, .size = AGX_HANDOFF_PAGE, .map_phys = map_page, .unmap_phys = unmap_page};
    maps = unmaps = 0;
    map_fails = 0;
}

TEST(check_accepts_a_16k_aligned_region_of_whole_pages) {
    setup();
    CHECK_EQ(agx_handoff_check(&h), AGX_OK);
    h.size = 0x8000;
    CHECK_EQ(agx_handoff_check(&h), AGX_OK);
}

TEST(check_reports_an_undescribed_region_as_unresolved) {
    setup();
    h.pa = h.size = 0; /* a non-Apple boot must describe it */
    CHECK_EQ(agx_handoff_check(&h), AGX_EUNRESOLVED);
    CHECK_EQ(agx_handoff_check(NULL), AGX_EINVAL);
}

TEST(check_rejects_the_geometry_sptm_rejects) {
    setup();
    h.size = 0x2000; /* smaller than a page: RTB-FW:796 */
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
    h.size = 0x6000; /* not a multiple of the 16 KiB page */
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
    h.size = 0;
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
}

TEST(check_rejects_a_base_the_firmware_would_map_wrongly) {
    setup();
    h.pa = PA + 0x1000; /* the firmware maps pa >> 14, RTB-FW:793 */
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
    h.pa = 0;
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
    h.pa = 0xffffffffffffc000ULL; /* pa + size wraps */
    CHECK_EQ(agx_handoff_check(&h), AGX_EINVAL);
}

TEST(verify_reads_only_the_magic_qword_and_writes_nothing) {
    uint64_t copy[AGX_HANDOFF_PAGE / 8], seen = 0;
    size_t n;

    setup();
    memset(page, 0x5a, sizeof page);
    page[AGX_HANDOFF_OFF_MAGIC / 8] = AGX_HANDOFF_MAGIC; /* RTB-FW:800 */
    memcpy(copy, page, sizeof page);
    CHECK_EQ(agx_handoff_verify(&dev, &h, &seen), AGX_OK);
    CHECK_EQ(seen, AGX_HANDOFF_MAGIC);
    CHECK_EQ(maps, 1);
    CHECK_EQ(last_map_pa, PA + 8);
    CHECK_EQ(last_map_bytes, 8);
    CHECK_EQ(unmaps, 1);
    CHECK_MEM(page, copy, sizeof page);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
}

TEST(verify_reports_a_different_magic_as_eio_with_the_value_seen) {
    uint64_t seen = 0;

    setup();
    page[AGX_HANDOFF_OFF_MAGIC / 8] = 0x4b1d000000000001ULL;
    CHECK_EQ(agx_handoff_verify(&dev, &h, &seen), AGX_EIO);
    CHECK_EQ(seen, 0x4b1d000000000001ULL);
    CHECK_EQ(unmaps, 1);
    setup();
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_EIO); /* a zeroed page: nobody has written the magic */
}

TEST(verify_does_not_map_when_the_region_is_undescribed_or_malformed) {
    setup();
    h.pa = h.size = 0;
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_EUNRESOLVED);
    h.pa = PA;
    h.size = 0x1000;
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_EINVAL);
    CHECK_EQ(maps, 0);
}

TEST(verify_without_the_mapping_hooks_is_einval) {
    setup();
    h.map_phys = NULL;
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_EINVAL);
}

TEST(verify_fails_with_enomem_when_the_page_cannot_be_mapped) {
    setup();
    map_fails = 1;
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_ENOMEM);
    CHECK_EQ(maps, 1);
    CHECK_EQ(unmaps, 0);
}

/* ---- agx_handoff_init (S1-B2, owner direction 2026-11-16): the KMD-owned bounded builder. The zero fixture replays H1B-MEM2
 * (gpu-s1-h1b-mem2/probe-1.txt, 2026-11-16): every sampled qword of the region reads 0. ---- */

TEST(init_writes_exactly_the_two_magic_qwords_into_the_h1b_zero_fixture) {
    uint64_t s0 = 0, s8 = 0;

    setup();
    CHECK_EQ(agx_handoff_init(&dev, &h, &s0, &s8), AGX_OK);
    CHECK_EQ(s0, AGX_HANDOFF_MAGIC);
    CHECK_EQ(s8, AGX_HANDOFF_MAGIC);
    /* one mapping for the page, one unmap; the read-back values are the two stored magics */
    CHECK_EQ(maps, 1);
    CHECK_EQ(last_map_pa, PA);
    CHECK_EQ(last_map_bytes, AGX_HANDOFF_PAGE);
    CHECK_EQ(unmaps, 1);
    /* the write set is exactly qwords 0 and 1; every other byte of the page is still the fixture's zero */
    CHECK_EQ(page[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(page[1], AGX_HANDOFF_MAGIC);
    for (unsigned i = 2; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(page[i], 0);
    /* the pre-ASC gate now passes on the page the builder left */
    CHECK_EQ(agx_handoff_verify(&dev, &h, NULL), AGX_OK);
}

TEST(init_reports_the_read_back_values_and_idempotent_case_writes_nothing_again) {
    uint64_t s0 = 0, s8 = 0;
    size_t nwrites_before;

    setup();
    CHECK_EQ(agx_handoff_init(&dev, &h, &s0, &s8), AGX_OK);
    /* a second run on the state the builder itself left is the documented idempotent same-value case: AGX_OK, no store repeated */
    nwrites_before = f.nwrites;
    s0 = s8 = 0;
    CHECK_EQ(agx_handoff_init(&dev, &h, &s0, &s8), AGX_OK);
    CHECK_EQ(s0, AGX_HANDOFF_MAGIC);
    CHECK_EQ(s8, AGX_HANDOFF_MAGIC);
    CHECK_EQ(maps, 2);
    CHECK_EQ(f.nwrites, nwrites_before); /* the idempotent case stored nothing (map/unmap are not writes) */
}

TEST(init_refuses_a_nonzero_pair_it_did_not_write_and_touches_nothing) {
    size_t n;

    setup();
    page[1] = 0x4b1d000000000001ULL; /* only +0x08 foreign: the builder's pair must both be zero or both be the magic */
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EUNRESOLVED);
    CHECK_EQ(page[1], 0x4b1d000000000001ULL);
    CHECK_EQ(page[0], 0);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(unmaps, 1); /* the mapping was released on the refusal path */
    setup();
    page[0] = AGX_HANDOFF_MAGIC; /* only +0x00: same refusal */
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EUNRESOLVED);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    setup();
    page[0] = 1; /* any other nonzero pair */
    page[1] = 2;
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EUNRESOLVED);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
}

TEST(init_refuses_bad_geometry_and_map_failure_before_any_write) {
    size_t n;

    setup();
    h.pa = h.size = 0;
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EUNRESOLVED);
    h.pa = 0xffffffffffffc000ULL; /* pa + size wraps */
    h.size = AGX_HANDOFF_PAGE;
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EINVAL);
    CHECK_EQ(maps, 0);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    setup();
    map_fails = 1;
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_ENOMEM);
    CHECK_EQ(unmaps, 0);
}

TEST(init_without_the_mapping_hooks_is_einval) {
    setup();
    h.map_phys = NULL;
    CHECK_EQ(agx_handoff_init(&dev, &h, NULL, NULL), AGX_EINVAL);
    CHECK_EQ(maps, 0);
}

TEST(firmware_segment_flush_is_unresolved_and_touches_nothing) {
    struct agx_handoff_seg seg = {PA, AGX_HANDOFF_PAGE};
    size_t n;

    setup();
    CHECK_EQ(agx_handoff_flush_firmware_segments(&dev, &seg, 1), AGX_EUNRESOLVED);
    CHECK_EQ(maps, 0);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
}

/* ---- agx_handoff_inspect (Ruling D-10): informational, never stops bring-up ---- */

TEST(inspect_without_a_region_is_ok_and_reads_nothing) {
    struct agx_handoff_info info;
    size_t n;

    setup();
    h.pa = h.size = 0;
    memset(&info, 0xee, sizeof info);
    CHECK_EQ(agx_handoff_inspect(&dev, &h, &info), AGX_OK);
    CHECK(!info.described);
    CHECK_EQ(info.geometry, AGX_EUNRESOLVED);
    CHECK(!info.read);
    CHECK_EQ(info.word0, 0);
    CHECK_EQ(info.word8, 0);
    CHECK_EQ(maps, 0);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(agx_handoff_inspect(NULL, &h, &info), AGX_EINVAL);
    CHECK_EQ(agx_handoff_inspect(&dev, &h, NULL), AGX_EINVAL);
}

TEST(inspect_reads_words_0_and_8_only_and_writes_nothing) {
    struct agx_handoff_info info;
    uint64_t copy[AGX_HANDOFF_PAGE / 8];
    size_t n;

    setup();
    page[0] = 0x4b1d000000000002ULL; /* what SPTM writes at +0x00, D 27.4 */
    page[0x18 / 8] = 0xffff;
    page[1] = 0x1234;
    memcpy(copy, page, sizeof page);
    CHECK_EQ(agx_handoff_inspect(&dev, &h, &info), AGX_OK);
    CHECK(info.described);
    CHECK_EQ(info.geometry, AGX_OK);
    CHECK(info.read);
    CHECK_EQ(info.word0, 0x4b1d000000000002ULL);
    CHECK_EQ(info.word8, 0x1234);
    CHECK_EQ(maps, 2);
    CHECK_EQ(unmaps, 2);
    CHECK_EQ(last_map_pa, PA + AGX_HANDOFF_OFF_MAGIC);
    CHECK_EQ(last_map_bytes, 8);
    CHECK_MEM(page, copy, sizeof page);
    fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK(strstr(f.last_log, "agx: handoff described=1 geom=0 w0=0x4b1d000000000002 w8=0x1234") != NULL);
}

TEST(inspect_with_bad_geometry_is_ok_and_reads_nothing) {
    struct agx_handoff_info info;

    setup();
    h.size = 0x1000;
    CHECK_EQ(agx_handoff_inspect(&dev, &h, &info), AGX_OK);
    CHECK(info.described);
    CHECK_EQ(info.geometry, AGX_EINVAL);
    CHECK(!info.read);
    CHECK_EQ(maps, 0);
    setup();
    h.map_phys = NULL; /* geometry fine, hook missing: nothing is read either */
    CHECK_EQ(agx_handoff_inspect(&dev, &h, &info), AGX_OK);
    CHECK(!info.read);
    CHECK_EQ(maps, 0);
}

TEST(inspect_with_a_failed_map_is_ok_and_marks_unread) {
    struct agx_handoff_info info;

    setup();
    map_fails = 1;
    page[0] = 5;
    CHECK_EQ(agx_handoff_inspect(&dev, &h, &info), AGX_OK);
    CHECK(info.described);
    CHECK_EQ(info.geometry, AGX_OK);
    CHECK(!info.read);
    CHECK_EQ(info.word0, 0);
    CHECK_EQ(info.word8, 0);
    CHECK_EQ(unmaps, 0);
}

/* Comment contract (review T5 fix 1): the header text is the spec readers trust, so pin the corrected statements. */
static char *read_core_file(const char *name) {
    static char buf[65536];
    char path[512];
    FILE *f;
    size_t n;

    snprintf(path, sizeof path, "%s/%s", AGX_CORE_DIR, name);
    f = fopen(path, "rb");
    if (!f) {
        snprintf(path, sizeof path, "%s/%s", AGX_SHARED_DIR, name);
        f = fopen(path, "rb");
    }
    if (!f) return NULL;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return buf;
}

TEST(header_says_sptm_writes_the_magic_at_word0) {
    char *t = read_core_file("agx_handoff.h");

    CHECK(t != NULL);
    if (!t) return;
    CHECK(strstr(t, "only CHECKED by SPTM") == NULL);
    CHECK(strstr(t, "no PROVEN write for the driver to") == NULL);
    CHECK(strstr(t, "SPTM WRITES the microPPL magic 0x4b1d000000000002 at +0x00") != NULL);
    CHECK(strstr(t, "+0x00  u64  0x4b1d000000000002, written by SPTM") != NULL);
    CHECK(strstr(t, "agx_handoff_inspect (Ruling D-10)") != NULL);
    CHECK(strstr(t, "agx_handoff_verify is kept") != NULL);
}
