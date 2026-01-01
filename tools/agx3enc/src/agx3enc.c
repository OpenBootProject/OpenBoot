// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3enc: encoder / decoder core. C11, libc only. Table-driven from agx3enc_data.c (see agx3enc_tab.h). */
#include <string.h>
#ifdef AGX3_TRACE
#include <stdio.h>
#endif
#include "agx3enc.h"
#include "agx3enc_tab.h"

#define MAX_REG 125
#define NOT_USED 0xFFFFFFFFu

/* ---------------------------------------------------------------- operand helpers */
agx3_operand agx3_op_imm(uint64_t v) { agx3_operand o; memset(&o, 0, sizeof o); o.kind = AGX3_OP_IMM; o.imm = v; return o; }
agx3_operand agx3_op_reg(agx3_reg r) { agx3_operand o; memset(&o, 0, sizeof o); o.kind = AGX3_OP_REG; o.reg = r; return o; }
agx3_operand agx3_op_uni(agx3_uni u) { agx3_operand o; memset(&o, 0, sizeof o); o.kind = AGX3_OP_UNI; o.uni = u; return o; }
agx3_reg agx3_r(unsigned n) { agx3_reg r; r.rk = AGX3_RK_FULL; r.hi = 0; r.num = (uint16_t)n; return r; }
agx3_reg agx3_rl(unsigned n) { agx3_reg r; r.rk = AGX3_RK_HALF; r.hi = 0; r.num = (uint16_t)n; return r; }
agx3_reg agx3_rh(unsigned n) { agx3_reg r; r.rk = AGX3_RK_HALF; r.hi = 1; r.num = (uint16_t)n; return r; }
agx3_reg agx3_rt(unsigned n, unsigned cnt) { agx3_reg r; r.rk = (uint8_t)cnt; r.hi = 0; r.num = (uint16_t)n; return r; }

static int name_index(const char *s)
{
    uint32_t i;
    for (i = 0; i < agx3_regnames_n; i++)
        if (strcmp(agx3_regnames[i], s) == 0) return (int)i;
    return -1;
}

agx3_reg agx3_rname(const char *name)
{
    agx3_reg r; int i = name_index(name);
    r.rk = AGX3_RK_NAME; r.hi = 0; r.num = i < 0 ? AGX3_NONAME : (uint16_t)i;
    return r;
}

/* ---------------------------------------------------------------- generic helpers */
static const agx3_form *form_of(const agx3_variant *v) { return &agx3_forms[v->form]; }

static void bit_flip(uint8_t *b, unsigned p) { b[p >> 3] ^= (uint8_t)(1u << (p & 7)); }
static void xor_mask(uint8_t *b, uint32_t off, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) bit_flip(b, agx3_pos[off + i]);
}

static uint64_t norm_imm(unsigned W, uint64_t v)
{
    if (W && W < 64 && (v >> 63) && (v | ((1ULL << W) - 1)) == ~0ULL) v &= (1ULL << W) - 1;
    return v;
}

/* sign-extension width of operand opi in the form of v (from its need row) */
static unsigned sext_of(const agx3_variant *v, unsigned opi)
{
    const agx3_need *nd = &agx3_needs[form_of(v)->need0 + opi];
    return nd->kind == 1 ? nd->sext : 0;
}

static int reg_h(const agx3_reg *r, int *kind, unsigned *u)
{
    unsigned h;
    if (r->rk == AGX3_RK_NAME) return -1;
    if (r->rk == AGX3_RK_HALF) { h = 2u * r->num + (r->hi ? 1u : 0u); *kind = AGX3_RK_HALF; *u = h; return (int)h; }
    h = 2u * r->num; *kind = r->rk; *u = h / 2; return (int)h;
}

/* ---------------------------------------------------------------- need (length) of an operand */
#define REFUSED 0xFF

