/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The mailbox's request slot (spec 5.9, DC-14). Debug-core safe: it calls nothing. */

#include "dbg/dbg_mbox.h"
#include "utils.h"

/* At most size - 1 bytes of src; dst is always terminated. */
static void copy_text(volatile char *dst, u32 size, const volatile char *src)
{
    u32 i = 0;

    if (!size)
        return;
    for (; src && i < size - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

bool dbg_mbox_core_up(const volatile struct dbg_mbox *m)
{
    return m && (m->dbg_state == DBG_STATE_STARTED || m->dbg_state == DBG_STATE_RUNNING);
}

bool dbg_cmd_allowed(__maybe_unused u32 cmd, u32 stage)
{
#ifdef NVME_S1_KC_START
    /* the KC/arex ANS start runs the unchanged nvme_init sequence: only the parked halting image's wfe loop serves it
     * (nvme_s1_halt), so no launch machinery can run concurrently; in every other stage the post is refused */
    if (cmd == DBG_CMD_NVME_S1_KC_START)
        return stage == DBG_STAGE_PARKED;
#endif
    return stage == DBG_STAGE_MAINLOOP;
}

const char *dbg_stage_name(u32 stage)
{
    switch (stage) {
        case DBG_STAGE_BOOT:
            return "BOOT";
        case DBG_STAGE_MAINLOOP:
            return "MAINLOOP";
        case DBG_STAGE_LAUNCHING:
            return "LAUNCHING";
        case DBG_STAGE_IN_UEFI:
            return "IN_UEFI";
        case DBG_STAGE_PARKED:
            return "PARKED";
        default:
            return "?";
    }
}

int dbg_mbox_post(struct dbg_mbox_client *c, volatile struct dbg_mbox *m, u32 cmd, const u64 arg[6],
                  const char *text, u64 now, u64 timeout_ticks)
{
    if (c->outstanding)
        return -16;
    if (!dbg_cmd_allowed(cmd, m->main_stage))
        return -1;

    /* The mailbox outlives a debug-core restart and the client does not, so the next seq comes from
     * the mailbox: a rsp_seq left by the old client can never match it. */
    u32 prev = m->req_seq;
    u32 seq = prev >= 0x7fffffff ? 1 : prev + 1;

    /* A seqlock: req_seq reads 0 while the args are rewritten, so the main side can tell a request
     * that changed under its copy (cancelled or timed out, then posted again) from a whole one. */
    __atomic_store_n(&m->req_seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    m->req_cmd = cmd;
    for (int i = 0; i < 6; i++)
        m->req_arg[i] = arg ? arg[i] : 0;
    copy_text(m->req_text, sizeof m->req_text, text);
    c->last_seq = seq;
    c->outstanding = seq;
    c->deadline = now + timeout_ticks;
    __atomic_store_n(&m->req_seq, seq, __ATOMIC_RELEASE);
#ifndef DBG_HOST
    sysop("sev"); /* a main core parked in wfe (the halting image's loop serves `nvme start`) wakes to serve it */
#endif
    return seq;
}

int dbg_mbox_check(struct dbg_mbox_client *c, volatile struct dbg_mbox *m, u64 now, s32 *status,
                   u64 ret[2], char *text, u32 max)
{
    if (!c->outstanding)
        return 0;
    if (__atomic_load_n(&m->rsp_seq, __ATOMIC_ACQUIRE) == c->outstanding) {
        *status = m->rsp_status;
        ret[0] = m->rsp_ret[0];
        ret[1] = m->rsp_ret[1];
        copy_text(text, max, m->rsp_text);
        c->outstanding = 0;
        return 1;
    }
    if ((s64)(now - c->deadline) >= 0) {
        c->outstanding = 0;
        return -110;
    }
    return 0;
}

void dbg_mbox_cancel(struct dbg_mbox_client *c)
{
    c->outstanding = 0;
}

bool dbg_mbox_take(volatile struct dbg_mbox *m, u32 *last_served, struct dbg_mbox_req *out)
{
    u32 seq = __atomic_load_n(&m->req_seq, __ATOMIC_ACQUIRE);

    if (seq == 0 || seq == *last_served)
        return false;
    out->seq = seq;
    out->cmd = m->req_cmd;
    for (int i = 0; i < 6; i++)
        out->arg[i] = m->req_arg[i];
    copy_text(out->text, sizeof out->text, m->req_text);
    /* reposted under the copy: leave last_served, the next call takes the new request */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&m->req_seq, __ATOMIC_RELAXED) != seq)
        return false;
    *last_served = seq;
    return true;
}

void dbg_mbox_answer(volatile struct dbg_mbox *m, u32 seq, s32 status, u64 r0, u64 r1,
                     const char *text)
{
    m->rsp_status = status;
    m->rsp_ret[0] = r0;
    m->rsp_ret[1] = r1;
    copy_text(m->rsp_text, sizeof m->rsp_text, text);
    __atomic_store_n(&m->rsp_seq, seq, __ATOMIC_RELEASE);
}
