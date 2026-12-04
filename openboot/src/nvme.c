/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "adt.h"
#include "assert.h"
#include "malloc.h"
#include "nvme.h"
#include "nvme_med.h"
#include "nvme_policy.h"
#include "nvme_s1.h"
#include "nvme_wlatch.h"
#include "nvme_serr.h"
#include "pmgr.h"
#include "rtkit.h"
#include "sart.h"
#include "string.h"
#include "utils.h"

#define NVME_TIMEOUT          1000000
#define NVME_ENABLE_TIMEOUT   5000000
#define NVME_SHUTDOWN_TIMEOUT 5000000
#define NVME_QUEUE_SIZE       64

#define NVME_CC            0x14
#define NVME_CC_SHN        GENMASK(15, 14)
#define NVME_CC_SHN_NONE   0
#define NVME_CC_SHN_NORMAL 1
#define NVME_CC_SHN_ABRUPT 2
#define NVME_CC_EN         BIT(0)

#define NVME_CSTS             0x1c
#define NVME_CSTS_SHST        GENMASK(3, 2)
#define NVME_CSTS_SHST_NORMAL 0
#define NVME_CSTS_SHST_BUSY   1
#define NVME_CSTS_SHST_DONE   2
#define NVME_CSTS_RDY         BIT(0)

#define NVME_AQA 0x24
#define NVME_ASQ 0x28
#define NVME_ACQ 0x30

#define NVME_DB_ACQ  0x1004
#define NVME_DB_IOCQ 0x100c

#define NVME_BOOT_STATUS    0x1300
#define NVME_BOOT_STATUS_OK 0xde71ce55

#define NVME_LINEAR_SQ_CTRL    0x24908
#define NVME_LINEAR_SQ_CTRL_EN BIT(0)

#define NVME_IOQ_CMDS           0x1200
#define NVME_IOQ_CQES           0x1208
#define NVME_MAX_PEND_CMDS_CTRL 0x1210
#define NVME_DB_LINEAR_ASQ      0x2490c
#define NVME_DB_LINEAR_IOSQ     0x24910

#define NVMMU_NUM       0x28100
#define NVMMU_ASQ_BASE  0x28108
#define NVMMU_IOSQ_BASE 0x28110

#define NVME_ADMIN_CMD_DELETE_SQ 0x00
#define NVME_ADMIN_CMD_CREATE_SQ 0x01
#define NVME_ADMIN_CMD_DELETE_CQ 0x04
#define NVME_ADMIN_CMD_CREATE_CQ 0x05
#define NVME_ADMIN_CMD_IDENTIFY  0x06
#define NVME_QUEUE_CONTIGUOUS    BIT(0)

#ifndef NVME_NO_WRITE
#define NVME_OP_FLUSH 0x00
#define NVME_OP_WRITE 0x01
#endif
#define NVME_OP_READ  0x02

struct nvme_command {
    u8 opcode;
    u8 flags;
    u8 tag;
    u8 rsvd; // normal NVMe has tag as u16
    u32 nsid;
    u32 cdw2;
    u32 cdw3;
    u64 metadata;
    u64 prp1;
    u64 prp2;
    u32 cdw10;
    u32 cdw11;
    u32 cdw12;
    u32 cdw13;
    u32 cdw14;
    u32 cdw15;
};

/* the only place an SQE opcode is stored: check_nvme_nowrite.sh greps for any other */
static inline void nvme_sqe_set_opcode(struct nvme_command *sqe, u8 op) { sqe->opcode = op; }

struct nvme_completion {
    u64 result;
    u32 rsvd; // normal NVMe has the sq_head and sq_id here
    u16 tag;
    u16 status;
};

struct nvme_queue {
    struct nvme_tcb *tcbs;
    struct nvme_command *cmds;
    struct nvme_completion *cqes;

    u8 cq_head;
    u8 cq_phase;

    bool adminq;
};

static_assert(sizeof(struct nvme_command) == 64, "invalid nvme_command size");
static_assert(sizeof(struct nvme_completion) == 16, "invalid nvme_completion size");
static_assert(sizeof(struct nvme_tcb) == 128, "invalid nvme_tcb size");
static_assert(sizeof(struct nvme_sqe) == sizeof(struct nvme_command), "nvme_sqe and nvme_command differ");
static_assert(sizeof(struct nvme_cqe) == sizeof(struct nvme_completion), "nvme_cqe and nvme_completion differ");
static_assert(offsetof(struct nvme_cqe, cid) == offsetof(struct nvme_completion, tag), "CQE tag offset");
static_assert(offsetof(struct nvme_cqe, status) == offsetof(struct nvme_completion, status), "CQE status offset");

