// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dxbc2dxil_probe: runs the UMD glue (agxumd_dxbc.c) on DXBC files, both ways the D3D12 UMD can get a shader.
 *   dxbc2dxil_probe OUTDIR a.dxbc b.dxbc ...
 * per input writes OUTDIR/<name>.conv.cso (container -> IDxbcConverter::Convert) and OUTDIR/<name>.drv.bin (tokens + signatures taken from the container's
 * ISGN/OSGN/PSGN parts -> ConvertInDriver, the form D3D11On12 gives a driver) and prints one line per input.  Builds with MSVC (win\build.cmd). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "agxumd_dxbc.h"

static uint32_t rd(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc((size_t)sz);
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static int spit(const char *dir, const char *name, const char *ext, const void *p, size_t n)
{
    char path[1024];
    FILE *f;

    snprintf(path, sizeof path, "%s/%s.%s", dir, name, ext);
    f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(p, 1, n, f);
    fclose(f);
    return 0;
}

static const uint8_t *part(const uint8_t *c, size_t n, const char *fcc, uint32_t *sz)
{
    uint32_t cnt = rd(c + 28), i;

    for (i = 0; i < cnt; i++) {
        uint32_t off = rd(c + 32 + 4 * i);
        if (off + 8 > n) return NULL;
        if (memcmp(c + off, fcc, 4) == 0) { *sz = rd(c + off + 4); return c + off + 8; }
    }
    return NULL;
}

/* ISGN/OSGN/PSGN (and the ISG1/OSG1 forms): u32 count, u32 8, then elements.  24 bytes: name, index, sysval, comptype, reg, mask|rwmask<<8.  32 bytes (…1): stream first and min precision last. */
static int sig_from(const uint8_t *c, size_t n, const char *a, const char *b, agx_dxbc_sig_entry *e, uint32_t max)
{
    uint32_t sz = 0, cnt, i, esz;
    const uint8_t *p = part(c, n, a, &sz);

    esz = 24;
    if (!p) { p = part(c, n, b, &sz); esz = 32; }
    if (!p) return 0;
    cnt = rd(p);
    if (cnt > max) cnt = max;
    for (i = 0; i < cnt; i++) {
        const uint8_t *q = p + 8 + i * esz;

        memset(&e[i], 0, sizeof e[i]);
        if (esz == 24) {
            e[i].system_value = rd(q + 8); e[i].component_type = rd(q + 12); e[i].reg = rd(q + 16); e[i].mask = q[20];
        } else {
            e[i].stream = (uint8_t)rd(q); e[i].system_value = rd(q + 12); e[i].component_type = rd(q + 16); e[i].reg = rd(q + 20); e[i].mask = q[24]; e[i].min_precision = rd(q + 28);
        }
    }
    return (int)cnt;
}

int main(int argc, char **argv)
{
    int i, bad = 0;

    if (argc < 3) { fprintf(stderr, "usage: dxbc2dxil_probe OUTDIR files...\n"); return 2; }
    printf("dxilconv available: %d\n", agx_dxbc_available());
    for (i = 2; i < argc; i++) {
        size_t n = 0, outn = 0, tn = 0;
        uint8_t *c = slurp(argv[i], &n);
        char name[256], err[400] = "";
        const char *base = strrchr(argv[i], '\\'), *b2 = strrchr(argv[i], '/'), *dot;
        void *out = NULL;
        int rc;
        uint32_t szs = 0;
        const uint8_t *tok;
        agx_dxbc_sig_entry in[32], ou[32], pc[32];
        agx_dxbc_sigs sg;

        if (b2 > base) base = b2;
        base = base ? base + 1 : argv[i];
        snprintf(name, sizeof name, "%s", base);
        dot = strrchr(name, '.'); if (dot) name[dot - name] = 0;
        if (!c) { printf("%-12s cannot read\n", name); bad++; continue; }
        rc = agx_dxbc_convert(c, n, NULL, &out, &outn, err, sizeof err);
        printf("%-12s container: rc=%d %zu -> %zu bytes %s\n", name, rc, n, outn, rc ? err : "");
        if (rc == 0) spit(argv[1], name, "conv.cso", out, outn); else bad++;
        agx_dxbc_free(out); out = NULL; outn = 0;
        tok = part(c, n, "SHEX", &szs);
        if (!tok) tok = part(c, n, "SHDR", &szs);
        if (!tok) { printf("%-12s no SHEX/SHDR part\n", name); bad++; free(c); continue; }
        memset(&sg, 0, sizeof sg);
        sg.nin = (uint32_t)sig_from(c, n, "ISGN", "ISG1", in, 32);
        sg.nout = (uint32_t)sig_from(c, n, "OSGN", "OSG1", ou, 32);
        sg.npc = (uint32_t)sig_from(c, n, "PCSG", "PSG1", pc, 32);
        sg.in = in; sg.out = ou; sg.pc = pc;
        tn = szs;
        rc = agx_dxbc_convert(tok, tn, &sg, &out, &outn, err, sizeof err);
        printf("%-12s in-driver: rc=%d tokens %zu bytes (sig %u/%u/%u) -> %zu bytes %s\n", name, rc, tn, sg.nin, sg.nout, sg.npc, outn, rc ? err : "");
        if (rc == 0) spit(argv[1], name, "drv.bin", out, outn); else bad++;
        agx_dxbc_free(out);
        free(c);
    }
    return bad ? 1 : 0;
}
