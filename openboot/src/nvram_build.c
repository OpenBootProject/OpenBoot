/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvram_build.h"

#define HDR      24 /* v3 bank header (K50) */
#define REC_HDR  36 /* v3 record header (K50) */
#define NAME_MAX 63
#define TMPL     "boot-volume"
#define REC_7C   0x7C /* the deleted state of the v3 bank: dropped */
#define REC_7E   0x7E /* EDK2: added, in deleted transition: the old half of an update, or the live value of a cut one */

/* K52: the System GUID as the 16 bytes of a record. Every other GUID is Common. */
const uint8_t NVB_SYS_GUID[16] = {0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92,
                                     0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16};

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static uint32_t slen(const char *s)
{
    uint32_t n = 0;

    while (s[n])
        n++;
    return n;
}

static bool printable(const char *s, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if ((uint8_t)s[i] < 0x20 || (uint8_t)s[i] > 0x7E)
            return false;
    }
    return true;
}

static bool eq(const uint8_t *a, uint32_t n, const char *b, uint32_t m)
{
    if (n != m)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != (uint8_t)b[i])
            return false;
    }
    return true;
}

static void copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        dst[i] = src[i];
}

static uint32_t trim_nul(const uint8_t *d, uint32_t n)
{
    while (n && !d[n - 1])
        n--;
    return n;
}

static bool same_bytes(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

static uint32_t rec_end(const uint8_t *buf, const struct nvram_rec *r)
{
    return (uint32_t)(r->data - buf) + r->data_len;
}

static bool is_sys(const uint8_t *buf, const struct nvram_rec *r)
{
    return same_bytes(buf + r->off + 16, NVB_SYS_GUID, 16);
}

static bool is_named(const struct nvram_rec *r, const char *name, uint32_t n)
{
    return eq(r->name, r->name_len, name, n);
}

/* The record the new one takes its GUID and its value convention from. */
static bool is_template(const struct nvram_rec *r)
{
    return r->state == NVRAM_REC_PRESENT && r->part == NVRAM_PART_SYSTEM && r->crc_ok && is_named(r, TMPL, slen(TMPL));
}

/* The first present record of that name in file order, which is the one K52's get_variable returns. */
static bool first_present(const uint8_t *buf, uint32_t len, const char *name, struct nvram_rec *r)
{
    struct nvram_iter it;
    uint32_t n = slen(name);

    if (nvram_iter_init(&it, buf, len))
        return false;
    while (nvram_iter_next(&it, r) > 0) {
        if (r->state == NVRAM_REC_PRESENT && is_named(r, name, n))
            return true;
    }
    return false;
}

/* True when the bank holds a present (0x7F) record of the name and the GUID of r. */
static bool has_present_twin(const uint8_t *buf, uint32_t len, const struct nvram_rec *r)
{
    struct nvram_iter it;
    struct nvram_rec t;

    if (nvram_iter_init(&it, buf, len))
        return false;
    it.skip_crc = true; /* one walk per 0x7E record: the CRCs are checked by the main walk */
    while (nvram_iter_next(&it, &t) > 0) {
        if (t.state == NVRAM_REC_PRESENT && eq(t.name, t.name_len, (const char *)r->name, r->name_len) &&
            same_bytes(buf + t.off + 16, buf + r->off + 16, 16))
            return true;
    }
    return false;
}

/* The states the builder knows are superseded and drops: 0x7C, 0xFD (deleted), and 0x7E / 0xFE (in a deleted transition) that have a present twin. Any
 * other state byte is a record the builder does not understand: it is copied through unchanged, never dropped. */
static bool state_dropped(uint8_t st)
{
    return st == REC_7C || st == REC_7E || st == NVRAM_REC_DELETED || st == NVRAM_REC_TRANSIT;
}

/* What the walk of the active bank found. */
struct scan {
    uint32_t used_end, tmpl_off, kept, dropped, replaced, unknown;
    bool tmpl, tmpl_nul, crc_bad, other_var, lone_7e, unknown_named; /* unknown_named: an unknown-state record has the name of a variable being written */
    bool idle[NVB_VARS_MAX]; /* var i needs no change: a set that is there once with that value, a delete of one that is not */
};

/* The present records of the bank that are var v: count and how many of them already hold its value; conflict when a
 * present record has the name of v under another GUID (never overwritten, never shadowed). */
struct vstat {
    uint32_t cnt, same;
    bool conflict;
};

static void var_stat(const uint8_t *act, uint32_t len, const struct nvb_var *v, struct vstat *vs)
{
    struct nvram_iter it;
    struct nvram_rec r;
    uint32_t nn = slen(v->name), vn = v->value ? slen(v->value) : 0;

    *vs = (struct vstat){0};
    if (nvram_iter_init(&it, act, len))
        return;
    while (nvram_iter_next(&it, &r) > 0) {
        if (r.state != NVRAM_REC_PRESENT || !is_named(&r, v->name, nn))
            continue;
        if (!same_bytes(act + r.off + 16, v->guid, 16)) {
            vs->conflict = true;
            continue;
        }
        vs->cnt++;
        vs->same += v->value && eq(r.data, trim_nul(r.data, r.data_len), v->value, vn);
    }
}

static bool var_idle(const struct nvb_var *v, const struct vstat *vs)
{
    return v->value ? vs->cnt == 1 && vs->same == 1 : vs->cnt == 0;
}

/* The index of the var a present record is the name of, or -1. */
static int var_of(const struct nvram_rec *r, const struct nvb_var *vars, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (is_named(r, vars[i].name, slen(vars[i].name)))
            return (int)i;
    }
    return -1;
}