static enum {
    NVME_T8103 = 0,
    NVME_T8132 = 1,
} nvme_type;

static bool nvme_initialized = false;
static u8 nvme_die;

static asc_dev_t *nvme_asc = NULL;
static rtkit_dev_t *nvme_rtkit = NULL;
static sart_dev_t *nvme_sart = NULL;

static u64 nvme_base;

static void nvme_io_w32(void *ctx, u32 off, u32 v)
{
    (void)ctx;
    write32(nvme_base + off, v);
}

static u32 nvme_io_r32(void *ctx, u32 off)
{
    (void)ctx;
    return read32(nvme_base + off);
}

static const struct nvme_reg_io nvme_reg_io = {NULL, nvme_io_w32, nvme_io_r32};

static struct nvme_queue adminq, ioq;

static bool alloc_queue(struct nvme_queue *q)
{
    memset(q, 0, sizeof(*q));

    q->tcbs = memalign(SZ_16K, NVME_QUEUE_SIZE * sizeof(*q->tcbs));
    if (!q->tcbs)
        return false;

    q->cmds = memalign(SZ_16K, NVME_QUEUE_SIZE * sizeof(*q->cmds));
    if (!q->cmds)
        goto free_tcbs;

    q->cqes = memalign(SZ_16K, NVME_QUEUE_SIZE * sizeof(*q->cqes));
    if (!q->cqes)
        goto free_cmds;

    memset(q->tcbs, 0, NVME_QUEUE_SIZE * sizeof(*q->tcbs));
    memset(q->cmds, 0, NVME_QUEUE_SIZE * sizeof(*q->cmds));
    memset(q->cqes, 0, NVME_QUEUE_SIZE * sizeof(*q->cqes));
    q->cq_head = 0;
    q->cq_phase = 1;
    return true;

free_cmds:
    free(q->cmds);
free_tcbs:
    free(q->tcbs);
    return false;
}

static void free_queue(struct nvme_queue *q)
{
    free(q->cmds);
    free(q->tcbs);
    free(q->cqes);
}

static void nvme_poll_syslog(void)
{
    struct rtkit_message msg;
    rtkit_recv(nvme_rtkit, &msg);
}

static bool nvme_ctrl_disable(void)
{
    u64 timeout = timeout_calculate(NVME_TIMEOUT);

    clear32(nvme_base + NVME_CC, NVME_CC_EN);
    while (read32(nvme_base + NVME_CSTS) & NVME_CSTS_RDY && !timeout_expired(timeout))
        nvme_poll_syslog();

    return !(read32(nvme_base + NVME_CSTS) & NVME_CSTS_RDY);
}

static bool nvme_ctrl_enable(void)
{
    u64 timeout = timeout_calculate(NVME_ENABLE_TIMEOUT);

    mask32(nvme_base + NVME_CC, NVME_CC_SHN, NVME_CC_EN);
    while (!(read32(nvme_base + NVME_CSTS) & NVME_CSTS_RDY) && !timeout_expired(timeout))
        nvme_poll_syslog();

    return read32(nvme_base + NVME_CSTS) & NVME_CSTS_RDY;
}

static bool nvme_ctrl_shutdown(void)
{
    u64 timeout = timeout_calculate(NVME_SHUTDOWN_TIMEOUT);

    mask32(nvme_base + NVME_CC, NVME_CC_SHN, FIELD_PREP(NVME_CC_SHN, NVME_CC_SHN_NORMAL));
    while (FIELD_GET(NVME_CSTS_SHST, read32(nvme_base + NVME_CSTS)) != NVME_CSTS_SHST_DONE &&
           !timeout_expired(timeout))
        nvme_poll_syslog();

    return FIELD_GET(NVME_CSTS_SHST, read32(nvme_base + NVME_CSTS)) == NVME_CSTS_SHST_DONE;
}

