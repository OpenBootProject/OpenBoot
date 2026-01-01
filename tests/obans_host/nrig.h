// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The rig of the native obans host tests: a register-level fake of the ANS (ASC mailbox with the RTKit management protocol, SART v4, the NVMe BAR with the
 * linear SQ and the NVMMU) that counts every rule the real coprocessor is known to enforce or that the handoff design relies on, guest RAM, and an obans
 * core (OBANS_NATIVE) on top. A violation is counted and named in n.why; the tests end with CHECK_EQ(N.viol, 0) unless they provoke one. */
#ifndef NRIG_H
#define NRIG_H

#include "dbg_test.h"
#include "obans.h"

#define NRAM_BASE 0x10000000000ull
#define NRAM_SIZE (32u << 20)
#define NDATA_BASE (NRAM_BASE + 0x800000) /* test data buffers; below: the driver's queues, TCBs, lists, pool and bounce buffer */
#define NNSZE 0x1000000ull                /* 64 GiB at 4 KiB */
#define NWIN_FIRST 0x100000ull
#define NWIN_LAST 0x1FFFFFull

enum nrig_sess { NS_QUIESCED, NS_SLEEP, NS_HELLO, NS_EPMAP, NS_STARTING, NS_ON, NS_UP, NS_CRASHED };

struct nrig_msg {
    u64 msg;
    u32 ep;
};
struct nrig_wr {
    u64 lba;
    u32 blocks;
    u8 first; /* first data byte the controller read from the PRPs */
};

struct nrig {
    struct obans a;
    struct ans_io io;
    struct obans_mem mem;
    struct ansn_info info;
    /* ASC + RTKit */
    u32 cpu_control;
    enum nrig_sess sess;
    struct nrig_msg i2a[64];
    u32 i2a_n;
    u64 a2i_msg0;
    u32 started, bufreq_sent, bufrep_got, ap_power;
    u32 n_hello, n_syslog_sent, n_syslog_acked, n_a2i;
    bool two_epmaps; /* the endpoint map comes in two messages */
    bool rdy_stuck;  /* CSTS.RDY never rises: a controller that does not come up */
    bool mute;       /* the coprocessor answers no message any more (a hang, not a crash report) */
    /* SART */
    u32 sart_cfg[16], sart_pa[16], sart_sz[16];
    /* NVMe */
    u32 cc, csts, aqa, lsq, maxpend, nvmmu_num;
    u32 mqes;                  /* CAP.MQES (the controller reads 0xFD: 254 entries at most); the queue depth in use is (AQA & 0xFFFF) + 1, NVMMU_NUM is the SPTM's constant 0x3F */
    u64 asq, acq, atcb, iotcb, ioq_cqes, ioq_cmds, iosq, iocq;
    bool sq_on, cq_on, cq_ien;
    u32 acq_tail, acq_head, iocq_tail, iocq_head;
    bool acq_phase, iocq_phase;
    bool alive_adm[256], alive_io[256]; /* tag sent and its TCB not yet invalidated */
    bool held_io[256];                /* IO command waiting for nrig_complete */
    bool hold;
    u32 n_nvme_wr, n_io, n_adm, n_inval, n_cqdb;
    struct nrig_wr wr[64];
    u32 n_wr, n_flush;
    u32 viol;
    const char *why;
    u64 stall_total;
    u32 n_block, n_unblock;
    bool intm;                 /* INTMS written and INTMC not yet: the line is masked */
    u32 n_intms, n_intmc;
    u32 stat_busy;             /* TCB_STAT reads that answer non-zero before it reads 0 */
    bool stat_stuck;           /* TCB_STAT never reads 0 */
    u32 fail_op, fail_sf;      /* an admin command with this opcode (not 0) is completed with this NVMe status instead of 0 */
    u32 swallow_op;            /* an admin command with this opcode (not 0) is never completed */
    u32 ident_nsze_add;        /* Identify answers the namespace size plus this */
    u64 clock_us;              /* the test clock behind io.now_us, advanced by every stall and every register read when clock_step is set */
    u32 clock_step;
};

extern struct nrig N;
#ifndef NRIG_RAM_IDENTITY
extern u8 nrig_ram[NRAM_SIZE];
#endif

void nrig_init(struct nrig *n, u32 flags); /* ANSN_F_* of the info page; nothing started */
int nrig_start(struct nrig *n);
u8 *nrig_va(u64 pa);
u8 nrig_disk_byte(u64 off);
void nrig_complete(struct nrig *n, u32 hwtag, u32 sf); /* the controller finishes a held IO command */
bool nrig_irq(const struct nrig *n);                   /* the level of the completion line */
void nrig_push(struct nrig *n, u64 msg, u32 ep);       /* the coprocessor sends a message */
enum obans_rc nrig_scsi(struct nrig *n, const u8 *cdb, u32 cdb_len, const struct obans_sg *sg, u32 n_sg, u8 *buf_va, u32 bytes, bool data_in, u32 *tag, u8 *st,
                        u8 sense[18]);
void ncdb_rw16(u8 *c, u8 op, u64 lba, u32 blocks);

#endif