static int need_of(const agx3_need *nd, const agx3_operand *o, unsigned L0, int flags_dummy)
{
    uint32_t i;
    (void)flags_dummy;
    switch (nd->kind) {
    case 1: {
        uint64_t v;
        unsigned n = L0;
        if (o->kind != AGX3_OP_IMM) return -1;
        v = norm_imm(nd->sext, o->imm);
        for (i = 0; i < nd->n1; i++) {
            const agx3_nbit *b = &agx3_nbits[nd->e1 + i];
            if ((v >> b->j) & 1) {
                if (b->len == REFUSED) return -1;
                if (b->len > n) n = b->len;
            }
        }
        for (i = 0; i < nd->n2; i++) {
            const agx3_ngrp *g = &agx3_ngrps[nd->e2 + i];
            uint64_t key = v & g->gmask;
            uint32_t k;
            for (k = 0; k < g->nv; k++) {
                const agx3_nval *nv = &agx3_nvals[g->v0 + k];
                if (nv->v == key) {
                    if (nv->len == REFUSED) return -1;
                    if (nv->len > n) n = nv->len;
                    break;
                }
            }
        }
        return (int)n;
    }
    case 2: {
        int kind; unsigned u;
        if (o->kind != AGX3_OP_REG || reg_h(&o->reg, &kind, &u) < 0) return -1;
        for (i = 0; i < nd->n1; i++) {
            const agx3_nreg *r = &agx3_nregs[nd->e1 + i];
            if (r->kind == kind && u >= r->ulo && u <= r->uhi) return r->len == REFUSED ? -1 : r->len;
        }
        /* a register the probing never listed for this operand: the length of the nearest listed one of the same kind (the layout variant is then
         * checked for complete coverage of the register's bits in encode, so a too-short variant is refused rather than truncated) */
        {
            long best = -1; int bl = (int)L0;
            for (i = 0; i < nd->n1; i++) {
                const agx3_nreg *r = &agx3_nregs[nd->e1 + i];
                long d;
                if (r->kind != kind || r->len == REFUSED) continue;
                d = u < r->ulo ? (long)r->ulo - (long)u : (long)u - (long)r->uhi;
                if (best < 0 || d < best) { best = d; bl = r->len; }
            }
            return bl;
        }
    }
    case 3:
        if (o->kind != AGX3_OP_REG || o->reg.rk != AGX3_RK_NAME) return -1;
        for (i = 0; i < nd->n1; i++) {
            const agx3_nname *r = &agx3_nnames[nd->e1 + i];
            if (r->name == o->reg.num) return r->len == REFUSED ? -1 : r->len;
        }
        return -1;
    case 4:
        if (o->kind != AGX3_OP_UNI) return -1;
        for (i = 0; i < nd->n1; i++) {
            const agx3_nuni *r = &agx3_nunis[nd->e1 + i];
            if (r->size == o->uni.size && o->uni.n >= r->nlo && o->uni.n <= r->nhi) return r->len == REFUSED ? -1 : r->len;
        }
        {
            long best = -1; int bl = (int)L0;
            for (i = 0; i < nd->n1; i++) {
                const agx3_nuni *r = &agx3_nunis[nd->e1 + i];
                long d;
                if (r->size != o->uni.size || r->len == REFUSED) continue;
                d = o->uni.n < r->nlo ? (long)r->nlo - o->uni.n : (long)o->uni.n - r->nhi;
                if (best < 0 || d < best) { best = d; bl = r->len; }
            }
            return bl;
        }
    }
    return -1;
}