/* 0, or NVB_E_HDR when the records cannot be walked to a clean end. lay gets the present bytes of each class
 * of the records that are carried forward. */
static int scan_bank(const uint8_t *act, uint32_t len, const struct nvb_var *vars, uint32_t n, struct scan *sc,
                     struct nvram_layout *lay)
{
    struct nvram_iter it;
    struct nvram_rec r;
    int rc;

    *sc = (struct scan){0};
    for (uint32_t i = 0; i < n; i++) {
        struct vstat vs;

        var_stat(act, len, &vars[i], &vs);
        sc->other_var |= vs.conflict;
        sc->idle[i] = var_idle(&vars[i], &vs);
    }
    if (nvram_iter_init(&it, act, len))
        return NVB_E_HDR;
    while ((rc = nvram_iter_next(&it, &r)) > 0) {
        uint32_t n_rec = rec_end(act, &r) - r.off;
        int vi;

        if (state_dropped(r.state)) {
            sc->dropped++;
            if ((r.state == REC_7E || r.state == NVRAM_REC_TRANSIT) && !sc->lone_7e && !has_present_twin(act, len, &r))
                sc->lone_7e = true;
            continue;
        }
        if (r.state != NVRAM_REC_PRESENT) {
            /* a state this builder does not know: carried forward byte for byte, counted in its class like a present record, never matched to a variable */
            sc->unknown++;
            sc->kept++;
            if (var_of(&r, vars, n) >= 0)
                sc->unknown_named = true;
            if (is_sys(act, &r))
                lay->sys_bytes += n_rec;
            else
                lay->com_bytes += n_rec;
            continue;
        }
        if (!r.crc_ok)
            sc->crc_bad = true;
        vi = var_of(&r, vars, n);
        if (vi >= 0 && !sc->idle[vi]) {
            if (same_bytes(act + r.off + 16, vars[vi].guid, 16))
                sc->replaced++;
            continue;
        }
        sc->kept++;
        if (is_sys(act, &r))
            lay->sys_bytes += n_rec;
        else
            lay->com_bytes += n_rec;
        if (!sc->tmpl && is_template(&r)) {
            sc->tmpl = true;
            sc->tmpl_off = r.off;
            sc->tmpl_nul = r.data_len && !r.data[r.data_len - 1];
        }
    }
    if (rc < 0)
        return NVB_E_HDR;
    sc->used_end = it.off;
    lay->used_end = it.off;
    return 0;
}

static bool same_name(const char *a, const char *b)
{
    uint32_t n = slen(a);

    return n == slen(b) && eq((const uint8_t *)a, n, b, n);
}

