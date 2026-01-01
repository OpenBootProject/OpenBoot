/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The read-only gP13 client through the settled trackpad SMC session (plan WU5-5); labels and rules in apcie_smc_gp13.h.
 * Pure: no MMIO, no globals, no clock of its own. */
#include "apcie_smc_gp13.h"
#include "ui_mtp.h" /* smc_msg_key_info, smc_msg_read_key, smc_result */

#define GP13_EP 0x20          /* the SMC key endpoint (openboot smc.c) */
#define GP13_NOTIFY 0x18      /* SMC_NOTIFICATION: ignored, not a drop */
#define GP13_POP_MAX 8u       /* at most this many replies popped per step (bounded, no spin) */

void apcie_smc_gp13_init(struct apcie_smc_gp13 *c)
{
    *c = (struct apcie_smc_gp13){0};
}

bool apcie_smc_claim_ok(const struct apcie_smc_snap *s)
{
    return s && s->afe == APCIE_SMC_AFE_DONE && s->sm == 0 && !s->sm_out && !s->claimed;
}

int apcie_smc_gp13_begin(struct apcie_smc_gp13 *c, const struct apcie_smc_io *io, u32 now_ms)
{
    if (!c || !io || !io->send || !io->pop || !io->key_info_size || !io->claim)
        return -1;
    if (c->st != APCIE_GP13_IDLE)
        return -1; /* one-shot: an operation is outstanding or already finished */
    c->io = io;
    c->t0 = now_ms;
    c->st = APCIE_GP13_WAIT;
    return 0;
}

static u8 gp13_err(struct apcie_smc_gp13 *c, u8 rc)
{
    c->st = APCIE_GP13_ERR;
    c->rc = rc;
    return c->st;
}

u8 apcie_smc_gp13_step(struct apcie_smc_gp13 *c, u32 now_ms)
{
    if (!c)
        return APCIE_GP13_ERR;
    if (c->st != APCIE_GP13_WAIT && c->st != APCIE_GP13_INFO && c->st != APCIE_GP13_READ)
        return c->st; /* IDLE/DONE/ERR: nothing moves */
    if (c->st == APCIE_GP13_WAIT) {
        struct apcie_smc_snap s;
        u8 r = c->io->claim(c->io->ctx, &s);
        if (r == APCIE_SMC_CLAIM_BUSY)
            return now_ms - c->t0 > APCIE_GP13_WAIT_MS ? gp13_err(c, APCIE_GP13_RC_TIMEOUT) : APCIE_GP13_WAIT;
        if (r != APCIE_SMC_CLAIMED)
            return gp13_err(c, APCIE_GP13_RC_REFUSED);
        c->win = s.win;
        c->next_id = s.next_id & 15;
        c->id = c->next_id;
        if (c->io->send(c->io->ctx, smc_msg_key_info(c->id, APCIE_SMC_KEY_GP13)))
            return gp13_err(c, APCIE_GP13_RC_SEND);
        c->t_sent = now_ms;
        c->st = APCIE_GP13_INFO;
        return APCIE_GP13_INFO;
    }
    for (u32 n = 0; n < GP13_POP_MAX; n++) {
        u32 ep = 0;
        u64 m = 0;
        int r = c->io->pop(c->io->ctx, &ep, &m);
        if (r < 0)
            return gp13_err(c, APCIE_GP13_RC_SEND);
        if (r == 0)
            break;
        if (ep != GP13_EP) {
            c->dropped++;
            continue;
        }
        if ((u8)m == GP13_NOTIFY)
            continue;
        u32 id, len, val;
        u32 res = smc_result(m, &id, &len, &val);
        if (id != c->id) {
            c->dropped++; /* late or mismatched: never attributed to this operation */
            continue;
        }
        if (res)
            return gp13_err(c, APCIE_GP13_RC_SMC);
        if (c->st == APCIE_GP13_INFO) {
            u32 size = c->io->key_info_size(c->io->ctx);
            if (size != APCIE_SMC_GP13_SIZE)
                return gp13_err(c, APCIE_GP13_RC_SIZE);
            c->key_size = size;
            c->id = (c->id + 1) & 15;
            if (c->io->send(c->io->ctx, smc_msg_read_key(c->id, APCIE_SMC_KEY_GP13, APCIE_SMC_GP13_SIZE)))
                return gp13_err(c, APCIE_GP13_RC_SEND);
            c->t_sent = now_ms;
            c->st = APCIE_GP13_READ;
            return APCIE_GP13_READ;
        }
        if (len != APCIE_SMC_GP13_SIZE) /* the returned length (bits 31:16) cross-checks the read size */
            return gp13_err(c, APCIE_GP13_RC_SIZE);
        c->value = val; /* bits 63:32 */
        c->rc = APCIE_GP13_OK;
        c->st = APCIE_GP13_DONE;
        return APCIE_GP13_DONE;
    }
    if (now_ms - c->t_sent > APCIE_GP13_OP_MS)
        return gp13_err(c, APCIE_GP13_RC_TIMEOUT);
    return c->st;
}

u32 apcie_smc_gp13_value(const struct apcie_smc_gp13 *c) { return c && c->st == APCIE_GP13_DONE ? c->value : 0; }
u32 apcie_smc_gp13_key_size(const struct apcie_smc_gp13 *c) { return c && c->st == APCIE_GP13_DONE ? c->key_size : 0; }
u32 apcie_smc_gp13_rc(const struct apcie_smc_gp13 *c) { return c && c->st == APCIE_GP13_ERR ? c->rc : APCIE_GP13_OK; }
u32 apcie_smc_gp13_dropped(const struct apcie_smc_gp13 *c) { return c ? c->dropped : 0; }

enum apcie_pwr_state apcie_smc_gp13_classify(const struct apcie_smc_gp13 *c, const struct apcie_fn_rec *rec)
{
    if (!c || c->st != APCIE_GP13_DONE)
        return APCIE_PWR_UNKNOWN;
    return apcie_pkw4_classify(rec, c->value, c->key_size);
}

static size_t put(char *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        o[i] = s[i];
    return n;
}

static size_t put_hex8(char *o, u32 v)
{
    for (int s = 28; s >= 0; s -= 4)
        *o++ = "0123456789abcdef"[(v >> s) & 15];
    return 8;
}

static size_t put_dec(char *o, u32 v)
{
    char d[10];
    size_t n = 0;
    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (size_t i = 0; i < n; i++)
        o[i] = d[n - 1 - i];
    return n;
}

size_t apcie_smc_gp13_line(const struct apcie_smc_gp13 *c, char *buf, size_t cap)
{
    static const char prefix[] = "pcipt-bringup: smc gP13=";
    char tmp[64];
    size_t n = put(tmp, prefix, sizeof(prefix) - 1);
    if (c && c->st == APCIE_GP13_DONE) {
        tmp[n++] = '0';
        tmp[n++] = 'x';
        n += put_hex8(tmp + n, c->value);
        n += put(tmp + n, " rc=0", 5);
    } else {
        u32 rc = c ? (c->st == APCIE_GP13_ERR ? c->rc : APCIE_GP13_RC_REFUSED) : APCIE_GP13_RC_REFUSED;
        n += put(tmp + n, "none rc=", 8);
        n += put_dec(tmp + n, rc);
    }
    if (cap) {
        size_t w = n < cap - 1 ? n : cap - 1;
        put(buf, tmp, w);
        buf[w] = 0;
    }
    return n;
}
