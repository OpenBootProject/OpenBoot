// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Test of the ported reference encoder (agx3_ref) against the oracle cases of tests/make_cases.py (or the sweep).
   test_ref DYLIB CASES.tsv OPPROPS.bin OUT.tsv   -> OUT: group source id hex opcode status got_hex   (status: OK = bytes equal the ORIGINAL instruction, ORACLE = equals the oracle's re-encoding only, DIFF, REFUSE, NODEC) */
#include "../src/port/agx3_ref.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
static void segv(int sig, siginfo_t *si, void *u) { (void)u; void *bt[32]; int n = backtrace(bt, 32); fprintf(stderr, "signal %d at %p\n", sig, si->si_addr); backtrace_symbols_fd(bt, n, 2); _exit(139); }
#endif

static int unhex(const char *h, uint8_t *o, int max)
{
    int n = 0;
    while (h[0] && h[1] && n < max) { unsigned v; sscanf(h, "%2x", &v); o[n++] = (uint8_t)v; h += 2; }
    return n;
}
static void tohex(const uint8_t *b, int n, char *o) { for (int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]); o[2 * n] = 0; }

int main(int argc, char **argv)
{
#ifdef __linux__
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; { static char alt[1 << 16]; stack_t ss = { alt, 0, sizeof alt }; sigaltstack(&ss, NULL); } sigaction(SIGABRT, &sa, NULL);
#endif
    if (argc < 5) { fprintf(stderr, "usage\n"); return 2; }
    if (agx3_ref_init(strcmp(argv[1], "-") ? argv[1] : NULL)) { fprintf(stderr, "image load failed\n"); return 1; }
    if (strcmp(argv[3], "-") && agx3_ref_load_opprops(argv[3])) { fprintf(stderr, "opprops load failed\n"); return 1; }
    FILE *f = fopen(argv[2], "r"), *o = fopen(argv[4], "w");
    if (!f || !o) return 1;
    static char line[1 << 16];
    long n = 0, ok = 0, orc = 0, diff = 0, refuse = 0, nodec = 0;
    fclose(f);
    /* proper parse */
    f = fopen(argv[2], "r");
    n = 0;
    while (fgets(line, sizeof line, f)) {
        char *fld[7];
        char *p = line;
        for (int i = 0; i < 7; i++) {
            fld[i] = p;
            char *t = strchr(p, '\t');
            if (!t) { char *nl = strchr(p, '\n'); if (nl) *nl = 0; for (int j = i + 1; j < 7; j++) fld[j] = p + strlen(p); break; }
            *t = 0; p = t + 1;
        }
        { char *nl = strchr(fld[6], '\n'); if (nl) *nl = 0; }
        n++;
        long opc = atol(fld[4]);
        uint8_t orig[32], orac[32], got[32];
        int lo = unhex(fld[3], orig, 32), lc = unhex(fld[6], orac, 32);
        const char *st;
        char gh[80] = "";
        if (opc < 0) { st = "NODEC"; nodec++; }
        else {
            agx3_ref_op ops[24];
            uint8_t expr[24][0x50];
            uint32_t no = 0;
            for (char *s = fld[5]; *s && no < 24;) {
                ops[no].kind = (uint8_t)strtol(s, &s, 10);
                s++;
                if (ops[no].kind == 5) {            /* outer:inner hex of the target expression */
                    unhex(s, expr[no], 0x28); unhex(s + 81, expr[no] + 0x28, 0x28);
                    uint64_t ip = (uint64_t)(uintptr_t)(expr[no] + 0x28);
                    memcpy(expr[no] + 0x18, &ip, 8);
                    ops[no].value = (uint64_t)(uintptr_t)expr[no];
                    s += 80 + 1 + 80;
                } else ops[no].value = strtoull(s, &s, 10);
                no++;
                if (*s == ',') s++;
            }
            if (getenv("AGX_TRACE")) { fprintf(stderr, "case %ld opc %ld ops %s\n", n, opc, fld[5]); }
            int lg = agx3_ref_encode((uint32_t)opc, ops, no, got);
            if (lg == 0) { st = "REFUSE"; refuse++; }
            else {
                tohex(got, lg, gh);
                if (lg == lo && !memcmp(got, orig, lo)) { st = "OK"; ok++; }
                else if (lg == lc && !memcmp(got, orac, lc)) { st = "ORACLE"; orc++; }
                else { st = "DIFF"; diff++; }
            }
        }
        fprintf(o, "%s\t%s\t%s\t%s\t%ld\t%s\t%s\n", fld[0], fld[1], fld[2], fld[3], opc, st, gh);
    }
    fclose(f); fclose(o);
    printf("cases %ld  equal-to-original %ld  equal-to-oracle-only %ld  differ %ld  refuse %ld  not-decodable %ld\n", n, ok, orc, diff, refuse, nodec);
    return 0;
}
