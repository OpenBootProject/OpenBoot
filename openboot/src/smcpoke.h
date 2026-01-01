/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Read-only SMC diagnostic (CPUPERF_SMC_POKE=1 images): `cpuperf smc read <4cc>`. The name is historical: this file once held the zETM/SMB
 * feed that was tested as the way to make the SMC's auto fan loop run under Windows; the hypothesis was disproved (macOS never feeds zETM,
 * F0md stays 0, the SMC runs the fans itself) and the feed, its allowlist
 * and every write path were removed on 2026-11-14. The only SMC writer in an image is fanctl.c, and it writes only F0md F1md F0Tg F1Tg.
 *
 * Runs in the thermal guard's host (cpuperf_svc_poll), like fanctl, on the guard's SMC engine and session window, one engine action per poll,
 * never while a key of the round or a fan operation is in flight. Reads only: GET_KEY_INFO (0x13) then READ_KEY (0x10); this file never opts a
 * write opcode into the engine. Pure part: types.h, smc_engine.h, smc_proto.h, smc_value.h; no clock, no MMIO, no printf, no float; the window
 * read is a callback (smcpoke_hw.c on hardware). */
#ifndef SMCPOKE_H
#define SMCPOKE_H

#include "types.h"
#include "smc_engine.h"

#define SMCPOKE_MAXLEN 120u

enum smcpoke_err { SMCPOKE_OK = 0, SMCPOKE_E_KEY, SMCPOKE_E_LEN, SMCPOKE_E_ENGINE };

/* Exactly four printable ASCII characters (no more, no less); the key as smc_fourcc packs it. */
bool smcpoke_key_parse(const char *s, u32 *key);
const char *smcpoke_err_str(int err);

struct smcpoke_res { /* the result of one monitor request */
    u32 status;      /* enum smcpoke_err */
    int rc;          /* the engine result of the failed operation, or 0 */
    u8 len, flags;
    char type[4];
    u8 n;            /* bytes in data */
    u8 data[SMCPOKE_MAXLEN];
};

struct smcpoke {
    u64 win;                                  /* the SMC session window (0: no session) */
    void (*get)(u64 win, u8 *b, u32 n);       /* loads n bytes from the window */
    u32 req_seq, done_seq;                    /* the request (main core -> host), only through __atomic */
    u32 req_key;
    struct smcpoke_res res;
    u32 seen_seq;                             /* host state */
    bool job;
    u32 step;
    s8 inflight;
    u8 op;
    u32 j_key;
    u8 j_len, j_flags;
    char j_type[4];
    u32 polls, err;
    int err_rc;
};

/* The window callback (smcpoke_hw.c); the pure tests pass their own. */
void smcpoke_hw_get(u64 win, u8 *b, u32 n);
void smcpoke_init(struct smcpoke *p, void (*get)(u64, u8 *, u32));
void smcpoke_set_window(struct smcpoke *p, u64 win);
/* Main core: post a read of `key` (it must pass smcpoke_key_parse) when none is open; false when one is still open. Returns the seq to wait for through smcpoke_done. */
bool smcpoke_post(struct smcpoke *p, u32 key, u32 *seq);
bool smcpoke_done(const struct smcpoke *p, u32 seq);
bool smcpoke_open(const struct smcpoke *p);
/* Host poll: at most one engine action. idle: the host has no key of its own or of the fan controller in flight. */
void smcpoke_poll(struct smcpoke *p, struct smc_engine *e, bool idle);

#endif
