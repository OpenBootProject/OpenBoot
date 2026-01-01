/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The stage-3 one-shot gP13 power client (plan WU5-3); labels and rules in apcie_smc_pwr.h.
 * Pure: no MMIO, no globals, no clock of its own, never a claim. */
#include "apcie_smc_pwr.h"
#include "ui_mtp.h" /* smc_msg_write_key, smc_msg_read_key, smc_result */

#define PWR_EP 0x20     /* the SMC key endpoint (openboot smc.c) */
#define PWR_NOTIFY 0x18 /* SMC_NOTIFICATION: ignored, not a drop */
#define PWR_POP_MAX 8u  /* at most this many replies popped per step (bounded, no spin) */

int apcie_smc_pwr_begin(struct apcie_smc_pwr *c, const struct apcie_smc_io *io, u64 win, u8 first_id,
                        u32 key, u32 on_value, bool do_write, bool do_readback, u32 now_ms)
{
    if (!c || !io || !io->send || !io->pop)
        return -1;
    if (do_write && !io->win_wr32)
        return -1;
    if (c->st != APCIE_PWR_IDLE)
        return -1; /* one-shot: an operation is outstanding or already finished */
    c->io = io;
    c->win = win;
    c->key = key;
    c->on_value = on_value;
    c->t_sent = now_ms;
    c->value = 0;
    c->id = first_id & 15;
    c->do_write = do_write ? 1 : 0;
    c->do_readback = do_readback ? 1 : 0;
    c->dropped = 0;
    c->rc = APCIE_PWR_OK;
    c->st = APCIE_PWR_SEND;
    return 0;
}

static u8 pwr_err(struct apcie_smc_pwr *c, u8 rc)
{
    c->st = APCIE_PWR_ERR;
    c->rc = rc;
    return c->st;
}

int apcie_smc_pwr_rw_begin(struct apcie_smc_pwr *c, const struct apcie_smc_io *io, u64 win, u8 first_id,
                           u32 key, u32 cmd, u32 now_ms)
{
    if (!c || !io || !io->send || !io->pop || !io->win_wr32)
        return -1;
    if (c->st != APCIE_PWR_IDLE)
        return -1; /* one-shot: an operation is outstanding or already finished */
    c->io = io;
    c->win = win;
    c->key = key;
    c->cmd = cmd;
    c->t_sent = now_ms;
    c->value = 0;
    c->id = first_id & 15;
    c->do_write = 0;
    c->dropped = 0;
    c->rc = APCIE_PWR_OK;
    c->st = APCIE_PWR_RW_SEND;
    return 0;
}

/* one pop pass shared by WACK and READ: drops what is not this operation's reply and decodes a
 * matching reply into res/len/val; returns 1 matched, 0 nothing popped, negative pop error */
static int pwr_pop(struct apcie_smc_pwr *c, u32 *res, u32 *len, u32 *val)
{
    for (u32 n = 0; n < PWR_POP_MAX; n++) {
        u32 ep = 0, id = 0;
        u64 m = 0;
        int r = c->io->pop(c->io->ctx, &ep, &m);

        if (r < 0)
            return -1;
        if (r == 0)
            return 0;
        if (ep != PWR_EP) {
            c->dropped++;
            continue;
        }
        if ((u8)m == PWR_NOTIFY)
            continue;
        *res = smc_result(m, &id, len, val);
        if (id != c->id) {
            c->dropped++; /* late or mismatched: never attributed to this operation */
            continue;
        }
        return 1;
    }
    return 0;
}