/* ---------------------------------------------------------------- encode one variant */
static int contrib(const agx3_variant *v, const agx3_field *f, const agx3_operand *o, uint8_t *x)
{
    uint32_t i;
    switch (f->kind) {
    case AGX3_FK_GROUP: {
        uint64_t key;
        if (o->kind != AGX3_OP_IMM) return AGX3_E_KIND;
        key = norm_imm(sext_of(v, f->opi), o->imm) & f->gmask;
        for (i = 0; i < f->ntab; i++) {
            const agx3_tabent *t = &agx3_tabents[f->t0 + i];
            if (t->key == key) { xor_mask(x, t->off, t->n); return 0; }
        }
        return AGX3_E_NOVARIANT;
    }
    case AGX3_FK_TABLE:
        if (o->kind != AGX3_OP_REG || o->reg.rk != AGX3_RK_NAME) return AGX3_E_KIND;
        for (i = 0; i < f->ntab; i++) {
            const agx3_tabent *t = &agx3_tabents[f->t0 + i];
            if (t->key == o->reg.num) { xor_mask(x, t->off, t->n); return 0; }
        }
        return AGX3_E_NOVARIANT;
    case AGX3_FK_IMM: {
        uint64_t val;
        if (o->kind != AGX3_OP_IMM) return AGX3_E_KIND;
        val = norm_imm(sext_of(v, f->opi), o->imm);
        for (i = 0; i < f->nmap; i++) {
            const agx3_map *m = &agx3_maps[f->m0 + i];
            if ((val >> m->j) & 1) xor_mask(x, m->off, m->n);
        }
        return 0;
    }
    case AGX3_FK_UEXPR: {
        uint32_t nbits = 0, ft;
        if (o->kind != AGX3_OP_UNI) return AGX3_E_KIND;
        for (i = 0; i < f->nmap; i++) { unsigned j = agx3_maps[f->m0 + i].j; if (j < 10) nbits |= 1u << j; }
        if (o->uni.n & ~nbits) return AGX3_E_NOVARIANT;
        ft = o->uni.n | ((o->uni.size == 4) ? 1u << 10 : 0) | ((o->uni.size == 8) ? 1u << 11 : 0);
        for (i = 0; i < f->nmap; i++) {
            const agx3_map *m = &agx3_maps[f->m0 + i];
            if ((ft >> m->j) & 1) xor_mask(x, m->off, m->n);
        }
        return 0;
    }
    case AGX3_FK_REG: {
        int kind, ki = -1; unsigned u, h, ft, ft2 = 0xFFFFFFFFu;
        unsigned k;
        if (o->kind != AGX3_OP_REG) return AGX3_E_KIND;
        if (reg_h(&o->reg, &kind, &u) < 0) return AGX3_E_KIND;
        h = (unsigned)reg_h(&o->reg, &kind, &u);
        for (k = 0; k < f->nkinds; k++) if (f->kinds[k] == kind) { ki = (int)k; break; }
        if (ki < 0) return AGX3_E_NOVARIANT;
        ft = h;
        if (ki) ft |= 1u << (f->hbits + ki - 1);
        for (i = 0; i < f->nmap; i++) { ft2 &= ~(1u << agx3_maps[f->m0 + i].j); }
        if (ft2 & ft) return AGX3_E_NOVARIANT;       /* a feature bit of the register that this layout has no column for */
        for (i = 0; i < f->nmap; i++) {
            const agx3_map *m = &agx3_maps[f->m0 + i];
            if ((ft >> m->j) & 1) xor_mask(x, m->off, m->n);
        }
        return 0;
    }
    }
    return AGX3_E_NOVARIANT;
}

static int encode_variant_idx(uint32_t vi, const agx3_insn *in, uint8_t *out)
{
    const agx3_variant *v = &agx3_variants[vi];
    uint8_t x[AGX3_MAXLEN];
    uint32_t i;
    memcpy(x, v->base, AGX3_MAXLEN);
    for (i = 0; i < v->nf; i++) {
        const agx3_field *f = &agx3_fields[v->f0 + i];
        int r;
        if (f->opi >= in->nops) return AGX3_E_NOPS;
        r = contrib(v, f, &in->op[f->opi], x);
#ifdef AGX3_TRACE
        if (r) fprintf(stderr, "variant %u len %u field %u opi %u kind %u -> %d\n", (unsigned)vi, v->length, (unsigned)i, f->opi, f->kind, r);
#endif
        if (r) return r;
    }
    memset(out, 0, AGX3_MAXLEN);
    memcpy(out, x, v->length);
    return v->length;
}

int agx3_encode_variant(const agx3_insn *in, uint8_t *out)
{
    if (in->variant >= agx3_variants_n) return AGX3_E_BADVARIANT;
    return encode_variant_idx(in->variant, in, out);
}

/* ---------------------------------------------------------------- selection */
static int pattern_char(const agx3_operand *o)
{
    switch (o->kind) {
    case AGX3_OP_IMM: return 'I';
    case AGX3_OP_UNI: return 'U';
    case AGX3_OP_REG: return 'R';
    }
    return '?';
}

static int reg_limit_ok(const agx3_operand *o)
{
    if (o->kind != AGX3_OP_REG || o->reg.rk == AGX3_RK_NAME) return 1;
    if (o->reg.rk >= 2) return (unsigned)o->reg.num + o->reg.rk - 1 <= MAX_REG;
    return o->reg.num <= MAX_REG;
}

static int first_form(unsigned id)
{
    uint32_t lo = 0, hi = agx3_forms_n;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (agx3_forms[m].id < id) lo = m + 1; else hi = m;
    }
    return (lo < agx3_forms_n && agx3_forms[lo].id == id) ? (int)lo : -1;
}