static bool nvme_exec_command(struct nvme_queue *q, struct nvme_command *cmd, u64 *result)
{
#ifdef NVME_NO_WRITE
    /* the single submit point: whatever the caller built, a no-write image sends only READ on the IO queue and the admin commands
     * of init, shutdown and identify (nvme_policy.h) */
    if (!nvme_nowrite_allows(q->adminq, cmd->opcode)) {
        printf("nvme: command refused (no-write build): %s opcode 0x%x\n", q->adminq ? "admin" : "io", cmd->opcode);
        return false;
    }
#else
    /* a write image: READ, WRITE, FLUSH on the IO queue and the same admin commands; the callers are fixed code, this is the second layer */
    if (!nvme_write_allows(q->adminq, cmd->opcode)) {
        printf("nvme: command refused (write build): %s opcode 0x%x\n", q->adminq ? "admin" : "io", cmd->opcode);
        return false;
    }
#if NVME_WLATCH_ENFORCE
    /* the write latch (nvme_wlatch.h): unset or empty = READ only; set = a write only inside its windows. NLB is 0-based in cdw12. */
    if (!nvme_wlatch_allows(q->adminq, cmd->opcode, cmd->nsid, ((u64)cmd->cdw11 << 32) | cmd->cdw10, (cmd->cdw12 & 0xFFFFu) + 1u)) {
        printf("nvme: command refused (write latch): %s opcode 0x%x\n", q->adminq ? "admin" : "io", cmd->opcode);
        return false;
    }
#endif
#endif
    bool found = false;
    u64 timeout;
    u8 tag = 0;
    struct nvme_command *queue_cmd = &q->cmds[tag];
    struct nvme_tcb *tcb = &q->tcbs[tag];

    memcpy(queue_cmd, cmd, sizeof(*cmd));
    queue_cmd->tag = tag;

    struct nvme_sqe sqe;
    memcpy(&sqe, queue_cmd, sizeof(sqe));
    nvme_tcb_fill(tcb, tag, &sqe, 0, queue_cmd->opcode & 1);

    /* make sure ANS2 can see the command and tcb before triggering it */
    dma_wmb();

    nvme_poll_syslog();
    if (q->adminq)
        write32(nvme_base + NVME_DB_LINEAR_ASQ, tag);
    else
        write32(nvme_base + NVME_DB_LINEAR_IOSQ, tag);
    nvme_poll_syslog();

    timeout = timeout_calculate(NVME_TIMEOUT);
    struct nvme_completion cqe;
    while (!timeout_expired(timeout)) {
        nvme_poll_syslog();

        /* we need a DMA read barrier here since the CQ will be updated using DMA */
        dma_rmb();
        if (!nvme_cq_peek((const struct nvme_cqe *)q->cqes, q->cq_head, q->cq_phase, (struct nvme_cqe *)&cqe)) /* phase first, then the entry (see nvme_cq_peek) */
            continue;

        if (cqe.tag == tag) {
            found = true;
            if (result)
                *result = cqe.result;
        } else {
            printf("nvme: invalid tag in CQ: expected %d but got %d\n", tag, cqe.tag);
        }

        if (!nvme_tcb_inval(&nvme_reg_io, cqe.tag))
            printf("nvme: NVMMU invalidation for tag %d failed\n", cqe.tag);

        /* increment head and switch phase once the end of the queue has been reached */
        q->cq_head += 1;
        if (q->cq_head == NVME_QUEUE_SIZE) {
            q->cq_head = 0;
            q->cq_phase ^= 1;
        }

        if (q->adminq)
            write32(nvme_base + NVME_DB_ACQ, q->cq_head);
        else
            write32(nvme_base + NVME_DB_IOCQ, q->cq_head);
        break;
    }

    if (!found) {
        printf("nvme: could not find command completion in CQ\n");
        return false;
    }

    cqe.status >>= 1;
    if (cqe.status) {
        printf("nvme: command failed with status %d\n", cqe.status);
        return false;
    }

    return true;
}

/* Hardware tags 2..33 for the mediator (and the bench): the register writes of nvme_exec_command, split into submit and reap. Tag 0 stays
 * EL2's own (nvme_read, the admin queue); the caller keeps the two apart, they share the IO CQ head. Nothing here prints on the normal path. */
#define NVME_HW_TAG_LAST (VANS_HW_TAG_BASE + VANS_HW_TAGS - 1)

static bool nvme_hw_down;
static bool nvme_hw_said_op;
static u32 nvme_hw_inval_bad;
static u32 nvme_hw_refused_n;
static bool nvme_hw_quiet; /* the guest runs: nothing on the hw path prints (check_nvme_quiet.sh), neither here nor in rtkit.c */
/* the contract of nvme.h: submit, reap and drain are each atomic against every other core (CQ head/phase/doorbell, mailbox, counters) */
static DECLARE_SPINLOCK(nvme_hw_lock);
/* Forensics for an absorbed SError (nvme_serr.h): the newest register access, set immediately before it, and the times of the events around it. Written under
 * nvme_hw_lock; nvme_hw_trace_get reads it without the lock (the SError handler runs after the access, on the core that made it, or on one that spins). */
