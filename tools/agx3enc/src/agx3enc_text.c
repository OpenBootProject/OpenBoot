// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3enc: text form of instructions ("op11079 R0, #0x0, #3, R1, #0x10"), the syntax of the compiler's listings. */
#include <string.h>
#include <stdio.h>
#include "agx3enc.h"

static int is_digit(char c) { return c >= '0' && c <= '9'; }
static const char *skipws(const char *s) { while (*s == ' ' || *s == '\t') s++; return s; }

static int parse_u64(const char *s, const char **end, uint64_t *v)
{
    uint64_t r = 0; int neg = 0, any = 0, base = 10;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    for (;; s++) {
        int d;
        if (is_digit(*s)) d = *s - '0';
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else break;
        r = r * (uint64_t)base + (uint64_t)d; any = 1;
    }
    if (!any) return -1;
    *end = s; *v = neg ? (uint64_t)(0 - r) : r;
    return 0;
}

static int parse_operand(const char *s, const char *e, agx3_operand *o)
{
    char tok[64]; size_t n = (size_t)(e - s);
    const char *p, *q; uint64_t v;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    if (!n || n >= sizeof tok) return AGX3_E_KIND;
    memcpy(tok, s, n); tok[n] = 0;
    memset(o, 0, sizeof *o);
    if (tok[0] == '#') {
        if (parse_u64(tok + 1, &q, &v) || *q) return AGX3_E_KIND;
        *o = agx3_op_imm(v);
        return 0;
    }
    if ((tok[0] == 'U' || tok[0] == 'u') && is_digit(tok[1])) {
        uint64_t nn, sz;
        if (parse_u64(tok + 1, &q, &nn) || *q != '/' || parse_u64(q + 1, &q, &sz) || *q) return AGX3_E_KIND;
        { agx3_uni u; u.n = (uint16_t)nn; u.size = (uint8_t)sz; *o = agx3_op_uni(u); }
        return 0;
    }
    if (tok[0] == 'R' && is_digit(tok[1])) {
        uint64_t a; unsigned cnt = 1;
        agx3_reg r;
        p = tok + 1;
        if (parse_u64(p, &q, &a)) return AGX3_E_KIND;
        if (*q == 'L' && !q[1]) r = agx3_rl((unsigned)a);
        else if (*q == 'H' && !q[1]) r = agx3_rh((unsigned)a);
        else if (!*q) r = agx3_r((unsigned)a);
        else {
            while (*q == '_' && q[1] == 'R') {
                uint64_t b;
                if (parse_u64(q + 2, &q, &b)) return AGX3_E_KIND;
                if (b != a + cnt) return AGX3_E_REGLIMIT;
                cnt++;
            }
            if (*q || cnt < 2) return AGX3_E_KIND;
            r = agx3_rt((unsigned)a, cnt);
        }
        *o = agx3_op_reg(r);
        return 0;
    }
    {
        agx3_reg r = agx3_rname(tok);
        if (r.num == AGX3_NONAME) return AGX3_E_DOMAIN;
        *o = agx3_op_reg(r);
        return 0;
    }
}

int agx3_parse(const char *line, agx3_insn *out)
{
    const char *s = skipws(line), *e;
    uint64_t v;
    memset(out, 0, sizeof *out);
    if (s[0] != 'o' || s[1] != 'p') return AGX3_E_NOID;
    if (parse_u64(s + 2, &e, &v)) return AGX3_E_NOID;
    out->id = (uint16_t)v;
    if (*e == '.') { if (parse_u64(e + 1, &e, &v)) return AGX3_E_NOID; out->length = (uint8_t)v; }
    s = skipws(e);
    while (*s && *s != ';') {
        const char *t = s;
        int r;
        while (*t && *t != ',' && *t != ';') t++;
        if (out->nops >= AGX3_MAXOPS) return AGX3_E_NOPS;
        r = parse_operand(s, t, &out->op[out->nops]);
        if (r) return r;
        out->nops++;
        s = *t == ',' ? skipws(t + 1) : t;
    }
    return 0;
}

int agx3_format(const agx3_insn *in, char *buf, size_t n)
{
    size_t pos = 0; unsigned i;
    extern const char *const agx3_regnames[]; extern const uint32_t agx3_regnames_n;
    int w = snprintf(buf, n, "op%u", (unsigned)in->id);
    pos = w > 0 ? (size_t)w : 0;
    for (i = 0; i < in->nops && pos < n; i++) {
        const agx3_operand *o = &in->op[i];
        char t[64];
        if (o->kind == AGX3_OP_IMM) snprintf(t, sizeof t, "#0x%llx", (unsigned long long)o->imm);
        else if (o->kind == AGX3_OP_UNI) snprintf(t, sizeof t, "U%u/%u", (unsigned)o->uni.n, (unsigned)o->uni.size);
        else if (o->reg.rk == AGX3_RK_NAME) snprintf(t, sizeof t, "%s", o->reg.num < agx3_regnames_n ? agx3_regnames[o->reg.num] : "?");
        else if (o->reg.rk == AGX3_RK_FULL) snprintf(t, sizeof t, "R%u", (unsigned)o->reg.num);
        else if (o->reg.rk == AGX3_RK_HALF) snprintf(t, sizeof t, "R%u%c", (unsigned)o->reg.num, o->reg.hi ? 'H' : 'L');
        else {
            unsigned k, l = 0; t[0] = 0;
            for (k = 0; k < o->reg.rk; k++) l += (unsigned)snprintf(t + l, sizeof t - l, "%sR%u", k ? "_" : "", (unsigned)o->reg.num + k);
        }
        w = snprintf(buf + pos, n - pos, "%s %s", i ? "," : "", t);
        if (w > 0) pos += (size_t)w;
    }
    return (int)pos;
}