static unsigned hamming(const uint8_t *a, const agx3_key *k, unsigned n)
{
    unsigned i, d = 0;
    for (i = 0; i < n; i++) d += a[i] != k->v[i];
    return d;
}

static uint64_t mapped_bits(const agx3_variant *v, unsigned opi)
{
    uint32_t i; uint64_t m = 0;
    for (i = 0; i < v->nf; i++) {
        const agx3_field *f = &agx3_fields[v->f0 + i];
        if (f->opi != opi) continue;
        if (f->kind == AGX3_FK_IMM) m |= f->vmask;
        else if (f->kind == AGX3_FK_GROUP) m |= f->gmask;
    }
    return m;
}

static int has_imm_fields(const agx3_variant *v, unsigned opi)
{
    uint32_t i;
    for (i = 0; i < v->nf; i++) {
        const agx3_field *f = &agx3_fields[v->f0 + i];
        if (f->opi == opi && (f->kind == AGX3_FK_IMM || f->kind == AGX3_FK_GROUP)) return 1;
    }
    return 0;
}

int agx3_encode_ex(agx3_insn *in, uint8_t *out, int flags)
{
    char pat[AGX3_MAXOPS + 1];
    int fi, nforms_seen = 0, last_err = AGX3_E_NOVARIANT;
    unsigned i;
    if (in->nops > AGX3_MAXOPS) return AGX3_E_NOPS;
    for (i = 0; i < in->nops; i++) {
        pat[i] = (char)pattern_char(&in->op[i]);
        if (pat[i] == '?') return AGX3_E_KIND;
        if (!(flags & AGX3_F_RAW) && !reg_limit_ok(&in->op[i])) return AGX3_E_REGLIMIT;
    }
    pat[in->nops] = 0;
    fi = first_form(in->id);
    if (fi < 0) return AGX3_E_NOID;
    for (; (uint32_t)fi < agx3_forms_n && agx3_forms[fi].id == in->id; fi++) {
        const agx3_form *fm = &agx3_forms[fi];
        uint8_t need[AGX3_MAXOPS]; unsigned L, maxneed = 0, L0 = agx3_variants[fm->var0].L0;
        uint32_t cand[256]; unsigned ncand = 0, k;
        int ok = 1;
        if (fm->nops != in->nops) { last_err = AGX3_E_NOPS; continue; }
        if (strcmp(fm->pattern, pat) != 0) { if (last_err == AGX3_E_NOVARIANT) last_err = AGX3_E_KIND; continue; }
        nforms_seen++;
        for (i = 0; i < in->nops; i++) {
            int n = need_of(&agx3_needs[fm->need0 + i], &in->op[i], L0, 0);
            if (n < 0) { ok = 0; break; }
            need[i] = (uint8_t)n;
            if ((unsigned)n > maxneed) maxneed = (unsigned)n;
        }
        if (!ok) { last_err = AGX3_E_DOMAIN; continue; }
        L = maxneed > L0 ? maxneed : L0;
        if (in->length) {
            if (in->length < maxneed) { last_err = AGX3_E_DOMAIN; continue; }
            L = in->length;
        }
        for (k = 0; k < fm->nvar && ncand < 256; k++)
            if (agx3_variants[fm->var0 + k].length == L) cand[ncand++] = fm->var0 + k;
        if (!ncand) { last_err = AGX3_E_NOVARIANT; continue; }
        /* order by (min hamming distance to a key, index): selection sort, the lists are short */
        {
            unsigned score[256], a, b;
            for (a = 0; a < ncand; a++) {
                const agx3_variant *v = &agx3_variants[cand[a]];
                unsigned best = 99, q;
                for (q = 0; q < v->nk; q++) { unsigned d = hamming(need, &agx3_keys[v->k0 + q], in->nops); if (d < best) best = d; }
                score[a] = best;
            }
            for (a = 0; a < ncand; a++) {
                unsigned m = a;
                for (b = a + 1; b < ncand; b++) if (score[b] < score[m] || (score[b] == score[m] && cand[b] < cand[m])) m = b;
                if (m != a) { unsigned ts = score[a]; uint32_t tc = cand[a]; score[a] = score[m]; cand[a] = cand[m]; score[m] = ts; cand[m] = tc; }
            }
        }
        for (k = 0; k < ncand; k++) {
            uint8_t buf[AGX3_MAXLEN];
            int r = encode_variant_idx(cand[k], in, buf);
            if (r > 0) {
                const agx3_variant *v = &agx3_variants[cand[k]];
                if (flags & AGX3_F_STRICT) {
                    for (i = 0; i < in->nops; i++) {
                        if (in->op[i].kind == AGX3_OP_IMM && has_imm_fields(v, i)) {
                            uint64_t d = norm_imm(sext_of(v, i), in->op[i].imm) & ~mapped_bits(v, i);
                            if (d) return AGX3_E_DROP;
                        }
                    }
                }
                memcpy(out, buf, (size_t)r);
                in->length = (uint8_t)r;
                in->variant = (uint16_t)cand[k];
                return r;
            }
            last_err = r;
        }
    }
    if (!nforms_seen && last_err == AGX3_E_NOVARIANT) return AGX3_E_KIND;
    return last_err;
}