static struct nvme_hw_trace nvme_trace;
static uintptr_t nvme_ps_addr[2]; /* the PMGR power-state words of the ANS devices, found once in nvme_init (0 = not found) */

static inline void trace_op(u32 op, u32 tag)
{
    nvme_trace.op = op, nvme_trace.tag = tag, nvme_trace.t_op = get_ticks();
}

static u32 nvme_ps_word(u32 i)
{
    return nvme_ps_addr[i] ? read32(nvme_ps_addr[i]) : NVME_SERR_NEVER;
}

void nvme_hw_trace_get(struct nvme_hw_trace *t, u32 ps_now[2])
{
    *t = nvme_trace;
    ps_now[0] = nvme_ps_word(0), ps_now[1] = nvme_ps_word(1);
}

bool nvme_hw_submit(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device)
{
    struct nvme_command *queue_cmd;
    bool sent = false;

    (void)ctx;
    spin_lock(&nvme_hw_lock);
    if (!nvme_initialized || hwtag < VANS_HW_TAG_BASE || hwtag > NVME_HW_TAG_LAST)
        goto out;
#ifdef NVME_NO_WRITE
    /* the same policy as nvme_exec_command (check_nvme_nowrite.sh rule 4c): READ on the IO queue and nothing that moves data to the device */
    if (to_device || !nvme_nowrite_allows(false, sqe->cdw0 & 0xFF)) {
        nvme_hw_refused_n++;
        goto out;
    }
#else
#if NVME_WLATCH_ENFORCE
    /* the write latch asks before anything reaches the queue: the hardware path carries the guest's READ, WRITE and FLUSH */
    if (!nvme_wlatch_allows(false, sqe->cdw0 & 0xFF, sqe->nsid, ((u64)sqe->cdw11 << 32) | sqe->cdw10, (sqe->cdw12 & 0xFFFFu) + 1u)) {
        nvme_hw_refused_n++;
        goto out;
    }
#endif
#endif
    /* the opcode filter of nvme_hw_opcode_ok (check_nvme_nowrite.sh requires this call): an NVME_NO_WRITE build lets READ through and nothing else */
    if (!nvme_hw_opcode_ok(sqe->cdw0)) {
        if (!nvme_hw_said_op) {
            nvme_hw_said_op = true;
            if (!nvme_hw_quiet) printf("nvme: hw refused opcode 0x%x\n", sqe->cdw0 & 0xFF);
        }
        nvme_hw_refused_n++;
        goto out;
    }
    trace_op(NVME_HWOP_SQE_TCB, hwtag);
    queue_cmd = &ioq.cmds[hwtag];
    memcpy(queue_cmd, sqe, sizeof(*sqe));
    queue_cmd->tag = hwtag;
    nvme_tcb_fill(&ioq.tcbs[hwtag], hwtag, sqe, bytes, to_device);

    /* make sure ANS2 can see the command and tcb before triggering it */
    dma_wmb();
    trace_op(NVME_HWOP_SQ_DB, hwtag);
    nvme_trace.t_prev_submit = nvme_trace.t_submit, nvme_trace.t_submit = nvme_trace.t_op, nvme_trace.n_submit++;
    write32(nvme_base + NVME_DB_LINEAR_IOSQ, hwtag);
    sent = true;
out:
    spin_unlock(&nvme_hw_lock);
    return sent;
}

u32 nvme_hw_refused(void)
{
    return nvme_hw_refused_n;
}

bool nvme_hw_reap(void *ctx, struct nvme_cqe *cqe)
{
    u32 head, phase;
    bool got = false;

    (void)ctx;
    spin_lock(&nvme_hw_lock);
    if (!nvme_initialized)
        goto out;

    /* we need a DMA read barrier here since the CQ will be updated using DMA */
    dma_rmb();
    head = ioq.cq_head;
    phase = ioq.cq_phase;
    if (!nvme_cq_peek((const struct nvme_cqe *)ioq.cqes, head, phase, cqe))
        goto out;

    trace_op(NVME_HWOP_TCB_INVAL, cqe->cid);
    if (!nvme_tcb_inval(&nvme_reg_io, cqe->cid))
        nvme_hw_inval_bad++;

    /* increment head and switch phase once the end of the queue has been reached */
    nvme_cq_advance(&head, &phase, NVME_QUEUE_SIZE);
    ioq.cq_head = head;
    ioq.cq_phase = phase;
    trace_op(NVME_HWOP_CQ_DB, cqe->cid);
    write32(nvme_base + NVME_DB_IOCQ, ioq.cq_head);
    nvme_trace.t_reap = nvme_trace.t_op, nvme_trace.n_reap++;
    got = true;
out:
    spin_unlock(&nvme_hw_lock);
    return got;
}

