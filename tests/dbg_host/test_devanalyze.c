/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot
 *
 * Analysis mode (sub-project 3-3): the component table and matcher, the ADT walk and report, the report text and the draft. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "dbg_test.h"
#include "devcomp.h"

/* a raw compatible list from a string with embedded NULs: the length is given, as an ADT property length is */
#define LIST(s) (s), (u32)(sizeof(s) - 1 + 1)

TEST(match_exact_version_is_green) {
    const struct devcomp *c;
    u32 col;

    CHECK_EQ(devcomp_match(LIST("aic,3"), &c, &col), 0);
    CHECK(c != NULL);
    CHECK_STR(c->name, "aic");
    CHECK_EQ(col, DC_GREEN);
}

TEST(match_known_family_unknown_version_is_yellow) {
    const struct devcomp *c;
    u32 col;

    devcomp_match(LIST("mcc,t6050"), &c, &col);
    CHECK(c != NULL);
    CHECK_STR(c->name, "mcc");
    CHECK_EQ(col, DC_YELLOW);
}

TEST(match_no_family_is_red) {
    const struct devcomp *c;
    u32 col;

    devcomp_match(LIST("foo,bar"), &c, &col);
    CHECK(c == NULL);
    CHECK_EQ(col, DC_RED);
    devcomp_match(NULL, 0, &c, &col);
    CHECK(c == NULL);
    CHECK_EQ(col, DC_RED);
    devcomp_match("", 1, &c, &col); /* an empty list: one NUL */
    CHECK_EQ(col, DC_RED);
}

TEST(match_list_uses_any_entry) {
    const struct devcomp *c;
    u32 col;

    devcomp_match(LIST("unknown,x\0aic,3"), &c, &col);
    CHECK(c != NULL && strcmp(c->name, "aic") == 0);
    CHECK_EQ(col, DC_GREEN);
    /* a green entry later in the list beats a family-only entry of the same row */
    devcomp_match(LIST("aic,9\0aic,2"), &c, &col);
    CHECK_EQ(col, DC_GREEN);
    /* the M5 Pro's i2c list: the second entry is the accepted one */
    devcomp_match(LIST("i2c,t8101\0i2c,s5l8940x\0iic,soft"), &c, &col);
    CHECK(c != NULL && strcmp(c->name, "i2c") == 0);
    CHECK_EQ(col, DC_GREEN);
}

TEST(match_malformed_list_is_red) {
    const struct devcomp *c;
    u32 col;

    /* len cuts the string before its NUL: no entry */
    devcomp_match("aic,3", 5, &c, &col);
    CHECK(c == NULL);
    CHECK_EQ(col, DC_RED);
    /* a cut second entry is ignored, the first complete one counts */
    devcomp_match("aic,3\0aic,", 10, &c, &col);
    CHECK_EQ(col, DC_GREEN);
    /* a prefix of a version is not the version */
    devcomp_match("aic,\0", 5, &c, &col);
    CHECK_EQ(col, DC_YELLOW);
    devcomp_match("aic,33\0", 7, &c, &col);
    CHECK_EQ(col, DC_YELLOW);
}

TEST(table_rows_are_well_formed) {
    CHECK(devcomp_n >= 8);
    for (unsigned i = 0; i < devcomp_n; i++) {
        const struct devcomp *r = &devcomp_table[i];

        CHECK(r->name && r->path_prefix && r->family && r->source && r->versions);
        CHECK(r->n_versions >= 1);
        CHECK(r->path_prefix[0] == '/');
        for (unsigned j = i + 1; j < devcomp_n; j++)
            CHECK(strcmp(r->name, devcomp_table[j].name) != 0);
        for (u32 v = 0; v < r->n_versions; v++)
            CHECK(strncmp(r->versions[v], r->family, strlen(r->family)) == 0);
    }
}

TEST(devcomp_table_matches_driver_sources) {
    /* the table-versus-source comparison is check_devcomp.sh (run by the suite); here the script exists */
    CHECK(devcomp_n > 0);
    CHECK(access("check_devcomp.sh", R_OK) == 0);
}

/* ---- the walk and the report ---- */
#include "devanalyze.h"
#include "devtable.h"