int agx3_encode(const agx3_insn *in, uint8_t *out, int flags)
{
    agx3_insn tmp = *in;
    return agx3_encode_ex(&tmp, out, flags);
}

/* ---------------------------------------------------------------- decode */
typedef struct { uint64_t w[3]; } vec;
#define MAXCOL 512
#define CW (MAXCOL / 64)
typedef struct { uint64_t w[CW]; } combo;

static void vec_from(vec *v, const uint8_t *b, unsigned n)
{
    unsigned i;
    memset(v, 0, sizeof *v);
    for (i = 0; i < n; i++) v->w[i >> 3] |= (uint64_t)b[i] << (8 * (i & 7));
}
static void vec_xor(vec *a, const vec *b) { a->w[0] ^= b->w[0]; a->w[1] ^= b->w[1]; a->w[2] ^= b->w[2]; }
static int vec_zero(const vec *a) { return !(a->w[0] | a->w[1] | a->w[2]); }
static int vec_top(const vec *a)
{
    int i, b;
    for (i = 2; i >= 0; i--)
        if (a->w[i]) { for (b = 63; b >= 0; b--) if ((a->w[i] >> b) & 1) return i * 64 + b; }
    return -1;
}
static void vec_set(vec *a, unsigned p) { a->w[p >> 6] |= 1ULL << (p & 63); }
static int vec_get(const vec *a, unsigned p) { return (int)((a->w[p >> 6] >> (p & 63)) & 1); }
static void vec_mask(vec *a, uint32_t off, unsigned n) { unsigned i; for (i = 0; i < n; i++) vec_set(a, agx3_pos[off + i]); }
static void combo_xor(combo *a, const combo *b) { int i; for (i = 0; i < CW; i++) a->w[i] ^= b->w[i]; }
static int combo_get(const combo *a, unsigned p) { return (int)((a->w[p >> 6] >> (p & 63)) & 1); }
static int combo_weight(const combo *a, unsigned n)
{
    unsigned i; int w = 0;
    for (i = 0; i < n; i++) w += combo_get(a, i);
    return w;
}

typedef struct { uint32_t field; unsigned j; vec m; } column;

typedef struct {
    const agx3_variant *v;
    vec y;
    unsigned ncols; column cols[MAXCOL];
    int have[192]; vec bv[192]; combo bc[192];
    unsigned nker; combo ker[8];
    unsigned ncat; uint32_t catf[32]; vec catex[32];
} dctx;

static int field_order(const agx3_field *f) { return f->kind == AGX3_FK_REG ? 0 : f->kind == AGX3_FK_UEXPR ? 1 : 2; }

static void field_bits(const agx3_field *f, vec *b)
{
    uint32_t i;
    memset(b, 0, sizeof *b);
    if (f->kind == AGX3_FK_GROUP || f->kind == AGX3_FK_TABLE) {
        for (i = 0; i < f->ntab; i++) vec_mask(b, agx3_tabents[f->t0 + i].off, agx3_tabents[f->t0 + i].n);
    } else {
        for (i = 0; i < f->nmap; i++) vec_mask(b, agx3_maps[f->m0 + i].off, agx3_maps[f->m0 + i].n);
    }
}

