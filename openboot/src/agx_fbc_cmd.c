/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_fbc_cmd.h. */
#include "agx_fwboot.h"
#include "agx_fbc_cmd.h"
#include "agx_fbc.h"
#include "agx_fbc_view.h"
#include "agx_fbc_rt.h"
#include "agx_fbc_judge.h"
#include "agx_rplfile.h"

#define LOG(s, ...) agx_log(&(s)->os.os, __VA_ARGS__)
#ifndef AGX_DIAG
#define AGX_DIAG 0 /* openboot/Makefile passes -DAGX_DIAG=<0|1> to this object as to agx_fwboot.o */
#endif
#if AGX_DIAG
#define FBC_TRACE(s, ...) agx_log(&(s)->os.os, __VA_ARGS__) /* AGX_DIAG breadcrumb before each stick read: a hang inside the USB host stack would show as the last line */
#else
#define FBC_TRACE(s, ...) ((void)0)
#endif

#define FBC_MAXDIM AGX_FBJ_MAXDIM /* each side; w * h <= FBC_MAXPIX (size ladder: 256x256, 512x64); the limits of the core judge (agx_fbc_judge.h) */
#define FBC_MAXPIX AGX_FBJ_MAXPIX
#define OFF_EXP 0u
#define EXP_MAX (AGX_RGBA_HDR + FBC_MAXPIX * 4)
#define OFF_OUT 0x40040u
#define OUT_MAX AGX_FBJ_OUT_MAX /* decoded texels: w*h*bpp <= 256 KiB (256x256 at 4 B/px) */
#define OFF_RGBA 0x80040u
#define OFF_MASK 0xC0040u /* the AGXMSK01 file of a pixels-only set: 0x14 + w * h bytes */
#define MASK_MAX (AGX_MSK_HDR + FBC_MAXPIX)
#define AGX_FBC_POOL (OFF_MASK + 0x10040u)

static uint64_t knob(const struct agx_fwboot *s, unsigned id) { return s->g.rnd.cfg.set[id] ? s->g.rnd.cfg.v[id] : agx_rnd_knob_default(id); }

/* the reference file of an id is /agxreplay/<exp name>.rgba: the container name for ids 1..5, the .exp name for every set (6..8: tri_t0, tri_2tri, tri_2pso; the others:
 * the set name, agx_rplf_set) */
static const char *name_of(unsigned id)
{
    const struct agx_rplf_set *set;

    if (id >= 1 && id <= agx_rplf_count())
        return agx_rplf_name(id);
    set = id > agx_rplf_count() ? agx_rplf_set(id) : NULL;
    return set ? set->exp : NULL;
}

static uint8_t *pool(struct agx_fwboot *s)
{
    if (s->fbc.buf == NULL) {
        uint64_t pa;

        s->fbc.buf = agx_alloc_coherent(&s->os.os, AGX_FBC_POOL, 0x4000, &pa);
        if (s->fbc.buf == NULL)
            LOG(s, "agxfw fbc: the EL2 pool has no room for the %u-byte image buffers\n", (unsigned)AGX_FBC_POOL);
    }
    return s->fbc.buf;
}

