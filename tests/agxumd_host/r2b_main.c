// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rpl2bridge command line: rpl2bridge <set.rpl> <outdir> <name> [--any-value] [--own-buffer] [--rt VA SIZE] [--pre USERBLOCK VA SIZE] [expectation sidecar extensions...]
 * --any-value: validate as the KMD's file render job does (AGX_SUBMIT_LIM_REPLAY); --own-buffer: a set outside the arena windows (staged in the core's own buffer); --rt: the target of the set's pass when it has no kind-2 segment; --pre: one more render record
 * before the set's own (the source pass of a two-record job, P9HANG round 13: tools/agxcap/gen_job.py writes all three).
 * writes <outdir>/<name>.rpl, <name>.crc and copies <set>.<ext> to <outdir>/<name>.<ext> for each extension given (default: exp rgba mask, those that exist) */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "rpl2bridge.h"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    uint8_t *b;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int spit(const char *path, const void *d, size_t n)
{
    FILE *f = fopen(path, "wb");
    int ok;

    if (!f)
        return -1;
    ok = fwrite(d, 1, n, f) == n;
    ok &= fclose(f) == 0;
    return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
    static const char *dflt[] = { "exp", "rgba", "mask" };
    const char *setp, *outdir, *name;
    char path[1100], base[1024], err[600], crc[10];
    size_t sl = 0, cl = 0;
    uint8_t *set, *cont = NULL;
    struct r2b_info in;
    const char **ext = dflt;
    int next = 3, use_hints = 0;
    struct r2b_head_hints hints = { .set_policy = 1 };
    uint8_t *pre = NULL;

    if (argc < 4) {
        fprintf(stderr, "usage: %s <set.rpl> <outdir> <name> [ext...]\n", argv[0]);
        return 2;
    }
    setp = argv[1]; outdir = argv[2]; name = argv[3];
    {
        int i = 4;

        while (i < argc && !strncmp(argv[i], "--", 2)) {
            if (!strcmp(argv[i], "--any-value")) {
                hints.any_value = 1;
                i += 1;
            } else if (!strcmp(argv[i], "--own-buffer")) {
                hints.own_buffer_ok = 1;
                i += 1;
            } else if (!strcmp(argv[i], "--rt") && i + 2 < argc) {
                hints.rt_va = strtoull(argv[i + 1], NULL, 0);
                hints.rt_size = (uint32_t)strtoul(argv[i + 2], NULL, 0);
                i += 3;
            } else if (!strcmp(argv[i], "--pre") && i + 3 < argc) {
                size_t pl = 0;

                pre = slurp(argv[i + 1], &pl);
                if (!pre || pl != 0x9d0) {
                    fprintf(stderr, "rpl2bridge: %s is not a 0x9d0-byte user block\n", argv[i + 1]);
                    return 1;
                }
                hints.pre_rec = pre;
                hints.pre_rt_va = strtoull(argv[i + 2], NULL, 0);
                hints.pre_rt_size = (uint32_t)strtoul(argv[i + 3], NULL, 0);
                i += 4;
            } else {
                fprintf(stderr, "rpl2bridge: unknown or incomplete option %s\n", argv[i]);
                return 2;
            }
            use_hints = 1;
        }
        if (argc > i) {
            ext = (const char **)(argv + i);
            next = argc - i;
        }
    }
    set = slurp(setp, &sl);
    if (!set) {
        fprintf(stderr, "rpl2bridge: cannot read %s\n", setp);
        return 1;
    }
    if (r2b_convert_ex(set, sl, use_hints ? &hints : NULL, &cont, &cl, &in, err, sizeof err) != 0) {
        fprintf(stderr, "rpl2bridge: REFUSED %s: %s\n", setp, err);
        if (in.notes[0])
            fprintf(stderr, "  notes: %s\n", in.notes);
        return 1;
    }
    if (mkdir(outdir, 0777) != 0 && errno != EEXIST) {
        perror("mkdir");
        return 1;
    }
    r2b_crc_sidecar(cont, cl, crc);
    snprintf(path, sizeof path, "%s/%s.rpl", outdir, name);
    if (spit(path, cont, cl) != 0) return 1;
    snprintf(path, sizeof path, "%s/%s.crc", outdir, name);
    if (spit(path, crc, 9) != 0) return 1;
    snprintf(base, sizeof base, "%s", setp);
    if (strlen(base) > 4 && !strcmp(base + strlen(base) - 4, ".rpl"))
        base[strlen(base) - 4] = 0;
    for (int i = 0; i < next; i++) {
        size_t xl = 0;
        uint8_t *x;

        snprintf(path, sizeof path, "%s.%s", base, ext[i]);
        x = slurp(path, &xl);
        if (!x) {
            printf("  sidecar .%s: not present next to the set\n", ext[i]);
            continue;
        }
        snprintf(path, sizeof path, "%s/%s.%s", outdir, name, ext[i]);
        if (spit(path, x, xl) != 0) return 1;
        printf("  sidecar .%s: %zu bytes copied\n", ext[i], xl);
        free(x);
    }
    printf("%s: %zu bytes (set %zu), crc %.8s, %u segments, %u relocation sites applied (%u unresolved), blob %u bytes at 0x%x\n", name, cl, sl, crc, in.nseg, in.relocs, in.unresolved, in.abi_len, in.abi_off);
    printf("  target %ux%u at 0x%llx (0x%llx bytes, %s), tile %ux%u, stream 0x%llx+0x%llx, shaders 0x%llx+0x%llx\n", in.width, in.height, (unsigned long long)in.rt_va, (unsigned long long)in.rt_size,
           in.layout ? "compressed" : "linear", in.tile_w, in.tile_h, (unsigned long long)in.stream_va, (unsigned long long)in.stream_size, (unsigned long long)in.shaders_va,
           (unsigned long long)in.shaders_size);
    printf("  notes: %s\n", in.notes);
    free(cont);
    free(set);
    free(pre);
    return 0;
}