void nvme_hw_rtkit_drain(void)
{
    struct rtkit_message msg;

    spin_lock(&nvme_hw_lock);
    if (nvme_initialized && nvme_rtkit) {
        trace_op(NVME_HWOP_MBOX, 0);
        nvme_trace.t_drain = nvme_trace.t_op, nvme_trace.n_drain++;
        if (rtkit_recv(nvme_rtkit, &msg) < 0)
            nvme_hw_down = true;
    }
    spin_unlock(&nvme_hw_lock);
}

void nvme_hw_set_quiet(bool quiet)
{
    spin_lock(&nvme_hw_lock);
    nvme_hw_quiet = quiet;
    if (nvme_rtkit)
        rtkit_set_quiet(nvme_rtkit, quiet);
    spin_unlock(&nvme_hw_lock);
}

bool nvme_hw_crashed(void)
{
    return nvme_hw_down;
}

u32 nvme_hw_inval_failed(void)
{
    return nvme_hw_inval_bad;
}

const struct nvme_med_hw *nvme_hw_ops(void)
{
    static const struct nvme_med_hw ops = {.ctx = NULL, .submit = nvme_hw_submit, .reap = nvme_hw_reap};

    return &ops;
}

void nvme_build_banner(void)
{
    static bool said;
    if (said)
        return;
    said = true;
    printf("%s\n", NVME_BUILD_TEXT);
#ifdef OB_RELEASE_PROFILE
    printf("%s\n", ob_release_marker); /* the positive marker, read from the image by tests/dbg_host/check_release_marker.sh; the reference also keeps it through --gc-sections */
    printf("sb: keyset %s\n", ob_keyset_name);
    __asm__ volatile("" ::"r"(ob_lab_hold_marker)); /* keeps `ob-lab-hold: <0|1>` through --gc-sections (check_release_marker.sh, mkmanifest.py read it) */
#endif
}

static bool nvme_touched;
#if defined(NVME_HANDOFF_PROBE) || defined(ANS_NATIVE)
static bool nvme_keep_rtkit; /* probe image: the RTKit session of the previous nvme_init is still up (nvme_release_light, attach form) */
#endif

/* True from the first nvme_init() call on, before the controller is touched: the hold module pins that nothing reached the disk. */
bool nvme_was_touched(void)
{
    return nvme_touched;
}