/* read <name>.rgba into the pool (OFF_EXP). want_w / want_h = the target's size when known (0 = unknown): the file must hold exactly that many pixels. 0 or 1 (one log line) */
static int fbc_load_name(struct agx_fwboot *s, const char *n, uint32_t want_w, uint32_t want_h)
{
    char path[96];
    uint64_t size = 0;
    uint8_t *b;
    struct agx_rgba r;

    s->fbc.exp_len = 0;
    s->fbc.name = NULL;
    if (agx_rplf_path_name(n, ".rgba", path, sizeof path) != 0) {
        LOG(s, "agxfw fbc: reference image name too long, nothing read\n");
        return 1;
    }
    if (agx_rplfile_size(path, &size) != 0 || size < AGX_RGBA_HDR || size > EXP_MAX) {
        LOG(s, "agxfw fbc: %s: missing or out of range (0x%x..%u bytes), nothing read (tools/agxcap/gen_rgba.py writes it; agxreplay-stage.sh copies it)\n", path, (unsigned)AGX_RGBA_HDR,
            (unsigned)EXP_MAX);
        return 1;
    }
    if (want_w && want_h && size != AGX_RGBA_HDR + (uint64_t)want_w * want_h * 4) {
        LOG(s, "agxfw fbc: %s: %llu bytes do not match the %ux%u target (%llu expected), nothing read\n", path, (unsigned long long)size, (unsigned)want_w, (unsigned)want_h,
            (unsigned long long)(AGX_RGBA_HDR + (uint64_t)want_w * want_h * 4));
        return 1;
    }
    b = pool(s);
    if (b == NULL)
        return 1;
    FBC_TRACE(s, "agxfw render diag: reading %s (%llu bytes) from the stick\n", path, (unsigned long long)size);
    if (agx_rplfile_read(path, 0, b + OFF_EXP, (uint32_t)size) != (int)size || agx_rgba_open(&r, b + OFF_EXP, (size_t)size) != AGX_OK || r.w > FBC_MAXDIM || r.h > FBC_MAXDIM || r.w * r.h > FBC_MAXPIX) {
        LOG(s, "agxfw fbc: %s: unreadable or not a valid AGXRGB01 image of at most %ux%u (magic, size, crc)\n", path, FBC_MAXDIM, FBC_MAXDIM);
        return 1;
    }
    if (want_w && want_h && (r.w != want_w || r.h != want_h)) {
        LOG(s, "agxfw fbc: %s: the file is %ux%u, the target %ux%u, nothing read\n", path, (unsigned)r.w, (unsigned)r.h, (unsigned)want_w, (unsigned)want_h);
        s->fbc.exp_len = 0;
        return 1;
    }
    s->fbc.exp_len = (uint32_t)size;
    s->fbc.name = n;
    LOG(s, "agxfw fbc: %s read: expected image %ux%u RGBA8, crc ok\n", path, (unsigned)r.w, (unsigned)r.h);
    return 0;
}

static int fbc_load_depth(struct agx_fwboot *s, const char *name, uint32_t w, uint32_t h);

static int fbc_load(struct agx_fwboot *s, uint64_t id)
{
    const char *n = id ? name_of((unsigned)id) : NULL;
    uint32_t w = 0, h = 0;

    s->fbc.exp_len = 0;
    s->fbc.name = NULL;
    if (id == 0) {
        LOG(s, "agxfw fbc: expected image dropped\n");
        return 0;
    }
    if (n == NULL) {
        LOG(s, "agxfw fbc: id %llu is not a container or set (1..%u containers, %u..%u and %u..%u sets), nothing read\n", (unsigned long long)id, agx_rplf_count(), agx_rplf_count() + 1,
            (unsigned)(agx_rplf_count() + agx_rplf_set_count()), (unsigned)AGX_RPLF_ID2, (unsigned)(AGX_RPLF_ID2 + agx_rplf_set2_count() - 1));
        return 1;
    }
    if (s->rplf_id == id && s->rplf_len) { /* the loaded container's target size, when it is the one asked for */
        if (s->rplf_x2_on && s->rplf_x2.n) {
            uint64_t rsize = 0;
            char path[96];
            int ci, di;

            if (agx_rplf_path_name(n, ".rgba", path, sizeof path) != 0 || agx_rplfile_size(path, &rsize) != 0)
                rsize = 0;
            ci = agx_exp2_pick_colour(&s->rplf_x2, rsize); /* the picture belongs to the colour target, not to target 0 (the depth buffer of the depth sets) */
            di = agx_exp2_pick_depth(&s->rplf_x2);
            if (ci < 0 && di >= 0 && rsize == 0) /* no colour target and no .rgba on the stick: the reference of a depth-only set is its depth plane */
                return fbc_load_depth(s, n, s->rplf_x2.t[di].w, s->rplf_x2.t[di].h);
            ci = ci >= 0 ? ci : 0; /* no colour target but a .rgba: the old rule (target 0's size) */
            w = s->rplf_x2.t[ci].w;
            h = s->rplf_x2.t[ci].h;
        } else if (s->g.rnd.cfg.set[AGX_RK_RT_W] && s->g.rnd.cfg.set[AGX_RK_RT_H]) {
            w = (uint32_t)s->g.rnd.cfg.v[AGX_RK_RT_W];
            h = (uint32_t)s->g.rnd.cfg.v[AGX_RK_RT_H];
        }
    }
    return fbc_load_name(s, n, w, h);
}