static bool vars_ok(const struct nvb_var *vars, uint32_t n)
{
    if (!vars || !n || n > NVB_VARS_MAX)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nn, vn;

        if (!vars[i].guid || !vars[i].name)
            return false;
        nn = slen(vars[i].name);
        if (!nn || nn > NAME_MAX || !printable(vars[i].name, nn))
            return false;
        if (vars[i].value) {
            vn = slen(vars[i].value);
            if (!vn || vn > NVB_VALUE_MAX || !printable(vars[i].value, vn))
                return false;
        }
        for (uint32_t j = 0; j < i; j++) {
            if (same_name(vars[i].name, vars[j].name))
                return false; /* one name twice */
        }
    }
    return true;
}

/* A new record of the K52 template for var v, nul as boot-volume stores its value; its length. */
static uint32_t put_rec(uint8_t *rec, const struct nvb_var *v, bool nul)
{
    uint32_t nn = slen(v->name), vn = slen(v->value), dn = vn + (nul ? 1 : 0);

    for (uint32_t i = 0; i < REC_HDR; i++)
        rec[i] = 0;
    rec[0] = 0xAA, rec[1] = 0x55; /* the start id 0x55AA, little endian */
    rec[2] = NVRAM_REC_PRESENT;
    wr32(rec + 8, nn + 1);
    wr32(rec + 12, dn);
    copy(rec + 16, v->guid, 16);
    copy(rec + REC_HDR, (const uint8_t *)v->name, nn);
    rec[REC_HDR + nn] = 0;
    copy(rec + REC_HDR + nn + 1, (const uint8_t *)v->value, vn);
    if (nul)
        rec[REC_HDR + nn + 1 + vn] = 0;
    wr32(rec + 32, nvram_crc32(rec + REC_HDR + nn + 1, dn));
    return REC_HDR + nn + 1 + dn;
}