static int prep(dctx *c, const agx3_variant *v)
{
    uint32_t i, k;
    unsigned cover[192];
    unsigned ord;
    memset(cover, 0, sizeof cover);
    c->v = v; c->ncols = 0; c->nker = 0; c->ncat = 0;
    memset(c->have, 0, sizeof c->have);
    for (i = 0; i < v->nf; i++) {
        vec b; int p;
        field_bits(&agx3_fields[v->f0 + i], &b);
        for (p = 0; p < 192; p++) if (vec_get(&b, (unsigned)p)) cover[p]++;
    }
    for (i = 0; i < v->nf; i++) {
        const agx3_field *f = &agx3_fields[v->f0 + i];
        if (f->kind == AGX3_FK_GROUP || f->kind == AGX3_FK_TABLE) {
            vec b; int p;
            if (c->ncat >= 32) return -1;
            field_bits(f, &b);
            memset(&c->catex[c->ncat], 0, sizeof(vec));
            for (p = 0; p < 192; p++) if (vec_get(&b, (unsigned)p) && cover[p] == 1) vec_set(&c->catex[c->ncat], (unsigned)p);
            c->catf[c->ncat++] = v->f0 + i;
        }
    }
    for (ord = 0; ord < 3; ord++) {
        for (i = 0; i < v->nf; i++) {
            const agx3_field *f = &agx3_fields[v->f0 + i];
            if (f->kind == AGX3_FK_GROUP || f->kind == AGX3_FK_TABLE || (unsigned)field_order(f) != ord) continue;
            for (k = 0; k < f->nmap; k++) {
                const agx3_map *m = &agx3_maps[f->m0 + k];
                column *col;
                if (c->ncols >= MAXCOL) return -1;
                col = &c->cols[c->ncols++];
                col->field = v->f0 + i; col->j = m->j;
                memset(&col->m, 0, sizeof col->m);
                vec_mask(&col->m, m->off, m->n);
            }
        }
    }
    /* elimination */
    for (i = 0; i < c->ncols; i++) {
        vec vv = c->cols[i].m; combo cc;
        memset(&cc, 0, sizeof cc);
        cc.w[i >> 6] |= 1ULL << (i & 63);
        for (;;) {
            int p = vec_top(&vv);
            if (p < 0) { if (c->nker < 8) c->ker[c->nker++] = cc; break; }
            if (c->have[p]) { vec_xor(&vv, &c->bv[p]); combo_xor(&cc, &c->bc[p]); }
            else { c->have[p] = 1; c->bv[p] = vv; c->bc[p] = cc; break; }
        }
    }
    return 0;
}

static int solve(const dctx *c, vec y, combo *sol)
{
    memset(sol, 0, sizeof *sol);
    for (;;) {
        int p = vec_top(&y);
        if (p < 0) return 1;
        if (!c->have[p]) return 0;
        vec_xor(&y, &c->bv[p]);
        combo_xor(sol, &c->bc[p]);
    }
}