/* the colour verdict of one target: decode target `idx` (rt, rt_bytes, w x h, 4-byte colour, compressed) and judge it as an image against <name>.rgba under <name>.mask. One
 * verdict line (it names the target); returns 1 = PASS, 0 = FAIL (every refusal is a FAIL line). A missing mask counts every pixel as exact (said in the line). The stick reads
 * are here; the size check, the decode, the comparison and their lines are the core's (core/agx_fbc_judge.c, shared with the kernel drivers). */
static int colour_verdict(struct agx_fwboot *s, const char *name, const uint8_t *rt, uint32_t rt_bytes, uint32_t w, uint32_t h, unsigned idx, const struct agx_exp2_tgt *t)
{
    const struct agx_fbj_tgt jt = {idx, t->name, t->fmt, w, h};
    struct agx_rgba ex;
    char path[96];
    uint64_t msize = 0;
    uint8_t *b;
    const uint8_t *mask = NULL;

    if (!agx_fbj_size_ok(&s->os.os, "", name, &jt))
        return 0;
    if (fbc_load_name(s, name, w, h) != 0) {
        LOG(s, "agxfw render tri: %s pixels: FAIL: no reference image (see the line above)\n", name);
        return 0;
    }
    b = (uint8_t *)s->fbc.buf;
    if (agx_rgba_open(&ex, b + OFF_EXP, s->fbc.exp_len) != AGX_OK)
        return 0;
    if (agx_rplf_path_name(name, ".mask", path, sizeof path) == 0 && agx_rplfile_size(path, &msize) == 0 && msize >= AGX_MSK_HDR && msize <= MASK_MAX) {
        FBC_TRACE(s, "agxfw render diag: reading %s (%llu bytes) from the stick\n", path, (unsigned long long)msize);
        if (agx_rplfile_read(path, 0, b + OFF_MASK, (uint32_t)msize) != (int)msize || agx_msk_open(b + OFF_MASK, (size_t)msize, w, h) != AGX_OK) {
            LOG(s, "agxfw render tri: %s pixels: FAIL: %s is unreadable or not an AGXMSK01 mask of %ux%u\n", name, path, (unsigned)w, (unsigned)h);
            return 0;
        }
        mask = b + OFF_MASK + AGX_MSK_HDR;
    }
    {
        const struct agx_fbj_work wk = {b + OFF_OUT, OUT_MAX, b + OFF_RGBA, OUT_MAX};

        return agx_fbj_colour(&s->os.os, "", name, &jt, rt, rt_bytes, &ex, mask, &wk, NULL);
    }
}

