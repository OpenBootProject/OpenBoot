// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* core/agx_regq.h: the RtlQueryRegistryValues table is built from a descriptor list with the terminator guaranteed (bugcheck 0x7E class: q[40] held 39 values + RenderBase). The header is compiled here against stand-in WDK types. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "agx_test.h"

typedef wchar_t WCHAR;
typedef const WCHAR *PCWSTR;
typedef WCHAR *PWSTR;
typedef unsigned char *PUCHAR;
typedef struct {
    unsigned long QueryRoutine_unused;
    unsigned long Flags;
    PWSTR Name;
    void *EntryContext;
    unsigned long DefaultType;
    void *DefaultData;
    unsigned long DefaultLength;
} RTL_QUERY_REGISTRY_TABLE;
#define RTL_QUERY_REGISTRY_DIRECT 0x20
#define RTL_QUERY_REGISTRY_TYPECHECK 0x100
#define RTL_QUERY_REGISTRY_TYPECHECK_SHIFT 24
#define REG_NONE 0
#define REG_SZ 1
#define REG_DWORD 4
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#include "agx_regq.h"

struct dst { unsigned v[80]; };
#define N 64
static struct agx_regq_dw g_dw[N];
static const WCHAR g_nm[] = L"V";

static int is_zero(const RTL_QUERY_REGISTRY_TABLE *e)
{
    static const RTL_QUERY_REGISTRY_TABLE z;
    return memcmp(e, &z, sizeof z) == 0;
}

TEST(terminator_is_zero_for_every_count_and_optional_string_entry) {
    unsigned i;

    for (i = 0; i < N; i++) {
        g_dw[i].name = g_nm;
        g_dw[i].off = i * sizeof(unsigned);
    }
    for (unsigned ndw = 0; ndw <= N; ndw++)
        for (unsigned with_str = 0; with_str < 2; with_str++) {
            struct dst d;
            WCHAR s[4];
            unsigned cap = ndw + with_str + 1; /* the tightest legal table */
            RTL_QUERY_REGISTRY_TABLE *q = malloc((cap + 3) * sizeof *q);
            unsigned live;

            memset(q, 0xa5, (cap + 3) * sizeof *q); /* dirty stack / pool */
            live = agx_regq_build(q, cap, g_dw, ndw, &d, with_str ? g_nm : NULL, s);
            CHECK_EQ(live, ndw + with_str);
            CHECK(is_zero(&q[live]));
            for (i = 0; i < live; i++)
                CHECK(q[i].Name != NULL);
            if (live && ndw)
                CHECK_EQ((size_t)((unsigned char *)q[ndw - 1].EntryContext - (unsigned char *)&d), g_dw[ndw - 1].off);
            if (with_str)
                CHECK(q[ndw].EntryContext == s);
            /* one entry short: refused, and the table is all zero (a query reads nothing) */
            if (cap > 1) {
                live = agx_regq_build(q, cap - 1, g_dw, ndw, &d, with_str ? g_nm : NULL, s);
                CHECK_EQ(live, 0xffffffffu);
                CHECK(is_zero(&q[0]));
            }
            free(q);
        }
}

TEST(slot_macros_are_values_plus_string_plus_terminator) {
    static const struct agx_regq_dw a[7] = {{0}};
    CHECK_EQ(AGX_REGQ_SLOTS(a), 9);
    CHECK_EQ(AGX_REGQ_SLOTS_NOSTR(a), 8);
    CHECK_EQ(AGX_REGQ_COUNT(a), 7);
}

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

/* Text guard: no RTL_QUERY_REGISTRY_TABLE array in the KMD / UMD sources has a hand-written size. */
TEST(no_query_table_has_a_hand_written_size) {
    static const char *files[] = {"../../win/gpu/agxkmd/wddm/agx_wddm_aux.c", "../../win/gpu/agxkmd/sys/agx_sys.c"};

    for (unsigned f = 0; f < 2; f++) {
        char *src = slurp(files[f]);
        const char *p;
        unsigned seen = 0;

        CHECK(src != NULL);
        if (!src)
            continue;
        for (p = src; (p = strstr(p, "RTL_QUERY_REGISTRY_TABLE q[")) != NULL; p++) {
            seen++;
            CHECK(strncmp(p + 27, "AGX_REGQ_SLOTS", 14) == 0);
        }
        CHECK(seen >= 1);
        CHECK(strstr(src, "agx_regq_build(") != NULL);
        free(src);
    }
}
