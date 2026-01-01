/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot
 *
 * devanalyze [--draft] FILE.adt: the firmware's analyzer (openboot/src/devanalyze.c) over a raw ADT dump.
 * Prints the report, and with --draft the DRAFT device.toml. Exit 0 when every needed block has a node, 1 when one is
 * missing, 2 when the file cannot be read or is not an ADT. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devanalyze.h"

static struct da_report rep;
static char text[1 << 16];

int main(int argc, char **argv)
{
    int draft = 0, i = 1;
    FILE *f;
    long n;
    unsigned char *b;
    int rc;

    if (i < argc && !strcmp(argv[i], "--draft")) {
        draft = 1;
        i++;
    }
    if (i != argc - 1) {
        fprintf(stderr, "usage: devanalyze [--draft] FILE.adt\n");
        return 2;
    }
    f = fopen(argv[i], "rb");
    if (!f) {
        fprintf(stderr, "devanalyze: cannot open %s\n", argv[i]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n > 0 ? (size_t)n : 1);
    if (!b || n < 0 || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "devanalyze: cannot read %s\n", argv[i]);
        return 2;
    }
    fclose(f);
    rc = da_analyze(b, (unsigned)n, &rep);
    if (rc) {
        fprintf(stderr, "devanalyze: %s is not a valid ADT (%d)\n", argv[i], rc);
        return 2;
    }
    if (draft)
        da_write_draft(&rep, b, (unsigned)n, text, sizeof(text));
    else
        da_format_report(&rep, text, sizeof(text));
    fputs(text, stdout);
    free(b);
    return rep.needed_ok ? 0 : 1;
}