/* read <name>.depth.bin (a raw depth32float plane, w * h little-endian words, no header: openboot-windows-drivers/tools/agxgen, .depth.pix "plane depth bpp 4") into OFF_EXP; 0 or 1 (one log line) */
static int fbc_load_depth(struct agx_fwboot *s, const char *name, uint32_t w, uint32_t h)
{
    char path[96];
    uint64_t size = 0;
    uint8_t *b;

    s->fbc.exp_len = 0;
    s->fbc.name = NULL;
    if (agx_rplf_path_name(name, ".depth.bin", path, sizeof path) != 0) {
        LOG(s, "agxfw fbc: reference depth name too long, nothing read\n");
        return 1;
    }
    if (agx_rplfile_size(path, &size) != 0) {
        LOG(s, "agxfw fbc: %s: missing, nothing read (agxgen writes <name>.depth.bin / .depth.mask next to the .exp; stage them)\n", path);
        return 1;
    }
    if (size != (uint64_t)w * h * 4 || size > OUT_MAX) {
        LOG(s, "agxfw fbc: %s: %llu bytes do not match the %ux%u depth32float target (%llu expected), nothing read\n", path, (unsigned long long)size, (unsigned)w, (unsigned)h, (unsigned long long)w * h * 4);
        return 1;
    }
    b = pool(s);
    if (b == NULL)
        return 1;
    FBC_TRACE(s, "agxfw render diag: reading %s (%llu bytes) from the stick\n", path, (unsigned long long)size);
    if (agx_rplfile_read(path, 0, b + OFF_EXP, (uint32_t)size) != (int)size) {
        LOG(s, "agxfw fbc: %s: unreadable, nothing read\n", path);
        return 1;
    }
    s->fbc.exp_len = (uint32_t)size;
    s->fbc.name = name;
    LOG(s, "agxfw fbc: %s read: expected depth plane %ux%u depth32float (raw words, no checksum in the file)\n", path, (unsigned)w, (unsigned)h);
    return 0;
}

/* the depth verdict of target `idx` (fmt 252): the compressed target decoded as depth32float against <name>.depth.bin under <name>.depth.mask. Same line shape as the colour
 * verdict (so the harness parser reads it); 1 PASS, 0 FAIL. The judge is the core's (agx_fbj_depth) */
static int depth_verdict(struct agx_fwboot *s, const char *name, const uint8_t *rt, uint32_t rt_bytes, uint32_t w, uint32_t h, unsigned idx, const struct agx_exp2_tgt *t)
{
    const struct agx_fbj_tgt jt = {idx, t->name, t->fmt, w, h};
    char path[96];
    uint64_t msize = 0;
    uint8_t *b;
    const uint8_t *mask = NULL;

    if (!agx_fbj_size_ok(&s->os.os, "", name, &jt))
        return 0;
    if (fbc_load_depth(s, name, w, h) != 0) {
        LOG(s, "agxfw render tri: %s pixels: FAIL: no reference depth plane (see the line above)\n", name);
        return 0;
    }
    b = (uint8_t *)s->fbc.buf;
    if (agx_rplf_path_name(name, ".depth.mask", path, sizeof path) == 0 && agx_rplfile_size(path, &msize) == 0 && msize >= AGX_MSK_HDR && msize <= MASK_MAX) {
        FBC_TRACE(s, "agxfw render diag: reading %s (%llu bytes) from the stick\n", path, (unsigned long long)msize);
        if (agx_rplfile_read(path, 0, b + OFF_MASK, (uint32_t)msize) != (int)msize || agx_msk_open(b + OFF_MASK, (size_t)msize, w, h) != AGX_OK) {
            LOG(s, "agxfw render tri: %s pixels: FAIL: %s is unreadable or not an AGXMSK01 mask of %ux%u\n", name, path, (unsigned)w, (unsigned)h);
            return 0;
        }
        mask = b + OFF_MASK + AGX_MSK_HDR;
    }
    {
        const struct agx_fbj_work wk = {b + OFF_OUT, OUT_MAX, b + OFF_RGBA, OUT_MAX};

        return agx_fbj_depth(&s->os.os, "", name, &jt, rt, rt_bytes, b + OFF_EXP, mask, &wk, NULL);
    }
}

/* `render 12` of a pixels-only set (AGX_EXP2_H_PIXELS): the reference belongs to the COLOUR target (agx_exp2_pick_colour: "color0", else "colorN"; target 0 is the depth buffer in
 * the generated depth sets); a set without a colour target is judged by its depth plane when <name>.depth.bin is a depth32float target's reference. rt[i] = target i in the stage
 * (NULL: not in a replay segment). Returns 1 PASS, 0 FAIL, -1 REFUSED: the set has no target the references can belong to (one "pixels: REFUSED" line; the caller lets the byte
 * verdict stand: a picture is never compared with a depth buffer) */
