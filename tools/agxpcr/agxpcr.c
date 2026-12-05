// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxpcr: host decoder of agxkmd's persistent crumb ring (C:\Windows\Temp\agxkmd-crumbs.bin, the raw ring the driver's ticker / named flushes write; format core/agx_pcr.h).
 * The .txt next to it is the same text, but only as of the last named flush; the .bin is also written by the ticker every ~300 ms, so after a hang it is the newer one.
 * Build: cc -O1 -I win/gpu/agxkmd/core -o agxpcr tools/agxpcr/agxpcr.c win/gpu/agxkmd/core/agx_pcr.c
 * Use:   agxpcr crumbs.bin [from_seq]    -> a header line (valid, next / oldest seq, instance), then one line per record: seq, instance, seconds since that instance's DriverEntry, text */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "agx_pcr.h"

int main(int argc, char **argv)
{
    static unsigned char buf[AGX_PCR_BYTES];
    FILE *f;
    size_t n, m, cap = 8u << 20;
    uint32_t next = 0, from = 0;
    char *out;

    if (argc < 2) {
        fprintf(stderr, "usage: %s crumbs.bin [from_seq]\n", argv[0]);
        return 2;
    }
    if (argc > 2)
        from = (uint32_t)strtoul(argv[2], NULL, 0);
    f = fopen(argv[1], "rb");
    if (f == NULL) {
        perror(argv[1]);
        return 1;
    }
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (n != AGX_PCR_BYTES)
        fprintf(stderr, "%s: %zu bytes, the ring is %u: decoding what is there\n", argv[1], n, (unsigned)AGX_PCR_BYTES);
    printf("# valid %d, %zu bytes, next seq %u, oldest seq %u, instance %u\n", agx_pcr_valid(buf, (uint32_t)n), n, agx_pcr_next_seq(buf), agx_pcr_oldest_seq(buf, (uint32_t)n), agx_pcr_inst(buf));
    out = malloc(cap);
    if (out == NULL)
        return 1;
    m = agx_pcr_format(buf, (uint32_t)n, from, out, cap, &next);
    fwrite(out, 1, m, stdout);
    free(out);
    return 0;
}