static int build_operands(const dctx *c, const uint32_t *catsel, const combo *sol, agx3_insn *out)
{
    const agx3_variant *v = c->v;
    const agx3_form *fm = form_of(v);
    uint64_t imm[AGX3_MAXOPS];
    int have_op[AGX3_MAXOPS];
    uint32_t i;
    unsigned col, a;
    memset(imm, 0, sizeof imm); memset(have_op, 0, sizeof have_op);
    memset(out, 0, sizeof *out);
    out->id = v->id; out->nops = fm->nops; out->length = v->length; out->variant = (uint16_t)(v - agx3_variants);
    for (a = 0; a < c->ncat; a++) {
        const agx3_field *f = &agx3_fields[c->catf[a]];
        const agx3_tabent *t = &agx3_tabents[f->t0 + catsel[a]];
        if (f->kind == AGX3_FK_GROUP) { imm[f->opi] |= t->key; have_op[f->opi] |= 2; }
        else { out->op[f->opi].kind = AGX3_OP_REG; out->op[f->opi].reg.rk = AGX3_RK_NAME; out->op[f->opi].reg.num = (uint16_t)t->key; have_op[f->opi] |= 1; }
    }
    /* accumulate feature bits per field */
    for (i = 0; i < v->nf; i++) {
        const agx3_field *f = &agx3_fields[v->f0 + i];
        uint64_t ft = 0;
        if (f->kind == AGX3_FK_GROUP || f->kind == AGX3_FK_TABLE) continue;
        for (col = 0; col < c->ncols; col++)
            if (c->cols[col].field == v->f0 + i && combo_get(sol, col)) ft |= 1ULL << c->cols[col].j;
        if (f->kind == AGX3_FK_IMM) { imm[f->opi] |= ft; have_op[f->opi] |= 2; }
        else if (f->kind == AGX3_FK_UEXPR) {
            unsigned b10 = (unsigned)(ft >> 10) & 1, b11 = (unsigned)(ft >> 11) & 1, size = 2, k;
            const agx3_need *nd = &agx3_needs[fm->need0 + f->opi];
            if (b10 && b11) return 0;
            if (b11) size = 8; else if (b10) size = 4;
            else if (nd->kind == 4 && nd->n1) {
                unsigned best = 99;
                for (k = 0; k < nd->n1; k++) { const agx3_nuni *u = &agx3_nunis[nd->e1 + k]; if (u->len != REFUSED && u->size < best) best = u->size; }
                if (best != 99) size = best;
            }
            out->op[f->opi].kind = AGX3_OP_UNI; out->op[f->opi].uni.n = (uint16_t)(ft & 0x3ff); out->op[f->opi].uni.size = (uint8_t)size;
            have_op[f->opi] |= 1;
        } else {
            unsigned h = (unsigned)(ft & ((1ULL << f->hbits) - 1)), nsel = f->nkinds ? f->nkinds - 1u : 0, sel = nsel ? (unsigned)(ft >> f->hbits) & ((1u << nsel) - 1) : 0, ki = 0;
            unsigned kind;
            agx3_reg *r = &out->op[f->opi].reg;
            if (sel) { unsigned b = 0; while (!((sel >> b) & 1)) b++; if (sel != (1u << b)) return 0; ki = b + 1; if (ki >= f->nkinds) return 0; }
            kind = f->kinds[ki];
            out->op[f->opi].kind = AGX3_OP_REG;
            r->rk = (uint8_t)kind;
            if (kind == AGX3_RK_HALF) { r->num = (uint16_t)(h >> 1); r->hi = (uint8_t)(h & 1); }
            else { if (h & 1) return 0; r->num = (uint16_t)(h >> 1); r->hi = 0; }
            have_op[f->opi] |= 1;
        }
    }
    for (i = 0; i < fm->nops; i++) {
        if (fm->pattern[i] == 'I') {
            uint64_t val = imm[i];
            unsigned W = sext_of(v, i);
            if (W >= 40 && W < 64 && ((val >> (W - 1)) & 1)) val |= ~((1ULL << W) - 1);
            out->op[i].kind = AGX3_OP_IMM; out->op[i].imm = val;
        } else if (!(have_op[i] & 1)) return 0;
    }
    return 1;
}

