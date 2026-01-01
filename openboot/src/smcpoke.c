/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Read-only SMC diagnostic (smcpoke.h). Compiled only with CPUPERF_SMC_POKE=1: a default image has no object of this file. */
#include "dbg/dbg_config.h" /* CPUPERF_SMC_POKE comes from build/dbg_cfg.h */
#ifdef CPUPERF_SMC_POKE
#include "smcpoke.h"
#include "smc_proto.h"
#include "smc_value.h"

enum { OP_NONE = 0, OP_INFO, OP_READ };

bool smcpoke_key_parse(const char *s, u32 *key)
{
    if (!s || !key)
        return false;
    for (u32 i = 0; i < 4; i++)
        if ((u8)s[i] <= 0x20 || (u8)s[i] > 0x7e)
            return false;
    if (s[4])
        return false;
    *key = smc_fourcc(s);
    return true;
}

const char *smcpoke_err_str(int err)
{
    static const char *const s[] = {"ok", "bad key", "length zero or above 120", "engine/SMC error"};

    return err >= 0 && err < (int)(sizeof s / sizeof s[0]) ? s[err] : "?";
}

void smcpoke_init(struct smcpoke *p, void (*get)(u64, u8 *, u32))
{
    *p = (struct smcpoke){0};
    p->get = get;
    p->inflight = -1;
}

void smcpoke_set_window(struct smcpoke *p, u64 win)
{
    p->win = win;
}

bool smcpoke_open(const struct smcpoke *p)
{
    return __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE) != __atomic_load_n(&p->done_seq, __ATOMIC_ACQUIRE);
}

bool smcpoke_post(struct smcpoke *p, u32 key, u32 *seq)
{
    if (smcpoke_open(p))
        return false;
    p->req_key = key;
    *seq = __atomic_add_fetch(&p->req_seq, 1u, __ATOMIC_RELEASE);
    return true;
}

bool smcpoke_done(const struct smcpoke *p, u32 seq)
{
    return __atomic_load_n(&p->done_seq, __ATOMIC_ACQUIRE) == seq;
}

static void finish(struct smcpoke *p)
{
    __atomic_store_n(&p->done_seq, p->seen_seq, __ATOMIC_RELEASE);
    p->job = false;
    p->step = 0;
    p->inflight = -1;
}

static void fail_job(struct smcpoke *p, u32 status, int rc)
{
    if (p->err == 0)
        p->err_rc = rc;
    p->err++;
    p->res.status = status;
    p->res.rc = rc;
    finish(p);
}

/* The op in flight is finished: rc 1 with its reply, or a failure. */
static void complete(struct smcpoke *p, int rc, u64 reply)
{
    struct smc_reply d;

    p->inflight = -1;
    if (rc != 1) {
        fail_job(p, SMCPOKE_E_ENGINE, rc);
        return;
    }
    smc_dec_reply(reply, &d);
    if (p->op == OP_INFO) {
        u8 rec[6];

        p->get(p->win, rec, sizeof rec);
        p->j_len = rec[0];
        p->j_flags = rec[5];
        p->res.len = rec[0];
        p->res.flags = rec[5];
        for (u32 i = 0; i < 4; i++) {
            p->j_type[i] = (char)rec[1 + i];
            p->res.type[i] = (char)rec[1 + i];
        }
        if (rec[0] == 0 || rec[0] > SMCPOKE_MAXLEN) {
            fail_job(p, SMCPOKE_E_LEN, 0);
            return;
        }
    } else {
        u8 b[SMCPOKE_MAXLEN] = {0};
        u32 len = p->j_len;

        if (len <= 4)
            smc_small_data(d.value, (u8)len, b);
        else
            p->get(p->win, b, len);
        p->res.n = (u8)len;
        for (u32 i = 0; i < len; i++)
            p->res.data[i] = b[i];
    }
    p->step++;
}

static bool submit(struct smcpoke *p, struct smc_engine *e, u8 op, u32 key, u8 len)
{
    u64 cmd = 0;
    u8 id = 0;

    if (op == OP_INFO) {
        if (smc_enc_get_key_info(key, &cmd) != 0)
            return false;
    } else if (smc_enc_read_key(key, len, &cmd) != 0) {
        return false;
    }
    int rc = smc_eng_submit(e, cmd, &id);

    if (rc == SMC_ENG_EBUSY)
        return true; /* nothing sent, same op next poll */
    p->op = op;
    if (rc != 0) {
        fail_job(p, SMCPOKE_E_ENGINE, rc);
        return true;
    }
    p->inflight = (s8)id;
    return true;
}

void smcpoke_poll(struct smcpoke *p, struct smc_engine *e, bool idle)
{
    p->polls++;
    if (!e || e->dead || !p->win) {
        u32 rs = __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE);

        if (p->job || rs != p->seen_seq) { /* a request with no engine is answered, not left waiting */
            p->seen_seq = rs;
            p->res = (struct smcpoke_res){0};
            fail_job(p, SMCPOKE_E_ENGINE, !e || e->dead ? SMC_ENG_EIO : SMC_ENG_EINVAL);
        }
        p->inflight = -1;
        return;
    }
    if (p->inflight >= 0) {
        u64 reply = 0;
        int rc = smc_eng_poll(e, (u8)p->inflight, &reply);

        if (rc != 0)
            complete(p, rc, reply); /* one engine action this poll */
        return;
    }
    if (!idle)
        return;
    if (!p->job) {
        u32 rs = __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE);

        if (rs == p->seen_seq)
            return;
        p->seen_seq = rs;
        p->job = true;
        p->step = 0;
        p->j_key = p->req_key;
        p->res = (struct smcpoke_res){0};
    }
    if (p->step < 2) {
        if (!submit(p, e, p->step == 0 ? OP_INFO : OP_READ, p->j_key, p->step == 0 ? 0 : p->j_len))
            fail_job(p, SMCPOKE_E_KEY, SMC_ENG_EINVAL); /* not encodable */
        return;
    }
    finish(p);
}
#else
typedef int smcpoke_not_built; /* a default image has no SMC diagnostic */
#endif
