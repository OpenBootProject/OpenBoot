/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The text half of the firmware-side hang diagnostics: see agx_diag_fmt.h. Pure: bytes in, text out, no OS include (the EL2 monitor's `hwprobe gpu` links this file and agx_crash.c only). */
#include "agx_diag_fmt.h"
#include "agx_crash.h"

/* ---- the sink ---- */
void agx_dsink_init(struct agx_dsink *s, char *buf, size_t cap)
{
    s->p = buf;
    s->cap = cap;
    s->len = 0;
    s->trunc = 0;
    if (buf != NULL && cap != 0)
        buf[0] = 0;
}

void agx_dsink_ch(struct agx_dsink *s, char c)
{
    if (s->p == NULL || s->cap == 0 || s->len + 1 >= s->cap) {
        s->trunc = 1;
        return;
    }
    s->p[s->len++] = c;
    s->p[s->len] = 0;
}

void agx_dsink_str(struct agx_dsink *s, const char *t)
{
    if (t == NULL)
        t = "(null)";
    while (*t)
        agx_dsink_ch(s, *t++);
}

void agx_dsink_dec(struct agx_dsink *s, uint64_t v)
{
    char t[21];
    unsigned n = 0;

    do {
        t[n++] = (char)('0' + (unsigned)(v % 10u));
        v /= 10u;
    } while (v != 0);
    while (n != 0)
        agx_dsink_ch(s, t[--n]);
}

void agx_dsink_hex(struct agx_dsink *s, uint64_t v, unsigned digits)
{
    unsigned n = 1;

    if (digits > 16)
        digits = 16;
    while (n < 16 && (v >> (4 * n)) != 0)
        n++;
    if (n < digits)
        n = digits;
    agx_dsink_str(s, "0x");
    while (n != 0) {
        unsigned d = (unsigned)((v >> (4 * --n)) & 0xf);

        agx_dsink_ch(s, (char)(d < 10 ? '0' + d : 'a' + d - 10));
    }
}

void agx_diag_nl(struct agx_dsink *s) { agx_dsink_ch(s, '\n'); }

void agx_diag_pre(struct agx_dsink *s, const char *who)
{
    agx_dsink_str(s, "GPUDIAG ");
    agx_dsink_str(s, who);
}

void agx_diag_kv(struct agx_dsink *s, const char *k, uint64_t v, unsigned digits)
{
    agx_dsink_ch(s, ' ');
    agx_dsink_str(s, k);
    agx_dsink_ch(s, '=');
    agx_dsink_hex(s, v, digits);
}

void agx_diag_kd(struct agx_dsink *s, const char *k, uint64_t v)
{
    agx_dsink_ch(s, ' ');
    agx_dsink_str(s, k);
    agx_dsink_ch(s, '=');
    agx_dsink_dec(s, v);
}

/* ---- the crash log ---- */
struct run_ctx {
    struct agx_dsink *s;
    const char *who;
    unsigned shown, total;
};

static void run_cb(void *ctx, const char *run)
{
    struct run_ctx *c = ctx;

    c->total++;
    if (c->shown >= AGX_DIAG_RUNS)
        return;
    c->shown++;
    agx_diag_pre(c->s, "crash ");
    agx_dsink_str(c->s, c->who);
    agx_dsink_str(c->s, " text: ");
    agx_dsink_str(c->s, run);
    agx_diag_nl(c->s);
}

void agx_diag_crash(struct agx_dsink *s, const char *who, uint64_t pa, const uint8_t *p, size_t n)
{
    struct agx_crash c;
    uint32_t dump, q, k;
    struct run_ctx rc;

    agx_diag_pre(s, "crash ");
    agx_dsink_str(s, who);
    if (pa == 0) {
        agx_dsink_str(s, ": no crash buffer was offered by the firmware (no ep-1 offer seen)\n");
        return;
    }
    if (p == NULL || n < 8) {
        agx_dsink_str(s, ": buffer at ");
        agx_dsink_hex(s, pa, 0);
        agx_dsink_str(s, " could not be read (not mapped)\n");
        return;
    }
    if (!agx_crash_parse(p, n, &c)) {
        agx_dsink_str(s, ": no CLHE header at ");
        agx_dsink_hex(s, pa, 0);
        agx_dsink_str(s, ", first words");
        agx_dsink_ch(s, ' ');
        agx_dsink_hex(s, c.first[0], 8);
        agx_dsink_ch(s, ' ');
        agx_dsink_hex(s, c.first[1], 8);
        agx_dsink_str(s, " (the firmware has not written a crash log)\n");
        return;
    }
    agx_dsink_str(s, ": CLHE at ");
    agx_dsink_hex(s, pa, 0);
    agx_diag_kd(s, "version", c.version);
    agx_diag_kv(s, "size", c.size, 0);
    agx_diag_kv(s, "flags", c.flags, 0);
    agx_diag_nl(s);
    if (c.crashed) {
        agx_diag_pre(s, "crash ");
        agx_dsink_str(s, who);
        agx_dsink_str(s, ": FIRMWARE CRASHED");
        agx_diag_kv(s, "pc", c.pc, 16);
        agx_diag_kv(s, "lr", c.lr, 16);
        agx_diag_kv(s, "far", c.far_addr, 16);
        agx_diag_kv(s, "esr", c.esr, 8);
        agx_diag_kv(s, "x0", c.x0, 16);
        agx_diag_kv(s, "x4", c.x4, 16);
        agx_diag_nl(s);
    } else {
        agx_diag_pre(s, "crash ");
        agx_dsink_str(s, who);
        agx_dsink_str(s, ": header present, no register section with a pc (not an exception)\n");
    }
    rc = (struct run_ctx){s, who, 0, 0};
    (void)agx_crash_text_runs(p, c.limit, run_cb, &rc);
    if (rc.total > rc.shown) {
        agx_diag_pre(s, "crash ");
        agx_dsink_str(s, who);
        agx_dsink_str(s, " text: ... ");
        agx_dsink_dec(s, rc.total - rc.shown);
        agx_dsink_str(s, " more run(s) not shown\n");
    }
    dump = c.limit < (c.crashed ? AGX_DIAG_CRASH_DUMP_CRASHED : AGX_DIAG_CRASH_DUMP) ? c.limit : (c.crashed ? AGX_DIAG_CRASH_DUMP_CRASHED : AGX_DIAG_CRASH_DUMP);
    for (q = 0; q < dump; q += 32) {
        agx_diag_pre(s, "crash ");
        agx_dsink_str(s, who);
        agx_dsink_str(s, " +");
        agx_dsink_hex(s, q, 3);
        agx_dsink_ch(s, ':');
        for (k = 0; k < 8; k++) {
            agx_dsink_ch(s, ' ');
            agx_dsink_hex(s, agx_crash_word(p, n, q + 4 * k), 8);
        }
        agx_diag_nl(s);
    }
}

/* ---- rings ---- */
void agx_diag_ring_view(struct agx_dsink *s, const char *who, const struct agx_diag_ringv *v, unsigned n)
{
    uint32_t un, i;
    unsigned k;

    agx_diag_pre(s, who);
    if (v == NULL || v->fetch == NULL || v->slots == 0) {
        agx_dsink_str(s, " ring: not bound\n");
        return;
    }
    agx_dsink_str(s, " ring:");
    agx_diag_kd(s, "slots", v->slots);
    agx_diag_kd(s, "read", v->rd);
    agx_diag_kd(s, "write", v->wr);
    agx_diag_kd(s, "consumed", v->consumed);
    agx_diag_kd(s, "proto_err", v->proto_err);
    if (v->stopped)
        agx_dsink_str(s, " STOPPED");
    if (v->rd >= v->slots || v->wr >= v->slots) {
        agx_dsink_str(s, " (an index is outside the ring: not walked)\n");
        return;
    }
    un = v->wr >= v->rd ? v->wr - v->rd : v->wr + v->slots - v->rd;
    agx_diag_kd(s, "unconsumed", un);
    agx_diag_nl(s);
    if (n > AGX_DIAG_RING_MAX)
        n = AGX_DIAG_RING_MAX;
    if (n > v->slots)
        n = v->slots;
    for (k = 0; k < n; k++) {
        uint8_t e[AGX_DIAG_ENTRY];
        uint32_t d[AGX_DIAG_ENTRY / 4], any = 0;
        unsigned j;

        i = (v->wr + v->slots - 1 - k) % v->slots; /* newest first */
        agx_diag_pre(s, who);
        agx_dsink_ch(s, '[');
        agx_dsink_dec(s, i);
        agx_dsink_ch(s, ']');
        agx_dsink_ch(s, k < un ? '*' : ' ');
        if (!v->fetch(v->ctx, i, e)) {
            agx_dsink_str(s, " (not readable)\n");
            continue;
        }
        for (j = 0; j < AGX_DIAG_ENTRY / 4; j++) {
            d[j] = agx_crash_word(e, AGX_DIAG_ENTRY, 4 * j);
            any |= d[j];
        }
        if (!any) {
            agx_dsink_str(s, " (empty)\n");
            continue;
        }
        agx_dsink_str(s, " t=");
        agx_dsink_dec(s, d[0]);
        for (j = 1; j < AGX_DIAG_ENTRY / 4; j++) {
            agx_dsink_ch(s, ' ');
            agx_dsink_hex(s, d[j], 8);
        }
        agx_diag_nl(s);
    }
}