static u8 *load(const char *path, u32 *size) {
    FILE *f = fopen(path, "rb");
    u8 *b;
    long n;

    if (!f) {
        fprintf(stderr, "cannot open %s (run from tests/dbg_host)\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n); /* exactly n bytes: a read past the end is an ASan error in a SAN=1 build */
    if (fread(b, 1, (size_t)n, f) != (size_t)n)
        exit(2);
    fclose(f);
    *size = (u32)n;
    return b;
}

static struct da_report rep; /* 20 KB: not on the stack */

static int analyze_file(const char *name) {
    char path[128];
    u32 n;
    u8 *b;
    int rc;

    snprintf(path, sizeof(path), "fixtures/%s", name);
    b = load(path, &n);
    rc = da_analyze(b, n, &rep);
    free(b);
    return rc;
}

static const struct da_row *row_of(const char *path) {
    for (u32 i = 0; i < rep.n_rows; i++)
        if (strcmp(rep.rows[i].path, path) == 0)
            return &rep.rows[i];
    return NULL;
}

TEST(analyze_m5pro_fixture_needed_blocks_known) {
    const struct devtable_entry *j716s = devtable_find(0x6050, 0x0c);

    CHECK_EQ(analyze_file("../../../devices/t6050/j716s/adt.bin"), DA_OK);
    CHECK(rep.ids_valid);
    CHECK_EQ(rep.chip_id, 0x6050);
    CHECK_EQ(rep.board_id, 0x0c);
    CHECK(rep.needed_ok);
    CHECK_EQ(rep.missing, 0);
    CHECK(rep.closest == j716s);
    /* counts of an independent reference implementation over the same file (see the commit body) */
    CHECK_EQ(rep.n_green, 63);
    CHECK_EQ(rep.n_yellow, 7);
    CHECK_EQ(rep.n_red, 396);
    CHECK_EQ(rep.n_rows, DA_MAX_ROWS);
    CHECK_EQ(rep.n_dropped, 63 + 7 + 396 - DA_MAX_ROWS);
}

TEST(analyze_unknown_board_names_closest) {
    CHECK_EQ(analyze_file("adt_unknown_board.bin"), DA_OK);
    CHECK_EQ(rep.chip_id, 0x6050);
    CHECK_EQ(rep.board_id, 0x0d);
    CHECK(devtable_find(rep.chip_id, rep.board_id) == NULL);
    CHECK(rep.closest != NULL);
    CHECK_STR(rep.closest->board, "j716s");
    CHECK(rep.needed_ok);
}

TEST(analyze_unknown_chip_has_no_closest) {
    /* an M5 tree relabelled 0x8103: the descriptor miss, not a real other SoC */
    CHECK_EQ(analyze_file("adt_unknown_chip.bin"), DA_OK);
    CHECK_EQ(rep.chip_id, 0x8103);
    CHECK(rep.closest == NULL);
}

TEST(analyze_missing_needed_component_is_red) {
    const struct da_row *r;

    CHECK_EQ(analyze_file("adt_no_aic.bin"), DA_OK);
    CHECK(!rep.needed_ok);
    CHECK(rep.missing != 0);
    r = row_of("/arm-io/aic");
    CHECK(r != NULL);
    CHECK(r && r->colour == DC_RED && r->needed && strcmp(r->component, "aic") == 0);
    CHECK_EQ(rep.n_green, 62);
    CHECK_EQ(rep.n_red, 397);
}

TEST(analyze_version_mismatch_is_yellow) {
    const struct da_row *r;

    CHECK_EQ(analyze_file("adt_aic_version.bin"), DA_OK);
    CHECK(rep.needed_ok); /* the family is there: a yellow needed component does not fail the verdict */
    r = row_of("/arm-io/aic");
    CHECK(r != NULL);
    CHECK(r && r->colour == DC_YELLOW);
    CHECK_EQ(rep.n_green, 62);
    CHECK_EQ(rep.n_yellow, 8);
}

TEST(analyze_extra_block_is_red_but_not_needed) {
    const struct da_row *r;

    CHECK_EQ(analyze_file("adt_extra_block.bin"), DA_OK);
    CHECK(rep.needed_ok);
    r = row_of("/arm-io/i2c0");
    CHECK(r != NULL);
    CHECK(r && r->colour == DC_RED && !r->needed && r->component == NULL);
    CHECK(r && strcmp(r->compat, "frobnicate,v1") == 0);
    CHECK_EQ(rep.n_green, 62);
    CHECK_EQ(rep.n_red, 397);
}

TEST(analyze_node_without_status_is_not_red) {
    /* no node of the M5 tree has a `status` property, so nothing may be called disabled: the known blocks are green
     * (a driver exists), never red because of a missing marker */
    CHECK_EQ(analyze_file("../../../devices/t6050/j716s/adt.bin"), DA_OK);
    for (u32 i = 0; i < rep.n_rows; i++)
        if (rep.rows[i].component && rep.rows[i].colour == DC_RED)
            CHECK(0);
    CHECK(rep.n_green > 0);
}

TEST(analyze_known_node_without_reg_is_yellow) {
    const struct da_row *r;

    CHECK_EQ(analyze_file("adt_no_reg.bin"), DA_OK);
    r = row_of("/arm-io/aic");
    CHECK(r != NULL);
    CHECK(r && r->colour == DC_YELLOW);
    CHECK(rep.needed_ok);
    CHECK_EQ(rep.n_green, 62);
    CHECK_EQ(rep.n_yellow, 8);
}

TEST(analyze_truncated_adt) {
    u32 n;
    u8 *b = load("../../devices/t6050/j716s/adt.bin", &n);

    CHECK_EQ(da_analyze(b, n / 2, &rep), DA_E_FORMAT);
    CHECK_EQ(da_analyze(b, n - 1, &rep), DA_E_FORMAT);
    for (u32 cut = 0; cut < 400; cut++) /* every short prefix: an error, no overread (exact-size copy) */
        {
            u8 *c = malloc(cut ? cut : 1);

            memcpy(c, b, cut);
            CHECK(da_analyze(c, cut, &rep) != DA_OK);
            free(c);
        }
    free(b);
}

TEST(analyze_bad_header) {
    u8 h[16];

    memset(h, 0xff, sizeof(h));
    CHECK_EQ(da_analyze(h, sizeof(h), &rep), DA_E_FORMAT);
    memset(h, 0, sizeof(h)); /* an empty root is a valid tree with no ids */
    CHECK_EQ(da_analyze(h, 8, &rep), DA_OK);
    CHECK(!rep.ids_valid);
    CHECK(!rep.needed_ok);
    CHECK_EQ(da_analyze(NULL, 8, &rep), DA_E_ARG);
    CHECK_EQ(da_analyze(h, 8, NULL), DA_E_ARG);
}

TEST(analyze_oversized_property) {
    u32 n;
    u8 *b = load("../../devices/t6050/j716s/adt.bin", &n);

    /* the root's first property: set its length field to run past the end */
    b[8 + 32 + 0] = 0xff;
    b[8 + 32 + 1] = 0xff;
    b[8 + 32 + 2] = 0xff;
    b[8 + 32 + 3] = 0x7f;
    CHECK_EQ(da_analyze(b, n, &rep), DA_E_FORMAT);
    /* the same with the flag bit set */
    b[8 + 32 + 3] = 0xff;
    CHECK_EQ(da_analyze(b, n, &rep), DA_E_FORMAT);
    free(b);
}

/* ---- a built tree ---- */
struct tb {
    u8 *p;
    u32 n, cap;
};

static void tb_put(struct tb *t, const void *d, u32 n) {
    if (t->n + n > t->cap) {
        t->cap = (t->n + n) * 2;
        t->p = realloc(t->p, t->cap);
    }
    memcpy(t->p + t->n, d, n);
    t->n += n;
}

static void tb_u32(struct tb *t, u32 v) { tb_put(t, &v, 4); }

static void tb_prop(struct tb *t, const char *name, const void *v, u32 n) {
    char nm[32] = {0};
    static const u8 pad[4] = {0};

    strncpy(nm, name, 31);
    tb_put(t, nm, 32);
    tb_u32(t, n);
    tb_put(t, v, n);
    tb_put(t, pad, (4 - n % 4) % 4);
}

static void tb_str(struct tb *t, const char *name, const char *s) { tb_prop(t, name, s, (u32)strlen(s) + 1); }

TEST(report_overflow_counts_dropped_rows) {
    struct tb t = {0};
    const u32 chip = 0x9999, board = 1, reg[2] = {0x1000, 0x10};
    char nm[16];

    /* root: 3 children; chosen: 2 props; arm-io: aic, dart, mcc and DA_MAX_ROWS + 10 unknown children */
    tb_u32(&t, 1); tb_u32(&t, 2);
    tb_str(&t, "name", "device-tree");
    /* chosen */
    tb_u32(&t, 3); tb_u32(&t, 0);
    tb_str(&t, "name", "chosen");
    tb_prop(&t, "chip-id", &chip, 4);
    tb_prop(&t, "board-id", &board, 4);
    /* arm-io */
    tb_u32(&t, 1); tb_u32(&t, 3 + DA_MAX_ROWS + 10);
    tb_str(&t, "name", "arm-io");
    {
        static const char *const nodes[3][2] = {{"aic", "aic,3"}, {"dart-x", "dart,t8110"}, {"mcc", "mcc,t6050"}};

        for (int i = 0; i < 3; i++) {
            tb_u32(&t, 3); tb_u32(&t, 0);
            tb_str(&t, "name", nodes[i][0]);
            tb_str(&t, "compatible", nodes[i][1]);
            tb_prop(&t, "reg", reg, 8);
        }
    }
    for (int i = 0; i < DA_MAX_ROWS + 10; i++) {
        tb_u32(&t, 2); tb_u32(&t, 0);
        snprintf(nm, sizeof(nm), "blk%d", i);
        tb_str(&t, "name", nm);
        tb_str(&t, "compatible", "unbound,thing");
    }
    CHECK_EQ(da_analyze(t.p, t.n, &rep), DA_OK);
    CHECK_EQ(rep.n_red, DA_MAX_ROWS + 10);
    CHECK_EQ(rep.n_green + rep.n_yellow, 3); /* aic, dart green, mcc yellow */
    CHECK_EQ(rep.n_rows, DA_MAX_ROWS);
    CHECK_EQ(rep.n_dropped, 3 + DA_MAX_ROWS + 10 - DA_MAX_ROWS);
    CHECK(rep.needed_ok);
    CHECK(rep.closest == NULL); /* chip 0x9999 has no descriptor */
    /* yellow and red are kept in preference to green: no green row survives, the yellow one does */
    for (u32 i = 0; i < rep.n_rows; i++)
        CHECK(rep.rows[i].colour != DC_GREEN);
    free(t.p);
}

TEST(analyze_too_deep_tree_is_a_format_error) {
    struct tb t = {0};

    for (int i = 0; i < 40; i++) { /* a chain of 40 nested nodes */
        tb_u32(&t, 0);
        tb_u32(&t, 1);
    }
    tb_u32(&t, 0); tb_u32(&t, 0);
    CHECK_EQ(da_analyze(t.p, t.n, &rep), DA_E_FORMAT);
    free(t.p);
}

/* ---- report text and the draft ---- */
static char text[1 << 16];

static u8 *analyze_keep(const char *name, u32 *n) {
    char path[128];
    u8 *b;

    snprintf(path, sizeof(path), "fixtures/%s", name);
    b = load(path, n);
    CHECK_EQ(da_analyze(b, *n, &rep), DA_OK);
    return b;
}

TEST(format_report_known_shape) {
    u32 n, gn;
    u8 *b = analyze_keep("adt_extra_block.bin", &n);
    u8 *golden = load("fixtures/report_extra_block.txt", &gn);
    u32 w = da_format_report(&rep, text, sizeof(text));

    CHECK_EQ(w, gn);
    CHECK_EQ(w, strlen(text));
    CHECK_MEM(text, golden, gn);
    free(b);
    free(golden);
}

TEST(format_report_names_missing_needed_block) {
    u32 n;
    u8 *b = analyze_keep("adt_no_aic.bin", &n);

    da_format_report(&rep, text, sizeof(text));
    CHECK(strstr(text, "needed blocks: MISSING aic") != NULL);
    CHECK(strstr(text, "R /arm-io/aic needed:aic") != NULL);
    CHECK(strstr(text, "needed blocks: OK") == NULL);
    free(b);
}

TEST(format_report_never_says_enabled) {
    u32 n;
    u8 *b = analyze_keep("../../../devices/t6050/j716s/adt.bin", &n);

    da_format_report(&rep, text, sizeof(text));
    CHECK(strstr(text, "enabled") == NULL);
    CHECK(strstr(text, "Enabled") == NULL);
    CHECK(strstr(text, "\"known\" means a driver exists for this compatible, not that the block is powered or works\n") != NULL);
    for (char *l = text; *l;) { /* no block line carries a verdict word of its own */
        char *e = strchr(l, '\n');

        if ((l[0] == 'Y' || l[0] == 'R') && l[1] == ' ')
            CHECK(memmem(l, (size_t)(e - l), " OK", 3) == NULL);
        l = e ? e + 1 : l + strlen(l);
    }
    free(b);
}

TEST(format_report_truncates_safely) {
    u32 n;
    u8 *b = analyze_keep("../../../devices/t6050/j716s/adt.bin", &n);
    char small[64];

    memset(small, 0x5a, sizeof(small));
    CHECK_EQ(da_format_report(&rep, small, 40), 39);
    CHECK_EQ(small[39], 0);
    CHECK_EQ((u8)small[40], 0x5a); /* nothing written past n */
    CHECK_EQ(da_format_report(&rep, small, 1), 0);
    CHECK_EQ(small[0], 0);
    CHECK_EQ(da_format_report(&rep, small, 0), 0);
    memset(small, 0x5a, sizeof(small));
    CHECK_EQ(da_write_draft(&rep, b, n, small, 40), 39);
    CHECK_EQ(small[39], 0);
    CHECK_EQ((u8)small[40], 0x5a);
    free(b);
}

TEST(draft_has_no_layout_or_cpu_table) {
    u32 n;
    u8 *b = analyze_keep("adt_unknown_board.bin", &n);

    da_write_draft(&rep, b, n, text, sizeof(text));
    CHECK(strstr(text, "[layout]") == NULL);
    CHECK(strstr(text, "[cpu]") == NULL);
    CHECK(strstr(text, "[device]") != NULL);
    CHECK(strstr(text, "# DRAFT written by OpenBoot analysis mode; unverified; edit before submitting\n") == text);
    CHECK(strstr(text, "name = \"unknown (0x6050/0xd)\"") != NULL);
    CHECK(strstr(text, "soc = \"t6050\"") != NULL);
    CHECK(strstr(text, "chip_ids = [0x6050]") != NULL);
    CHECK(strstr(text, "board_ids = [0xd]") != NULL);
    CHECK(strstr(text, "# carveout region-id-45 base 0x") != NULL);
    CHECK(strstr(text, "# yellow: /arm-io/mcc mcc mcc,t6050") != NULL);
    CHECK(strstr(text, "# red: /arm-io/i2c5/mogul-las mogul,a1222") != NULL);
    free(b);
}

TEST(draft_tier_is_experimental) {
    u32 n;
    u8 *b = analyze_keep("adt_unknown_chip.bin", &n);

    da_write_draft(&rep, b, n, text, sizeof(text));
    CHECK(strstr(text, "tier = \"experimental\"\n") != NULL);
    CHECK(strstr(text, "tier = \"supported\"") == NULL);
    CHECK(strstr(text, "soc = \"unknown\"\n") != NULL); /* no descriptor claims 0x8103 */
    CHECK(strstr(text, "name = \"unknown (0x8103/0xc)\"") != NULL);
    free(b);
}

TEST(draft_lists_quirks_as_comments_only) {
    static const struct devtable_entry fake = {.name = "Fake", .soc = "t0000", .board = "j0", .tier = DEVTABLE_TIER_SUPPORTED,
                                               .n_quirks = 2, .quirks = {"alpha-fix", "beta-fix"}};
    u32 n;
    u8 *b = analyze_keep("adt_unknown_board.bin", &n);

    rep.closest = &fake;
    da_write_draft(&rep, b, n, text, sizeof(text));
    CHECK(strstr(text, "names = []\n") != NULL);
    CHECK(strstr(text, "# try: alpha-fix\n# try: beta-fix\n") != NULL);
    CHECK(strstr(text, "soc = \"t0000\"") != NULL);
    for (char *l = text; *l;) { /* the only non-comment mention of a quirk is the empty list */
        char *e = strchr(l, '\n');

        if (strncmp(l, "alpha-fix", 9) == 0 || strncmp(l, "\"alpha-fix\"", 11) == 0)
            CHECK(0);
        l = e ? e + 1 : l + strlen(l);
    }
    free(b);
}

TEST(draft_without_ids_asks_to_fill_them) {
    u8 h[8] = {0};

    CHECK_EQ(da_analyze(h, 8, &rep), DA_OK);
    da_write_draft(&rep, h, 8, text, sizeof(text));
    CHECK(strstr(text, "# chip-id or board-id was not found") != NULL);
    da_format_report(&rep, text, sizeof(text));
    CHECK(strstr(text, "chip-id=? board-id=?") != NULL);
}
