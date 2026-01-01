// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usage: nvme_r1_replay <s1-gpt-hex.txt> <r1 dir> <report.md> [--window <first-hex>,<last-hex>]
 * Replays <r1 dir>/r1_gpt_writes.bin and r1_order.txt (nvme_reh_report.py --extract-gpt) on the S1 GPT through the window guard (refuse policy) and
 * the validate policy, and compares the outcome with the verdict on the last line of the report. The window is the one built into nvme_window_cfg.h,
 * and the disk after the replay must still pass med_window_check with those constants; --window replaces both (for fixtures of another disk). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r1_replay.h"
#include "nvme_window_cfg.h"

static struct gpt_raw s1;

static u8 *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    u8 *b;
    long n;
    if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET)) {
        fprintf(stderr, "nvme_r1_replay: cannot read %s\n", path);
        exit(2);
    }
    b = calloc((size_t)n + 1, 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n)
        exit(2);
    fclose(f);
    *len = (size_t)n;
    return b;
}

/* the `gpt-hex: <idx> lba=<hex> off=<hex4> <64 hex>` lines of the S1 capture: 11 blocks of 128 lines each */
static void parse_s1(const char *path)
{
    size_t len, seen = 0;
    char *t = (char *)slurp(path, &len);
    u64 lbas[GPT_RAW_LBAS] = {0};
    bool have[GPT_RAW_LBAS][128] = {{false}};

    for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
        unsigned idx, off;
        unsigned long long lba;
        char hex[65];
        if (sscanf(line, "gpt-hex: %u lba=%llx off=%x %64s", &idx, &lba, &off, hex) != 4 || strlen(hex) != 64 || idx >= GPT_RAW_LBAS || off % 32 || off >= 4096) {
            if (!strncmp(line, "gpt-hex:", 8)) {
                fprintf(stderr, "nvme_r1_replay: bad S1 line\n");
                exit(2);
            }
            continue;
        }
        for (int i = 0; i < 32; i++) {
            unsigned b;
            sscanf(hex + 2 * i, "%2x", &b);
            s1.blk[idx][off + i] = (u8)b;
        }
        if (!have[idx][off / 32])
            seen++;
        have[idx][off / 32] = true;
        lbas[idx] = lba;
    }
    if (seen != GPT_RAW_LBAS * 128) {
        fprintf(stderr, "nvme_r1_replay: the S1 capture has %zu of %u lines\n", seen, GPT_RAW_LBAS * 128);
        exit(2);
    }
    s1.bak_arr_lba = lbas[6];
    s1.bak_hdr_lba = lbas[10];
}

/* an owner outcome needs the report to name the same reason: the replay's refusal text ("apple-slot 1", "pmbr"), or the revert of a flush-split, on an "owner:" line */
static bool report_names_reason(const char *rep, const struct r1_result *r)
{
    const char *needle = r->why[0] ? r->why : r->reverts ? "flush-split" : NULL;

    if (strcmp(r->outcome, "owner"))
        return true;
    for (const char *l = rep; needle && l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        size_t n = strcspn(l, "\n");
        char line[256];

        if (!strncmp(l, "owner: ", 7) && n < sizeof(line)) {
            memcpy(line, l, n);
            line[n] = 0;
            if (strstr(line, needle))
                return true;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    struct med_window_cfg cfg = {.first = NVME_WINDOW_FIRST, .last = NVME_WINDOW_LAST, .disk_guid = NVME_WINDOW_DISK_GUID, .esp = NVME_WINDOW_ESP_GUID,
                                 .win = NVME_WINDOW_WIN_GUID, .msr = NVME_WINDOW_MSR_GUID, .winre = NVME_WINDOW_WINRE_GUID,
                                 .apple_digest = NVME_WINDOW_APPLE_DIGEST, .apple_count = NVME_WINDOW_APPLE_COUNT, .lba_bytes = 4096};
    struct gpt_win win = {NVME_WINDOW_FIRST, NVME_WINDOW_LAST};
    const struct med_window_cfg *use_cfg = &cfg;
    struct r1_result r;
    size_t n, nrep, nord;
    char dir[512], *rep, *verdict;
    u8 *recs;
    char *order;
    int rc;
    bool pass;

    if (argc != 4 && argc != 6) {
        fprintf(stderr, "usage: nvme_r1_replay <s1-gpt-hex.txt> <r1 dir> <report.md> [--window <first-hex>,<last-hex>]\n");
        return 2;
    }
    if (argc == 6) {
        unsigned long long f, l;
        if (strcmp(argv[4], "--window") || sscanf(argv[5], "%llx,%llx", &f, &l) != 2)
            return 2;
        win = (struct gpt_win){f, l};
        use_cfg = NULL;
    }
    parse_s1(argv[1]);
    snprintf(dir, sizeof(dir), "%s/r1_gpt_writes.bin", argv[2]);
    recs = slurp(dir, &n);
    snprintf(dir, sizeof(dir), "%s/r1_order.txt", argv[2]);
    order = (char *)slurp(dir, &nord);
    rep = (char *)slurp(argv[3], &nrep);
    verdict = strstr(rep, "reh-report: verdict=");
    if (!verdict) {
        fprintf(stderr, "nvme_r1_replay: no reh-report line in %s\n", argv[3]);
        return 2;
    }
    verdict += strlen("reh-report: verdict=");
    verdict[strcspn(verdict, " \n")] = 0;
    rc = r1_replay(&s1, win, use_cfg, recs, n, order, &r);
    if (rc) {
        printf("r1-replay: FAIL the writes file and the order file do not agree\n");
        return 1;
    }
    printf("replay: writes=%u flushes=%u refuse-refused=%u commits=%u noops=%u refused=%u reverts=%u why='%s'\n", r.writes, r.flushes, r.refuse_refused, r.commits,
           r.noops, r.refused, r.reverts, r.why);
    printf("replay: tables-valid=%d apple-same=%d window-ok=%d outcome=%s report=%s\n", r.tables_valid, r.apple_same, r.window_ok, r.outcome, verdict);
    pass = !strcmp(r.outcome, verdict) && r.refuse_refused == r.writes && r.window_ok && r.apple_same && report_names_reason(rep, &r);
    if (!strcmp(r.outcome, "validate") && r.commits)
        pass = pass && r.tables_valid;
    printf("r1-replay: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
