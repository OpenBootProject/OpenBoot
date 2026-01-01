// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* parity.c - see parity.h */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "parity.h"
#include "agx_submit_abi.h"
#include "agx_user_block.h"

static const char *agxgen_dir(void)
{
    const char *v = getenv("AGXGEN_DIR");

    return v && *v ? v : "~/the generator tree";
}

static int exists(const char *path)
{
    struct stat sb;

    return stat(path, &sb) == 0;
}

const char *parity_unavailable(const char *batch_dir)
{
    static char why[1200];
    char p[1024];

    if (system("python3 -c 'import sys' >/dev/null 2>&1") != 0)
        return "python3 is not runnable";
    snprintf(p, sizeof p, "%s/tools/agxgen/bscene.py", agxgen_dir());
    if (!exists(p)) {
        snprintf(why, sizeof why, "%s not readable (AGXGEN_DIR)", p);
        return why;
    }
    snprintf(p, sizeof p, "%s/shaders.json", batch_dir);
    if (!exists(p)) {
        snprintf(why, sizeof why, "%s not readable (the batch directory)", p);
        return why;
    }
    return "";
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc(n ? (size_t)n : 1);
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

static void errf(char *err, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void errf(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!err || !cap)
        return;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static int scratch_dir(char *dir, size_t cap)
{
    const char *t = getenv("TMPDIR");

    snprintf(dir, cap, "%s/agxparity-XXXXXX", t && *t ? t : "/tmp");
    return mkdtemp(dir) ? 0 : -1;
}

static void rm_scratch(const char *dir)
{
    char cmd[1200];

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0) { /* nothing to do: a leftover scratch directory is harmless */ }
}

int parity_build_b(const char *scene_json, size_t json_len, const char *pack_path, const char *batch_dir, const struct r2b_head_hints *hints, uint8_t **cont, size_t *cont_len, char *err, size_t errcap)
{
    char dir[600], sj[700], rpl[700], log[700], cmd[4096];
    uint8_t *set;
    size_t sl = 0;
    int rc;
    char cerr[500];
    struct r2b_info info;

    *cont = NULL;
    if (scratch_dir(dir, sizeof dir) != 0) {
        errf(err, errcap, "cannot make a scratch directory");
        return -1;
    }
    snprintf(sj, sizeof sj, "%s/scene.json", dir);
    snprintf(rpl, sizeof rpl, "%s/out.rpl", dir);
    snprintf(log, sizeof log, "%s/py.log", dir);
    if (spit(sj, scene_json, json_len) != 0) {
        errf(err, errcap, "cannot write %s", sj);
        rm_scratch(dir);
        return -1;
    }
    /* the Python builder with the one rule it lacks (task agx-tex item 1; the second patch lets the scene format take the other sampled 8-bit formats and the hash_bytes contents, texstate.SAMPLED_FORMATS): a pool starts no earlier than the 64 KB page after the end of the previous one (VidMm maps whole 64 KB pages).
     * Identical to next_va of agxumd_gen1.c; a no-op at every size whose allocations already meet it (all the proven ones). */
    snprintf(cmd, sizeof cmd, "cd '%s' && python3 -c \"import sys, runpy; import tools.agxgen.layout as L, tools.agxgen.bscene as B, tools.agxgen.texstate as T; o = L.next_va; L.next_va = lambda va, size: max(o(va, size), (va + size + 0xffff) & ~0xffff); e = B._enum; B._enum = lambda v, vals, w: e(v, tuple(vals) + tuple(T.SAMPLED_FORMATS) if w == 'texture.format' and 'rgba8_unorm' in vals else tuple(vals) + ('hash_bytes', 'bc1_blocks', 'bc3_blocks') if w == 'texture.contents' else vals, w); "
             "sys.argv = ['agxgen'] + sys.argv[1:]; runpy.run_module('tools.agxgen', run_name='__main__')\" build-scene '%s' '%s' --pack '%s' --shaders '%s' >'%s' 2>&1", agxgen_dir(), sj, rpl, pack_path, batch_dir, log);
    rc = system(cmd);
    if (rc != 0) {
        size_t ll = 0;
        uint8_t *l = slurp(log, &ll);
        size_t keep = ll > 900 ? 900 : ll;

        errf(err, errcap, "python build-scene failed (status %d): %.*s", rc, (int)keep, l ? (const char *)l + (ll - keep) : "(no log)");
        free(l);
        rm_scratch(dir);
        return -1;
    }
    set = slurp(rpl, &sl);
    rm_scratch(dir);
    if (!set) {
        errf(err, errcap, "python wrote no container");
        return -1;
    }
    if (r2b_convert_ex(set, sl, hints, cont, cont_len, &info, cerr, sizeof cerr) != 0) {
        errf(err, errcap, "rpl2bridge refused the python container: %s", cerr);
        free(set);
        return -1;
    }
    free(set);
    return 0;
}

static uint32_t ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return ld32(p) | (uint64_t)ld32(p + 4) << 32; }