u8 apcie_smc_pwr_step(struct apcie_smc_pwr *c, u32 now_ms)
{
    if (!c)
        return APCIE_PWR_ERR;
    if (c->st != APCIE_PWR_SEND && c->st != APCIE_PWR_WACK && c->st != APCIE_PWR_READ &&
        c->st != APCIE_PWR_RW_SEND && c->st != APCIE_PWR_RW_READ)
        return c->st; /* IDLE/DONE/ERR: nothing moves */

    if (c->st == APCIE_PWR_RW_SEND) {
        /* the 2M query: the command word precedes the RW_KEY send, exactly as the 2L write
         * convention (window offset 0 before the message) */
        if (c->io->win_wr32(c->io->ctx, c->win, c->cmd))
            return pwr_err(c, APCIE_PWR_RC_SEND);
        if (c->io->send(c->io->ctx, smc_msg_rw_key(c->id, c->key, 4, 4)))
            return pwr_err(c, APCIE_PWR_RC_SEND);
        c->t_sent = now_ms;
        c->st = APCIE_PWR_RW_READ;
        return c->st;
    }

    if (c->st == APCIE_PWR_RW_READ) {
        /* the RW reply carries its length as SIZE [23:16] with WSIZE [31:24] checked
         * independently (a reply with 0x0404 in [31:16] is valid): smc_result's 16-bit size
         * decode is deliberately NOT used here; other protocol clients keep theirs */
        for (u32 n = 0; n < PWR_POP_MAX; n++) {
            u32 ep = 0, id, wsize, size;
            u64 m = 0;
            u8 res;
            int r = c->io->pop(c->io->ctx, &ep, &m);

            if (r < 0)
                return pwr_err(c, APCIE_PWR_RC_SEND);
            if (r == 0)
                break;
            if (ep != PWR_EP) {
                c->dropped++;
                continue;
            }
            if ((u8)m == PWR_NOTIFY)
                continue;
            res = (u8)m; /* rc [7:0] */
            id = (u32)(m >> 12) & 15;
            wsize = (u32)(m >> 24) & 0xFF; /* WSIZE [31:24], checked independently of SIZE */
            size = (u32)(m >> 16) & 0xFF;  /* the reply length is SIZE [23:16] */
            if (id != c->id) {
                c->dropped++; /* late or mismatched: never attributed to this operation */
                continue;
            }
            /* the wire facts of the matched reply are preserved before the rc mapping (the 2M
             * raw-byte diagnostic); the local rc and every refusal behavior are unchanged */
            c->raw = res;
            c->wsize = (u8)wsize;
            c->rsize = (u8)size;
            c->value = (u32)(m >> 32);
            if (res)
                return pwr_err(c, APCIE_PWR_RC_SMC);
            if (wsize != 4 || size != 4)
                return pwr_err(c, APCIE_PWR_RC_SIZE);
            c->rc = APCIE_PWR_OK;
            c->st = APCIE_PWR_DONE;
            return c->st;
        }
        if (now_ms - c->t_sent > APCIE_GP13_OP_MS)
            return pwr_err(c, APCIE_PWR_RC_TIMEOUT);
        return c->st;
    }

    if (c->st == APCIE_PWR_SEND) {
        if (c->do_write) {
            /* the window data precedes the WRITE_KEY send (recon R5-Q3 1.5; smc.c:173-179) */
            if (c->io->win_wr32(c->io->ctx, c->win, c->on_value))
                return pwr_err(c, APCIE_PWR_RC_SEND);
            if (c->io->send(c->io->ctx, smc_msg_write_key(c->id, c->key, 4)))
                return pwr_err(c, APCIE_PWR_RC_SEND);
            c->t_sent = now_ms;
            c->st = APCIE_PWR_WACK;
            return c->st;
        }
        if (c->io->send(c->io->ctx, smc_msg_read_key(c->id, c->key, 4)))
            return pwr_err(c, APCIE_PWR_RC_SEND);
        c->t_sent = now_ms;
        c->st = APCIE_PWR_READ;
        return c->st;
    }

    {
        u32 res = 0, len = 0, val = 0;
        int r = pwr_pop(c, &res, &len, &val);

        if (r < 0)
            return pwr_err(c, APCIE_PWR_RC_SEND);
        if (r > 0) {
            if (res)
                return pwr_err(c, APCIE_PWR_RC_SMC);
            if (c->st == APCIE_PWR_WACK) {
                if (!c->do_readback) {
                    /* the power-link experiment: the WRITE_KEY ack is the witness, done here */
                    c->rc = APCIE_PWR_OK;
                    c->st = APCIE_PWR_DONE;
                    return c->st;
                }
                /* the write is accepted; the readback runs at the next id */
                c->id = (c->id + 1) & 15;
                if (c->io->send(c->io->ctx, smc_msg_read_key(c->id, c->key, 4)))
                    return pwr_err(c, APCIE_PWR_RC_SEND);
                c->t_sent = now_ms;
                c->st = APCIE_PWR_READ;
                return c->st;
            }
            if (len != 4) /* the returned length (bits 31:16) cross-checks the read size */
                return pwr_err(c, APCIE_PWR_RC_SIZE);
            c->value = val; /* bits 63:32 */
            c->rc = APCIE_PWR_OK;
            c->st = APCIE_PWR_DONE;
            return c->st;
        }
    }
    if (now_ms - c->t_sent > APCIE_GP13_OP_MS)
        return pwr_err(c, APCIE_PWR_RC_TIMEOUT);
    return c->st;
}

u32 apcie_smc_pwr_value(const struct apcie_smc_pwr *c) { return c && c->st == APCIE_PWR_DONE ? c->value : 0; }
u32 apcie_smc_pwr_rc(const struct apcie_smc_pwr *c) { return c && c->st == APCIE_PWR_ERR ? c->rc : APCIE_PWR_OK; }
u32 apcie_smc_pwr_dropped(const struct apcie_smc_pwr *c) { return c ? c->dropped : 0; }
u32 apcie_smc_pwr_raw(const struct apcie_smc_pwr *c) { return c ? c->raw : 0; }
u32 apcie_smc_pwr_wsize(const struct apcie_smc_pwr *c) { return c ? c->wsize : 0; }
u32 apcie_smc_pwr_size(const struct apcie_smc_pwr *c) { return c ? c->rsize : 0; }
u32 apcie_smc_pwr_raw_value(const struct apcie_smc_pwr *c)
{
    return c ? c->value : 0; /* the matched reply's data word (diagnostic; unlike value(), not DONE-gated) */
}

bool apcie_pwr_pin80_output_low(u32 w) { return ((w >> 1) & 7) == 1 && !(w & 1); }
bool apcie_pwr_perst_asserted(u32 w82c) { return !(w82c & 1); }