bool nvme_init(void)
{
    nvme_touched = true;
    if (nvme_initialized) {
        printf("nvme: already initialized\n");
        return true;
    }

    int adt_path[8];
    int node = adt_path_offset_trace(adt, "/arm-io/ans", adt_path);
    if (node < 0) {
        printf("nvme: Error getting NVMe node /arm-io/ans\n");
        return NULL;
    }

    if (adt_get_property(adt, node, "nvme-secure-bar"))
        // M4+ generations have the nvme-secure-bar property and 10+ regs.
        // reg[9] mostly mirrors reg[3] but some things only work through reg[9].
        // macOS uses both, but using reg[9] for everything works too.
        // T8132 variants also require extra writes to set up the IO queues.
        nvme_type = NVME_T8132;
    else
        // M1-M3 generations use reg[3] for everything.
        nvme_type = NVME_T8103;

    int nvme_reg = nvme_type == NVME_T8132 ? 9 : 3;
    if (adt_get_reg(adt, adt_path, "reg", nvme_reg, &nvme_base, NULL) < 0) {
        printf("nvme: Error getting NVMe base address.\n");
        return NULL;
    }

    u32 cg;
    if (ADT_GETPROP(adt, node, "clock-gates", &cg) < 0) {
        printf("nvme: clock-gates not set\n");
        nvme_die = (nvme_base >> 37) & 3;
    } else {
        nvme_die = FIELD_GET(PMGR_DIE_ID, cg);
    }
    printf("nvme: ANS is on die %d\n", nvme_die);

    if (!alloc_queue(&adminq)) {
        printf("nvme: Error allocating admin queue\n");
        return NULL;
    }
    if (!alloc_queue(&ioq)) {
        printf("nvme: Error allocating admin queue\n");
        goto out_adminq;
    }

    ioq.adminq = false;
    adminq.adminq = true;

#if defined(NVME_HANDOFF_PROBE) || defined(ANS_NATIVE)
    if (nvme_keep_rtkit)
        goto attached; /* the session, its buffers and the SART entries are the ones of the previous owner: no handshake */
#endif
    nvme_asc = asc_init("/arm-io/ans");
    if (!nvme_asc)
        goto out_ioq;

    nvme_sart = sart_init("/arm-io/sart-ans");
    if (!nvme_sart)
        goto out_asc;

    nvme_rtkit = rtkit_init("nvme", nvme_asc, NULL, NULL, nvme_sart, false);
    if (!nvme_rtkit)
        goto out_sart;

    if (!rtkit_boot(nvme_rtkit))
        goto out_rtkit;

#if defined(NVME_HANDOFF_PROBE) || defined(ANS_NATIVE)
attached:
    nvme_keep_rtkit = false;
#endif
    if (poll32(nvme_base + NVME_BOOT_STATUS, 0xffffffff, NVME_BOOT_STATUS_OK, USEC_PER_SEC) < 0) {
        printf("nvme: ANS did not boot correctly.\n");
        goto out_shutdown;
    }

    /* setup controller and NVMMU for linear submission queue */
    set32(nvme_base + NVME_LINEAR_SQ_CTRL, NVME_LINEAR_SQ_CTRL_EN);
    write32(nvme_base + NVME_MAX_PEND_CMDS_CTRL,
            ((NVME_QUEUE_SIZE - 1) << 16) | (NVME_QUEUE_SIZE - 1));
    write32(nvme_base + NVMMU_NUM, NVME_QUEUE_SIZE - 1);
    write64_lo_hi(nvme_base + NVMMU_ASQ_BASE, (u64)adminq.tcbs);
    write64_lo_hi(nvme_base + NVMMU_IOSQ_BASE, (u64)ioq.tcbs);

    /* setup admin queue */
    if (!nvme_ctrl_disable()) {
        printf("nvme: timeout while waiting for CSTS.RDY to clear\n");
        goto out_shutdown;
    }
    write64_lo_hi(nvme_base + NVME_ASQ, (u64)adminq.cmds);
    write64_lo_hi(nvme_base + NVME_ACQ, (u64)adminq.cqes);
    write32(nvme_base + NVME_AQA, ((NVME_QUEUE_SIZE - 1) << 16) | (NVME_QUEUE_SIZE - 1));
    if (!nvme_ctrl_enable()) {
        printf("nvme: timeout while waiting for CSTS.RDY to be set\n");
        goto out_disable_ctrl;
    }

    /* setup IO queue */
    struct nvme_command cmd;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_CREATE_CQ);
    cmd.prp1 = (u64)ioq.cqes;
    cmd.cdw10 = 1; // cq id
    cmd.cdw10 |= (NVME_QUEUE_SIZE - 1) << 16;
    cmd.cdw11 = NVME_QUEUE_CONTIGUOUS;
    if (!nvme_exec_command(&adminq, &cmd, NULL)) {
        printf("nvme: create cq command failed\n");
        goto out_disable_ctrl;
    }

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_CREATE_SQ);
    cmd.prp1 = (u64)ioq.cmds;
    cmd.cdw10 = 1; // sq id
    cmd.cdw10 |= (NVME_QUEUE_SIZE - 1) << 16;
    cmd.cdw11 = NVME_QUEUE_CONTIGUOUS;
    cmd.cdw11 |= 1 << 16; // cq id for this sq
    if (!nvme_exec_command(&adminq, &cmd, NULL)) {
        printf("nvme: create sq command failed\n");
        goto out_delete_cq;
    }

    if (nvme_type == NVME_T8132) {
        // Extra write required to set up the IO queues on M4+.
        // Otherwise, the ANS crashes and the crashlog says
        // `I/O SQ  : 0x000000000` / `I/O CQ  : 0x000000000`.
        write64_lo_hi(nvme_base + NVME_IOQ_CQES, (u64)ioq.cqes);
        write64_lo_hi(nvme_base + NVME_IOQ_CMDS, (u64)ioq.cmds);
    }

    nvme_initialized = true;
    printf("nvme: initialized at 0x%lx\n", nvme_base);
    /* the PMGR power-state words of the ANS devices: the baseline the SError record is compared with (bit 28 auto, 9 was clock-gated, 8 was power-gated, 7:4 actual) */
    nvme_ps_addr[0] = pmgr_ps_addr(nvme_die, "ANS");
    nvme_ps_addr[1] = pmgr_ps_addr(nvme_die, "ANS2");
    nvme_trace.ps_init[0] = nvme_ps_word(0), nvme_trace.ps_init[1] = nvme_ps_word(1);
    nvme_trace.t_init = get_ticks();
    printf("nvme: pmgr ps ANS=0x%x ANS2=0x%x (ffffffff: no such device) die %d\n", nvme_trace.ps_init[0], nvme_trace.ps_init[1], nvme_die);
    nvme_note_no_write();
    return true;

