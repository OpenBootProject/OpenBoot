/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_sess.h: the state of one dcpext session (dcpext0..3). dcpx.c keeps nothing outside it: the DART walk, the pool, the tables, the
 * rings and the counters are per session, so two sessions share no state (each dcpext has its own pair of DARTs). dcpx_sess(n) hands out
 * the n-th one; dcpx_attached() is true when any of them is latched. Only dcpx.c reads the inside; callers hold the pointer.
 */
#ifndef DCPX_SESS_H
#define DCPX_SESS_H

#include "dcpx/dcpx.h"
#include "dcpx/dcpx_txq.h"
#include "dcpx/dcpx_proto.h"

#define CALL_MAX      0x400 /* the largest port call / reply kept */
#define LIST_MAX      0x4000
#ifdef OB_DCPX_EDID
#define NEP           4 /* + endpoint 0x2a (DCPEXT0Endpoint11, INFERRED) for the CopyEDID lab switch */
#else
#define NEP           3
#endif

struct dcpx_sess;

#ifdef OB_DCPX_LAB_E1
#define DCPX_E1_N 64 /* a power of two: the ring of one session (experiment E1), the last 32 are printed at a crash */
struct dcpx_e1rec {
    u64 t; /* get_ticks(), the 24 MHz counter */
    u32 kind, a, b;
};
#endif

struct dart {
    u64 base, l0;
    u32 sid;
    u64 rg_iova; /* range flush: the pages of the job being flushed (dart-dispext only); rg_pages 0 = none, a whole-stream flush */
    u32 rg_pages;
    u8 rg_idlog; /* the id words were logged */
};

struct ring {
    bool ready;
    u8 *hdr, *buf;
    u32 bufsz;
};

struct afkep {
    u8 ep;
    bool used, init_sent, started;
    u16 tag;
    u64 shm_pa, shm_dva, shm_sz;
    struct ring tx, rx;
    u8 ctr, cmd_seq, pend_seq;
    u16 pend_group; /* of the no-wait post: the reply check of dcpx_port_result */
    u32 pend_op;
    int svc_ch, pend_ch;
    u64 txb_pa, txb_dva, rxb_pa, rxb_dva;
    bool cmd_pending, reply_ready;
    bool rx_more; /* no-wait: entries were left in the ring (no room for their replies, or the pass was full): read on at the next service call */
    u32 retcode, rx_blen, announces;
};

static struct dcpx_info info = {.attach_rc = 1};

struct dcpx_z {
    const struct dcpx_io *io;
    const struct dcpx_handler *h;
    u32 flags;
    u64 t0, budget_end;
    u64 asc;
    struct dart dcp, disp;
    u64 pool, pool_iova, buf_used, tbl_used, fb, fb_len;
    bool pt_err, ioerr, latched;
    u32 epmap[8];
    bool hello_seen, hello_acked, epmap_done, ap_sent, crashed, bad, stop_req;
    const char *bad_why;
    u32 iop_power, ap_power;
    bool crash_req_seen;
    bool cr_served;     /* W3: the crashlog buffer the DCP asked for when it crashed was given to it (its panic text lands there) */
    u64 cr_pa, cr_len, cr_dva;
    struct afkep e[NEP];
    struct afkep *port; /* the endpoint the port service announced on */
    int port_ch;
    u64 sl_pa, sl_dva, sl_len;
    u32 sl_size, sl_cnt, sl_printed;
    bool raw_dumped;
    u8 call_buf[CALL_MAX], rep_buf[CALL_MAX], frame[CALL_MAX + 0x40];
    u8 tm[LIST_MAX], cm[LIST_MAX];
    u32 tm_len, cm_len;
    const struct dcpx_range *slot_rng; /* W3: the slot ranges the glue admitted (third map bound, dcpx_slots_set); the glue owns the array */
    unsigned slot_n;
    bool (*ustop)(void *); /* the caller's stop test of dcpx_pump and its context */
    void *uctx;
    /* log sink of the loud modes (console / io->line); set where z is reset, called through the pointer so that the no-wait service entry reaches
     * no print symbol (tests/dbg_host/check_mtp_quiet.sh) */
    void (*log)(struct dcpx_sess *s, const char *line);
    bool (*tx_wait)(struct dcpx_sess *s, u32 ep, u64 msg); /* the waiting send of the loud modes, bound the same way */
    /* the announce parser allocates: bound here, called only when !nowait (check_mtp_quiet denies the allocator names on the service path) */
    void (*announce_parse)(struct dcpx_sess *s, const u8 *d, u32 size, char *en, u32 enl, char *ec, u32 ecl, s64 *unit);
#ifdef OB_DCPX_EDID
    /* OB_DCPX_EDID: the CopyEDID call (dcpx_edid_call, built here: too big for the stack of the tick), the bytes kept, the announce on 0x2a */
    u8 edid_pay[DCPX_EDID_HDR + DCPX_EDID_CAP], edid_frm[DCPX_EDID_HDR + DCPX_EDID_CAP + 0x60];
    u8 edid[DCPX_EDID_MAX];
    u32 edid_len;
    bool edid_ok; /* the kept bytes are whole and every block sum was ok (what the guest op serves) */
    bool edid_open_sent;
    u32 edid_msgs; /* messages seen on 0x2a (the first 24 are logged) */
#endif
    bool nowait;  /* DCPX_F_NOWAIT is set and dcpx_service is running: no waits, quiet log */
    struct dcpx_txq txq;
    struct dcpx_lring lring;
#ifdef OB_DCPX_LAB_E1
    struct dcpx_e1rec e1r[DCPX_E1_N];
    u32 e1n;           /* records written so far (the ring keeps the last DCPX_E1_N) */
    u64 e1_open_t;     /* get_ticks() when the flip core was first seen open, 0 = closed */
    bool e1_done;      /* the healthy-boot register line was printed for this opening */
#endif
    /* the port call a handler deferred (DCPX_CALL_DEFER, no-wait mode): its entry and bytes, answered by dcpx_call_finish */
    struct {
        bool active;
        struct dcpx_entry e;
        u32 plen;
        u8 call[CALL_MAX];
    } dfr;
};

struct dcpx_sess {
    unsigned idx; /* 0..DCPX_NSESS-1: dcpext<idx> */
    char p_asc[24], p_dcp_dart[24], p_disp_dart[24], p_mapper[24]; /* the ADT paths and the mapper name of this instance */
    struct dcpx_info info;
    u8 *rsv_pool; /* the pool reserved before the launch window check (dcpx_pool_give), 0 = attach takes its own */
    struct dcpx_z z;
};

#endif