int nvram_build_vars(const uint8_t *act, uint32_t len, const struct nvb_var *vars, uint32_t n, uint8_t *out,
                     uint32_t out_len, struct nvram_build *bi)
{
    struct nvram_layout *lay;
    struct nvram_bank hb;
    struct nvram_iter it;
    struct nvram_rec r;
    struct scan sc;
    uint32_t add = 0, at;
    bool all_idle = true;
    int rc;

    if (!bi)
        return NVB_E_ARG;
    *bi = (struct nvram_build){0};
    lay = &bi->lay;
    if (!act || !out || !vars_ok(vars, n))
        return NVB_E_ARG;
    if (out_len < len || ((uintptr_t)out < (uintptr_t)act + len && (uintptr_t)act < (uintptr_t)out + len))
        return NVB_E_ARG;
    if (len < NVRAM_PROBE_BYTES)
        return NVB_E_HDR;
    nvram_bank_probe(act, len, &hb);
    if (hb.fmt != NVRAM_FMT_V3)
        return NVB_E_HDR;
    if (act[14] != 1)
        return NVB_E_VERSION;
    if (!hb.valid)
        return NVB_E_HDR;
    rc = scan_bank(act, len, vars, n, &sc, lay);
    if (rc)
        return rc;
    if (sc.crc_bad)
        return NVB_E_CRC;
    if (sc.lone_7e)
        return NVB_E_STATE;
    /* A carried unknown-state record of a written name would sit beside the new record (or beside the deletion), and what iBoot makes of its state is not
     * known: refuse rather than leave two answers. N0 shows unknown=0 on the maintainer's bank, so this is not reached there. */
    if (sc.unknown_named)
        return NVB_E_STATE;
    if (sc.other_var)
        return NVB_E_EXISTS;
    for (uint32_t i = 0; i < n; i++)
        all_idle &= sc.idle[i];
    if (all_idle)
        return NVB_NOOP;

    for (uint32_t i = sc.used_end; i < len; i++) {
        if (act[i] != 0xFF)
            return NVB_E_TAIL;
    }
    if (!sc.tmpl)
        return NVB_E_NOTEMPLATE;
    if (!same_bytes(act + sc.tmpl_off + 16, NVB_SYS_GUID, 16))
        return NVB_E_GUID;

    bi->old_gen = hb.generation;
    if (hb.generation == 0xFFFFFFFFu)
        return NVB_E_GEN;
    bi->new_gen = hb.generation + 1;
    at = HDR + lay->sys_bytes + lay->com_bytes; /* where the new records go: after the kept ones */
    lay->size = hb.size;
    lay->system_size = rd32(act + 16);
    lay->common_size = rd32(act + 20);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t rl;

        if (sc.idle[i] || !vars[i].value)
            continue;
        rl = REC_HDR + slen(vars[i].name) + 1 + slen(vars[i].value) + (sc.tmpl_nul ? 1 : 0);
        add += rl;
        if (same_bytes(vars[i].guid, NVB_SYS_GUID, 16))
            lay->sys_bytes += rl;
        else
            lay->com_bytes += rl;
    }
    if (lay->sys_bytes > lay->system_size || lay->com_bytes > lay->common_size)
        return NVB_E_CAP;
    if (at + add > hb.size)
        return NVB_E_FULL;

    copy(out, act, HDR);
    wr32(out + 8, bi->new_gen);
    at = HDR;
    nvram_iter_init(&it, act, len);
    while (nvram_iter_next(&it, &r) > 0) {
        uint32_t n_rec = rec_end(act, &r) - r.off;
        int vi;

        if (state_dropped(r.state))
            continue;
        vi = r.state == NVRAM_REC_PRESENT ? var_of(&r, vars, n) : -1;
        if (vi >= 0 && !sc.idle[vi])
            continue;
        copy(out + at, act + r.off, n_rec);
        at += n_rec;
    }
    bi->rec_off = at;
    for (uint32_t i = 0; i < n; i++) {
        if (!sc.idle[i] && vars[i].value)
            at += put_rec(out + at, &vars[i], sc.tmpl_nul);
    }
    for (uint32_t i = at; i < len; i++)
        out[i] = 0xFF;

    bi->rec_len = at - bi->rec_off;
    bi->new_end = at;
    bi->kept = sc.kept;
    bi->dropped = sc.dropped;
    bi->replaced = sc.replaced;
    bi->unknown = sc.unknown;
    return nvram_build_verify_vars(act, len, out, vars, n) ? NVB_OK : NVB_E_VERIFY;
}

int nvram_build_set(const uint8_t *act, uint32_t len, const char *name, const char *value, uint8_t *out,
                    uint32_t out_len, struct nvram_build *bi)
{
    struct nvb_var v = {NVB_SYS_GUID, name, value};

    if (!value) { /* nvram_build_vars() would read a NULL value as a delete */
        if (bi)
            *bi = (struct nvram_build){0};
        return NVB_E_ARG;
    }
    return nvram_build_vars(act, len, &v, 1, out, out_len, bi);
}