int agx_fbc_pixel_verdict_set(struct agx_fwboot *s, const char *name, const struct agx_exp2 *x, const uint8_t *const *rt)
{
    char path[96];
    uint64_t rsize = 0;
    int ci, di;

    if (agx_rplf_path_name(name, ".rgba", path, sizeof path) != 0 || agx_rplfile_size(path, &rsize) != 0)
        rsize = 0;
    ci = agx_exp2_pick_colour(x, rsize);
    if (ci >= 0) {
        const struct agx_exp2_tgt *t = &x->t[ci];

        if (rt[ci] == NULL) {
            LOG(s, "agxfw render tri: %s pixels: FAIL: colour target %d %s: captured VA 0x%llx is in no replay segment\n", name, ci, t->name, (unsigned long long)t->gpu);
            return 0;
        }
        return colour_verdict(s, name, rt[ci], t->len, t->w, t->h, (unsigned)ci, t);
    }
    di = agx_exp2_pick_depth(x);
    if (di >= 0) {
        const struct agx_exp2_tgt *t = &x->t[di];

        if (rt[di] == NULL) {
            LOG(s, "agxfw render tri: %s pixels: FAIL: depth target %d %s: captured VA 0x%llx is in no replay segment\n", name, di, t->name, (unsigned long long)t->gpu);
            return 0;
        }
        return depth_verdict(s, name, rt[di], t->len, t->w, t->h, (unsigned)di, t);
    }
    LOG(s, "agxfw render tri: %s pixels: REFUSED: none of the %u target(s) is a colour target (name colorN, colour format) or a depth32float plane: no picture is compared with a target it does not belong to, the byte verdict stands\n",
        name, x->n);
    return -1;
}