out_delete_cq:
    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_DELETE_CQ);
    cmd.cdw10 = 1; // cq id
    if (!nvme_exec_command(&adminq, &cmd, NULL))
        printf("nvme: delete cq command failed\n");
out_disable_ctrl:
    nvme_ctrl_shutdown();
    nvme_ctrl_disable();
    nvme_poll_syslog();
out_shutdown:
    rtkit_sleep(nvme_rtkit);
    // Some machines call this ANS, some ANS2...
    pmgr_reset(nvme_die, "ANS");
    pmgr_reset(nvme_die, "ANS2");
out_rtkit:
    rtkit_free(nvme_rtkit);
out_sart:
    sart_free(nvme_sart);
out_asc:
    asc_free(nvme_asc);
out_ioq:
    free_queue(&ioq);
out_adminq:
    free_queue(&adminq);
    return false;
}

void nvme_ensure_shutdown(void)
{
    nvme_asc = asc_init("/arm-io/ans");
    if (!nvme_asc)
        return;

    if (!asc_cpu_running(nvme_asc)) {
        printf("nvme: ANS not running\n");
        asc_free(nvme_asc);
        nvme_asc = NULL;
        return;
    }

    printf("nvme: Found ANS left powered, doing a proper shutdown\n");

    nvme_sart = sart_init("/arm-io/sart-ans");
    if (!nvme_sart)
        goto fail;

    nvme_rtkit = rtkit_init("nvme", nvme_asc, NULL, NULL, nvme_sart, false);
    if (!nvme_rtkit)
        goto fail;

    if (!rtkit_boot(nvme_rtkit))
        goto fail;

    rtkit_sleep(nvme_rtkit);

fail:
    if (nvme_rtkit) {
        rtkit_free(nvme_rtkit);
        nvme_rtkit = NULL;
    }
    if (nvme_sart) {
        sart_free(nvme_sart);
        nvme_sart = NULL;
    }
    asc_free(nvme_asc);
    nvme_asc = NULL;

    // Some machines call this ANS, some ANS2...
    pmgr_reset(nvme_die, "ANS");
    pmgr_reset(nvme_die, "ANS2");
}

void nvme_shutdown(void)
{
    if (!nvme_initialized) {
        // nvme_ensure_shutdown();
        return;
    }

    struct nvme_command cmd;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_DELETE_SQ);
    cmd.cdw10 = 1; // sq id
    if (!nvme_exec_command(&adminq, &cmd, NULL))
        printf("nvme: delete sq command failed\n");

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_DELETE_CQ);
    cmd.cdw10 = 1; // cq id
    if (!nvme_exec_command(&adminq, &cmd, NULL))
        printf("nvme: delete cq command failed\n");

    if (!nvme_ctrl_shutdown())
        printf("nvme: timeout while waiting for controller shutdown\n");
    if (!nvme_ctrl_disable())
        printf("nvme: timeout while waiting for CSTS.RDY to clear\n");

    rtkit_sleep(nvme_rtkit);
    // Some machines call this ANS, some ANS2...
    pmgr_reset(nvme_die, "ANS");
    pmgr_reset(nvme_die, "ANS2");
    rtkit_free(nvme_rtkit);
    sart_free(nvme_sart);
    asc_free(nvme_asc);
    free_queue(&ioq);
    free_queue(&adminq);
    nvme_initialized = false;

    printf("nvme: shutdown done\n");
}

#if defined(NVME_HANDOFF_PROBE) || defined(ANS_NATIVE)
/* The handoff probe (nvme_handoff_probe.c) and the native launch (el2_ans_native.c): the owner gives the controller up without the full nvme_shutdown. The IO queues are deleted and CC.EN cleared
 * with the proven admin commands of nvme_shutdown; no CC.SHN, no rtkit_sleep, no pmgr reset. Then, by form:
 *   NVME_RELEASE_ATTACH:  the RTKit session, its buffers and the SART entries stay as they are; the next nvme_init skips the RTKit boot (nvme_keep_rtkit)
 *   NVME_RELEASE_QUIESCE: rtkit_quiesce (AP and IOP power to QUIESCED, the ASC keeps running), the session is freed; the next nvme_init boots RTKit as usual
 * Nothing here moves data to the disk. */
