// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Corpus harness for core/agx_fbc.c (not part of `make test`: the dumps are not in the repository).
 *   make fbc_corpus CORPUS=<dir written by tools/agxcap/fbc_export.py>
 *   build/fbc_corpus --exp <set>.exp <set>.rgba     (the post-pass target of a replay set against its expected image)
 * For every texture of DIR/manifest.txt it decodes NAME.bin with agx_fbc_decode and compares with agxfb.py's decode (NAME.py) pixel for pixel, with the CPU-read
 * reference (NAME.ref) where there is one, and (compressed textures up to 256x256) the C encoder with agxfb.py's encode (NAME.enc). Prints one line per texture
 * that differs and the counts; exit 0 only when every texture agxfb.py decodes fully (no unknown subtile) agrees with it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_fbc.h"

static uint8_t *slurp(const char *dir, const char *name, const char *ext, size_t *n)
{
    char p[1024];
    FILE *f;
    uint8_t *b;
    long len;

    snprintf(p, sizeof p, "%s/%s.%s", dir, name, ext);
    f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)len + 1);
    if (fread(b, 1, (size_t)len, f) != (size_t)len)
        exit(2);
    fclose(f);
    *n = (size_t)len;
    return b;
}

/* fbc_corpus --exp FILE.exp FILE.rgba: the post-pass render target of a replay set (AGXEXP01: 0x40 header, then the storage + tag plane) decoded by the C code and
 * judged against the expected image file (AGXRGB01) the way the monitor does (the same view functions) */
#include "agx_fbc_view.h"
static int exp_mode(const char *expf, const char *rgbaf)
{
    size_t ne, nr;
    uint8_t *e, *g, *out;
    struct agx_rgba r;
    struct agx_fbc_surf s;
    struct agx_fbc_stats st;
    struct agx_fbv_res v;
    uint32_t w, h, rt_len;
    char a[1024], b[1024];

    snprintf(a, sizeof a, "%s", expf);
    snprintf(b, sizeof b, "%s", rgbaf);
    {
        FILE *f = fopen(a, "rb");
        if (!f || (fseek(f, 0, SEEK_END), 0)) return 2;
        ne = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        e = malloc(ne);
        if (fread(e, 1, ne, f) != ne) return 2;
        fclose(f);
        f = fopen(b, "rb");
        if (!f) return 2;
        fseek(f, 0, SEEK_END);
        nr = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        g = malloc(nr);
        if (fread(g, 1, nr, f) != nr) return 2;
        fclose(f);
    }
    w = e[0x10] | e[0x11] << 8; h = e[0x14] | e[0x15] << 8; rt_len = e[0x18] | e[0x19] << 8 | e[0x1a] << 16;
    if (agx_rgba_open(&r, g, nr) != AGX_OK || memcmp(e, "AGXEXP01", 8) || agx_fbc_layout(&s, w, h, AGX_FBC_RGBA8, 1, 1) != AGX_OK || s.data_bytes + s.tag_bytes > rt_len) {
        printf("exp_mode: bad inputs\n");
        return 2;
    }
    out = malloc((size_t)w * h * 4);
    if (agx_fbc_decode(&s, e + 0x40, s.data_bytes, e + 0x40 + s.data_bytes, s.tag_bytes, out, (size_t)w * h * 4, &st) != AGX_OK) {
        printf("exp_mode: decode refused\n");
        return 1;
    }
    agx_fbv_compare(out, w, h, &r, &v);
    printf("%s: %ux%u, %u solid %u raw %u comp %u unknown subtiles; of %u pixels: %u equal, %u differ\n", expf, w, h, st.solid, st.raw, st.comp, st.unknown, w * h, v.equal, v.differ);
    return v.differ != 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--exp"))
        return exp_mode(argv[2], argv[3]);
    char man[1024], line[512];
    FILE *m;
    unsigned total = 0, agree = 0, bad = 0, unsup = 0, ref_ok = 0, ref_n = 0, enc_ok = 0, enc_n = 0, unk_py = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    snprintf(man, sizeof man, "%s/manifest.txt", argv[1]);
    m = fopen(man, "r");
    if (!m) {
        perror(man);
        return 2;
    }
    while (fgets(line, sizeof line, m)) {
        char name[256];
        unsigned w, h, mtl, lv, comp, unk;
        size_t nb, np, nr, ne;
        uint8_t *bin, *py, *ref, *enc, *out;
        struct agx_fbc_surf s;
        struct agx_fbc_stats st;
        int f;
        agx_status rc;

        if (sscanf(line, "%255s %u %u %u %u %u %u", name, &w, &h, &mtl, &lv, &comp, &unk) != 7)
            continue;
        total++;
        f = agx_fbc_fmt_from_mtl(mtl);
        bin = slurp(argv[1], name, "bin", &nb);
        py = slurp(argv[1], name, "py", &np);
        ref = slurp(argv[1], name, "ref", &nr);
        enc = slurp(argv[1], name, "enc", &ne);
        if (f < 0 || !bin || !py) {
            unsup++;
            printf("%-44s %ux%u mtl %u: format not supported by agx_fbc\n", name, w, h, mtl);
            goto next;
        }
        if (agx_fbc_layout(&s, w, h, (unsigned)f, lv, comp) != AGX_OK || nb < s.data_bytes + s.tag_bytes) {
            bad++;
            printf("%-44s layout/size mismatch (have %zu)\n", name, nb);
            goto next;
        }
        out = malloc((size_t)w * h * s.bpp);
        rc = agx_fbc_decode(&s, bin, s.data_bytes, comp ? bin + s.data_bytes : NULL, s.tag_bytes, out, (size_t)w * h * s.bpp, &st);
        if (rc != AGX_OK || np != (size_t)w * h * s.bpp || memcmp(out, py, np) != 0) {
            bad++;
            printf("%-44s %ux%u %s: DIFFERS from agxfb.py (status %d, unknown %u)\n", name, w, h, agx_fbc_fmt_name((unsigned)f), (int)rc, st.unknown);
        } else {
            agree++;
            if (unk)
                unk_py++;
        }
        if (ref && nr >= np) {
            ref_n++;
            ref_ok += memcmp(out, ref, np) == 0;
        }
        if (enc && comp) {
            struct agx_fbc_surf e1; /* agxfb.py encode() knows no mip chain: compare on the level-0 layout */
            uint8_t *d, *t;

            agx_fbc_layout(&e1, w, h, (unsigned)f, 1, 1);
            s = e1;
            d = malloc(s.data_bytes);
            t = malloc(s.tag_bytes);
            enc_n++;
            if (agx_fbc_encode(&s, py, np, 1, d, s.data_bytes, t, s.tag_bytes) == AGX_OK && ne == s.data_bytes + s.tag_bytes && !memcmp(d, enc, s.data_bytes) &&
                !memcmp(t, enc + s.data_bytes, s.tag_bytes))
                enc_ok++;
            else
                printf("%-44s encoder differs from agxfb.py encode\n", name);
            free(d);
            free(t);
        }
        free(out);
    next:
        free(bin);
        free(py);
        free(ref);
        free(enc);
    }
    printf("fbc_corpus: %u textures; C decode == agxfb.py on %u (%u of them with unknown subtiles agxfb.py also marks), differs %u, format unsupported %u;\n"
           "            C decode == CPU-read reference on %u of %u; C encode == agxfb.py encode on %u of %u\n",
           total, agree, unk_py, bad, unsup, ref_ok, ref_n, enc_ok, enc_n);
    return bad ? 1 : 0;
}