static int decode_variant(const agx3_variant *v, const uint8_t *buf, agx3_insn *out, uint8_t *check)
{
    dctx c;      /* about 35 KB on the stack: no mutable global state, the decoder is reentrant */
    vec x, y;
    uint32_t cnt[32], total = 1;
    unsigned a, tries = 0;
    uint32_t i;
    uint8_t chk[AGX3_MAXLEN];
    for (i = 0; i < v->length; i++) if ((buf[i] & v->opmask[i]) != v->opval[i]) return 0;
    if (prep(&c, v) < 0) return 0;
    vec_from(&x, buf, v->length);
    vec_from(&y, v->base, v->length);
    vec_xor(&y, &x);
    c.y = y;
    for (a = 0; a < c.ncat; a++) {
        const agx3_field *f = &agx3_fields[c.catf[a]];
        uint32_t n = 0;
        for (i = 0; i < f->ntab; i++) {
            vec m; const agx3_tabent *t = &agx3_tabents[f->t0 + i];
            vec d;
            memset(&m, 0, sizeof m); vec_mask(&m, t->off, t->n);
            d = m; vec_xor(&d, &y);
            d.w[0] &= c.catex[a].w[0]; d.w[1] &= c.catex[a].w[1]; d.w[2] &= c.catex[a].w[2];
            if (vec_zero(&d)) n++;
        }
        if (!n) return 0;
        cnt[a] = n; total *= n;
        if (total > 4096) return 0;
    }
    /* enumerate combinations: for each category the i-th matching entry */
    {
        uint32_t combo_i;
        for (combo_i = 0; combo_i < total; combo_i++) {
            uint32_t rem = combo_i, chosen[32];
            vec y2 = y;
            for (a = 0; a < c.ncat; a++) {
                const agx3_field *f = &agx3_fields[c.catf[a]];
                uint32_t want = rem % cnt[a], seen = 0;
                rem /= cnt[a];
                for (i = 0; i < f->ntab; i++) {
                    vec m, d; const agx3_tabent *t = &agx3_tabents[f->t0 + i];
                    memset(&m, 0, sizeof m); vec_mask(&m, t->off, t->n);
                    d = m; vec_xor(&d, &y);
                    d.w[0] &= c.catex[a].w[0]; d.w[1] &= c.catex[a].w[1]; d.w[2] &= c.catex[a].w[2];
                    if (vec_zero(&d)) { if (seen == want) { chosen[a] = i; vec_xor(&y2, &m); break; } seen++; }
                }
            }
            {
                combo s0, cand[1 << 5]; unsigned ncand = 1, kk, q;
                if (!solve(&c, y2, &s0)) continue;
                cand[0] = s0;
                for (kk = 0; kk < c.nker && kk < 5; kk++)
                    for (q = 0; q < (1u << kk); q++) { cand[(1u << kk) + q] = cand[q]; combo_xor(&cand[(1u << kk) + q], &c.ker[kk]); }
                ncand = 1u << (c.nker < 5 ? c.nker : 5);
                {
                    int used[1 << 5];
                    memset(used, 0, sizeof used);
                    for (q = 0; q < ncand; q++) {
                        unsigned best = 0, bw = 1u << 30, z;
                        for (z = 0; z < ncand; z++) if (!used[z]) { unsigned wgt = (unsigned)combo_weight(&cand[z], c.ncols); if (wgt < bw) { bw = wgt; best = z; } }
                        used[best] = 1;
                        if (++tries > 20000) return 0;
                        if (build_operands(&c, chosen, &cand[best], out)) {
                            if (encode_variant_idx((uint32_t)(v - agx3_variants), out, chk) == v->length && memcmp(chk, buf, v->length) == 0) {
                                if (check) memcpy(check, chk, v->length);
                                return 1;
                            }
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int decode_search(const uint8_t *buf, size_t avail, int length, int id, agx3_insn *out)
{
    unsigned L, tried[64]; unsigned nl = 0;
    uint32_t vi;
    if (avail < 2) return AGX3_E_SHORT;
    for (L = 2; L <= AGX3_MAXLEN; L += 2) {
        if (length && (unsigned)length != L) continue;
        if (avail < L) break;
        (void)tried; (void)nl;
        for (vi = 0; vi < agx3_variants_n; vi++) {
            const agx3_variant *v = &agx3_variants[vi];
            if (v->length != L) continue;
            if (id >= 0 && v->id != id) continue;
            if (decode_variant(v, buf, out, NULL)) return (int)L;
        }
        if (length) break;
    }
    return AGX3_E_NOMATCH;
}

int agx3_decode(const uint8_t *buf, size_t avail, int length, agx3_insn *out) { return decode_search(buf, avail, length, -1, out); }
int agx3_decode_id(const uint8_t *buf, size_t avail, int length, int id, agx3_insn *out) { return decode_search(buf, avail, length, id, out); }

/* ---------------------------------------------------------------- misc */
int agx3_have_id(unsigned id) { return first_form(id) >= 0; }
size_t agx3_variant_count(void) { return agx3_variants_n; }
const char *agx3_id_name(unsigned id)
{
    uint32_t i;
    for (i = 0; i < agx3_idnames_n; i++) if (agx3_idnames[i].id == id) return agx3_idnames[i].name;
    return "";
}
size_t agx3_id_list(uint16_t *ids, size_t max)
{
    size_t n = 0; uint32_t i;
    for (i = 0; i < agx3_idnames_n && n < max; i++) ids[n++] = agx3_idnames[i].id;
    return n;
}
const char *agx3_strerror(int c)
{
    switch (c) {
    case AGX3_OK: return "ok";
    case AGX3_E_NOID: return "id not in the table";
    case AGX3_E_NOPS: return "wrong operand count";
    case AGX3_E_KIND: return "operand kind does not fit any form";
    case AGX3_E_DOMAIN: return "operand outside the table's domain";
    case AGX3_E_NOVARIANT: return "no layout variant takes the operands";
    case AGX3_E_REGLIMIT: return "register beyond R125";
    case AGX3_E_DROP: return "immediate bits dropped by the layout";
    case AGX3_E_BADVARIANT: return "bad variant index";
    case AGX3_E_NOMATCH: return "no variant matches the bytes";
    case AGX3_E_SHORT: return "buffer too short";
    }
    return "error";
}