bool nvme_release_light(u32 form)
{
    struct nvme_command cmd;
    bool ok = true;

    if (!nvme_initialized)
        return false;
    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_DELETE_SQ);
    cmd.cdw10 = 1; // sq id
    ok = nvme_exec_command(&adminq, &cmd, NULL) && ok;
    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_DELETE_CQ);
    cmd.cdw10 = 1; // cq id
    ok = nvme_exec_command(&adminq, &cmd, NULL) && ok;
    ok = nvme_ctrl_disable() && ok;
    nvme_poll_syslog();
    if (form == NVME_RELEASE_ATTACH) {
        nvme_keep_rtkit = true;
    } else {
        ok = rtkit_quiesce(nvme_rtkit) && ok;
        rtkit_free(nvme_rtkit);
        sart_free(nvme_sart);
        asc_free(nvme_asc);
    }
    free_queue(&ioq);
    free_queue(&adminq);
    nvme_initialized = false;
    return ok;
}
#endif

#ifndef NVME_NO_WRITE
bool nvme_flush(u32 nsid)
{
    struct nvme_command cmd;

    if (!nvme_initialized)
        return false;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_OP_FLUSH);
    cmd.nsid = nsid;

    return nvme_exec_command(&ioq, &cmd, NULL);
}
#endif

#ifdef NVME_NO_WRITE
void nvme_note_no_write(void)
{
    static bool said;
    if (!said) {
        said = true;
        printf("nvme: write path compiled out\n");
    }
}
#endif

bool nvme_is_initialized(void)
{
    return nvme_initialized;
}

bool nvme_read(u32 nsid, u64 lba, void *buffer)
{
    struct nvme_command cmd;
    u64 buffer_addr = (u64)buffer;

    if (!nvme_initialized)
        return false;

    /* no need for 16K alignment here since the NVME page size is 4k */
    if (buffer_addr & (SZ_4K - 1))
        return false;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_OP_READ);
    cmd.nsid = nsid;
    cmd.prp1 = (u64)buffer_addr;
    cmd.cdw10 = lba;
    cmd.cdw11 = lba >> 32;
    cmd.cdw12 = 0; // #blocks, 0-based -> 1 block a 4096 bytes

    return nvme_exec_command(&ioq, &cmd, NULL);
}

#ifndef NVME_NO_WRITE
bool nvme_write(u32 nsid, u64 lba, void *buffer)
{
    struct nvme_command cmd;
    u64 buffer_addr = (u64)buffer;

    if (!nvme_initialized)
        return false;

    if (buffer_addr & (SZ_4K - 1))
        return false;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_OP_WRITE);
    cmd.nsid = nsid;
    cmd.prp1 = (u64)buffer_addr;
    cmd.cdw10 = lba;
    cmd.cdw11 = lba >> 32;
    cmd.cdw12 = 0; // 1 block a 4096 bytes; opcode bit0=1 -> DMA TO_DEVICE

    return nvme_exec_command(&ioq, &cmd, NULL);
}
#endif

bool nvme_identify_ns(u32 nsid, void *buffer)
{
    struct nvme_command cmd;
    u64 buffer_addr = (u64)buffer;

    if (!nvme_initialized)
        return false;

    if (buffer_addr & (SZ_4K - 1))
        return false;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_IDENTIFY);
    cmd.nsid = nsid;
    cmd.prp1 = (u64)buffer_addr;
    cmd.cdw10 = 0; // CNS 0: identify the namespace named by NSID

    return nvme_exec_command(&adminq, &cmd, NULL);
}

bool nvme_identify_ctrl(void *buffer)
{
    struct nvme_command cmd;
    u64 buffer_addr = (u64)buffer;

    if (!nvme_initialized)
        return false;

    if (buffer_addr & (SZ_4K - 1))
        return false;

    memset(&cmd, 0, sizeof(cmd));
    nvme_sqe_set_opcode(&cmd, NVME_ADMIN_CMD_IDENTIFY);
    cmd.nsid = 0;
    cmd.prp1 = (u64)buffer_addr;
    cmd.cdw10 = 1; // CNS 1: Identify Controller (CNS 2 is refused by ANS with status 0x0B)

    return nvme_exec_command(&adminq, &cmd, NULL);
}