/* decode the replayed target as one interpretation, then the verdict / dumps asked for */
static int fbc_one(struct agx_fwboot *s, unsigned fl, unsigned fmt, int plain, uint32_t w, uint32_t h)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_rgba ex;
    struct agx_fbv_res vr;
    const uint8_t *rt = (const uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.rt_off;
    uint8_t *b = (uint8_t *)s->fbc.buf, *rgba = b + OFF_RGBA;
    const char *mode = plain ? "plain Morton" : "compressed";
    int have = s->fbc.exp_len != 0 && agx_rgba_open(&ex, b + OFF_EXP, s->fbc.exp_len) == AGX_OK;
    agx_status rc = agx_fbc_layout(&sf, w, h, fmt, 1, !plain);

    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > OUT_MAX || (uint64_t)sf.data_bytes + sf.tag_bytes > s->g.rnd.rpl.rt_bytes) {
        LOG(s, "agxfw fbc: %ux%u %s as %s: does not fit (layout status %d, %u + %u bytes of %u in the target segment, decoded image limit %u bytes)\n", (unsigned)w, (unsigned)h,
            agx_fbc_fmt_name(fmt), mode, (int)rc, (unsigned)sf.data_bytes, (unsigned)sf.tag_bytes, (unsigned)s->g.rnd.rpl.rt_bytes, (unsigned)OUT_MAX);
        return 1;
    }
    rc = agx_fbc_decode(&sf, rt, sf.data_bytes, plain ? NULL : rt + sf.data_bytes, sf.tag_bytes, b + OFF_OUT, OUT_MAX, &st);
    if (rc == AGX_OK)
        rc = agx_fbc_to_rgba8(fmt, b + OFF_OUT, (size_t)w * h * sf.bpp, w, h, rgba, (size_t)w * h * 4);
    if (rc != AGX_OK) {
        LOG(s, "agxfw fbc: decode as %s refused: status %d\n", mode, (int)rc);
        return 1;
    }
    LOG(s, "agxfw fbc planes %u %u %s %u %u %u\n", (unsigned)w, (unsigned)h, agx_fbc_fmt_name(fmt), plain ? 0u : 1u, (unsigned)sf.data_bytes, (unsigned)sf.tag_bytes);
    if (!plain)
        LOG(s, "agxfw fbc: %s: subtiles %u solid, %u raw, %u compressed, %u empty, %u undecodable\n", mode, (unsigned)st.solid, (unsigned)st.raw, (unsigned)st.comp, (unsigned)st.empty,
            (unsigned)st.unknown);
    if (fl & 1) {
        if (!have)
            LOG(s, "agxfw fbc verdict (%s): no expected image loaded (`agxfw render 17 <id>`): nothing to judge\n", mode);
        else {
            agx_fbv_compare(rgba, w, h, &ex, &vr);
            if (vr.size_mismatch)
                LOG(s, "agxfw fbc verdict (%s): the target is %ux%u, the expected image %ux%u: FAIL\n", mode, (unsigned)w, (unsigned)h, (unsigned)ex.w, (unsigned)ex.h);
            else
                LOG(s, "agxfw fbc verdict (%s) %s: of %ux%u pixels: %u equal, %u differ%s; first differing pixel (%u,%u) got 0x%08x expected 0x%08x; box x %u..%u y %u..%u: %s\n", mode,
                    s->fbc.name ? s->fbc.name : "?", (unsigned)w, (unsigned)h, (unsigned)vr.equal, (unsigned)vr.differ, vr.differ ? "" : " (none)", (unsigned)vr.first_x,
                    (unsigned)vr.first_y, (unsigned)vr.first_got, (unsigned)vr.first_exp, (unsigned)(vr.differ ? vr.minx : 0), (unsigned)vr.maxx, (unsigned)(vr.differ ? vr.miny : 0),
                    (unsigned)vr.maxy, vr.differ ? "FAIL" : "PASS");
        }
    }
    if (fl & 2) {
        struct agx_fbv_cls cls[AGX_FBV_MAXCLS];
        uint32_t oth, x0 = ((fl >> 8) & 0xff) * 8, y0 = ((fl >> 16) & 0xff) * 8, cw = w > x0 ? w - x0 : 0, ch = h > y0 ? h - y0 : 0;
        unsigned n;
        char row[72];

        cw = cw > 64 ? 64 : cw;
        ch = ch > 64 ? 64 : ch;
        n = agx_fbv_classes(rgba, w, h, x0, y0, cw, ch, cls, &oth);
        for (unsigned i = 0; i < n; i++)
            LOG(s, "agxfw fbc legend %c %02x%02x%02x%02x %u\n", cls[i].ch, (unsigned)(cls[i].rgba & 0xff), (unsigned)(cls[i].rgba >> 8 & 0xff), (unsigned)(cls[i].rgba >> 16 & 0xff),
                (unsigned)(cls[i].rgba >> 24), (unsigned)cls[i].count);
        if (oth)
            LOG(s, "agxfw fbc legend # other %u\n", (unsigned)oth);
        LOG(s, "agxfw fbc window %u %u %u %u\n", (unsigned)x0, (unsigned)y0, (unsigned)cw, (unsigned)ch);
        for (uint32_t y = y0; y < y0 + ch; y++) {
            agx_fbv_row(rgba, w, y, x0, cw, cls, n, row);
            row[cw] = 0;
            LOG(s, "agxfw fbc row %u %s\n", (unsigned)y, row);
        }
    }
    for (unsigned plane = 0; plane < 2; plane++) {
        const unsigned bit = plane ? 8 : 4;
        const uint8_t *p = rt + (plane ? 0 : sf.data_bytes);
        const uint32_t n = plane ? sf.data_bytes : sf.tag_bytes;
        char hx[65];

        if (!(fl & bit) || (!plane && plain))
            continue;
        for (uint32_t o = 0; o < n; o += 32) {
            const uint32_t k = n - o < 32 ? n - o : 32;

            agx_fbv_hex(p + o, k, hx);
            hx[2 * k] = 0;
            LOG(s, "agxfw fbc %s %x %s\n", plane ? "data" : "tags", (unsigned)o, hx);
        }
    }
    return 0;
}