bool nvram_build_verify_vars(const uint8_t *act, uint32_t len, const uint8_t *img, const struct nvb_var *vars, uint32_t n)
{
    struct nvram_bank ha, hi;
    struct nvram_iter ia, ib;
    struct nvram_rec a, b;
    bool have_tmpl = false, nul = false, idle[NVB_VARS_MAX];
    int rc;

    if (!vars_ok(vars, n) || len < NVRAM_PROBE_BYTES)
        return false;
    nvram_bank_probe(act, len, &ha);
    nvram_bank_probe(img, len, &hi);
    if (ha.fmt != NVRAM_FMT_V3 || hi.fmt != NVRAM_FMT_V3 || !ha.valid || !hi.valid || act[14] != 1 || img[14] != 1)
        return false;
    if (ha.generation == 0xFFFFFFFFu || hi.generation != ha.generation + 1)
        return false;
    if (!same_bytes(img, act, 8) || !same_bytes(img + 12, act + 12, HDR - 12))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        struct vstat vs;

        var_stat(act, len, &vars[i], &vs);
        if (vs.conflict)
            return false; /* it would come before the new record: the first in file order wins */
        idle[i] = var_idle(&vars[i], &vs);
    }

    if (nvram_iter_init(&ia, act, len) || nvram_iter_init(&ib, img, len))
        return false;
    while ((rc = nvram_iter_next(&ia, &a)) > 0) {
        uint32_t n_rec = rec_end(act, &a) - a.off;
        int vi;

        if (state_dropped(a.state))
            continue;
        if (a.state == NVRAM_REC_PRESENT && !have_tmpl && is_template(&a)) {
            have_tmpl = true;
            nul = a.data_len && !a.data[a.data_len - 1];
        }
        vi = a.state == NVRAM_REC_PRESENT ? var_of(&a, vars, n) : -1;
        if (vi >= 0 && !idle[vi])
            continue;
        if (nvram_iter_next(&ib, &b) <= 0 || (a.state == NVRAM_REC_PRESENT && !b.crc_ok) || rec_end(img, &b) - b.off != n_rec ||
            !same_bytes(img + b.off, act + a.off, n_rec))
            return false;
    }
    if (rc < 0 || !have_tmpl)
        return false;

    /* the new records: the K52 template, in the order given, and the last ones */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nn = slen(vars[i].name), dn;

        if (idle[i] || !vars[i].value)
            continue;
        dn = slen(vars[i].value) + (nul ? 1 : 0);
        if (nvram_iter_next(&ib, &b) <= 0 || !b.crc_ok || b.state != NVRAM_REC_PRESENT ||
            !same_bytes(img + b.off + 16, vars[i].guid, 16) || !is_named(&b, vars[i].name, nn) || b.data_len != dn ||
            rd32(img + b.off + 4) || rd32(img + b.off + 8) != nn + 1 || img[b.off + 3] || rd32(img + b.off + 12) != dn)
            return false;
    }
    if (nvram_iter_next(&ib, &b) != 0)
        return false;
    for (uint32_t i = ib.off; i < len; i++) {
        if (img[i] != 0xFF)
            return false;
    }

    /* what a reader gets: the new values by name (a delete: nothing), the old boot-volume */
    for (uint32_t i = 0; i < n; i++) {
        bool got = first_present(img, len, vars[i].name, &b);

        if (vars[i].value ? !got || !eq(b.data, trim_nul(b.data, b.data_len), vars[i].value, slen(vars[i].value)) : got)
            return false;
    }
    if (first_present(act, len, TMPL, &a) != first_present(img, len, TMPL, &b))
        return false;
    if (first_present(act, len, TMPL, &a) && (a.data_len != b.data_len || !same_bytes(a.data, b.data, a.data_len)))
        return false;
    return true;
}

bool nvram_build_verify(const uint8_t *act, uint32_t len, const uint8_t *img, const char *name, const char *value)
{
    struct nvb_var v = {NVB_SYS_GUID, name, value};

    return name && value && nvram_build_verify_vars(act, len, img, &v, 1);
}

int nvram_pick_target(const struct nvram_bank *banks, uint32_t count, int active)
{
    uint32_t t;

    if (count < 2 || active < 0 || (uint32_t)active >= count)
        return -1;
    if (banks[active].fmt != NVRAM_FMT_V3 || !banks[active].valid)
        return -1;
    for (uint32_t i = 0; i < count; i++) {
        if (banks[i].valid && banks[i].generation > banks[active].generation)
            return -1; /* the active bank must be the newest, or gen + 1 would not win */
    }
    t = ((uint32_t)active + 1) % count;
    if (banks[t].valid) {
        if (banks[t].fmt != NVRAM_FMT_V3 || banks[t].generation >= banks[active].generation)
            return -1;
        for (uint32_t i = 0; i < count; i++) {
            if (banks[i].valid && banks[i].generation < banks[t].generation)
                return -1;
        }
    }
    return (int)t;
}

uint32_t nvram_plan_token(uint32_t active, uint32_t old_gen, uint32_t target, uint32_t new_gen, const uint8_t *img,
                          uint32_t len)
{
    uint8_t b[20];
    uint32_t t;

    wr32(b, active);
    wr32(b + 4, target);
    wr32(b + 8, old_gen);
    wr32(b + 12, new_gen);
    wr32(b + 16, nvram_crc32(img, len));
    t = nvram_crc32(b, sizeof b);
    return t ? t : 1;
}
