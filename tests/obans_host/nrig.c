// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifdef NRIG_RAM_IDENTITY
#define _GNU_SOURCE /* MAP_FIXED_NOREPLACE */
#include <stdint.h>
#endif
#include <string.h>
#include "nrig.h"

struct nrig N;
#ifdef NRIG_RAM_IDENTITY
/* the firmware driver test: its code uses a pointer as the physical address, so guest RAM is mapped at NRAM_BASE itself */
#include <sys/mman.h>
#define nrig_ram ((u8 *)(uintptr_t)NRAM_BASE)
static void ram_map(void)
{
    static bool done;
    if (!done) {
        void *p = mmap((void *)(uintptr_t)NRAM_BASE, NRAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        CHECK(p == (void *)(uintptr_t)NRAM_BASE);
        done = true;
    }
}
#else
u8 nrig_ram[NRAM_SIZE];
static void ram_map(void)
{
}
#endif

#define T(m) ((u32)(((m) >> 52) & 0xFF))
#define TP(t) ((u64)(t) << 52)
#define EPS_ANNOUNCED ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 8) | (1u << 10))
#define EPS_TO_START ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 8))
#define BUF_EPS ((1u << 1) | (1u << 2) | (1u << 4))

static void viol(struct nrig *n, const char *why)
{
    n->viol++;
    if (!n->why)
        n->why = why;
}

u8 *nrig_va(u64 pa)
{
    return nrig_ram + (pa - NRAM_BASE);
}

static bool in_ram(u64 pa, u64 len)
{
    return pa >= NRAM_BASE && len <= NRAM_SIZE && pa - NRAM_BASE <= NRAM_SIZE - len;
}

u8 nrig_disk_byte(u64 off)
{
    return (u8)(((off * 2654435761u) >> 13) ^ off);
}

void nrig_push(struct nrig *n, u64 msg, u32 ep)
{
    if (n->i2a_n < 64) {
        n->i2a[n->i2a_n].msg = msg;
        n->i2a[n->i2a_n++].ep = ep;
    } else {
        viol(n, "i2a overflow");
    }
}

static bool sart_covers(const struct nrig *n, u64 pa, u64 len)
{
    for (u32 i = 0; i < 16; i++) {
        u64 b = (u64)n->sart_pa[i] << 12, s = (u64)n->sart_sz[i] << 12;
        if (n->sart_cfg[i] && pa >= b && len <= s && pa - b <= s - len)
            return true;
    }
    return false;
}

/* ---- RTKit ---- */

static void a2i(struct nrig *n, u64 m, u32 ep)
{
    u32 t = T(m);
    n->n_a2i++;
    if (n->mute)
        return;
    if (!(n->cpu_control & ANSN_ASC_CPU_RUN)) {
        viol(n, "message to a stopped ASC");
        return;
    }
    if (ep == 2 && t == ANSN_MSG_SYSLOG_LOG) {
        n->n_syslog_acked++;
        return;
    }
    if (ep == 1 || ep == 2 || ep == 4) {
        if (t == ANSN_MSG_BUFFER_REQUEST) { /* the reply: the address must be 16 KiB aligned RAM the SART allows */
            u64 addr = m & ((1ull << 42) - 1), bytes = ((m >> 44) & 0xFF) << 12;
            if (!(n->bufreq_sent >> ep & 1) || (n->bufrep_got >> ep & 1))
                viol(n, "buffer reply nobody asked for");
            if ((addr & (ANSN_ALIGN - 1)) || !in_ram(addr, bytes) || !sart_covers(n, addr, bytes))
                viol(n, "buffer reply outside the SART");
            n->bufrep_got |= 1u << ep;
            if (n->sess == NS_STARTING && n->started == EPS_TO_START && (n->bufrep_got & BUF_EPS) == BUF_EPS) {
                n->sess = NS_ON;
                nrig_push(n, TP(ANSN_MGMT_IOP_PWR_ACK) | ANSN_PWR_ON, 0);
            }
        }
        return;
    }
    if (ep != 0) {
        viol(n, "message to an endpoint that was not announced");
        return;
    }
    switch (t) {
    case ANSN_MGMT_IOP_PWR: {
        u32 st = (u32)(m & 0xFFFF);
        if (st == ANSN_PWR_INIT) {
            if (n->sess != NS_QUIESCED && n->sess != NS_SLEEP)
                return; /* a session that is up (or half started, or crashed) answers nothing: runs ans-m0-3 */
            n->sess = NS_HELLO;
            n->started = n->bufreq_sent = n->bufrep_got = 0;
            n->n_hello++;
            nrig_push(n, TP(ANSN_MGMT_HELLO) | 11u | (12u << 16), 0);
        } else if (st == ANSN_PWR_QUIESCED || st == ANSN_PWR_SLEEP) {
            if (n->sess != NS_UP || n->ap_power != ANSN_PWR_QUIESCED)
                viol(n, "IOP power down without AP QUIESCED");
            if (n->cc & ANSN_CC_EN)
                viol(n, "IOP power down with the controller enabled");
            n->sess = st == ANSN_PWR_SLEEP ? NS_SLEEP : NS_QUIESCED;
            nrig_push(n, TP(ANSN_MGMT_IOP_PWR_ACK) | st, 0);
        } else {
            viol(n, "unknown IOP power state");
        }
        break;
    }
    case ANSN_MGMT_HELLO_ACK:
        if (n->sess != NS_HELLO || (m & 0xFFFF) != 12 || ((m >> 16) & 0xFFFF) != 12)
            viol(n, "HELLO ack out of order or wrong version");
        n->sess = NS_EPMAP;
        if (n->two_epmaps) {
            nrig_push(n, TP(ANSN_MGMT_EPMAP) | EPS_ANNOUNCED, 0);
        } else {
            nrig_push(n, TP(ANSN_MGMT_EPMAP) | (1ull << 51) | EPS_ANNOUNCED, 0);
        }
        break;
    case ANSN_MGMT_EPMAP: /* the reply */
        if (n->sess != NS_EPMAP)
            viol(n, "endpoint map reply out of order");
        if (m >> 51 & 1) {
            n->sess = NS_STARTING;
        } else if (n->two_epmaps && (m & 1)) {
            nrig_push(n, TP(ANSN_MGMT_EPMAP) | (1ull << 51) | (1ull << 32), 0); /* base 1, nothing in it, done */
        } else {
            viol(n, "endpoint map reply neither MORE nor DONE");
        }
        break;
    case ANSN_MGMT_START_EP: {
        u32 e = (u32)((m >> 32) & 0xFF);
        if (n->sess != NS_STARTING || !(m & 2) || e >= 32 || !(EPS_TO_START >> e & 1) || (n->started >> e & 1))
            viol(n, "START_EP out of order, repeated or for an endpoint that must stay unstarted");
        if (e < 32)
            n->started |= 1u << e;
        if (e == 1 || e == 2 || e == 4) { /* crashlog 0x20 pages, syslog 0x10, ioreport 0x40 */
            n->bufreq_sent |= 1u << e;
            nrig_push(n, TP(ANSN_MSG_BUFFER_REQUEST) | ((u64)(e == 1 ? 0x20 : e == 2 ? 0x10 : 0x40) << 44), e);
        }
        break;
    }
    case ANSN_MGMT_AP_PWR: {
        u32 st = (u32)(m & 0xFFFF);
        if (st == ANSN_PWR_ON) {
            if (n->sess != NS_ON)
                viol(n, "AP power ON before the IOP is ON");
            n->sess = NS_UP;
            n->ap_power = ANSN_PWR_ON;
            nrig_push(n, TP(ANSN_MGMT_AP_PWR) | ANSN_PWR_ON, 0);
            nrig_push(n, TP(ANSN_MSG_SYSLOG_INIT) | (0x80ull << 24) | 0x20, 2);
        } else if (st == ANSN_PWR_QUIESCED) {
            if (n->sess != NS_UP)
                viol(n, "AP QUIESCED without a session");
            n->ap_power = ANSN_PWR_QUIESCED;
            nrig_push(n, TP(ANSN_MGMT_AP_PWR) | ANSN_PWR_QUIESCED, 0);
        } else {
            viol(n, "unknown AP power state");
        }
        break;
    }
    default:
        viol(n, "unknown management message");
    }
}

/* ---- NVMe ---- */

/* the queue depth the driver told the controller: AQA's size field (NVMMU_NUM is a constant of the SPTM and says nothing about it) */
static u32 qdepth(const struct nrig *n)
{
    return (n->aqa & 0xFFFFu) + 1;
}

static void cq_post(struct nrig *n, bool admin, u32 cid, u32 sf)
{
    u64 base = admin ? n->acq : n->iocq;
    u32 *tail = admin ? &n->acq_tail : &n->iocq_tail, head = admin ? n->acq_head : n->iocq_head;
    bool *phase = admin ? &n->acq_phase : &n->iocq_phase;
    u8 *e;
    u32 qe = qdepth(n);
    if ((*tail + 1) % qe == head) {
        viol(n, "CQ overrun");
        return;
    }
    if (!in_ram(base, 16 * qe)) {
        viol(n, "CQ outside RAM");
        return;
    }
    e = nrig_va(base) + 16 * *tail;
    memset(e, 0, 12);
    e[12] = (u8)cid, e[13] = (u8)(cid >> 8);
    e[14] = (u8)((*phase ? 1 : 0) | (sf << 1)), e[15] = (u8)(sf >> 7); /* the status word last */
    if (++*tail == qe) {
        *tail = 0;
        *phase = !*phase;
    }
}

static u64 ld64(const u8 *p)
{
    u64 v;
    memcpy(&v, p, 8);
    return v;
}

static u32 ld32(const u8 *p)
{
    u32 v;
    memcpy(&v, p, 4);
    return v;
}

/* the TCB the NVMMU holds for this command: it must be there before the doorbell, name the tag, carry the SQE's PRPs and the right direction */
static bool tcb_ok(struct nrig *n, u64 tcbs, u32 tag, const u8 *sqe, bool to_device)
{
    const u8 *t;
    u64 prp1 = ld64(sqe + 24), prp2 = ld64(sqe + 32);
    if (!in_ram(tcbs, qdepth(n) * 128))
        return false;
    t = nrig_va(tcbs) + 128 * tag;
    return t[0] == sqe[0] && t[2] == tag && ld64(t + 0x18) == prp1 && ld64(t + 0x20) == prp2 && ld32(t + 4) == ld32(sqe + 48) &&
           t[1] == (!prp1 ? 0 : to_device ? ANSN_TCB_DMA_TO_DEVICE : ANSN_TCB_DMA_FROM_DEVICE);
}

/* the data pages of a transfer, in order */
static bool prp_page(struct nrig *n, const u8 *sqe, u32 bytes, u32 page, u64 *pa)
{
    u64 prp1 = ld64(sqe + 24), prp2 = ld64(sqe + 32);
    u32 pages = (u32)(((prp1 & 4095) + bytes + 4095) / 4096);
    (void)n;
    if (page == 0)
        *pa = prp1;
    else if (pages == 2)
        *pa = prp2;
    else if (in_ram(prp2 + 8ull * (page - 1), 8))
        *pa = ld64(nrig_va(prp2) + 8 * (page - 1));
    else
        return false;
    return true;
}

static void io_data(struct nrig *n, const u8 *sqe, bool write)
{
    u64 lba = ld64(sqe + 40);
    u32 bytes = ((ld32(sqe + 48) & 0xFFFF) + 1) * n->info.lba_bytes, off = 0, page = 0;
    while (off < bytes) {
        u64 pa;
        u32 k;
        if (!prp_page(n, sqe, bytes, page, &pa)) {
            viol(n, "PRP list outside RAM");
            return;
        }
        k = 4096 - (u32)(pa & 4095);
        if (k > bytes - off)
            k = bytes - off;
        if (!in_ram(pa, k)) {
            viol(n, "data DMA outside RAM");
            return;
        }
        if (write) {
            if (off == 0 && n->n_wr < 64)
                n->wr[n->n_wr].first = *nrig_va(pa);
        } else {
            for (u32 i = 0; i < k; i++)
                nrig_va(pa)[i] = nrig_disk_byte(lba * n->info.lba_bytes + off + i);
        }
        off += k;
        page++;
    }
    if (write && n->n_wr < 64) {
        n->wr[n->n_wr].lba = lba;
        n->wr[n->n_wr++].blocks = (ld32(sqe + 48) & 0xFFFF) + 1;
    }
}

void nrig_complete(struct nrig *n, u32 hwtag, u32 sf)
{
    const u8 *sqe = nrig_va(n->iosq) + 64 * hwtag;
    u32 op = sqe[0];
    if (hwtag >= qdepth(n) || !n->held_io[hwtag]) {
        CHECK(0);
        return;
    }
    n->held_io[hwtag] = false;
    if (sf == 0 && op == 0x02)
        io_data(n, sqe, false);
    if (sf == 0 && op == 0x01)
        io_data(n, sqe, true);
    if (sf == 0 && op == 0x00)
        n->n_flush++;
    cq_post(n, false, hwtag, sf);
}

static void io_db(struct nrig *n, u32 tag)
{
    const u8 *sqe;
    u32 op;
    n->n_io++;
    if (!(n->csts & 1) || !n->sq_on || !n->cq_on || !n->ioq_cmds || !n->ioq_cqes || !(n->lsq & 1)) {
        viol(n, "IO doorbell without queues (the ANS crashes: IO SQ 0)");
        return;
    }
    if (tag < ANSN_TAG_BASE || tag >= qdepth(n)) {
        viol(n, "IO tag out of range");
        return;
    }
    if (tag + 1 >= qdepth(n)) { /* the SPTM's TCB count is the depth - 1 (0xFD of 254): macOS never sends the last index, and the firmware crashed on a burst that used it */
        viol(n, "IO tag at or above the TCB count (macOS uses 0..depth-2)");
        return;
    }
    if (n->alive_io[tag]) {
        viol(n, "duplicate tag");
        return;
    }
    sqe = nrig_va(n->iosq) + 64 * tag;
    op = sqe[0];
    if (sqe[2] != tag || sqe[1] != 0 || sqe[3] != 0 || ld32(sqe + 4) != 1)
        viol(n, "SQE: CID is not the slot, or flags, or NSID");
    if (op != 0x02 && op != 0x01 && op != 0x00)
        viol(n, "IO opcode outside READ/WRITE/FLUSH");
    if (!tcb_ok(n, n->iotcb, tag, sqe, op == 0x01))
        viol(n, "TCB does not match the command");
    n->alive_io[tag] = true;
    n->held_io[tag] = true;
    if (!n->hold)
        nrig_complete(n, tag, 0);
}

static void adm_db(struct nrig *n, u32 tag)
{
    const u8 *sqe;
    u32 op, sf = 0, c10, c11;
    u64 prp1;
    n->n_adm++;
    if (!(n->csts & 1) || !(n->lsq & 1) || !n->atcb || tag >= qdepth(n)) {
        viol(n, "admin doorbell before the controller and the NVMMU are set up");
        return;
    }
    if (n->alive_adm[tag]) {
        viol(n, "duplicate tag");
        return;
    }
    sqe = nrig_va(n->asq) + 64 * tag;
    op = sqe[0], prp1 = ld64(sqe + 24), c10 = ld32(sqe + 40), c11 = ld32(sqe + 44);
    if (sqe[2] != tag)
        viol(n, "admin SQE: CID is not the slot");
    if (!tcb_ok(n, n->atcb, tag, sqe, op & 1))
        viol(n, "admin TCB does not match the command");
    n->alive_adm[tag] = true;
    if (n->swallow_op && op == n->swallow_op)
        return; /* never completed */
    switch (op) {
    case 0x05:
        if (n->cq_on || (c10 & 0xFFFF) != 1 || (c10 >> 16) != qdepth(n) - 1 || !(c11 & 1) || !in_ram(prp1, 16 * qdepth(n)) || (prp1 & (ANSN_ALIGN - 1)))
            viol(n, "Create IO CQ");
        n->cq_on = true, n->cq_ien = (c11 & 2) != 0, n->iocq = prp1, n->iocq_tail = n->iocq_head = 0, n->iocq_phase = true;
        break;
    case 0x01:
        if (!n->cq_on || n->sq_on || (c10 & 0xFFFF) != 1 || (c10 >> 16) != qdepth(n) - 1 || c11 != (1u | (1u << 16)) || !in_ram(prp1, 64 * qdepth(n)) || (prp1 & (ANSN_ALIGN - 1)))
            viol(n, "Create IO SQ");
        n->sq_on = true, n->iosq = prp1;
        break;
    case 0x00:
        if (!n->sq_on || c10 != 1)
            viol(n, "Delete IO SQ");
        n->sq_on = false;
        break;
    case 0x04:
        if (!n->cq_on || n->sq_on || c10 != 1)
            viol(n, "Delete IO CQ");
        n->cq_on = false;
        break;
    case 0x06:
        if (ld32(sqe + 4) != 1 || c10 != 0 || !in_ram(prp1, 4096)) {
            viol(n, "Identify");
        } else {
            memset(nrig_va(prp1), 0, 4096);
            u64 nsze = n->info.nsze + n->ident_nsze_add;
            memcpy(nrig_va(prp1), &nsze, 8);
        }
        break;
    default:
        viol(n, "admin opcode outside init/shutdown/identify");
        sf = 0x01;
    }
    if (n->fail_op && op == n->fail_op)
        sf = n->fail_sf;
    cq_post(n, true, tag, sf);
}

static void cc_write(struct nrig *n, u32 v)
{
    bool was = n->cc & 1, is = v & 1;
    n->cc = v;
    if (was && !is) { /* controller reset: queues and commands are gone */
        n->csts &= ~1u;
        n->intm = false; /* a controller reset clears INTMS */
        n->sq_on = n->cq_on = false;
        memset(n->alive_adm, 0, sizeof(n->alive_adm));
        memset(n->alive_io, 0, sizeof(n->alive_io));
        memset(n->held_io, 0, sizeof(n->held_io));
        n->ioq_cmds = n->ioq_cqes = 0;
    }
    if (!was && is) {
        u32 qm1 = n->aqa & 0xFFFFu;
        if (!n->asq || !n->acq || n->aqa != ((qm1 << 16) | qm1) || qm1 + 1 > n->mqes + 1 || n->maxpend != ((qm1 << 16) | qm1) || (n->asq & (ANSN_ALIGN - 1)) || (n->acq & (ANSN_ALIGN - 1)))
            viol(n, "CC.EN without the admin queue");
        if (n->nvmmu_num != ANSN_NVMMU_NUM_VALUE)
            viol(n, "NVMMU_NUM is not the SPTM's constant 0x3F");
        if (n->sess != NS_UP)
            viol(n, "CC.EN without an RTKit session");
        if (!n->rdy_stuck)
            n->csts |= 1u;
        n->acq_tail = n->acq_head = 0, n->acq_phase = true;
    }
    if ((v & ANSN_CC_SHN_MASK) == ANSN_CC_SHN_NORMAL)
        n->csts = (n->csts & ~ANSN_CSTS_SHST_MASK) | ANSN_CSTS_SHST_DONE;
    else
        n->csts &= ~ANSN_CSTS_SHST_MASK;
}

static void set_lo_hi(u64 *r, u32 off, u32 v)
{
    *r = (off & 4) ? (*r & 0xFFFFFFFFull) | ((u64)v << 32) : (*r & ~0xFFFFFFFFull) | v;
}

static void nvme_wr(struct nrig *n, u32 off, u32 v)
{
    n->n_nvme_wr++;
    switch (off & ~4u) {
    case ANSN_ASQ: set_lo_hi(&n->asq, off, v); return;
    case ANSN_ACQ: set_lo_hi(&n->acq, off, v); return;
    case ANSN_NVMMU_ASQ_BASE: set_lo_hi(&n->atcb, off, v); return;
    case ANSN_NVMMU_IOSQ_BASE: set_lo_hi(&n->iotcb, off, v); return;
    case ANSN_IOQ_CQES: set_lo_hi(&n->ioq_cqes, off, v); return;
    case ANSN_IOQ_CMDS: set_lo_hi(&n->ioq_cmds, off, v); return;
    default: break;
    }
    switch (off) {
    case ANSN_CC: cc_write(n, v); break;
    case ANSN_AQA: n->aqa = v; break;
    case ANSN_LINEAR_SQ_CTRL: n->lsq = v; break;
    case ANSN_MAX_PEND_CMDS: n->maxpend = v; break;
    case ANSN_NVMMU_NUM: n->nvmmu_num = v; break;
    case ANSN_DB_LINEAR_ASQ: adm_db(n, v); break;
    case ANSN_DB_LINEAR_IOSQ: io_db(n, v); break;
    case ANSN_DB_ACQ: n->acq_head = v % qdepth(n); break;
    case ANSN_DB_IOCQ: n->iocq_head = v % qdepth(n), n->n_cqdb++; break;
    case ANSN_INTMS: n->intm = true, n->n_intms++; break;
    case ANSN_INTMC: n->intm = false, n->n_intmc++; break;
    case ANSN_NVMMU_TCB_INVAL:
        n->n_inval++;
        if (v >= qdepth(n) || (!n->alive_adm[v] && !n->alive_io[v]))
            viol(n, "TCB_INVAL of a tag that is not live");
        else if (v < ANSN_TAG_BASE)
            n->alive_adm[v] = false;
        else if (n->held_io[v])
            viol(n, "TCB_INVAL of a command the controller has not finished");
        else
            n->alive_io[v] = false;
        break;
    default:
        viol(n, "write to a register outside the proven set");
    }
}

static u32 nvme_rd(struct nrig *n, u32 off)
{
    switch (off) {
    case ANSN_CAP: return n->mqes;
    case ANSN_CC: return n->cc;
    case ANSN_CSTS: return n->csts;
    case ANSN_BOOT_STATUS: return (n->cpu_control & ANSN_ASC_CPU_RUN) ? ANSN_BOOT_STATUS_OK : 0;
    case ANSN_LINEAR_SQ_CTRL: return n->lsq;
    case ANSN_NVMMU_TCB_STAT:
        if (n->stat_stuck)
            return 1;
        if (n->stat_busy) {
            n->stat_busy--;
            return 1;
        }
        return 0;
    default:
        viol(n, "read of a register outside the proven set");
        return 0;
    }
}

/* ---- the accessors ---- */

static u32 io_rd32(void *ctx, u32 region, u32 off)
{
    struct nrig *n = ctx;
    n->clock_us += n->clock_step; /* a register read is an EL2 exit: it takes real time the step counts do not see */
    if (region == ANSN_R_NVME)
        return nvme_rd(n, off);
    if (region == ANSN_R_SART) {
        return off < 0x40 ? n->sart_cfg[off / 4] : off >= 0x60 && off < 0xA0 ? n->sart_pa[(off - 0x60) / 4] : off >= 0xC0 && off < 0x100 ? n->sart_sz[(off - 0xC0) / 4] : 0;
    }
    if (off == ANSN_ASC_CPU_CONTROL)
        return n->cpu_control;
    if (off == ANSN_ASC_A2I_CONTROL)
        return 0;
    if (off == ANSN_ASC_I2A_CONTROL)
        return n->i2a_n ? 0 : ANSN_ASC_MBOX_EMPTY;
    viol(n, "ASC read outside the mailbox");
    return 0;
}

static void io_wr32(void *ctx, u32 region, u32 off, u32 v)
{
    struct nrig *n = ctx;
    if (region == ANSN_R_NVME) {
        nvme_wr(n, off, v);
    } else if (region == ANSN_R_SART) {
        u32 i = 99;
        if (off < 0x40)
            n->sart_cfg[i = off / 4] = v;
        else if (off >= 0x60 && off < 0xA0)
            n->sart_pa[i = (off - 0x60) / 4] = v;
        else if (off >= 0xC0 && off < 0x100)
            n->sart_sz[i = (off - 0xC0) / 4] = v;
        else
            viol(n, "SART write outside the entries");
        if (i < 2)
            viol(n, "a SART entry of the previous owner was written");
    } else if (off == ANSN_ASC_CPU_CONTROL) {
        n->cpu_control = v;
    } else {
        viol(n, "ASC 32-bit write outside CPU_CONTROL");
    }
}

static u64 io_rd64(void *ctx, u32 region, u32 off)
{
    struct nrig *n = ctx;
    if (region != ANSN_R_ASC || !n->i2a_n) {
        viol(n, "64-bit read outside a filled I2A mailbox");
        return 0;
    }
    if (off == ANSN_ASC_I2A_RECV0)
        return n->i2a[0].msg;
    if (off == ANSN_ASC_I2A_RECV1) { /* reading the second word takes the message */
        u32 ep = n->i2a[0].ep;
        memmove(&n->i2a[0], &n->i2a[1], sizeof(n->i2a[0]) * --n->i2a_n);
        return ep;
    }
    viol(n, "ASC 64-bit read outside the mailbox");
    return 0;
}

static void io_wr64(void *ctx, u32 region, u32 off, u64 v)
{
    struct nrig *n = ctx;
    if (region != ANSN_R_ASC)
        viol(n, "64-bit write outside the ASC");
    else if (off == ANSN_ASC_A2I_SEND0)
        n->a2i_msg0 = v;
    else if (off == ANSN_ASC_A2I_SEND1)
        a2i(n, n->a2i_msg0, (u32)v);
    else
        viol(n, "ASC 64-bit write outside the mailbox");
}

static void io_stall(void *ctx, u32 us)
{
    ((struct nrig *)ctx)->stall_total += us;
    ((struct nrig *)ctx)->clock_us += us;
}

static u64 io_now(void *ctx)
{
    struct nrig *n = ctx;
    return n->clock_step ? n->clock_us : 0;
}

static void io_block(void *ctx)
{
    ((struct nrig *)ctx)->n_block++;
}

static void io_unblock(void *ctx)
{
    ((struct nrig *)ctx)->n_unblock++;
}

bool nrig_irq(const struct nrig *n)
{
    return n->cq_on && n->cq_ien && !n->intm && n->iocq_head != n->iocq_tail;
}

static void buf(struct obans_buf *b, u64 pa, u32 len)
{
    b->va = nrig_va(pa), b->pa = pa, b->len = len;
}

void nrig_init(struct nrig *n, u32 flags)
{
    u64 pa = NRAM_BASE;
    memset(n, 0, sizeof(*n));
    ram_map();
    memset(nrig_ram, 0, NRAM_SIZE);
    n->mqes = 0xFD;
    n->cpu_control = ANSN_ASC_CPU_RUN; /* as iBoot (or a previous owner's QUIESCE release) leaves it */
    n->sess = NS_QUIESCED;
    n->sart_cfg[0] = 0xFF, n->sart_pa[0] = 0x286700, n->sart_sz[0] = 0x1FF; /* the previous owner's entries */
    n->sart_cfg[1] = 0xFF, n->sart_pa[1] = 0x28CDC0, n->sart_sz[1] = 0x3F;
    n->info.magic = ANSN_MAGIC, n->info.version = ANSN_VERSION, n->info.flags = flags, n->info.hw_tags = 32;
    n->info.lba_bytes = 4096, n->info.mdts_bytes = 0x100000, n->info.sart_version = 4, n->info.queue_entries = ANSN_QUEUE_ENTRIES;
    n->info.nsze = NNSZE, n->info.win_first = NWIN_FIRST, n->info.win_last = NWIN_LAST;
    n->info.gpt_bak_first = NNSZE - 5, n->info.gpt_bak_last = NNSZE - 1;
    buf(&n->mem.asq, pa, 0x4000), pa += 0x4000;
    buf(&n->mem.acq, pa, 0x4000), pa += 0x4000;
    buf(&n->mem.iosq, pa, 0x4000), pa += 0x4000;
    buf(&n->mem.iocq, pa, 0x4000), pa += 0x4000;
    buf(&n->mem.atcb, pa, 0x8000), pa += 0x8000; /* 256 TCBs of 128 bytes */
    buf(&n->mem.iotcb, pa, 0x8000), pa += 0x8000;
    buf(&n->mem.ident, pa, 0x1000), pa += 0x4000;
    for (u32 i = 0; i < OBANS_MAX_TAGS; i++)
        buf(&n->mem.prp[i], pa, 0x1000), pa += 0x1000;
    pa = NRAM_BASE + 0x200000;
    buf(&n->mem.rtkpool, pa, 0x200000), pa += 0x200000;
    buf(&n->mem.bounce, pa, 0x100000);
    n->io.ctx = n;
    n->io.rd32 = io_rd32, n->io.wr32 = io_wr32, n->io.rd64 = io_rd64, n->io.wr64 = io_wr64, n->io.stall_us = io_stall;
    n->io.irq_block = io_block, n->io.irq_unblock = io_unblock;
    n->io.now_us = io_now;
}

int nrig_start(struct nrig *n)
{
    return obans_native_start(&n->a, &n->io, &n->mem, &n->info);
}

enum obans_rc nrig_scsi(struct nrig *n, const u8 *cdb, u32 cdb_len, const struct obans_sg *sg, u32 n_sg, u8 *buf_va, u32 bytes, bool data_in, u32 *tag, u8 *st,
                        u8 sense[18])
{
    struct obans_req q;
    memset(&q, 0, sizeof(q));
    memset(sense, 0, 18);
    q.cdb = cdb, q.cdb_len = cdb_len, q.sg = sg, q.n_sg = n_sg, q.bytes = bytes, q.data_in = data_in;
    q.sense = sense, q.sense_cap = 18, q.buf_va = buf_va;
    return obans_scsi(&n->a, &q, tag, st);
}

void ncdb_rw16(u8 *c, u8 op, u64 lba, u32 blocks)
{
    memset(c, 0, 16);
    c[0] = op;
    for (int i = 0; i < 8; i++)
        c[2 + i] = (u8)(lba >> (56 - 8 * i));
    c[10] = (u8)(blocks >> 24), c[11] = (u8)(blocks >> 16), c[12] = (u8)(blocks >> 8), c[13] = (u8)blocks;
}