static int fbc_verdict(struct agx_fwboot *s, uint64_t arg)
{
    unsigned fmt = (unsigned)((arg >> 24) & 0xff), cont = (unsigned)(arg & 0xf), mode = (unsigned)((arg >> 4) & 3);
    const unsigned fl = (cont ? cont : 1u) | (unsigned)(arg & 0xffff00u); /* content flags + window origin */
    const uint32_t w = (uint32_t)knob(s, AGX_RK_RT_W), h = (uint32_t)knob(s, AGX_RK_RT_H);
    const int uncomp = (knob(s, AGX_RK_FBC_UNCOMP) & 1) != 0;
    int rc = 0;

    if (!s->g.rnd.rpl.on || s->g.rnd.rpl.rt_bytes == 0) {
        LOG(s, "agxfw fbc: no replay is staged (`agxfw render 9 1` / `render 10 1` first)\n");
        return 1;
    }
    fmt = fmt ? fmt - 1 : AGX_FBC_RGBA8;
    if (fmt >= AGX_FBC_NFMT || w < 1 || h < 1 || w > FBC_MAXDIM || h > FBC_MAXDIM || w * h > FBC_MAXPIX || pool(s) == NULL) {
        LOG(s, "agxfw fbc: format %u or size %ux%u refused (at most %ux%u)\n", fmt, (unsigned)w, (unsigned)h, FBC_MAXDIM, FBC_MAXDIM);
        return 1;
    }
    if (mode & 2) { /* both interpretations */
        rc |= fbc_one(s, fl, fmt, 0, w, h);
        rc |= fbc_one(s, fl, fmt, 1, w, h);
    } else {
        rc |= fbc_one(s, fl, fmt, (mode & 1) ? 1 : uncomp, w, h);
    }
    return rc;
}

static int fbc_fill(struct agx_fwboot *s, uint64_t arg)
{
    const unsigned mode = (unsigned)(arg & 7);
    const uint32_t w = (uint32_t)knob(s, AGX_RK_RT_W), h = (uint32_t)knob(s, AGX_RK_RT_H), rgba = (arg & 8) ? (uint32_t)(arg >> 32) : (uint32_t)knob(s, AGX_RK_CLEAR_RGBA);
    const uint8_t px[4] = {(uint8_t)rgba, (uint8_t)(rgba >> 8), (uint8_t)(rgba >> 16), (uint8_t)(rgba >> 24)};
    uint8_t *rt = (uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.rt_off;
    uint32_t tag_off = 0;
    agx_status st;

    if (!s->g.rnd.rpl.on || s->g.rnd.rpl.rt_bytes == 0) {
        LOG(s, "agxfw fbc: no replay is staged (`agxfw render 9 1` / `render 10 1` first)\n");
        return 1;
    }
    if (mode == 4) {
        agx_rnd_rt_prefill(rt, s->g.rnd.rpl.rt_bytes, w * h * 4, (uint32_t)knob(s, AGX_RK_RT_SENTINEL), (unsigned)knob(s, AGX_RK_RPL_TAG));
        st = AGX_OK;
    } else {
        st = agx_fbc_rt_fill(rt, s->g.rnd.rpl.rt_bytes, w, h, AGX_FBC_RGBA8, px, mode, &tag_off);
    }
    agx_dcache_clean(&s->os.os, rt, s->g.rnd.rpl.rt_bytes < 0x10000 ? s->g.rnd.rpl.rt_bytes : 0x10000);
    LOG(s, "agxfw fbc: render target %ux%u pre-fill mode %u (1 solid, 2 raw, 3 plain, 4 sentinel) colour 0x%08x: status %d, tag plane at +0x%x\n", (unsigned)w, (unsigned)h, mode, (unsigned)rgba, (int)st,
        (unsigned)tag_off);
    return st == AGX_OK ? 0 : 1;
}

int agx_fwboot_fbc(struct agx_fwboot *s, unsigned sub, uint64_t arg)
{
    switch (sub) {
    case 0:
        return fbc_verdict(s, arg);
    case 1:
        return fbc_load(s, arg);
    case 2:
        return fbc_fill(s, arg);
    default:
        LOG(s, "agxfw fbc: unknown sub-command %u (render 16 = verdict / dumps, render 17 = load <name>.rgba, render 18 = pre-fill)\n", sub);
        return 1;
    }
}
