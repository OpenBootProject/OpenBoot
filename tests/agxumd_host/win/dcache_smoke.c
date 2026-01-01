// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcache_smoke.c - the Win32 branch of agxumd_dcache.c on a Windows host (tests/agxumd_host/win/dcache_smoke.sh builds it with cl /W4 /WX and runs it):
 * round trip, replace of an entry while a reader holds it open, bad entries, the size cap, the PE module id, and three processes hammering the same keys.  Prints PASS / FAIL lines, exit 0 = all pass. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_dcache.h"

static int fails;
#define CK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void key_of(int i, uint8_t k[32]) { agx_sha256 s; agx_sha256_init(&s); agx_sha256_update(&s, &i, sizeof i); agx_sha256_final(&s, k); }
static void value_of(int i, uint8_t *v, size_t n) { size_t j; for (j = 0; j < n; j++) v[j] = (uint8_t)(i * 31 + j * 7); }

static int hammer(const char *dir, int w)
{
    agx_dcache *c = agx_dcache_open(dir, NULL, 0, NULL, NULL);
    int round, i, bad = c ? 0 : 1;
    agx_dcache_stats st;

    for (round = 0; c && round < 30; round++)
        for (i = 0; i < 64; i++) {
            uint8_t k[32], v[3000], *got = NULL;
            size_t n = 0, vn = 1000 + (size_t)i * 30;

            key_of(i, k); value_of(i, v, vn);
            if (agx_dcache_get(c, k, &got, &n) == 1 && (n != vn || memcmp(got, v, vn) != 0))
                bad++;
            free(got);
            if ((i + w + round) % 2 == 0)
                (void)agx_dcache_put(c, k, v, vn);         /* a failed rename under contention is allowed (counted), a torn entry is not */
        }
    agx_dcache_get_stats(c, &st);
    bad += (int)st.bad;
    printf("hammer %d: hits %u writes %u write_fails %u bad %u\n", w, st.hits, st.writes, st.write_fails, st.bad);
    agx_dcache_close(c);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    char dir[MAX_PATH], p[1024], id[128], cmd[2048];
    uint8_t k[32], v[5000], *got = NULL;
    size_t n = 0;
    agx_dcache *c;
    agx_dcache_stats st;
    HANDLE h, pr[2];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    int i;
    DWORD code;

    if (argc == 4 && strcmp(argv[1], "hammer") == 0)
        return hammer(argv[2], atoi(argv[3]));
    if (argc != 2) { printf("usage: dcache_smoke <dir>\n"); return 2; }
    _snprintf_s(dir, sizeof dir, _TRUNCATE, "%s\\nested\\shadercache", argv[1]);
    agx_dcache_module_id(id, sizeof id);
    printf("module id: %s\n", id);
    CK(strncmp(id, "pe ", 3) == 0 && strcmp(id, "pe unknown") != 0);
    c = agx_dcache_open(dir, NULL, 0, NULL, NULL);
    CK(c != NULL);
    if (!c) return 1;
    key_of(1, k); value_of(1, v, sizeof v);
    CK(agx_dcache_get(c, k, &got, &n) == 0);
    CK(agx_dcache_put(c, k, v, sizeof v) == 0);
    CK(agx_dcache_get(c, k, &got, &n) == 1 && n == sizeof v && memcmp(got, v, n) == 0);
    free(got); got = NULL;
    /* replace while a reader holds the entry open the way agx_dcache_get opens it */
    agx_dcache_entry_path(c, k, p, sizeof p);
    h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CK(h != INVALID_HANDLE_VALUE);
    CK(agx_dcache_put(c, k, v, sizeof v) == 0);
    CloseHandle(h);
    CK(agx_dcache_get(c, k, &got, &n) == 1 && n == sizeof v);
    free(got); got = NULL;
    /* a corrupted payload byte: a miss, then rewritten */
    h = CreateFileA(p, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        uint8_t b = 0x5a; DWORD wr = 0;
        SetFilePointer(h, AGX_DCACHE_HDR_BYTES + 7, NULL, FILE_BEGIN);
        WriteFile(h, &b, 1, &wr, NULL);
        CloseHandle(h);
    }
    CK(agx_dcache_get(c, k, &got, &n) == 0);
    agx_dcache_get_stats(c, &st);
    CK(st.bad == 1);
    CK(agx_dcache_put(c, k, v, sizeof v) == 0);
    CK(agx_dcache_get(c, k, &got, &n) == 1);
    free(got); got = NULL;
    agx_dcache_close(c);
    /* the size cap */
    c = agx_dcache_open(dir, NULL, 64u << 10, NULL, NULL);
    for (i = 0; c && i < 100; i++) {
        key_of(1000 + i, k); value_of(i, v, 4000);
        CK(agx_dcache_put(c, k, v, 4000) == 0);
    }
    agx_dcache_get_stats(c, &st);
    printf("cap: evicted %u\n", st.evicted);
    CK(st.evicted > 0);
    key_of(1099, k);
    CK(agx_dcache_get(c, k, &got, &n) == 1);
    free(got); got = NULL;
    agx_dcache_close(c);
    /* two child processes and this one at once */
    for (i = 0; i < 2; i++) {
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        _snprintf_s(cmd, sizeof cmd, _TRUNCATE, "\"%s\" hammer \"%s\" %d", argv[0], dir, i + 1);
        CK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
        pr[i] = pi.hProcess;
        CloseHandle(pi.hThread);
    }
    CK(hammer(dir, 0) == 0);
    WaitForMultipleObjects(2, pr, TRUE, 120000);
    for (i = 0; i < 2; i++) {
        CK(GetExitCodeProcess(pr[i], &code) && code == 0);
        CloseHandle(pr[i]);
    }
    printf("%s dcache_smoke (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