/* names the place of byte `off` of a bridge container (A's own header says where its parts are; both containers have the same layout when they agree up to there) */
static void where(const uint8_t *c, size_t len, size_t off, char *out, size_t cap)
{
    uint32_t nseg = len >= 0x34 ? ld32(c + 0x10) : 0, rec_off = len >= 0x34 ? ld32(c + 0x18) : 0, seg_off = len >= 0x34 ? ld32(c + 0x20) : 0;
    uint32_t abi_off = len >= 0x34 ? ld32(c + 0x2c) : 0, abi_len = len >= 0x34 ? ld32(c + 0x30) : 0;
    static const char *const hdrname[13] = { "magic", "magic", "version", "flags", "nseg", "nrel", "rec_off", "rec_len", "seg_off", "rel_off", "total", "abi_off", "abi_len" };
    static const char *const segf[8] = { "va", "va", "size", "data_off", "data_len", "data_start", "kind", "call" };

    if (off < 0x34) {
        snprintf(out, cap, "container header word %s (+0x%zx)", hdrname[off / 4 < 13 ? off / 4 : 12], off);
    } else if (off >= rec_off && off < (size_t)rec_off + AGX_USER_BLOCK_BYTES) {
        snprintf(out, cap, "user block +0x%zx (the record's own user word offsets, agx3_user.xml)", off - rec_off);
    } else if (off >= seg_off && off < (size_t)seg_off + 32u * nseg) {
        size_t i = (off - seg_off) / 32, f = ((off - seg_off) % 32) / 4;

        snprintf(out, cap, "segment table entry %zu field %s (+0x%zx)", i, segf[f], (off - seg_off) % 32);
    } else if (abi_off && off >= abi_off && off < (size_t)abi_off + abi_len) {
        size_t o = off - abi_off;
        const char *f = o < 32 ? "submit header" : o < 40 + 32 ? "record header / vdm_stream" : o < 32 + 8 + 16 + 16 ? "state range" : o < 32 + 8 + 48 ? "shaders range" : o < 32 + 8 + 96 ? "colour target descriptor" :
                        o < 32 + 152 ? "bg/eot offsets, clear colour, load action, tile size" : "user block copy in the ABI blob";

        snprintf(out, cap, "ABI v2 blob +0x%zx (%s)", o, f);
    } else {
        size_t i;

        for (i = 0; i < nseg; i++) {
            const uint8_t *s = c + seg_off + 32 * i;
            uint32_t dl = ld32(s + 16), doff = ld32(s + 12), dst = ld32(s + 20);

            if (dl && off >= doff && off < (size_t)doff + dl) {
                snprintf(out, cap, "segment %zu (VA 0x%llx, kind %u) body at +0x%zx = VA 0x%llx", i, (unsigned long long)ld64(s), ld32(s + 24), (size_t)(off - doff + dst), (unsigned long long)(ld64(s) + off - doff + dst));
                return;
            }
        }
        snprintf(out, cap, "padding / unknown region");
    }
}

int parity_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, char *msg, size_t cap)
{
    size_t n = alen < blen ? alen : blen, i, ndiff = 0, first = (size_t)-1;
    char w[300];

    for (i = 0; i < n; i++)
        if (a[i] != b[i]) {
            if (first == (size_t)-1)
                first = i;
            ndiff++;
        }
    if (alen == blen && ndiff == 0) {
        if (cap)
            msg[0] = 0;
        return 0;
    }
    if (first == (size_t)-1)
        first = n;
    where(a, alen, first, w, sizeof w);
    snprintf(msg, cap, "A (%zu bytes) != B (%zu bytes): %zu differing byte(s) in the common part; first at offset 0x%zx: A=%02x B=%02x, in A: %s", alen, blen, ndiff, first,
             first < alen ? a[first] : 0, first < blen ? b[first] : 0, w);
    return 1;
}

int parity_json_equal(const char *json_a, size_t alen, const char *path_b, char *msg, size_t cap)
{
    char dir[600], pa[700], cmd[2600], log[700];
    int rc;

    if (scratch_dir(dir, sizeof dir) != 0)
        return -1;
    snprintf(pa, sizeof pa, "%s/a.json", dir);
    snprintf(log, sizeof log, "%s/cmp.log", dir);
    if (spit(pa, json_a, alen) != 0) {
        rm_scratch(dir);
        return -1;
    }
    snprintf(cmd, sizeof cmd,
             "python3 -I -c \"import json,sys\n"
             "a=json.load(open(sys.argv[1])); b=json.load(open(sys.argv[2]))\n"
             "def walk(x,y,p):\n"
             "    if type(x)!=type(y) and not (isinstance(x,(int,float)) and isinstance(y,(int,float)) and not isinstance(x,bool) and not isinstance(y,bool)):\n"
             "        return p+': type '+type(x).__name__+' vs '+type(y).__name__\n"
             "    if isinstance(x,dict):\n"
             "        for k in sorted(set(x)|set(y)):\n"
             "            if k not in x or k not in y: return p+'/'+k+': key only in '+('A' if k in x else 'B')\n"
             "            r=walk(x[k],y[k],p+'/'+k)\n"
             "            if r: return r\n"
             "        return None\n"
             "    if isinstance(x,list):\n"
             "        if len(x)!=len(y): return p+': length %%d vs %%d'%%(len(x),len(y))\n"
             "        for i,(u,v) in enumerate(zip(x,y)):\n"
             "            r=walk(u,v,p+'[%%d]'%%i)\n"
             "            if r: return r\n"
             "        return None\n"
             "    return None if x==y else p+': %%r vs %%r'%%(x,y)\n"
             "r=walk(a,b,'')\n"
             "print(r or 'EQUAL')\n"
             "sys.exit(1 if r else 0)\" '%s' '%s' >'%s' 2>&1", pa, path_b, log);
    rc = system(cmd);
    {
        size_t ll = 0;
        uint8_t *l = slurp(log, &ll);

        if (l && ll && cap) {
            size_t k = ll < cap - 1 ? ll : cap - 1;

            memcpy(msg, l, k);
            msg[k] = 0;
            while (k && (msg[k - 1] == '\n'))
                msg[--k] = 0;
        }
        free(l);
    }
    rm_scratch(dir);
    return rc == 0 ? 0 : (rc == 256 ? 1 : -1);
}
