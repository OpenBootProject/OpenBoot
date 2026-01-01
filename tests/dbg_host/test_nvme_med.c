// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_med.c, register file and info page: the reset state of the vANS window, the read-only info page, unknown offsets that read
 * 0 and count, CC.EN with the admin queue base checked against the guest RAM allow-list, the shutdown notification and the
 * guest-written counters. No hardware call may happen on any of these paths. */
#include <string.h>
#include "dbg_test.h"
#include "vans_regs.h"
#include "nvme_med.h"
#include "nvme_serr.h"
#include "fake_ans.h"
#include "nvme.h"
#include "gpt_fixture.h"
#include "nvme_med_gpt.h"
#include "nvme_med_wlog.h"
#ifdef NVME_REHEARSAL
#include "nvme_med_reh.h"
#endif

_Static_assert(sizeof(struct vans_info) == 96, "vans_info size");
_Static_assert(offsetof(struct vans_info, nsze) == 32, "nsze offset");
_Static_assert(offsetof(struct vans_info, win_first) == 40, "win_first offset");
_Static_assert(offsetof(struct vans_info, nguid) == 56, "nguid offset");
_Static_assert(offsetof(struct vans_info, gpt_bak_first) == 80, "gpt_bak_first offset");

#define RAM_BASE 0x800000000ull
#define RAM_SIZE (4 * 1024 * 1024)
#define RESV_BASE (RAM_BASE + 0x200000)
#define RESV_SIZE 0x100000
#define NSZE 0x1D1C0BEB0ull /* 1 TB class disk at 4096-byte LBAs: any value, it only has to come back */
#define GQ (VANS_GUEST_TAGS - 1) /* the 0-based size of the guest IO queues the tests create: the guest depth D = VANS_GUEST_TAGS */

static u8 ram[RAM_SIZE];
static u8 idns[4096];
static u8 shadow[VANS_HW_TAGS * 4096];
static struct med_range ram_r[1];
static struct med_range resv_r[1];

/* the GPT rig: what the next rig_cfg hands the mediator (consumed there) */
static struct med_gpt *want_gpt;
static const struct med_overlay_ops *want_ov;
static const struct wlog_map *want_wmap;
static struct wlog_agg rig_wagg;
static u8 gpt_buf[6 * 4096] __attribute__((aligned(4096)));
#ifdef NVME_REHEARSAL
#define REH_TEST_CAP 16u
static u32 want_reh_cap; /* the next rig_cfg arms the rehearsal overlay with this many pages (consumed there) */
static struct med_reh rig_reh;
static u64 reh_mem[(REH_TEST_CAP * 4096 + REH_TEST_CAP * 2 * 16) / 8];
static u8 reh_gather[1024 * 1024] __attribute__((aligned(4096)));
static struct wlog_agg rig_wtot;
static const struct med_overlay_ops reh_ov = {&rig_reh, med_reh_read_blk};
#endif
static char logbuf[256][160];
static u32 nlog;
static void test_log(void *ctx, const char *line)
{
    if (nlog < 256)
        strncpy(logbuf[nlog], line, sizeof(logbuf[0]) - 1);
    nlog++;
}
static bool logged(const char *prefix) /* some line starts with prefix */
{
    for (u32 i = 0; i < nlog && i < 256; i++)
        if (!strncmp(logbuf[i], prefix, strlen(prefix)))
            return true;
    return false;
}

struct rig {
    struct fake_ans f;
    struct nvme_med_hw hw;
    struct nvme_med_guest g;
    struct nvme_med m;
    u32 cqhead; /* the guest driver's admin CQ head */
};

/* guest RAM [RAM_BASE, RAM_BASE + ram_size) and one EL2 reservation of resv_size bytes at resv_base */
static void rig_cfg(struct rig *r, u64 ram_size, u64 resv_base, u64 resv_size)
{
    struct nvme_med_cfg c;
    ram_r[0].base = RAM_BASE;
    ram_r[0].size = ram_size;
    resv_r[0].base = resv_base;
    resv_r[0].size = resv_size;
    memset(idns, 0, sizeof(idns));
    for (int i = 0; i < 16; i++)
        idns[104 + i] = (u8)(0xA0 + i);
    for (int i = 0; i < 8; i++)
        idns[120 + i] = (u8)(0xB0 + i);
    memset(&c, 0, sizeof(c));
    c.ram = ram_r;
    c.n_ram = 1;
    c.resv = resv_r;
    c.n_resv = 1;
    c.lba_bytes = 4096;
    c.nsze = NSZE;
    c.gpt_bak_first = 0xE8F5C24;
    c.gpt_bak_last = 0xE8F5C28;
    c.idns = idns;
    c.shadow = shadow;
    c.shadow_pa = RESV_BASE;
    c.build_id = "ABCDEFGH-long";
    c.gpt = want_gpt;
    c.ov = want_ov;
    c.wmap = want_wmap;
    c.wagg = want_wmap ? &rig_wagg : NULL;
    c.gpt_buf = gpt_buf;
    c.gpt_buf_pa = RESV_BASE + 0x80000;
    want_gpt = NULL, want_ov = NULL, want_wmap = NULL;
    memset(&rig_wagg, 0, sizeof(rig_wagg));
#ifdef NVME_REHEARSAL
    memset(&rig_wtot, 0, sizeof(rig_wtot));
    if (want_reh_cap) {
        CHECK_EQ(med_reh_init(&rig_reh, reh_mem, sizeof(reh_mem), want_reh_cap), 0);
        c.reh = &rig_reh;
        c.reh_buf = reh_gather;
        c.wtot = &rig_wtot;
        c.ov = &reh_ov;
        c.wagg = c.wmap ? &rig_wagg : NULL;
    }
    want_reh_cap = 0;
#endif
    nlog = 0;
    memset(ram, 0, sizeof(ram));
    fake_ans_init(&r->f, ram, RAM_BASE, RAM_SIZE);
    fake_ans_ops(&r->f, &r->hw, &r->g);
    r->g.log = test_log;
    nvme_med_init(&r->m, &c, &r->hw, &r->g);
    r->cqhead = 0;
}

static void rig_up(struct rig *r) { rig_cfg(r, RAM_SIZE, RESV_BASE, RESV_SIZE); }

static u32 rd32(struct rig *r, u32 off) { return (u32)nvme_med_mmio_read(&r->m, off, 4); }
static void wr32(struct rig *r, u32 off, u32 v) { nvme_med_mmio_write(&r->m, off, 4, v); }

/* the ASQ/ACQ/AQA programming of a guest driver: two dwords each, low first */
static void prog_admin(struct rig *r, u64 asq, u64 acq)
{
    wr32(r, VANS_AQA, 0x00010001);
    wr32(r, VANS_ASQ, (u32)asq);
    wr32(r, VANS_ASQ + 4, (u32)(asq >> 32));
    wr32(r, VANS_ACQ, (u32)acq);
    wr32(r, VANS_ACQ + 4, (u32)(acq >> 32));
}

TEST(guest_register_reads_are_counted)
{
    struct rig r;
    rig_up(&r);
    CHECK_EQ(r.m.st.mmio_rd, 0);
    CHECK_EQ(rd32(&r, VANS_INFO), VANS_INFO_MAGIC); /* the INFO page read of a guest driver's FindAdapter */
    CHECK_EQ(rd32(&r, VANS_INFO + 4), VANS_INFO_VERSION);
    CHECK_EQ(r.m.st.mmio_rd, 2);
    CHECK_EQ(r.m.st.info_rd, 2);
    CHECK_EQ(r.m.st.last_rd_off, VANS_INFO + 4);
    CHECK_EQ(r.m.st.last_rd_val, VANS_INFO_VERSION);
    (void)rd32(&r, VANS_CSTS);
    CHECK_EQ(r.m.st.mmio_rd, 3);
    CHECK_EQ(r.m.st.info_rd, 2); /* a register outside the INFO page */
    CHECK_EQ(r.m.st.last_rd_off, VANS_CSTS);
    CHECK_EQ(r.m.st.mmio_wr, 0);
    wr32(&r, VANS_AQA, 0x00010001);
    CHECK_EQ(r.m.st.mmio_wr, 1);
}

TEST(vans_regs_contract)
{
    CHECK_EQ(VANS_IPA_BASE, 0x1F001100000ull);
    CHECK_EQ(VANS_SIZE, 0x40000);
    CHECK_EQ(VANS_INFO + sizeof(struct vans_info), 0x3F060);
    CHECK_EQ(VANS_INFO_MAGIC, 0x534E4156);
}

TEST(med_reset_state)
{
    static struct rig r;
    rig_up(&r);
    u64 cap = nvme_med_mmio_read(&r.m, VANS_CAP, 8);
    CHECK_EQ(cap & 0xFFFF, VANS_GUEST_TAGS - 1);
    CHECK_EQ((cap >> 16) & 1, 1);       /* CQR */
    CHECK_EQ((cap >> 24) & 0xFF, 0x28); /* TO */
    CHECK_EQ((cap >> 32) & 0xF, 0);     /* DSTRD */
    CHECK_EQ((cap >> 37) & 0xFF, 1);    /* CSS: NVM command set */
    CHECK_EQ((cap >> 48) & 0xFF, 0);    /* MPSMIN, MPSMAX */
    CHECK_EQ(rd32(&r, VANS_CAP), (u32)cap);
    CHECK_EQ(rd32(&r, VANS_CAP + 4), (u32)(cap >> 32));
    CHECK_EQ(rd32(&r, VANS_VS), 0x00010400);
    CHECK_EQ(rd32(&r, VANS_CSTS), 0);
    CHECK_EQ(rd32(&r, VANS_BOOT_STATUS), VANS_BOOT_STATUS_OK);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_info_page)
{
    static struct rig r;
    struct vans_info info;
    rig_up(&r);
    for (u32 o = 0; o < sizeof(info); o += 4) {
        u32 v = rd32(&r, VANS_INFO + o);
        memcpy((u8 *)&info + o, &v, 4);
    }
    CHECK_EQ(info.magic, VANS_INFO_MAGIC);
    CHECK_EQ(info.version, VANS_INFO_VERSION);
    CHECK_EQ(info.tags, 28);
    CHECK_EQ(info.lba_bytes, 4096);
    CHECK_EQ(info.mdts_bytes, 1024 * 1024);
    CHECK_EQ(info.admin_depth, VANS_ADMIN_DEPTH);
    CHECK_EQ(info.nsze, NSZE);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_INFO + 32, 8), NSZE);
    CHECK_EQ(info.nguid[0], 0xA0);
    CHECK_EQ(info.nguid[15], 0xAF);
    CHECK_EQ(info.eui64[0], 0xB0);
    CHECK_EQ(info.eui64[7], 0xB7);
    CHECK_EQ(info.flags, 0); /* fail closed: no write flag before a window was accepted, whatever the build (nvme_med_set_window) */
    CHECK_EQ(rd32(&r, VANS_INFO + 0x60), 0); /* the rest of the page reads 0 */
    CHECK_EQ(rd32(&r, VANS_INFO + 0xFFC), 0);
}

TEST(med_info_v2_bak_range)
{
    static struct rig r;
    rig_up(&r);
    CHECK_EQ(VANS_INFO_VERSION, 3);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_INFO + 80, 8), 0xE8F5C24);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_INFO + 88, 8), 0xE8F5C28);
}

#ifndef NVME_NO_WRITE
/* a write build never publishes the rehearsal flag or a full-disk window: the window stays what med_window_check produced, 0 with an empty cfg */
TEST(med_reh_window_never_in_write_build)
{
    static struct rig r;
    rig_up(&r);
    CHECK_EQ(r.m.info.flags & VANS_INFO_REHEARSAL, 0);
    CHECK_EQ(r.m.info.win_first, 0);
    CHECK_EQ(r.m.info.win_last, 0);
}
#endif

TEST(med_info_page_read_only)
{
    static struct rig r;
    rig_up(&r);
    u32 magic = rd32(&r, VANS_INFO);
    u64 nsze = nvme_med_mmio_read(&r.m, VANS_INFO + 32, 8);
    wr32(&r, VANS_INFO, 0);
    nvme_med_mmio_write(&r.m, VANS_INFO + 32, 8, 0);
    wr32(&r, VANS_INFO + 0xFFC, 0xFFFFFFFF);
    CHECK_EQ(rd32(&r, VANS_INFO), magic);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_INFO + 32, 8), nsze);
    CHECK_EQ(rd32(&r, VANS_INFO + 0xFFC), 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 3);
    CHECK_EQ(r.f.hw_calls, 0);
}

/* NVMMU (0x28118, 0x29120) and the linear SQ control (0x24908): the guest has no such registers */
TEST(med_unknown_offsets)
{
    static struct rig r;
    static const u32 offs[3] = {0x28118, 0x29120, 0x24908};
    rig_up(&r);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(rd32(&r, offs[i]), 0);
        wr32(&r, offs[i], 0x12345678);
        CHECK_EQ(rd32(&r, offs[i]), 0);
    }
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 3);
    CHECK_EQ(r.f.hw_calls, 0);
    CHECK_EQ(r.f.gread + r.f.gwrite + r.f.spi_calls, 0);
}

TEST(med_enable_disable)
{
    static struct rig r;
    rig_up(&r);
    prog_admin(&r, RAM_BASE + 0x1000, RAM_BASE + 0x2000);
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 1);
    CHECK_EQ(rd32(&r, VANS_CC) & 1, 1);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(rd32(&r, VANS_CSTS), 0);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 0);
    CHECK_EQ(r.f.hw_calls, 0);
}

/* ASQ and ACQ are read back as written, also as one 64-bit access */
TEST(med_admin_base_registers)
{
    static struct rig r;
    rig_up(&r);
    prog_admin(&r, RAM_BASE + 0x1000, RAM_BASE + 0x2000);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_ASQ, 8), RAM_BASE + 0x1000);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_ACQ, 8), RAM_BASE + 0x2000);
    CHECK_EQ(rd32(&r, VANS_AQA), 0x00010001);
    nvme_med_mmio_write(&r.m, VANS_ASQ, 8, RAM_BASE + 0x3000);
    CHECK_EQ(nvme_med_mmio_read(&r.m, VANS_ASQ, 8), RAM_BASE + 0x3000);
}

TEST(med_enable_refuses_bad_admin_base)
{
    static struct rig r;
    rig_up(&r);
    prog_admin(&r, RESV_BASE, RAM_BASE + 0x2000); /* the SQ lies in an EL2 reservation */
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 1, 0);
    CHECK_EQ((rd32(&r, VANS_CSTS) >> 1) & 1, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 1);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_enable_refuses_unaligned_and_outside_admin_base)
{
    static struct rig r;
    rig_up(&r);
    prog_admin(&r, RAM_BASE + 0x1008, RAM_BASE + 0x2000); /* not page aligned */
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 1);
    wr32(&r, VANS_CC, 0); /* CC.EN 0 clears CFS */
    CHECK_EQ(rd32(&r, VANS_CSTS), 0);
    prog_admin(&r, RAM_BASE + 0x1000, 0x1000); /* CQ below guest RAM */
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 2);
    wr32(&r, VANS_CC, 0);
    prog_admin(&r, RAM_BASE + RAM_SIZE - 0x1000, RAM_BASE + 0x2000); /* a 2-entry SQ is 128 bytes: inside */
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 1);
}

TEST(med_shutdown_notification)
{
    static struct rig r;
    rig_up(&r);
    prog_admin(&r, RAM_BASE + 0x1000, RAM_BASE + 0x2000);
    wr32(&r, VANS_CC, 1);
    wr32(&r, VANS_CC, 1 | (1u << 14)); /* SHN = normal shutdown */
    CHECK_EQ((rd32(&r, VANS_CSTS) >> 2) & 3, 2);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 1, 1);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_gstat_registers)
{
    static struct rig r;
    rig_up(&r);
    wr32(&r, VANS_GSTAT_BOUNCE, 7);
    wr32(&r, VANS_GSTAT_DXE_WREF, 9);
    CHECK_EQ(nvme_med_stats(&r.m)->bounce, 7);
    CHECK_EQ(nvme_med_stats(&r.m)->dxe_wref, 9);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 0);
}

TEST(med_gstat_pause_resume)
{
    static struct rig r;
    rig_up(&r);
    wr32(&r, VANS_GSTAT_PAUSE, 3);
    wr32(&r, VANS_GSTAT_RESUME, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->pause, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->resume, 3);
    wr32(&r, VANS_GSTAT_WDOG, 2);
    CHECK_EQ(nvme_med_stats(&r.m)->wdog, 2);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 0);
}

TEST(med_orphan_mask_write_ignored)
{
    static struct rig r;
    rig_up(&r);
    wr32(&r, VANS_ORPHAN_MASK, 0xFF);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
}

/* ---- admin emulation ---- */
#define ASQ_OFF 0x1000
#define ACQ_OFF 0x2000
#define BUF_OFF 0x10000 /* a guest buffer page for PRP1 */
#define QSQ_OFF 0x21000
#define QCQ_OFF 0x20000

#define ST_PHASE(c) ((c).status & 1)
#define ST_SC(c) (((c).status >> 1) & 0xFF)
#define ST_SCT(c) (((c).status >> 9) & 7)

static void adm_up(struct rig *r)
{
    rig_up(r);
    prog_admin(r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    wr32(r, VANS_CC, 1);
}

/* a guest reset and re-enable: its CQ head starts over */
static void readmin(struct rig *r)
{
    wr32(r, VANS_CC, 0);
    r->cqhead = 0;
    prog_admin(r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    wr32(r, VANS_CC, 1);
}

static struct nvme_sqe sqe_of(u32 op, u32 cid, u32 cdw10)
{
    struct nvme_sqe s;
    memset(&s, 0, sizeof(s));
    s.cdw0 = op | (cid << 16);
    s.nsid = 1;
    s.cdw10 = cdw10;
    return s;
}

static void put_sqe(const struct nvme_sqe *s, u32 slot) { memcpy(ram + ASQ_OFF + 64 * slot, s, sizeof(*s)); }
static struct nvme_cqe get_cqe(u32 idx)
{
    struct nvme_cqe c;
    memcpy(&c, ram + ACQ_OFF + 16 * idx, sizeof(c));
    return c;
}

/* one admin command in slot 0, the doorbell, the CQE the mediator posted, the guest's head doorbell */
static struct nvme_cqe adm(struct rig *r, const struct nvme_sqe *s)
{
    put_sqe(s, 0);
    wr32(r, VANS_LINEAR_ASQ_DB, 0);
    struct nvme_cqe c = get_cqe(r->cqhead);
    r->cqhead = (r->cqhead + 1) % 2;
    wr32(r, VANS_DB_ACQ, r->cqhead);
    return c;
}

static struct nvme_cqe adm_q(struct rig *r, u32 op, u32 cdw10, u32 cdw11, u64 prp1)
{
    struct nvme_sqe s = sqe_of(op, 0x77, cdw10);
    s.cdw11 = cdw11;
    s.prp1 = prp1;
    return adm(r, &s);
}
static struct nvme_cqe create_cq(struct rig *r, u32 qid, u32 size, u32 flags, u64 off)
{
    return adm_q(r, 0x05, qid | (size << 16), flags | (3u << 16), RAM_BASE + off);
}
static struct nvme_cqe create_sq(struct rig *r, u32 qid, u32 size, u32 cqid, u32 flags, u64 off)
{
    return adm_q(r, 0x01, qid | (size << 16), flags | (cqid << 16), RAM_BASE + off);
}

TEST(med_admin_identify_ns_bytes)
{
    static struct rig r;
    adm_up(&r);
    for (int i = 0; i < 4096; i++)
        idns[i] = (u8)(i * 7 + 3);
    memset(ram + BUF_OFF, 0xEE, 4096);
    struct nvme_cqe c = adm_q(&r, 0x06, 0, 0, RAM_BASE + BUF_OFF);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_PHASE(c), 1);
    CHECK_EQ(c.cid, 0x77);
    CHECK_EQ(c.sqid, 0);
    CHECK_MEM(ram + BUF_OFF, idns, 4096);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 1);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_identify_ns_refusals)
{
    static struct rig r;
    adm_up(&r);
    struct nvme_sqe s = sqe_of(0x06, 5, 0);
    s.nsid = 2; /* the disk has one namespace */
    s.prp1 = RAM_BASE + BUF_OFF;
    struct nvme_cqe c = adm(&r, &s);
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_SC(c), 0x0B);
    c = adm_q(&r, 0x06, 0, 0, RESV_BASE); /* the buffer is an EL2 reservation */
    CHECK_EQ(ST_SC(c), 0x04);
    c = adm_q(&r, 0x06, 0, 0, RAM_BASE + BUF_OFF + 8); /* not page aligned */
    CHECK_EQ(ST_SC(c), 0x04);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 2);
    CHECK_EQ(r.f.gwrite, 3); /* only the three CQEs reached the guest */
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_identify_ctrl_fields)
{
    static struct rig r;
    adm_up(&r);
    memset(ram + BUF_OFF, 0xEE, 4096);
    struct nvme_cqe c = adm_q(&r, 0x06, 1, 0, RAM_BASE + BUF_OFF);
    const u8 *p = ram + BUF_OFF;
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(p[0] | (p[1] << 8), 0x106B);     /* VID */
    CHECK_MEM(p + 4, "OBVANS0001          ", 20);                          /* SN */
    CHECK_MEM(p + 24, "OpenBoot vANS                           ", 40);     /* MN */
    CHECK_MEM(p + 64, "ABCDEFGH", 8);          /* FR */
    CHECK_EQ(p[77], 8);                        /* MDTS: 2^8 x 4 KiB */
    CHECK_EQ(p[256] | (p[257] << 8), 0);       /* OACS */
    CHECK_EQ(p[512], 0x66);                    /* SQES */
    CHECK_EQ(p[513], 0x44);                    /* CQES */
    CHECK_EQ(p[516] | (p[517] << 8), 1);       /* NN */
    CHECK_EQ(p[520] | (p[521] << 8), 0);       /* ONCS */
    CHECK_EQ(p[525], 1);                       /* VWC */
    CHECK_EQ(p[536] | p[537] | p[538] | p[539], 0); /* SGLS */
    CHECK_EQ(p[2000], 0);                      /* the page is written whole */
    CHECK_EQ(p[4095], 0);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_identify_ns_list_and_other_cns)
{
    static struct rig r;
    adm_up(&r);
    memset(ram + BUF_OFF, 0xEE, 4096);
    struct nvme_sqe s = sqe_of(0x06, 1, 2);
    s.nsid = 0;
    s.prp1 = RAM_BASE + BUF_OFF;
    struct nvme_cqe c = adm(&r, &s);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(ram[BUF_OFF], 1);
    CHECK_EQ(ram[BUF_OFF + 1] | ram[BUF_OFF + 2] | ram[BUF_OFF + 3], 0);
    CHECK_EQ(ram[BUF_OFF + 4] | ram[BUF_OFF + 2000] | ram[BUF_OFF + 4095], 0);
    static const u32 other[] = {3, 0x10, 0x11, 0xFF};
    for (int i = 0; i < 4; i++) {
        c = adm_q(&r, 0x06, other[i], 0, RAM_BASE + BUF_OFF);
        CHECK_EQ(ST_SCT(c), 0);
        CHECK_EQ(ST_SC(c), 0x02);
    }
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_create_delete_queues)
{
    static struct rig r;
    adm_up(&r);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "");
    struct nvme_cqe c = create_cq(&r, 1, GQ, 1, QCQ_OFF);
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_STR(nvme_med_qcreate_line(&r.m), ""); /* the line is for the first SQ */
    c = create_sq(&r, 1, GQ, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "nvme-med: guest qcreate sq=1 cq=1 depth=28");
    c = adm_q(&r, 0x04, 1, 0, 0); /* delete CQ with the SQ alive */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x0C);
    c = adm_q(&r, 0x00, 1, 0, 0);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(ST_SCT(c), 0);
    c = adm_q(&r, 0x04, 1, 0, 0);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(ST_SCT(c), 0);
    c = adm_q(&r, 0x00, 1, 0, 0); /* gone */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = adm_q(&r, 0x04, 1, 0, 0);
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 7);
    wr32(&r, VANS_CC, 0); /* a guest reset forgets the queues and the line */
    CHECK_STR(nvme_med_qcreate_line(&r.m), "");
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_create_queue_refusals)
{
    static struct rig r;
    adm_up(&r);
    struct nvme_cqe c = create_cq(&r, 2, GQ, 1, QCQ_OFF); /* only qid 1 */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = create_cq(&r, 0, GQ, 1, QCQ_OFF); /* qid 0 is the admin queue */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = create_cq(&r, 1, 32, 1, QCQ_OFF); /* depth 33 */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_cq(&r, 1, GQ, 0, QCQ_OFF); /* not physically contiguous */
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_sq(&r, 1, GQ, 1, 1, QSQ_OFF); /* CQ 1 does not exist yet */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x00);
    c = create_cq(&r, 1, GQ, 1, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_cq(&r, 1, GQ, 1, QCQ_OFF); /* twice */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = create_sq(&r, 2, GQ, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = create_sq(&r, 1, GQ, 2, 1, QSQ_OFF); /* CQ 2 */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x00);
    c = create_sq(&r, 1, 32, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_sq(&r, 1, GQ, 1, 0, QSQ_OFF);
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_SC(c), 0x02);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "");
    c = create_sq(&r, 1, 0, 1, 1, QSQ_OFF); /* depth 1 is accepted by the brief's rule */
    CHECK_EQ(ST_SC(c), 0);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "nvme-med: guest qcreate sq=1 cq=1 depth=1");
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 0);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_queue_base_outside_ram_refused)
{
    static struct rig r;
    rig_cfg(&r, 0x30400, RAM_BASE + 0x28000, 0x1000); /* RAM ends 0x400 into the page at 0x30000 */
    prog_admin(&r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    wr32(&r, VANS_CC, 1);
    struct nvme_cqe c = create_cq(&r, 1, GQ, 1, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, GQ, 1, 1, 0x28000); /* reserved range */
    CHECK_EQ(ST_SCT(c), 0);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_sq(&r, 1, GQ, 1, 1, QSQ_OFF + 8); /* not 4 KiB aligned */
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_sq(&r, 1, GQ, 1, 1, 0x30000); /* 2048 bytes, 0x400 left: crosses the end of RAM */
    CHECK_EQ(ST_SC(c), 0x02);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 3);
    c = adm_q(&r, 0x00, 1, 0, 0); /* no queue was recorded */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "");
    c = create_sq(&r, 1, GQ, 1, 1, QSQ_OFF); /* a good base still works */
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 3);
    CHECK_EQ(r.f.hw_calls, 0);
}

/* the EL2 reservation edges, with a reservation that does not start on a page boundary */
TEST(med_admin_queue_base_reservation_edges)
{
    static struct rig r;
    rig_cfg(&r, RAM_SIZE, RAM_BASE + 0x30700, 0x100);
    prog_admin(&r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    wr32(&r, VANS_CC, 1);
    struct nvme_cqe c = create_cq(&r, 1, GQ, 1, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, GQ, 1, 1, 0x30000); /* 28 * 64 = 0x700 bytes: ends at 0x30700, the reservation starts there: ok */
    CHECK_EQ(ST_SC(c), 0);
    c = adm_q(&r, 0x00, 1, 0, 0);
    CHECK_EQ(ST_SC(c), 0);
    rig_cfg(&r, RAM_SIZE, RAM_BASE + 0x306FF, 0x100); /* one byte of the ring is reserved */
    prog_admin(&r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    wr32(&r, VANS_CC, 1);
    c = create_cq(&r, 1, GQ, 1, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, GQ, 1, 1, 0x30000);
    CHECK_EQ(ST_SC(c), 0x02);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 1);
    c = create_cq(&r, 1, GQ, 1, RAM_SIZE - 0x1000); /* (already exists) */
    CHECK_EQ(ST_SCT(c), 1);
    readmin(&r);
    c = create_cq(&r, 1, GQ, 1, RAM_SIZE - 0x1000); /* the last page of RAM */
    CHECK_EQ(ST_SC(c), 0);
    readmin(&r);
    c = create_cq(&r, 1, GQ, 1, RAM_SIZE); /* the first page after RAM */
    CHECK_EQ(ST_SC(c), 0x02);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 2);
}

TEST(med_admin_all_opcodes_no_hw_sqe)
{
    static struct rig r;
    adm_up(&r);
    for (u32 op = 0; op < 256; op++) {
        struct nvme_sqe s = sqe_of(op, 0x1000 + op, 0);
        s.prp1 = RAM_BASE + BUF_OFF;
        struct nvme_cqe c = adm(&r, &s);
        CHECK_EQ(c.cid, 0x1000 + op);
        if (op != 0x00 && op != 0x01 && op != 0x04 && op != 0x05 && op != 0x06) {
            CHECK_EQ(ST_SCT(c), 0);
            CHECK_EQ(ST_SC(c), 0x01);
        }
    }
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 256);
    CHECK_EQ(r.f.hw_calls, 0); /* Format NVM 0x80, Sanitize 0x84, NS management 0x0D, FW download 0x11, vendor 0xD8 included */
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 0);
}

TEST(med_admin_acq_wrap_and_phase)
{
    static struct rig r;
    static const u32 want[5] = {1, 1, 0, 0, 1};
    adm_up(&r);
    for (u32 i = 0; i < 5; i++) {
        struct nvme_sqe s = sqe_of(0xFF, 0x40 + i, 0);
        put_sqe(&s, 0);
        wr32(&r, VANS_LINEAR_ASQ_DB, 0);
        struct nvme_cqe c = get_cqe(i % 2);
        CHECK_EQ(c.cid, 0x40 + i);
        CHECK_EQ(ST_PHASE(c), want[i]);
        CHECK_EQ(r.f.spi_level, 1);
    }
    wr32(&r, VANS_DB_ACQ, 0); /* the tail is at 1: not everything is consumed */
    CHECK_EQ(r.f.spi_level, 1);
    wr32(&r, VANS_DB_ACQ, 1);
    CHECK_EQ(r.f.spi_level, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 5);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_tag_selects_slot_and_is_bounded)
{
    static struct rig r;
    adm_up(&r);
    struct nvme_sqe a = sqe_of(0xFF, 0xA0, 0), b = sqe_of(0xFF, 0xA1, 0);
    put_sqe(&a, 0);
    put_sqe(&b, 1);
    wr32(&r, VANS_LINEAR_ASQ_DB, 1);
    CHECK_EQ(get_cqe(0).cid, 0xA1);
    wr32(&r, VANS_LINEAR_ASQ_DB, 2); /* the admin depth is 2: tags 0 and 1 only */
    wr32(&r, VANS_LINEAR_ASQ_DB, 0xFFFFFFFF);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 2);
    CHECK_EQ(get_cqe(1).cid, 0);
    /* a one-entry admin SQ: only slot 0 was checked against guest RAM at CC.EN, slot 1 is not read */
    wr32(&r, VANS_CC, 0);
    wr32(&r, VANS_AQA, 0x00010000);
    wr32(&r, VANS_CC, 1);
    wr32(&r, VANS_LINEAR_ASQ_DB, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 1);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_admin_doorbell_needs_enabled_controller)
{
    static struct rig r;
    rig_up(&r);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0); /* CC.EN is 0 */
    wr32(&r, VANS_DB_ACQ, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 2);
    CHECK_EQ(r.f.gread + r.f.gwrite + r.f.spi_calls, 0);
    prog_admin(&r, RESV_BASE, RAM_BASE + ACQ_OFF); /* enable refused: CFS */
    wr32(&r, VANS_CC, 1);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->adm, 0);
    CHECK_EQ(r.f.gread + r.f.gwrite + r.f.spi_calls, 0);
    CHECK_EQ(r.f.hw_calls, 0);
}

TEST(med_guest_reset_drops_spi_and_both_queues)
{
    static struct rig r;
    adm_up(&r);
    struct nvme_cqe c = create_cq(&r, 1, 3, 1, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, 3, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    struct nvme_sqe s = sqe_of(0xFF, 0x50, 0);
    put_sqe(&s, 0);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0); /* a CQE nobody consumed: SPI is up */
    CHECK_EQ(r.f.spi_level, 1);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(r.f.spi_level, 0);
    readmin(&r);
    c = adm_q(&r, 0x00, 1, 0, 0); /* the SQ is gone */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
    c = adm_q(&r, 0x04, 1, 0, 0); /* and the CQ */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x01);
}

TEST(med_identify_fr_pads_short_and_null_build_id)
{
    static struct rig r;
    adm_up(&r);
    r.m.cfg.build_id = "AB";
    memset(ram + BUF_OFF, 0xEE, 4096);
    adm_q(&r, 0x06, 1, 0, RAM_BASE + BUF_OFF);
    CHECK_MEM(ram + BUF_OFF + 64, "AB      ", 8);
    r.m.cfg.build_id = NULL;
    memset(ram + BUF_OFF, 0xEE, 4096);
    adm_q(&r, 0x06, 1, 0, RAM_BASE + BUF_OFF);
    CHECK_MEM(ram + BUF_OFF + 64, "        ", 8);
}

/* ---- IO submit ---- */

#define IO_DATA_OFF 0x100000ull /* data pages [0x100000, 0x200000), right below the EL2 reservation */
#define IO_LIST_OFF 0x40000ull
#define IO_DATA (RAM_BASE + IO_DATA_OFF)
#define IO_LIST (RAM_BASE + IO_LIST_OFF)

static void io_up(struct rig *r)
{
    adm_up(r);
    struct nvme_cqe c = create_cq(r, 1, GQ, 3, QCQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(r, 1, GQ, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
}

static struct nvme_sqe io_sqe(u32 op, u32 cid, u64 slba, u32 nlb, u64 prp1, u64 prp2)
{
    struct nvme_sqe s;
    memset(&s, 0, sizeof(s));
    s.cdw0 = op | (cid << 16);
    s.nsid = 1;
    s.prp1 = prp1;
    s.prp2 = prp2;
    s.cdw10 = (u32)slba;
    s.cdw11 = (u32)(slba >> 32);
    s.cdw12 = nlb;
    return s;
}
static void io_put(const struct nvme_sqe *s, u32 slot) { memcpy(ram + QSQ_OFF + 64 * slot, s, sizeof(*s)); }
static struct nvme_cqe io_cqe(u32 idx)
{
    struct nvme_cqe c;
    memcpy(&c, ram + QCQ_OFF + 16 * idx, sizeof(c));
    return c;
}
static void io_run(struct rig *r, u32 tag, const struct nvme_sqe *s)
{
    io_put(s, tag);
    wr32(r, VANS_LINEAR_IOSQ_DB, tag);
}
static void list_put(u64 off, const u64 *e, u32 n) { memcpy(ram + off, e, 8ull * n); }

TEST(med_io_read_one_page)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 0x1234, 5, 0, IO_DATA, 0);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_tag, 2);
    CHECK_EQ(r.f.last_sqe.cdw0 & 0xFF, 0x02);
    CHECK_EQ(r.f.last_sqe.cdw0 >> 16, 2);
    CHECK_EQ(r.f.last_sqe.nsid, 1);
    CHECK_EQ(r.f.last_sqe.prp1, IO_DATA);
    CHECK_EQ(r.f.last_sqe.cdw10, 5);
    CHECK_EQ(r.f.last_sqe.cdw12, 0);
    CHECK_EQ(r.f.last_bytes, 4096);
    CHECK_EQ(r.f.last_dev, 0);
    CHECK(nvme_med_busy(&r.m));
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 0); /* rd and bytes count completed READs */
    CHECK_EQ(nvme_med_stats(&r.m)->bytes, 0);
    CHECK_EQ(r.m.gcid[0], 0x1234);
    CHECK_EQ(io_cqe(0).status, 0); /* no completion for a command that runs */
}

TEST(med_io_hw_refusal_posts_internal_error)
{
    static struct rig r;
    io_up(&r);
    r.f.refuse_next = 1;
    struct nvme_sqe s = io_sqe(0x02, 0x77, 5, 0, IO_DATA, 0);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(ST_SC(io_cqe(0)), 0x06);
    CHECK_EQ(nvme_med_stats(&r.m)->refused, 1);
    CHECK(!nvme_med_busy(&r.m));
    CHECK_EQ(r.m.pool.live, 0); /* the hardware slot went back to the pool */
    s = io_sqe(0x02, 0x78, 6, 0, IO_DATA, 0);
    io_run(&r, 1, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK(fake_ans_complete(&r.f, r.f.last_tag, 0, 0));
    nvme_med_poll(&r.m, 1);
    CHECK_EQ(ST_SC(io_cqe(1)), 0);
    CHECK_EQ(io_cqe(1).cid, 0x78);
}

TEST(med_io_tag_map)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 0x4321, 0, 0, IO_DATA, 0);
    io_run(&r, 27, &s); /* the last guest slot (depth 28); the hardware tag is the next of the free list, not slot + 2 */
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_tag, 2);
    CHECK_EQ(r.f.last_sqe.cdw0 >> 16, 2);
    u32 gread = r.f.gread, gwrite = r.f.gwrite;
    wr32(&r, VANS_LINEAR_IOSQ_DB, 28);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 1);
    CHECK_EQ(r.f.gread, gread); /* nothing else happened */
    CHECK_EQ(r.f.gwrite, gwrite);
}

TEST(med_io_read_1mib_list)
{
    static struct rig r;
    u64 list[255];
    io_up(&r);
    for (int i = 0; i < 255; i++)
        list[i] = IO_DATA + 4096ull * (i + 1);
    list_put(IO_LIST_OFF, list, 255);
    struct nvme_sqe s = io_sqe(0x02, 9, 100, 255, IO_DATA, IO_LIST);
    io_run(&r, 3, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_tag, 2);
    CHECK_EQ(r.f.last_bytes, 1024 * 1024);
    CHECK_EQ(r.f.last_sqe.cdw12, 255);
    CHECK_EQ(r.f.last_sqe.prp1, IO_DATA);
    CHECK_EQ(r.f.last_sqe.prp2, RESV_BASE); /* the shadow page of hardware tag slot 0 (tag 2) */
    CHECK_MEM(shadow, list, sizeof(list));
}

TEST(med_io_prp1_offset_three_pages)
{
    static struct rig r;
    u64 list[2] = {IO_DATA + 0x1000, IO_DATA + 0x2000};
    io_up(&r);
    list_put(IO_LIST_OFF + 0x10, list, 2);
    struct nvme_sqe s = io_sqe(0x02, 1, 7, 1, IO_DATA + 0x200, IO_LIST + 0x10); /* 8 KiB from offset 0x200 touches 3 pages */
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_bytes, 8192);
    CHECK_EQ(r.f.last_sqe.prp1, IO_DATA + 0x200);
    CHECK_EQ(r.f.last_sqe.prp2, RESV_BASE);
    CHECK_MEM(shadow, list, sizeof(list));
}

TEST(med_io_two_pages_use_prp2_as_page_and_one_page_drops_it)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 1, 7, 1, IO_DATA, IO_DATA + 0x1000);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.last_sqe.prp2, IO_DATA + 0x1000);
    s = io_sqe(0x02, 2, 7, 0, IO_DATA, RESV_BASE); /* one page: PRP2 is not used, whatever the guest put there */
    io_run(&r, 1, &s);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(r.f.last_sqe.prp2, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 0);
}

TEST(med_io_prp_outside_allowlist_refused)
{
    static struct rig r;
    u64 l1[2] = {IO_DATA + 0x1000, RESV_BASE};              /* an entry inside the reservation */
    u64 l2[3] = {IO_DATA + 0x1000, IO_DATA + 0x2008, IO_DATA + 0x3000}; /* a misaligned middle entry */
    u64 l3[3] = {IO_DATA + 0x1000, IO_DATA + 0x2000, IO_DATA + 0x3000};
    io_up(&r);
    list_put(IO_LIST_OFF, l1, 2);
    list_put(IO_LIST_OFF + 0x100, l2, 3);
    list_put(IO_LIST_OFF + 0xFF8 - 0x1000 + 0x1000, l3, 1); /* the last entry that fits is at 0xFF8; three entries do not */
    static const struct { u64 prp1, prp2; u32 nlb; u32 sc; } t[] = {
        {RESV_BASE, 0, 0, 0x02},                          /* PRP1 in the reservation */
        {IO_DATA, IO_LIST, 2, 0x02},                      /* list entry in the reservation */
        {IO_DATA, IO_LIST + 0x100, 3, 0x13},              /* middle entry misaligned */
        {IO_DATA, IO_LIST + 0xFF8, 3, 0x13},              /* the list would cross its page */
        {IO_DATA, IO_LIST + 0x102, 3, 0x13},              /* list pointer not dword aligned */
        {0xFFFFFFFFFFFFF000ull, 0, 0, 0x02},              /* pa + len wraps 2^64 */
        {IO_DATA, 0xFFFFFFFFFFFFF000ull, 1, 0x02},       /* the second page wraps */
        {IO_DATA + 2, 0, 0, 0x13},                        /* PRP1 offset not dword aligned */
        {IO_DATA, IO_DATA + 0x1004, 1, 0x13},             /* PRP2 page pointer with an offset */
        {RAM_BASE + RAM_SIZE - 0x800, 0, 0, 0x02},        /* PRP1 offset 0x800: the page runs past the end of RAM */
        {IO_DATA, 0, 256, 0x02},                          /* 1 MiB + 4 KiB */
    };
    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct nvme_sqe s = io_sqe(0x02, 0x40 + i, 1, t[i].nlb, t[i].prp1, t[i].prp2);
        io_run(&r, i, &s);
        struct nvme_cqe c = io_cqe(i);
        CHECK_EQ(ST_SC(c), t[i].sc);
        CHECK_EQ(ST_SCT(c), 0);
        CHECK_EQ(c.cid, 0x40 + i);
        CHECK_EQ(c.sqid, 1);
        CHECK_EQ(r.f.n_submit, 0);
    }
    CHECK_EQ(r.f.hw_calls, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_dma, 10); /* every PRP refusal but the length one */
    CHECK_EQ(r.m.inflight, 0);                   /* a refused tag is free again */
}

TEST(med_io_opcode_allowlist_all_256)
{
    static struct rig r;
    u32 sent = 0;
    for (u32 op = 0; op < 256; op++) {
        io_up(&r);
        nvme_med_set_window(&r.m, true, 8, 8); /* a write build accepts WRITE inside the window only; no effect on a NO_WRITE build */
        struct nvme_sqe s = io_sqe(op, 0x30, 8, 0, IO_DATA, 0);
        io_run(&r, 0, &s);
#ifdef NVME_NO_WRITE
        bool ok = op == 0x02;
#else
        bool ok = op <= 0x02;
#endif
        CHECK_EQ(r.f.n_submit, ok ? 1 : 0);
        if (ok) {
            sent++;
            CHECK_EQ(r.f.last_sqe.cdw0 & 0xFF, op);
            CHECK_EQ(r.f.last_bytes, op == 0x00 ? 0 : 4096);
            CHECK_EQ(r.f.last_dev, op == 0x01);
        } else {
            CHECK_EQ(ST_SC(io_cqe(0)), 0x01);
            CHECK_EQ(nvme_med_stats(&r.m)->bad_op, 1);
        }
    }
#ifdef NVME_NO_WRITE
    CHECK_EQ(sent, 1);
#else
    CHECK_EQ(sent, 3);
#endif
}

TEST(med_io_fuse_psdt_nsid_refused)
{
    static struct rig r;
    io_up(&r);
    static const struct { u32 or_cdw0, nsid, sc; } t[] = {
        {0x100, 1, 0x02}, {0x4000, 1, 0x02}, {0x8000, 1, 0x02}, {0, 2, 0x0B}, {0, 0, 0x0B}, {0, 0xFFFFFFFFu, 0x0B},
    };
    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct nvme_sqe s = io_sqe(0x02, i, 1, 0, IO_DATA, 0);
        s.cdw0 |= t[i].or_cdw0;
        s.nsid = t[i].nsid;
        io_run(&r, i, &s);
        CHECK_EQ(ST_SC(io_cqe(i)), t[i].sc);
    }
    CHECK_EQ(r.f.n_submit, 0);
}

static const struct nvme_sqe *toctou_sqe;
static const u64 *toctou_list;
static void toctou_hook(struct fake_ans *f, u64 pa, u32 len)
{
    if (len == 64)
        memcpy(ram + (pa - RAM_BASE), toctou_sqe, 64);
    else if (len == 16)
        memcpy(ram + (pa - RAM_BASE), toctou_list, 16);
}

TEST(med_io_toctou_sqe_and_prp_list)
{
    static struct rig r;
    u64 list[2] = {IO_DATA + 0x1000, IO_DATA + 0x2000};
    u64 evil[2] = {RESV_BASE, RESV_BASE + 0x1000};
    struct nvme_sqe good = io_sqe(0x02, 0x11, 77, 2, IO_DATA, IO_LIST), bad = io_sqe(0x01, 0x11, 0, 2, RESV_BASE, IO_LIST);
    toctou_sqe = &bad;
    toctou_list = evil;
    io_up(&r);
    list_put(IO_LIST_OFF, list, 2);
    /* the guest rewrites its SQE and its list page right after EL2 read them: whatever is built must come from the first read */
    r.f.after_read = toctou_hook;
    io_run(&r, 4, &good);
    r.f.after_read = NULL;
    CHECK_EQ(r.f.n_submit, 1);
    struct nvme_sqe hw = r.f.last_sqe;
    u8 sh[16];
    memcpy(sh, shadow, 16); /* hardware tag slot 0: the first command takes tag 2 whatever its guest slot */
    CHECK_EQ(hw.cdw0 & 0xFF, 0x02);
    CHECK_EQ(hw.cdw10, 77);
    CHECK_EQ(hw.prp1, IO_DATA);
    CHECK_MEM(sh, list, 16);
    /* and once more after the doorbell */
    io_put(&bad, 4);
    list_put(IO_LIST_OFF, evil, 2);
    CHECK_MEM(&r.f.last_sqe, &hw, sizeof(hw));
    CHECK_MEM(shadow, list, 16);
    CHECK_EQ(r.f.n_submit, 1);
}

TEST(med_io_read_range)
{
    static struct rig r;
    io_up(&r);
    static const struct { u64 slba; u32 nlb; u32 sc; } t[] = {
        {NSZE - 1, 0, 0}, {NSZE - 1, 1, 0x80}, {~0ull, 0, 0x80}, {NSZE, 0, 0x80}, {~0ull, 1, 0x80}, {NSZE - 2, 1, 0}, {NSZE - 2, 2, 0x80},
    };
    u32 k = 0; /* the next error CQE: accepted commands post nothing */
    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        u64 prp2 = t[i].nlb ? IO_DATA + 0x1000 : 0;
        struct nvme_sqe s = io_sqe(0x02, i, t[i].slba, t[i].nlb, IO_DATA, prp2);
        u32 before = r.f.n_submit;
        io_run(&r, i, &s);
        if (t[i].sc == 0) {
            CHECK_EQ(r.f.n_submit, before + 1);
        } else {
            CHECK_EQ(r.f.n_submit, before);
            CHECK_EQ(ST_SC(io_cqe(k++)), 0x80);
        }
    }
    CHECK_EQ(k, 5);
    CHECK_EQ(nvme_med_stats(&r.m)->refused, 0); /* refused counts WRITE only */
}

TEST(med_io_double_doorbell)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 3, 1, 0, IO_DATA, 0);
    io_run(&r, 5, &s);
    u32 gread = r.f.gread;
    wr32(&r, VANS_LINEAR_IOSQ_DB, 5);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 1);
    CHECK_EQ(r.f.gread, gread);
}

TEST(med_io_hw_sqe_only_plain_fields)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 8, 6, 0, IO_DATA, 0);
    s.mptr = 0x1234;
    s.cdw2 = s.cdw3 = s.cdw13 = s.cdw14 = s.cdw15 = 0xA5A5A5A5;
    s.cdw12 |= 0xFFFF0000u; /* FUA, PRINFO and friends */
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 1);
    struct nvme_sqe z = io_sqe(0x02, 2, 6, 0, IO_DATA, 0);
    CHECK_MEM(&r.f.last_sqe, &z, sizeof(z));
}

TEST(med_io_needs_enabled_controller_and_queues)
{
    static struct rig r;
    adm_up(&r); /* enabled, no IO queues yet */
    struct nvme_sqe s = io_sqe(0x02, 1, 1, 0, IO_DATA, 0);
    io_put(&s, 0);
    wr32(&r, VANS_LINEAR_IOSQ_DB, 0);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
    CHECK_EQ(create_cq(&r, 1, 3, 1, QCQ_OFF).status >> 1, 0); /* 4 entries */
    create_sq(&r, 1, 3, 1, 1, QSQ_OFF);
    wr32(&r, VANS_LINEAR_IOSQ_DB, 4); /* inside the 32 tags, outside the ring the guest created */
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 1);
    io_put(&s, 3);
    wr32(&r, VANS_LINEAR_IOSQ_DB, 3);
    CHECK_EQ(r.f.n_submit, 1);
    wr32(&r, VANS_CC, 0); /* a reset forgets the queues */
    wr32(&r, VANS_LINEAR_IOSQ_DB, 0);
    CHECK_EQ(r.f.n_submit, 1);
}

TEST(med_dma_ok_edges)
{
    static struct rig r;
    rig_up(&r);
    const struct nvme_med_cfg *c = &r.m.cfg;
    CHECK(med_dma_ok(c, RAM_BASE + 2, 4));                        /* unaligned is the caller's rule */
    CHECK(!med_dma_ok(c, RAM_BASE, 0));
    CHECK(med_dma_ok(c, RAM_BASE + RAM_SIZE - 4096, 4096));      /* last page of RAM */
    CHECK(!med_dma_ok(c, RAM_BASE + RAM_SIZE - 4096, 4097));     /* one byte past RAM */
    CHECK(!med_dma_ok(c, RAM_BASE - 4096, 4096));                /* below RAM */
    CHECK(med_dma_ok(c, RESV_BASE - 4096, 4096));                /* ends exactly where the reservation starts */
    CHECK(!med_dma_ok(c, RESV_BASE - 4096, 4097));               /* one byte into it */
    CHECK(!med_dma_ok(c, RESV_BASE + RESV_SIZE - 1, 4));         /* starts in its last byte */
    CHECK(med_dma_ok(c, RESV_BASE + RESV_SIZE, 4096));           /* first page after it */
    CHECK(!med_dma_ok(c, ~0ull - 4095, 4096 + 1));               /* wraps */
    CHECK(!med_dma_ok(c, ~0ull - 4095, 4096));                   /* ends at 2^64 */
}

#ifndef NVME_NO_WRITE
TEST(med_io_write_and_flush_in_a_write_build)
{
    static struct rig r;
    io_up(&r);
    nvme_med_set_window(&r.m, true, 100, 200);
    struct nvme_sqe s = io_sqe(0x01, 1, 150, 0, IO_DATA, 0);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_dev, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->wr, 0); /* counted at completion */
    fake_ans_complete(&r.f, 2, 0, 0);
    nvme_med_poll(&r.m, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->wr, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bytes, 4096);
    static const struct { u64 slba; u32 nlb; } out[] = {{99, 0}, {201, 0}, {200, 1}, {0, 0}, {~0ull, 0}};
    for (u32 i = 0; i < sizeof(out) / sizeof(out[0]); i++) {
        s = io_sqe(0x01, 2, out[i].slba, out[i].nlb, IO_DATA, out[i].nlb ? IO_DATA + 0x1000 : 0);
        io_run(&r, 1 + i, &s);
        CHECK_EQ(ST_SC(io_cqe(i + 1)), 0x80); /* slot 0 holds the completed write */
    }
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->refused, 5);
    s = io_sqe(0x00, 3, 0, 0, 0, 0); /* FLUSH of namespace 1 */
    io_run(&r, 10, &s);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(r.f.last_bytes, 0);
    s.nsid = 2;
    io_run(&r, 11, &s);
    CHECK_EQ(r.f.n_submit, 2);
}
#endif

#ifndef NVME_NO_WRITE
/* the info page advertises writing only for a window the boot check accepted: that is what obans reads to decide read-only */
TEST(med_info_write_flag_follows_the_window)
{
    static struct rig r;
    rig_up(&r);
    CHECK_EQ(r.m.info.flags, 0);
    nvme_med_set_window(&r.m, true, 100, 200);
    CHECK_EQ(r.m.info.flags, VANS_INFO_WRITE_ENABLED);
    CHECK_EQ(r.m.info.win_first, 100);
    CHECK_EQ(r.m.info.win_last, 200);
    nvme_med_set_window(&r.m, false, 0, 0);
    CHECK_EQ(r.m.info.flags, 0);
    CHECK_EQ(r.m.info.win_first, 0);
    CHECK_EQ(r.m.info.win_last, 0);
}

/* writes off (window refused): a WRITE that arrives anyway is refused, even when a window is still readable in the page, and never reaches the controller */
TEST(med_write_with_writes_off_is_refused)
{
    static struct rig r;
    io_up(&r);
    nvme_med_set_window(&r.m, true, 100, 200);
    r.m.info.flags &= ~VANS_INFO_WRITE_ENABLED;
    struct nvme_sqe s = io_sqe(0x01, 1, 150, 0, IO_DATA, 0);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(ST_SC(io_cqe(0)), 0x80); /* LBA Range, which obans never sees: it answers DATA PROTECT itself */
    CHECK_EQ(nvme_med_stats(&r.m)->refused, 1);
}

/* writes off: FLUSH completes GOOD, counted, with no hardware command; writes on: it is forwarded and not counted */
TEST(med_flush_is_forwarded_only_with_writes_on)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x00, 1, 0, 0, 0, 0);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(ST_SC(io_cqe(0)), 0);
    CHECK_EQ(ST_SCT(io_cqe(0)), 0);
    CHECK_EQ(io_cqe(0).cid, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->flush_dropped, 1);
    CHECK_EQ(r.m.inflight, 0);
    nvme_med_set_window(&r.m, true, 100, 200);
    s = io_sqe(0x00, 2, 0, 0, 0, 0);
    io_run(&r, 1, &s);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->flush_dropped, 1);
}
#endif

/* ---- GPT policy: refuse (default) and validate (Task N3b) ---- */

#ifndef NVME_NO_WRITE
#define GB 0xE8F5C24ull /* the fixture's backup array; the backup header is GB + 4 */
static struct gpt_raw gref, gtgt;
static struct gpt_view gview;
static struct med_gpt gst;
static struct wlog_map gmap;

/* A write rig over the fixture disk. The window is the Windows range, so every GPT LBA lies outside it. staging: the validate policy's state and overlay. */
static bool gpt_stage_read(void *ctx, u64 lba, u8 *out4k) { return med_gpt_read(ctx, lba, out4k); }
static const struct med_overlay_ops gov = {&gst, gpt_stage_read};
static void gpt_up(struct rig *r, bool staging)
{
    gfx_m5(&gref, &gview, false);
    gfx_m5(&gtgt, &gview, true);
    gmap = (struct wlog_map){.v = &gview, .raw = &gref, .nsze = NSZE, .win_first = GFX_WIN_FIRST, .win_last = GFX_WIN_LAST};
    med_gpt_init(&gst, &gref, (struct gpt_win){GFX_WIN_FIRST, GFX_WIN_LAST});
    want_wmap = &gmap;
    if (staging) {
        want_gpt = &gst;
        want_ov = &gov;
    }
    io_up(r);
    nvme_med_set_window(&r->m, true, GFX_WIN_FIRST, GFX_WIN_LAST);
}

/* the guest writes n blocks of raw to lba on guest slot tag, from IO_DATA, as one command */
static void gw(struct rig *r, u32 tag, u64 lba, u32 n, const struct gpt_raw *raw)
{
    u64 list[8];
    memcpy(ram + IO_DATA_OFF, raw->blk[gpt_raw_index(raw, lba)], 4096ull * n);
    for (u32 k = 1; k < n; k++)
        list[k - 1] = IO_DATA + 4096ull * k;
    list_put(IO_LIST_OFF, list, n > 1 ? n - 1 : 0);
    struct nvme_sqe s = io_sqe(0x01, 0x100 + tag, lba, n - 1, IO_DATA, n == 1 ? 0 : n == 2 ? IO_DATA + 4096 : IO_LIST);
    io_run(r, tag, &s);
}

#ifndef NVME_GPT_VALIDATE
TEST(med_gptpol_refuse_every_gpt_lba)
{
    static struct rig r;
    static const u64 lbas[11] = {0, 1, 2, 3, 4, 5, GB, GB + 1, GB + 2, GB + 3, GB + 4};
    gpt_up(&r, false);
    for (u32 i = 0; i < 11; i++) {
        gw(&r, i, lbas[i], 1, &gref);
        CHECK_EQ(ST_SC(io_cqe(i)), 0x80);
    }
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->refused, 11);
    CHECK_STR(logbuf[0], "nvme-wr: w lba=0x0 n=1 class=PMBR seq=1");
    CHECK_STR(logbuf[10], "nvme-wr: w lba=0xe8f5c28 n=1 class=BGPT-H seq=11");
}
#endif

#ifdef NVME_GPT_VALIDATE
/* the hardware finishes the step it was given last, with status field sf */
static void gpt_step_done(struct rig *r, u32 sf)
{
    static u64 now;
    fake_ans_complete(&r->f, r->f.last_tag, 0, sf);
    nvme_med_poll(&r->m, ++now);
}

/* the guest writes all of raw as four commands: primary header, primary array, backup array, backup header */
static void gw_table(struct rig *r, const struct gpt_raw *raw)
{
    gw(r, 0, 1, 1, raw);
    gw(r, 1, 2, 4, raw);
    gw(r, 2, GB, 4, raw);
    gw(r, 3, GB + 4, 1, raw);
}

/* a refused window takes the GPT forwarding with it: the guest's GPT write is refused, nothing is staged or sent */
TEST(med_gptpol_writes_off_refuses_the_gpt_write)
{
    static struct rig r;
    gpt_up(&r, true);
    CHECK(r.m.info.flags & VANS_INFO_GPT_FORWARD);
    nvme_med_set_window(&r.m, false, 0, 0);
    CHECK_EQ(r.m.info.flags, 0);
    gw(&r, 0, 1, 1, &gtgt);
    CHECK_EQ(ST_SC(io_cqe(0)), 0x80);
    CHECK_EQ(r.f.n_submit, 0);
}

TEST(med_gptpol_validate_commit_end_to_end)
{
    static struct rig r;
    static const struct { u32 op; u64 lba; u32 n; } want[6] = {{1, GB, 4}, {1, GB + 4, 1}, {0, 0, 0}, {1, 1, 5}, {0, 0, 0}, {2, 1, 5}};
    gpt_up(&r, true);
    CHECK(r.m.info.flags & VANS_INFO_GPT_FORWARD);
    gw_table(&r, &gtgt);
    for (u32 i = 0; i < 3; i++)
        CHECK_EQ(ST_SC(io_cqe(i)), 0); /* staged: GOOD with no hardware */
    CHECK_EQ(io_cqe(2).cid, 0x102);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(io_cqe(3).status, 0); /* the commit holds the last guest write */
    for (u32 i = 0; i < 6; i++) {
        CHECK_EQ(r.f.n_submit, i + 1);
        CHECK_EQ(r.f.sub[i].cdw0 & 0xFF, want[i].op);
        CHECK_EQ(r.f.sub[i].cdw10, (u32)want[i].lba);
        CHECK_EQ(r.f.sub[i].cdw12, want[i].n ? want[i].n - 1 : 0);
        if (i == 3) { /* the primary goes out as one 5-block write from EL2's page-aligned copy */
            CHECK_MEM(gpt_buf, gtgt.blk[1], 5 * 4096);
            CHECK_EQ(r.f.sub[i].prp1, RESV_BASE + 0x80000);
            CHECK_EQ(((u64 *)shadow)[(u64)(r.f.last_tag - VANS_HW_TAG_BASE) * 512], RESV_BASE + 0x80000 + 4096);
        }
        if (i == 5) /* the read-back: the disk now holds the new primary */
            memcpy(gpt_buf, gtgt.blk[1], 5 * 4096);
        CHECK_EQ(io_cqe(3).status, 0);
        gpt_step_done(&r, 0);
    }
    CHECK_EQ(ST_SC(io_cqe(3)), 0);
    CHECK_EQ(io_cqe(3).cid, 0x103);
    CHECK_EQ(r.f.n_submit, 6);
    CHECK_EQ(med_gpt_stats(&gst)->commits, 1);
    CHECK(logged("nvme-wr: gpt commit ok steps=6"));
}

TEST(med_gptpol_commit_hw_error_gets_internal_error)
{
    static struct rig r;
    gpt_up(&r, true);
    gw_table(&r, &gtgt);
    gpt_step_done(&r, 0x06);
    CHECK_EQ(ST_SC(io_cqe(3)), 0x06);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK(med_gpt_stats(&gst)->latched_off);
    CHECK(logged("nvme-wr: gpt latched off"));
    gw(&r, 4, 2, 1, &gref); /* nothing GPT is accepted any more */
    CHECK_EQ(ST_SC(io_cqe(4)), 0x80);
}

TEST(med_gptpol_readback_mismatch_gets_internal_error)
{
    static struct rig r;
    gpt_up(&r, true);
    gw_table(&r, &gtgt);
    for (u32 i = 0; i < 5; i++)
        gpt_step_done(&r, 0);
    memcpy(gpt_buf, gtgt.blk[1], 5 * 4096); /* the read-back returns the table with its last byte wrong */
    gpt_buf[5 * 4096 - 1] ^= 1;
    gpt_step_done(&r, 0);
    CHECK_EQ(ST_SC(io_cqe(3)), 0x06);
    CHECK(logged("nvme-wr: gpt READBACK MISMATCH"));
    CHECK(logged("nvme-wr: gpt latched off"));
    CHECK(med_gpt_stats(&gst)->latched_off);
}

TEST(med_gptpol_second_gpt_write_during_commit_is_busy)
{
    static struct rig r;
    static u8 before[4096];
    gpt_up(&r, true);
    gw_table(&r, &gtgt);
    memcpy(before, gpt_buf, sizeof(before)); /* the running step's source */
    gw(&r, 4, 2, 1, &gref);
    CHECK_EQ(ST_SC(io_cqe(3)), 0x80); /* the held write 3 has no CQE yet, so this is the next entry */
    CHECK(logged("nvme-wr: gpt refused busy"));
    CHECK_MEM(gpt_buf, before, sizeof(before));
    CHECK_EQ(r.f.n_submit, 1);
}

TEST(med_gptpol_reset_mid_commit_latches_and_orphans_the_step)
{
    static struct rig r;
    gpt_up(&r, true);
    gw_table(&r, &gtgt);
    wr32(&r, VANS_CC, 0);
    CHECK(med_gpt_stats(&gst)->latched_off);
    CHECK(logged("nvme-wr: gpt latched off"));
    CHECK(nvme_med_busy(&r.m)); /* the hardware still owns the step */
    CHECK_EQ(__builtin_popcount(rd32(&r, VANS_ORPHAN_MASK)), 1); /* the step is an orphan the guest driver (obans) must wait for: its tag is not released early */
    gpt_step_done(&r, 0);
    CHECK_EQ(rd32(&r, VANS_ORPHAN_MASK), 0); /* reaped */
    CHECK(!nvme_med_busy(&r.m));
    CHECK_EQ(r.f.n_submit, 1); /* no next step */
    CHECK_EQ(io_cqe(3).status, 0); /* and no CQE for the held write */
}

TEST(med_gptpol_validate_refused_logs_diff)
{
    static struct rig r;
    static struct gpt_raw bad;
    gpt_up(&r, true);
    bad = gtgt;
    bad.blk[2][0] ^= 0xFF; /* an Apple entry's type GUID, in both copies */
    bad.blk[6][0] ^= 0xFF;
    gfx_recrc(&bad);
    gw_table(&r, &bad);
    CHECK_EQ(ST_SC(io_cqe(3)), 0x80);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK(logged("nvme-wr: gpt refused apple-slot 0"));
    CHECK(logged("nvme-wr: gpt slot 0 field type"));
}

TEST(med_gptpol_validate_mixed_refused)
{
    static struct rig r;
    gpt_up(&r, true);
    gw(&r, 0, 5, 2, &gref); /* LBA 5 is the last primary array block, 6 is not a GPT LBA */
    CHECK_EQ(ST_SC(io_cqe(0)), 0x80);
    CHECK_EQ(r.f.n_submit, 0);
}

/* a READ of LBA 1-3 at a 512-byte page offset; the hardware's bytes are the reference blocks, 0xD2 for LBA 2 */
static void read_1_3(struct rig *r, u32 tag)
{
    u64 list[3] = {IO_DATA + 4096, IO_DATA + 8192, IO_DATA + 12288};
    list_put(IO_LIST_OFF, list, 3);
    struct nvme_sqe s = io_sqe(0x02, 0x200 + tag, 1, 2, IO_DATA + 512, IO_LIST);
    io_run(r, tag, &s);
    memcpy(ram + IO_DATA_OFF + 512, gref.blk[1], 4096); /* what the hardware DMAs */
    memset(ram + IO_DATA_OFF + 512 + 4096, 0xD2, 4096);
    memcpy(ram + IO_DATA_OFF + 512 + 8192, gref.blk[3], 4096);
    gpt_step_done(r, 0);
}

TEST(med_gptpol_read_staged_block)
{
    static struct rig r;
    gpt_up(&r, true);
    memset(gtgt.blk[2], 0x5A, 4096);
    gw(&r, 0, 2, 1, &gtgt); /* the primary array's first block, staged */
    CHECK_EQ(ST_SC(io_cqe(0)), 0);
    read_1_3(&r, 1);
    CHECK_EQ(ST_SC(io_cqe(1)), 0);
    CHECK_MEM(ram + IO_DATA_OFF + 512, gref.blk[1], 4096);
    CHECK_EQ(ram[IO_DATA_OFF + 512 + 4096], 0x5A); /* the staged block, over the hardware's */
    CHECK_EQ(ram[IO_DATA_OFF + 512 + 8191], 0x5A);
    CHECK_MEM(ram + IO_DATA_OFF + 512 + 8192, gref.blk[3], 4096);
}

TEST(med_gptpol_flush_reverts)
{
    static struct rig r;
    gpt_up(&r, true);
    memset(gtgt.blk[2], 0x5A, 4096);
    gw(&r, 0, 2, 1, &gtgt);
    struct nvme_sqe f = io_sqe(0x00, 7, 0, 0, 0, 0);
    io_run(&r, 1, &f); /* the guest's FLUSH ends the open transaction and goes on to the hardware */
    CHECK_EQ(r.f.n_submit, 1);
    gpt_step_done(&r, 0);
    CHECK(logged("nvme-wr: gpt revert flush"));
    read_1_3(&r, 2);
    CHECK_EQ(ram[IO_DATA_OFF + 512 + 4096], 0xD2);
}
#endif
#endif

/* ---- completion walk, guest CQ, SPI level, vANS reset ---- */

#define CQ2_OFF 0x50000ull /* a second pair of IO queues, for "new queues at other addresses" */
#define SQ2_OFF 0x52000ull

static u32 poll_at(struct rig *r, u64 us) { return nvme_med_poll(&r->m, us); }
static void io_head(struct rig *r, u32 v) { wr32(r, VANS_DB_IOCQ, v); }
static struct nvme_cqe io_cqe_at(u64 cq_off, u32 idx)
{
    struct nvme_cqe c;
    memcpy(&c, ram + cq_off + 16 * idx, sizeof(c));
    return c;
}
/* one READ of one page on guest tag t with guest CID cid, rung */
static void io_read(struct rig *r, u32 t, u32 cid)
{
    struct nvme_sqe s = io_sqe(0x02, cid, t, 0, IO_DATA, 0);
    io_run(r, t, &s);
}

/* every hardware tag live (orphans of a forgotten queue hold 28 of them, 4 are free): the fifth command of the new queue waits as a raw copy, is
 * not re-read from the guest, and goes out checked, on the tag that came back, when the hardware answers an orphan */
TEST(med_io_no_free_hw_tag_parks_the_checked_copy)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 28; t++)
        io_read(&r, t, t);
    wr32(&r, VANS_CC, 0);
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    for (u32 t = 0; t < 4; t++) {
        struct nvme_sqe s = io_sqe(0x02, 0x30 + t, 1, 0, IO_DATA, 0);
        memcpy(ram + SQ2_OFF + 64 * t, &s, sizeof(s));
        wr32(&r, VANS_LINEAR_IOSQ_DB, t);
    }
    CHECK_EQ(r.f.n_submit, 32);
    struct nvme_sqe s = io_sqe(0x02, 0x21, 40, 0, IO_DATA, 0);
    memcpy(ram + SQ2_OFF + 64 * 4, &s, sizeof(s));
    wr32(&r, VANS_LINEAR_IOSQ_DB, 4);
    CHECK_EQ(r.f.n_submit, 32);
    CHECK(nvme_med_busy(&r.m));
    CHECK_EQ(r.m.deferred_mask, 1u << 4);
    struct nvme_sqe evil = io_sqe(0x01, 0x21, 0, 0, RESV_BASE, 0);
    memcpy(ram + SQ2_OFF + 64 * 4, &evil, sizeof(evil));
    wr32(&r, VANS_LINEAR_IOSQ_DB, 4); /* parked is in flight */
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 1);
    fake_ans_complete(&r.f, 9, 0, 0); /* an orphan comes back */
    poll_at(&r, 1);
    CHECK_EQ(r.f.n_submit, 33);
    CHECK_EQ(r.f.last_tag, 9);
    CHECK_EQ(r.f.last_sqe.cdw0 & 0xFF, 0x02);
    CHECK_EQ(r.f.last_sqe.cdw10, 40);
    CHECK_EQ(r.f.last_sqe.prp1, IO_DATA);
    CHECK_EQ(r.m.deferred_mask, 0);
    poll_at(&r, 2);
    CHECK_EQ(r.f.n_submit, 33); /* nothing parked any more */
}

/* the PRP list of a command is copied into the shadow page of its own hardware tag, so the list an orphan may still be fetching (another tag) stays */
TEST(med_io_orphan_shadow_page_is_never_reused)
{
    static struct rig r;
    u64 first[3] = {IO_DATA + 0x1000, IO_DATA + 0x2000, IO_DATA + 0x3000};
    u64 second[3] = {IO_DATA + 0x4000, IO_DATA + 0x5000, IO_DATA + 0x6000};
    u8 before[24];
    io_up(&r);
    list_put(IO_LIST_OFF, first, 3);
    struct nvme_sqe s = io_sqe(0x02, 0x55, 1, 3, IO_DATA, IO_LIST);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.last_tag, 2);
    CHECK_MEM(shadow, first, 24);
    memcpy(before, shadow, 24);
    wr32(&r, VANS_CC, 0); /* the command is an orphan now: the hardware may fetch its list from shadow page 0 */
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    list_put(IO_LIST_OFF, second, 3);
    memcpy(ram + SQ2_OFF, &s, sizeof(s)); /* the same slot 0 of the new queue */
    wr32(&r, VANS_LINEAR_IOSQ_DB, 0);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(r.f.last_tag, 3); /* the least recently freed tag, not the orphan's */
    CHECK_MEM(shadow, before, 24);
    CHECK_MEM(shadow + 4096, second, 24);
    CHECK_EQ(r.f.last_sqe.prp2, RESV_BASE + 4096); /* the hardware list is the page of its own tag */
}

TEST(med_poll_posts_cqe_and_raises_spi)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 3, 0x1234);
    CHECK_EQ(r.f.spi_level, 0);
    CHECK(fake_ans_complete(&r.f, 2, 0xABCD, 0)); /* slot 3 runs as the first hardware tag, 2 */
    CHECK_EQ(poll_at(&r, 10), 1);
    struct nvme_cqe c = io_cqe(0);
    CHECK_EQ(c.cid, 0x1234);
    CHECK_EQ(c.dw0, 0xABCD);
    CHECK_EQ(c.sqid, 1);
    CHECK_EQ(c.sqhd, 0);
    CHECK_EQ(ST_PHASE(c), 1);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_EQ(r.f.spi_level, 1);
    CHECK_EQ(r.m.inflight, 0);
    CHECK(!nvme_med_busy(&r.m));
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bytes, 4096);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 0);
    u32 calls = r.f.spi_calls;
    CHECK_EQ(poll_at(&r, 11), 0); /* nothing more to reap */
    CHECK_EQ(r.f.spi_calls, calls);
}

TEST(med_poll_carries_hardware_status_and_counts_only_good_reads)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 0x10);
    CHECK(fake_ans_complete(&r.f, 2, 0, (1u << 14) | 0x0281)); /* DNR, SCT 2, SC 0x81 */
    poll_at(&r, 1);
    struct nvme_cqe c = io_cqe(0);
    CHECK_EQ(c.status >> 1, (1u << 14) | 0x0281);
    CHECK_EQ(ST_PHASE(c), 1); /* the guest's phase, not the hardware's */
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->bytes, 0);
    CHECK_EQ(r.m.inflight, 0);
}

TEST(med_cq_head_drops_spi)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 1);
    io_read(&r, 1, 2);
    fake_ans_complete(&r.f, 2, 0, 0);
    fake_ans_complete(&r.f, 3, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.f.spi_level, 1);
    io_head(&r, 1);
    CHECK_EQ(r.f.spi_level, 1); /* one entry left */
    io_head(&r, 32);            /* v < depth: refused, counted, nothing moves */
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
    CHECK_EQ(r.f.spi_level, 1);
    io_head(&r, 2);
    CHECK_EQ(r.f.spi_level, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
}

TEST(med_irq_counters_batch_of_three)
{
    static struct rig r;
    io_up(&r);
    u64 up0 = nvme_med_stats(&r.m)->irq_up, down0 = nvme_med_stats(&r.m)->irq_down; /* the admin creates moved the line too */
    for (u32 t = 0; t < 3; t++)
        io_read(&r, t, 0x10 + t);
    for (u32 t = 0; t < 3; t++)
        fake_ans_complete(&r.f, 2 + t, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->inflight_max, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->cqes, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->irq_up - up0, 1); /* one rise for the batch, not one per CQE */
    io_head(&r, 3);                            /* the whole batch consumed: the line falls once */
    CHECK_EQ(nvme_med_stats(&r.m)->irq_down - down0, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->head_low, 0); /* the head moved with the line up: an interrupt pickup */
}

TEST(med_cq_without_ien_never_raises_the_line)
{
    static struct rig r;
    adm_up(&r);
    CHECK_EQ(ST_SC(create_cq(&r, 1, GQ, 1, QCQ_OFF)), 0); /* PC only */
    CHECK_EQ(ST_SC(create_sq(&r, 1, GQ, 1, 1, QSQ_OFF)), 0);
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(io_cqe(0).cid, 1);
    CHECK_EQ(r.f.spi_level, 0);
    io_head(&r, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->head_low, 1); /* a polled pickup */
}

TEST(med_intms_holds_the_line_down_until_intmc)
{
    static struct rig r;
    io_up(&r);
    wr32(&r, VANS_INTMS, 1);
    CHECK_EQ(rd32(&r, VANS_INTMS), 1);
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.f.spi_level, 0); /* the CQE is there, the line is masked */
    wr32(&r, VANS_INTMC, 1);
    CHECK_EQ(r.f.spi_level, 1); /* unmasked with a CQE waiting: the level rises again */
    io_head(&r, 1);
    CHECK_EQ(r.f.spi_level, 0);
    wr32(&r, VANS_INTMS, 1);
    wr32(&r, VANS_CC, 0); /* a controller reset clears the mask */
    CHECK_EQ(rd32(&r, VANS_INTMS), 0);
}

TEST(med_delete_io_cq_drops_the_line_its_entries_held_up)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.f.spi_level, 1); /* one CQE the guest never consumed */
    CHECK_EQ(ST_SC(adm_q(&r, 0x00, 1, 0, 0)), 0); /* Delete IO SQ */
    CHECK_EQ(r.f.spi_level, 1);
    CHECK_EQ(ST_SC(adm_q(&r, 0x04, 1, 0, 0)), 0); /* Delete IO CQ with the CQE still in it */
    CHECK_EQ(r.f.spi_level, 0);
    CHECK_EQ(ST_SC(create_cq(&r, 1, GQ, 3, QCQ_OFF)), 0); /* the new CQ starts empty, the line stays down */
    CHECK_EQ(r.f.spi_level, 0);
}

TEST(med_spi_level_is_the_or_of_both_cqs)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe a = sqe_of(0xFF, 0x50, 0);
    put_sqe(&a, 0);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0); /* an admin CQE nobody consumed */
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.f.spi_level, 1);
    io_head(&r, 1); /* IO CQ empty, admin CQ not */
    CHECK_EQ(r.f.spi_level, 1);
    wr32(&r, VANS_DB_ACQ, 1);
    CHECK_EQ(r.f.spi_level, 0);
    /* the other order: admin consumed first, the IO CQE keeps the line up */
    io_read(&r, 1, 2);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0);
    fake_ans_complete(&r.f, 3, 0, 0);
    poll_at(&r, 2);
    wr32(&r, VANS_DB_ACQ, 0);
    CHECK_EQ(r.f.spi_level, 1);
    io_head(&r, 2);
    CHECK_EQ(r.f.spi_level, 0);
}

TEST(med_cq_phase_wrap_28)
{
    static struct rig r;
    io_up(&r);
    for (u32 i = 0; i < 70; i++) {
        u32 t = i % 28;
        io_read(&r, t, 0x100 + i);
        CHECK(fake_ans_complete(&r.f, r.f.last_tag, i, 0));
        CHECK_EQ(poll_at(&r, i), 1);
        struct nvme_cqe c = io_cqe(i % 28);
        CHECK_EQ(c.cid, 0x100 + i);
        CHECK_EQ(c.dw0, i);
        CHECK_EQ(ST_PHASE(c), (i / 28) % 2 == 0 ? 1 : 0); /* flips at 28 and 56 */
        io_head(&r, (i + 1) % 28);
    }
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 70);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 0);
    CHECK_EQ(r.f.n_submit, 70);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(r.f.spi_level, 0);
}

TEST(med_cq_full_holds_completion)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 28; t++)
        io_read(&r, t, 0x200 + t);
    for (u32 t = 0; t < 28; t++)
        fake_ans_complete(&r.f, t + 2, 0, 0);
    CHECK_EQ(poll_at(&r, 5), 28);
    for (u32 i = 0; i < 27; i++)
        CHECK_EQ(io_cqe(i).cid, 0x200 + i);
    CHECK_EQ(io_cqe(27).status, 0); /* the 28th waits */
    CHECK_EQ(r.m.done_mask, 1u << 27);
    CHECK_EQ(r.m.inflight, 1u << 27);
    CHECK_EQ(r.f.spi_level, 1);
    wr32(&r, VANS_LINEAR_IOSQ_DB, 27); /* its tag is not free yet */
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 1);
    io_head(&r, 1);
    CHECK_EQ(io_cqe(27).cid, 0x200 + 27);
    CHECK_EQ(ST_PHASE(io_cqe(27)), 1);
    CHECK_EQ(io_cqe(0).cid, 0x200); /* never overwritten */
    CHECK_EQ(r.m.done_mask, 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(r.m.iocq_tail, 0);
    io_head(&r, 2);
    CHECK_EQ(io_cqe(27).cid, 0x200 + 27); /* and not posted twice */
    CHECK_EQ(io_cqe(0).cid, 0x200);
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 28);
}

TEST(med_cq_full_holds_an_error_completion_too)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 27; t++) { /* 27 refused commands fill the CQ without the hardware */
        struct nvme_sqe s = io_sqe(0x02, 0x300 + t, 0, 0, RESV_BASE, 0);
        io_run(&r, t, &s);
    }
    struct nvme_sqe s = io_sqe(0x02, 0x300 + 27, 0, 0, RESV_BASE, 0);
    io_run(&r, 27, &s);
    CHECK_EQ(io_cqe(27).status, 0);
    CHECK_EQ(r.m.done_mask, 1u << 27);
    io_head(&r, 3);
    CHECK_EQ(io_cqe(27).cid, 0x300 + 27);
    CHECK_EQ(ST_SC(io_cqe(27)), 0x02);
    CHECK_EQ(r.m.inflight, 0);
}

TEST(med_reset_inflight_completion_dropped)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 1);
    io_read(&r, 1, 2);
    io_read(&r, 2, 3);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 1, 0);
    CHECK_EQ(r.f.spi_level, 0);
    CHECK(nvme_med_busy(&r.m)); /* the hardware still owns three tags */
    readmin(&r);
    struct nvme_cqe c = create_cq(&r, 1, GQ, 1, CQ2_OFF);
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    CHECK_EQ(ST_SC(c), 0);
    fake_ans_complete(&r.f, 2, 0, 0);
    fake_ans_complete(&r.f, 3, 0, 0);
    fake_ans_complete(&r.f, 4, 0, 0);
    CHECK_EQ(poll_at(&r, 9), 3);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 3);
    for (u32 i = 0; i < 3; i++) {
        CHECK_EQ(io_cqe_at(QCQ_OFF, i).status, 0);
        CHECK_EQ(io_cqe_at(CQ2_OFF, i).status, 0);
    }
    CHECK_EQ(r.f.spi_level, 0);
    CHECK_EQ(r.m.orphan, 0);
    CHECK(!nvme_med_busy(&r.m));
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 0); /* nothing the guest could see completed */
}

TEST(med_reset_tag_not_reused_before_completion)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 4, 0x41);
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(r.f.last_tag, 2);
    wr32(&r, VANS_CC, 0);
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    struct nvme_sqe s = io_sqe(0x02, 0x99, 77, 0, IO_DATA, 0);
    memcpy(ram + SQ2_OFF + 64 * 4, &s, sizeof(s));
    wr32(&r, VANS_LINEAR_IOSQ_DB, 4);
    CHECK_EQ(r.f.n_submit, 2); /* hardware tag 2 is still the old command's: the new one runs on the next tag of the free list */
    CHECK_EQ(r.f.last_tag, 3);
    CHECK_EQ(r.f.last_sqe.cdw10, 77);
    fake_ans_complete(&r.f, 2, 0, 0); /* the orphan comes back: consumed, nothing is sent for it */
    poll_at(&r, 2);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(io_cqe_at(CQ2_OFF, 0).status, 0); /* the orphan's CQE went nowhere */
    CHECK_EQ(r.m.orphan, 0);
    fake_ans_complete(&r.f, 3, 0, 0);          /* the new command's own completion */
    poll_at(&r, 3);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(io_cqe_at(CQ2_OFF, 0).cid, 0x99);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(r.m.inflight, 0);
}

TEST(med_reset_drops_a_parked_command_and_a_held_completion)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 28; t++)
        io_read(&r, t, 1 + t);
    wr32(&r, VANS_CC, 0); /* 28 orphans, 4 free tags */
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    for (u32 t = 0; t < 5; t++) {
        struct nvme_sqe s = io_sqe(0x02, 0x99, 77, 0, IO_DATA, 0);
        memcpy(ram + SQ2_OFF + 64 * t, &s, sizeof(s));
        wr32(&r, VANS_LINEAR_IOSQ_DB, t);
    }
    CHECK_EQ(r.f.n_submit, 32);
    CHECK_EQ(r.m.deferred_mask, 1u << 4); /* the fifth waits: no hardware tag is free */
    wr32(&r, VANS_CC, 0);                 /* the guest resets again: the parked command is forgotten */
    CHECK_EQ(r.m.deferred_mask, 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(__builtin_popcount(r.m.orphan), 32); /* every tag still belongs to a command the hardware has not answered */
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 4);
    CHECK_EQ(r.f.n_submit, 32);           /* the dropped command is never sent */
    CHECK_EQ(__builtin_popcount(r.m.orphan), 31);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
}

TEST(med_reset_drops_held_completions_without_orphans)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 28; t++) {
        io_read(&r, t, t);
        fake_ans_complete(&r.f, t + 2, 0, 0);
    }
    poll_at(&r, 1);
    CHECK_EQ(r.m.done_mask, 1u << 27);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(r.m.done_mask, 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(r.m.orphan, 0); /* the hardware had finished it */
    CHECK(!nvme_med_busy(&r.m));
}

TEST(med_delete_io_sq_with_tags_in_flight_resets_the_controller)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 6, 0x66);
    struct nvme_sqe s = sqe_of(0x00, 0x11, 1); /* Delete IO SQ 1 */
    put_sqe(&s, 0);
    u32 gw = r.f.gwrite;
    wr32(&r, VANS_LINEAR_ASQ_DB, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 1, 0);
    CHECK_EQ(r.f.spi_level, 0);
    CHECK_EQ(r.f.gwrite, gw); /* no completion written: the admin queue is gone */
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(r.m.orphan, 1u << 0); /* the first command ran on hardware tag 2 */
    CHECK_EQ(rd32(&r, VANS_CC) & 1, 0);
    CHECK(!r.m.iosq_on);
}

/* the guest reads the orphans of its own reset: one bit per hardware tag still out, 0 when the hardware has answered all; a write changes nothing */
TEST(med_orphan_mask_register)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 3; t++)
        io_read(&r, t, 0x70 + t);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(rd32(&r, VANS_ORPHAN_MASK), 0x7);
    CHECK(fake_ans_complete(&r.f, 2, 0, 0));
    CHECK(fake_ans_complete(&r.f, 3, 0, 0));
    poll_at(&r, 1);
    CHECK_EQ(rd32(&r, VANS_ORPHAN_MASK), 0x4);
    wr32(&r, VANS_ORPHAN_MASK, 0xFFFFFFFF);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
    CHECK_EQ(rd32(&r, VANS_ORPHAN_MASK), 0x4);
    CHECK(fake_ans_complete(&r.f, 4, 0, 0));
    poll_at(&r, 2);
    CHECK_EQ(rd32(&r, VANS_ORPHAN_MASK), 0);
}

/* a guest reset with commands out at the real controller leaves the mediator alive: no CFS, no dead latch, the tags are quarantined and a late completion frees
 * its tag and goes nowhere */
TEST(med_guest_reset_with_commands_out_does_not_kill_the_mediator)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 3; t++)
        io_read(&r, t, 0x70 + t);
    wr32(&r, VANS_CC, 0);
    CHECK(!nvme_med_is_dead(&r.m));
    CHECK_EQ(rd32(&r, VANS_CSTS), 0);
    CHECK_EQ(nvme_med_stats(&r.m)->dead_why, 0);
    CHECK_EQ(r.m.orphan, 0x7);
    CHECK_EQ(r.m.pool.live, 0x7); /* quarantined: not handed out again */
    fake_ans_complete(&r.f, 3, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.m.orphan, 0x5);
    CHECK_EQ(r.m.pool.live, 0x5);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->cqes, 0); /* discarded */
}

/* an orphan the real controller never answers: alive for CAP.TO (20 s), dead for the boot after it, with its reason; an orphan answered in time kills nothing */
TEST(med_orphan_unanswered_for_cap_to_fails_the_disk)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 0x70);
    io_read(&r, 1, 0x71);
    wr32(&r, VANS_CC, 0);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1000000);
    CHECK_EQ(r.m.orphan, 0x2);
    poll_at(&r, 19999999);
    CHECK(!nvme_med_is_dead(&r.m));
    poll_at(&r, 20000001);
    CHECK(nvme_med_is_dead(&r.m));
    CHECK_EQ(nvme_med_stats(&r.m)->dead_why, 6);
    CHECK((rd32(&r, VANS_CSTS) & 2) != 0);
}

#ifndef NVME_NO_WRITE
/* the mediator's clock for the reset drain: 1 ms per read; the real completion of hardware tag fire_tag arrives at the fire_at-th read (0: never) */
static struct rig *drain_rig;
static u32 drain_reads, drain_fire_at, drain_fire_tag;
static u64 drain_clock(void *ctx)
{
    (void)ctx;
    if (++drain_reads == drain_fire_at)
        fake_ans_complete(&drain_rig->f, drain_fire_tag, 0, 0);
    return 1000ull * drain_reads;
}
static void drain_rig_up(struct rig *r, u32 fire_at)
{
    io_up(r);
    nvme_med_set_window(&r->m, true, 100, 200); /* the write flag comes only from an accepted window (a no-op on a NO_WRITE build) */
    r->m.g.now_us = drain_clock;
    drain_rig = r, drain_reads = 0, drain_fire_at = fire_at, drain_fire_tag = 2;
}

/* a reset with a WRITE out is not acknowledged before the real completion, which the guest never sees as a success; the retry of the same write is accepted after it */
TEST(med_reset_waits_for_the_orphaned_write_then_accepts_its_retry)
{
    static struct rig r;
    drain_rig_up(&r, 5);
    struct nvme_sqe s = io_sqe(0x01, 0x31, 150, 0, IO_DATA, 0);
    io_run(&r, 0, &s);
    wr32(&r, VANS_CC, 0);
    CHECK(!nvme_med_is_dead(&r.m));
    CHECK_EQ(rd32(&r, VANS_CSTS), 0);                 /* acknowledged ... */
    CHECK_EQ(r.m.orphan, 0);                          /* ... only after the hardware answered */
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->wr, 0);            /* not counted, not shown: a command the guest has to retry */
    CHECK_EQ(nvme_med_stats(&r.m)->cqes, 0);
    wr32(&r, VANS_CC, 0);
    readmin(&r);
    create_cq(&r, 1, GQ, 3, QCQ_OFF);
    create_sq(&r, 1, GQ, 1, 1, QSQ_OFF);
    io_run(&r, 0, &s);
    CHECK_EQ(r.f.n_submit, 2);
    CHECK_EQ(r.f.last_sqe.cdw10, 150);
    CHECK_EQ(r.f.last_dev, 1);
}

/* a FLUSH out at the reset that the hardware does not answer in the bound: the disk is failed for this boot, one log line, nothing more reaches the hardware */
TEST(med_reset_with_an_unanswered_flush_fails_the_disk_closed)
{
    static struct rig r;
    drain_rig_up(&r, 0);
    struct nvme_sqe s = io_sqe(0x00, 0x32, 0, 0, 0, 0);
    io_run(&r, 0, &s);
    wr32(&r, VANS_CC, 0);
    CHECK(nvme_med_is_dead(&r.m));
    CHECK_EQ(nvme_med_stats(&r.m)->dead_why, 5);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2); /* CFS, not ready */
    CHECK(logged("nvme-wr: a write orphaned by a guest reset"));
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2); /* a re-enable does not bring it back */
    CHECK_EQ(r.f.n_submit, 1);
}
#endif

TEST(med_admin_register_write_while_enabled_resets)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 1, 5);
    wr32(&r, VANS_ASQ, (u32)(RAM_BASE + 0x8000));
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 1, 0);
    CHECK_EQ(rd32(&r, VANS_CC) & 1, 0);
    CHECK_EQ(rd32(&r, VANS_ASQ), (u32)(RAM_BASE + 0x8000)); /* the guest is reprogramming: the value is latched */
    CHECK_EQ(r.m.orphan, 1u << 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 0);
    /* AQA and ACQ trigger it too, and only while EN = 1 */
    rig_up(&r);
    prog_admin(&r, RAM_BASE + ASQ_OFF, RAM_BASE + ACQ_OFF);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 0);
    wr32(&r, VANS_CC, 1);
    wr32(&r, VANS_AQA, 0x00010001);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 1);
    wr32(&r, VANS_CC, 1);
    wr32(&r, VANS_ACQ + 4, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->resets, 2);
}

TEST(med_poll_latency_updates_maxlat)
{
    static struct rig r;
    io_up(&r);
    poll_at(&r, 1000); /* the exit-time poll stamps the trap */
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 1250);
    CHECK_EQ(nvme_med_stats(&r.m)->maxlat_us, 250);
    io_head(&r, 1);
    io_read(&r, 1, 2);
    fake_ans_complete(&r.f, 3, 0, 0);
    poll_at(&r, 1350); /* the second command was stamped at 1250, 100 us: the maximum stays */
    CHECK_EQ(nvme_med_stats(&r.m)->maxlat_us, 250);
}

/* G4 run 1: maxlat=55172932us. The glue polls only while a tag is in flight, so the first doorbell of a quiet controller was stamped with the
 * time of the last poll (0 at boot) and the first completion measured the whole uptime. The glue now gives the mediator its clock. */
static u64 test_clock_us;
static u64 test_clock(void *ctx)
{
    (void)ctx;
    return test_clock_us;
}

TEST(med_doorbell_is_stamped_with_the_trap_clock)
{
    static struct rig r;
    io_up(&r);
    r.m.g.now_us = test_clock;
    test_clock_us = 55000000; /* 55 s of uptime, nothing polled since the controller came up */
    io_read(&r, 0, 1);
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 55000120);
    CHECK_EQ(nvme_med_stats(&r.m)->maxlat_us, 120);
}

/* `monitor nvme` has to show in one read whether the guest ever has two commands out: the in-flight count at each doorbell, the gap between doorbells, doorbell to CQE */
TEST(med_doorbell_pattern_stats)
{
    static struct rig r;
    const struct nvme_med_stats *st;
    io_up(&r);
    st = nvme_med_stats(&r.m);
    r.m.g.now_us = test_clock;
    u64 n0 = st->db_n;
    test_clock_us = 1000000;
    io_read(&r, 0, 1);
    test_clock_us = 1000100;
    io_read(&r, 1, 2);
    test_clock_us = 1000400;
    io_read(&r, 2, 3);
    CHECK_EQ(st->db_n - n0, 3);
    CHECK_EQ(st->inflight_max, 3);
    CHECK_EQ(st->db_hist[0], 1); /* 1 in flight */
    CHECK_EQ(st->db_hist[1], 1); /* 2 */
    CHECK_EQ(st->db_hist[2], 1); /* 3-4 */
    CHECK_EQ(st->db_gap_min_us, 100);
    CHECK_EQ(st->db_gap_n, 2);
    CHECK_EQ(st->db_gap_sum_us, 400);
    for (u32 t = 0; t < 3; t++)
        fake_ans_complete(&r.f, 2 + t, 0, 0);
    poll_at(&r, 1000500);
    CHECK_EQ(st->lat_n, 3);
    CHECK_EQ(st->lat_sum_us, 500 + 400 + 100);
}

/* An SError from the guest right after EL2 touched the real ANS: the coprocessor is taken out of service, every guest tag completes with an error. */
TEST(med_serr_after_a_hardware_touch_kills_the_controller)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 7);
    CHECK(!nvme_med_serr(&r.m, 0x2f, 0));      /* no breadcrumb: nothing of ours touched the hardware, the SError is not ours to absorb */
    CHECK(!nvme_med_serr(&r.m, 0x24, 0x10001)); /* not an SError */
    CHECK_EQ(nvme_med_stats(&r.m)->serr, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->serr_hw, 0);
    CHECK((rd32(&r, VANS_CSTS) & 2) == 0);
    CHECK(nvme_med_serr(&r.m, 0x2f, 0x10003)); /* submit (1), hardware tag 3 */
    CHECK_EQ(nvme_med_stats(&r.m)->serr, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->serr_hw, 0x10003); /* the access the SError is blamed on is kept for `monitor nvme` */
    CHECK((rd32(&r, VANS_CSTS) & 2) != 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(io_cqe_at(QCQ_OFF, 0).cid, 7);
    CHECK_EQ(ST_SC(io_cqe_at(QCQ_OFF, 0)), 6); /* Internal Error */
    CHECK(r.m.orphan & 1);                     /* the hardware tag may still complete: never handed out again */
}

/* The coprocessor can fault more than one guest-visible access: an SError taken after the first was absorbed (the mediator is already dead and
 * hw-off) is also absorbed, counted separately, as long as a hardware breadcrumb of that core or the grace window after the first one says it is the same
 * incident. An SError with neither, and one that comes before any absorbed SError, is still not ours. */
TEST(med_late_serr_after_the_first_is_absorbed_and_counted)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 7);
    CHECK(!nvme_med_serr_late(&r.m, 0x2f, 0x20000, true)); /* no SError absorbed yet: the first one goes through nvme_med_serr, not this */
    CHECK(nvme_med_serr(&r.m, 0x2f, 0x10003));
    CHECK(nvme_med_serr_late(&r.m, 0x2f, 0x20000, false));  /* a core whose last exit touched the hardware */
    CHECK(nvme_med_serr_late(&r.m, 0x2f, 0, true));         /* a core with no crumb, inside the grace window of the first */
    CHECK(!nvme_med_serr_late(&r.m, 0x2f, 0, false));       /* neither: the guest's or the machine's */
    CHECK(!nvme_med_serr_late(&r.m, 0x24, 0x20000, true));  /* not an SError */
    CHECK_EQ(nvme_med_stats(&r.m)->serr, 1);                /* the first stays the only blamed one */
    CHECK_EQ(nvme_med_stats(&r.m)->serr_hw, 0x10003);
    CHECK_EQ(nvme_med_stats(&r.m)->serr_late, 2);
}

/* The record of the first absorbed SError: ages of the hardware events in microseconds (24 ticks per us), NEVER for an event that did not happen,
 * 0 for a stamp that is not older than now, saturation instead of a wrap, the PMGR words as read. */
TEST(serr_record_ages_and_gaps)
{
    const u64 now = 24ull * 1000000;
    struct nvme_hw_trace t = {.t_init = now - 24 * 30000, .t_op = now - 24 * 3, .t_submit = now - 24 * 3, .t_prev_submit = now - 24 * 6000, .t_reap = now - 24 * 5000,
                              .t_drain = 0, .n_submit = 4, .n_reap = 3, .n_drain = 17, .op = NVME_HWOP_SQ_DB, .tag = 5, .ps_init = {0xf0, NVME_SERR_NEVER}};
    const u32 now_ps[2] = {0x0f0, 0x2f0};
    struct nvme_serr_rec r = {0};

    nvme_serr_rec_build(&r, &t, now, 24, now_ps);
    CHECK_EQ(r.op, NVME_HWOP_SQ_DB);
    CHECK_EQ(r.tag, 5);
    CHECK_EQ(r.n_submit, 4);
    CHECK_EQ(r.n_reap, 3);
    CHECK_EQ(r.n_drain, 17);
    CHECK_EQ(r.us_op, 3); /* the doorbell write was 3 us before the SError */
    CHECK_EQ(r.us_submit, 3);
    CHECK_EQ(r.us_prev_submit, 6000);
    CHECK_EQ(r.us_reap, 5000);
    CHECK_EQ(r.us_init, 30000);
    CHECK_EQ(r.us_drain, NVME_SERR_NEVER); /* no drain stamp: never */
    CHECK_EQ(r.ps_init[0], 0xf0);
    CHECK_EQ(r.ps_init[1], NVME_SERR_NEVER);
    CHECK_EQ(r.ps_now[0], 0x0f0);
    CHECK_EQ(r.ps_now[1], 0x2f0);
    nvme_serr_rec_build(&r, &t, 500, 24, now_ps); /* a clock that reads before the stamps: 0, not a wrap */
    CHECK_EQ(r.us_submit, 0);
    CHECK_EQ(r.us_init, 0);
    t.t_init = 1;
    nvme_serr_rec_build(&r, &t, 24ull * 0x100000000ull + 1, 24, now_ps); /* more than 2^32 us: saturates */
    CHECK_EQ(r.us_init, NVME_SERR_NEVER - 1);
    nvme_serr_rec_build(&r, &t, 25001, 0, now_ps); /* a zero tick rate is read as 1 */
    CHECK_EQ(r.us_init, 25000);
}

TEST(med_poll_ignores_foreign_tags)
{
    static struct rig r;
    io_up(&r);
    fake_ans_complete(&r.f, 0, 1, 0);
    fake_ans_complete(&r.f, 1, 1, 0);
    fake_ans_complete(&r.f, 40, 1, 0);
    CHECK_EQ(poll_at(&r, 1), 3);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 3);
    CHECK_EQ(io_cqe(0).status, 0);
    CHECK_EQ(r.f.spi_level, 0);
    u32 gw = r.f.gwrite;
    fake_ans_complete(&r.f, 34, 1, 0); /* one past the last guest tag */
    poll_at(&r, 2);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 4);
    CHECK_EQ(r.f.gwrite, gw);
}

TEST(med_poll_ignores_a_completion_for_a_tag_without_a_command)
{
    static struct rig r;
    io_up(&r);
    fake_ans_complete(&r.f, 9, 0, 0); /* guest tag 7 has nothing in flight */
    poll_at(&r, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(io_cqe(0).status, 0);
    CHECK_EQ(r.f.spi_level, 0);
}

TEST(med_shutdown_completes_when_the_last_tag_completes)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 1);
    wr32(&r, VANS_CC, 1 | (1u << 14));
    CHECK_EQ((rd32(&r, VANS_CSTS) >> 2) & 3, 1);
    poll_at(&r, 1);
    CHECK_EQ((rd32(&r, VANS_CSTS) >> 2) & 3, 1); /* still in flight */
    fake_ans_complete(&r.f, 2, 0, 0);
    poll_at(&r, 2);
    CHECK_EQ((rd32(&r, VANS_CSTS) >> 2) & 3, 2);
}

TEST(med_dead_completes_all_with_error)
{
    static struct rig r;
    io_up(&r);
    io_read(&r, 0, 0x71);
    io_read(&r, 1, 0x72);
    io_read(&r, 2, 0x73);
    nvme_med_dead(&r.m);
    CHECK_EQ(rd32(&r, VANS_CSTS) & 2, 2);
    for (u32 i = 0; i < 3; i++) {
        struct nvme_cqe c = io_cqe(i);
        CHECK_EQ(c.cid, 0x71 + i);
        CHECK_EQ(ST_SC(c), 0x06);
        CHECK_EQ(ST_SCT(c), 0);
        CHECK_EQ(ST_PHASE(c), 1);
    }
    CHECK_EQ(io_cqe(3).status, 0);
    CHECK_EQ(r.f.spi_level, 1);
    CHECK_EQ(r.m.inflight, 0);
    u32 n = r.f.n_submit;
    struct nvme_sqe s = io_sqe(0x02, 0x80, 0, 0, IO_DATA, 0);
    io_run(&r, 5, &s); /* further doorbells: ignored and counted */
    CHECK_EQ(r.f.n_submit, n);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 1);
    io_head(&r, 3);
    wr32(&r, VANS_LINEAR_ASQ_DB, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->ignored, 3);
    CHECK_EQ(r.f.spi_level, 1);
    fake_ans_complete(&r.f, 2, 0, 0); /* a hardware completion after the crash finds an orphan */
    poll_at(&r, 3);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 1);
    CHECK_EQ(io_cqe(3).status, 0);
}

TEST(med_dead_completes_a_parked_command)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < 28; t++)
        io_read(&r, t, 1 + t);
    wr32(&r, VANS_CC, 0);
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    for (u32 t = 0; t < 5; t++) {
        struct nvme_sqe s = io_sqe(0x02, t == 4 ? 0x77 : 0x70 + t, 1, 0, IO_DATA, 0);
        memcpy(ram + SQ2_OFF + 64 * t, &s, sizeof(s));
        wr32(&r, VANS_LINEAR_IOSQ_DB, t);
    }
    CHECK_EQ(r.m.deferred_mask, 1u << 4); /* no free hardware tag */
    nvme_med_dead(&r.m);
    CHECK_EQ(io_cqe_at(CQ2_OFF, 4).cid, 0x77);
    CHECK_EQ(ST_SC(io_cqe_at(CQ2_OFF, 4)), 0x06);
    CHECK_EQ(r.m.deferred_mask, 0);
    CHECK_EQ(r.f.n_submit, 32);
}

TEST(med_dead_survives_a_guest_reset)
{
    static struct rig r;
    adm_up(&r);
    nvme_med_dead(&r.m);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2); /* CFS stays through the reset */
    wr32(&r, VANS_CC, 1);
    CHECK_EQ(rd32(&r, VANS_CSTS), 2); /* and the controller does not come ready on a dead RTKit */
}

/* nvme_tcb_fill: the TCB of nvme_exec_command (nvme.c, the proven tag 0 path), now for any tag. The fixture below is that code, copied. */
static void old_exec_fill(struct nvme_tcb *tcb, u8 tag, const struct nvme_sqe *c)
{
    memset(tcb, 0, sizeof(*tcb));
    tcb->opcode = 0;
    if (!c->prp1)
        tcb->dma_flags = 0;
    else if (c->cdw0 & 1)
        tcb->dma_flags = 2; /* NVMMU_TCB_DMA_TO_DEVICE */
    else
        tcb->dma_flags = 1; /* NVMMU_TCB_DMA_FROM_DEVICE */
    tcb->slot_id = tag;
    tcb->len = c->cdw12;
    tcb->prp1 = c->prp1;
    tcb->prp2 = c->prp2;
}

TEST(tcb_fill_matches_exec_command)
{
    struct nvme_sqe s;
    struct nvme_tcb got, want;
    memset(&s, 0xEE, sizeof(s)); /* a stale TCB must be cleared whole, not field by field */
    memset(&got, 0xEE, sizeof(got));
    s.cdw0 = 0x02; /* READ */
    s.prp1 = 0x800123000ull;
    s.prp2 = 0;
    s.cdw12 = 0; /* one block, 0-based: what nvme_read sends */
    old_exec_fill(&want, 0, &s);
    nvme_tcb_fill(&got, 0, &s, 4096, false);
    CHECK_MEM(&got, &want, sizeof(got));
    CHECK_EQ(got.dma_flags, 1);
    CHECK_EQ(got.len, 0); /* the field is the NVMe length (0-based blocks, as Linux copies rw.length), not the byte count */
    CHECK_EQ(got.slot_id, 0);
}

TEST(tcb_fill_any_tag_with_prp2)
{
    struct nvme_sqe s;
    struct nvme_tcb got, want;
    memset(&s, 0, sizeof(s));
    s.cdw0 = 0x02;
    s.prp1 = 0x800000000ull;
    s.prp2 = 0x800200000ull;
    s.cdw12 = 255; /* 1 MiB of 4 KiB blocks */
    old_exec_fill(&want, 33, &s);
    nvme_tcb_fill(&got, 33, &s, 1u << 20, false);
    CHECK_MEM(&got, &want, sizeof(got));
    CHECK_EQ(got.slot_id, 33);
    CHECK_EQ(got.len, 255);
    CHECK_EQ(got.prp1, 0x800000000ull);
    CHECK_EQ(got.prp2, 0x800200000ull);
}

TEST(tcb_fill_direction_and_no_data)
{
    struct nvme_sqe s;
    struct nvme_tcb t;
    memset(&s, 0, sizeof(s));
    s.prp1 = 0x800000000ull;
    nvme_tcb_fill(&t, 5, &s, 4096, true);
    CHECK_EQ(t.dma_flags, 2);
    s.prp1 = 0; /* FLUSH or an admin command without data: no DMA flag whatever the direction */
    nvme_tcb_fill(&t, 5, &s, 0, true);
    CHECK_EQ(t.dma_flags, 0);
    CHECK_EQ(t.prp1, 0);
}

/* nvme_hw_opcode_ok: the filter nvme_hw_submit runs before any register write (review I2). Pure, so both builds of this file test it. */
TEST(hw_opcode_filter)
{
    for (u32 op = 0; op < 256; op++) {
        bool want = op == 0x02;
#ifndef NVME_NO_WRITE
        want = want || op == 0x00 || op == 0x01;
#endif
        CHECK_EQ(nvme_hw_opcode_ok(op), want);
        CHECK_EQ(nvme_hw_opcode_ok(0xABCD00u | op), want); /* only cdw0 bits 7:0 are the opcode; the tag and flags above it do not matter */
    }
#ifdef NVME_NO_WRITE
    CHECK(!nvme_hw_opcode_ok(0x00)); /* flush */
    CHECK(!nvme_hw_opcode_ok(0x01)); /* write */
    CHECK(!nvme_hw_opcode_ok(0x09)); /* dataset management */
#endif
    CHECK(nvme_hw_opcode_ok(0x02));
    CHECK(nvme_hw_opcode_ok(0x02 | (33u << 16)));
}

TEST(tagpool_fifo_and_double_free)
{
    struct nvme_tagpool p;
    int s[32];

    nvme_tagpool_init(&p, 32);
    for (int i = 0; i < 32; i++) {
        s[i] = nvme_tagpool_get(&p);
        CHECK_EQ(s[i], i);
    }
    CHECK_EQ(nvme_tagpool_get(&p), -1);
    CHECK(!nvme_tagpool_put(&p, 32)); /* out of range */
    CHECK(nvme_tagpool_put(&p, 7));
    CHECK_EQ(nvme_tagpool_peek(&p), 7); /* what get() returns next, nothing taken */
    CHECK_EQ(p.count, 1);
    CHECK(!nvme_tagpool_put(&p, 7)); /* freed twice: the second is a completion delivered twice */
    CHECK(nvme_tagpool_put(&p, 3));
    CHECK_EQ(nvme_tagpool_get(&p), 7); /* freed first, handed out first (3 is lower but was freed later) */
    CHECK_EQ(nvme_tagpool_get(&p), 3);
    CHECK_EQ(nvme_tagpool_peek(&p), -1);
    CHECK_EQ(nvme_tagpool_get(&p), -1);
    CHECK_EQ(p.live, 0xFFFFFFFFu);
    nvme_tagpool_init(&p, 5);
    for (int i = 0; i < 5; i++)
        CHECK_EQ(nvme_tagpool_get(&p), i);
    CHECK_EQ(nvme_tagpool_get(&p), -1);
    CHECK(!nvme_tagpool_put(&p, 5));
}

TEST(cq_peek_and_advance_wrap_with_phase)
{
    struct nvme_cqe ring[64], c;
    u32 head = 0, phase = 1;

    memset(ring, 0, sizeof(ring));
    CHECK(!nvme_cq_peek(ring, head, phase, &c)); /* a zeroed ring: phase 0 is old news for phase 1 */
    ring[0].cid = 9;
    ring[0].status = 1;
    CHECK(nvme_cq_peek(ring, head, phase, &c));
    CHECK_EQ(c.cid, 9);
    nvme_cq_advance(&head, &phase, 64);
    CHECK_EQ(head, 1);
    CHECK_EQ(phase, 1);
    head = 63;
    nvme_cq_advance(&head, &phase, 64);
    CHECK_EQ(head, 0);
    CHECK_EQ(phase, 0);
    CHECK(!nvme_cq_peek(ring, 0, phase, &c)); /* slot 0 still holds the first lap's phase 1 entry: not new in lap 2 */
    ring[0].status = 0;
    CHECK(nvme_cq_peek(ring, 0, phase, &c));
}

/* precheck Q1: TCB_STAT is the register the Linux driver reads (0x28120). The fake NVMMU refuses an invalidation of tag 70 and shows it
 * only there, so a reap that reads some other offset never sees a failed invalidation (bench inval-bad would be meaningless). */
TEST(tcb_inval_reads_tcb_stat_at_0x28120)
{
    struct fake_nvmmu n;
    struct nvme_reg_io io;

    fake_nvmmu_io(&n, &io);
    CHECK(nvme_tcb_inval(&io, 5)); /* took: STAT 0 */
    CHECK_EQ(n.n, 2);
    CHECK_EQ(n.log[0].op, 'W'); /* the write first, then exactly one read, nothing else */
    CHECK_EQ(n.log[0].v, 5);
    CHECK_EQ(n.log[1].op, 'R');
    CHECK_EQ(n.log[1].v, 0x28120);
    CHECK_EQ(n.other, 0);

    fake_nvmmu_io(&n, &io);
    CHECK(!nvme_tcb_inval(&io, 70)); /* refused: STAT nonzero must be seen */
    CHECK_EQ(n.n, 2);
    CHECK_EQ(n.other, 0);
}

/* ---- guest depth below the hardware tag count ----
 * The guest sees depth D = VANS_GUEST_TAGS (MQES D - 1, info page tags D); the hardware has H = VANS_HW_TAGS tags (2..33). A guest slot takes the
 * least recently freed hardware tag when its command is sent, and the completion maps the tag back to the slot, so a hardware tag rests for at
 * least H - D completions before it is submitted again (the coprocessor once asserted "duplicate tag error for tag 31" at 4 KiB qd32; cause open). */
_Static_assert(VANS_GUEST_TAGS == 28, "guest depth");
_Static_assert(VANS_HW_TAGS == 32, "hardware tags");
_Static_assert(VANS_HW_TAGS - VANS_GUEST_TAGS == 4, "slack");
#define SLACK 4 /* H - D completions: literal, so the property is not vacuous in a build where D = H */
#define SLACK_D 28

TEST(med_slack_guest_sees_depth_28_over_32_hardware_tags)
{
    static struct rig r;
    struct vans_info info;
    adm_up(&r);
    CHECK_EQ(rd32(&r, VANS_CAP) & 0xFFFF, 27); /* MQES 27: what a client reads */
    for (u32 i = 0; i < sizeof(info) / 4; i++)
        ((u32 *)(void *)&info)[i] = (u32)nvme_med_mmio_read(&r.m, VANS_INFO + 4 * i, 4);
    CHECK_EQ(info.tags, 28);
    struct nvme_cqe c = create_cq(&r, 1, 28, 1, QCQ_OFF); /* depth 29 */
    CHECK_EQ(ST_SCT(c), 1);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_cq(&r, 1, 27, 1, QCQ_OFF); /* depth 28 */
    CHECK_EQ(ST_SC(c), 0);
    c = create_sq(&r, 1, 28, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SC(c), 0x02);
    c = create_sq(&r, 1, 27, 1, 1, QSQ_OFF);
    CHECK_EQ(ST_SC(c), 0);
    CHECK_STR(nvme_med_qcreate_line(&r.m), "nvme-med: guest qcreate sq=1 cq=1 depth=28");
}

TEST(med_slack_doorbell_beyond_depth_is_refused_and_counted)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe s = io_sqe(0x02, 0x77, 0, 0, IO_DATA, 0);
    u32 gread = r.f.gread, gwrite = r.f.gwrite;
    for (u32 t = 28; t < 40; t++)
        wr32(&r, VANS_LINEAR_IOSQ_DB, t); /* slot t does not exist: the ring has 28 entries */
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 12);
    CHECK_EQ(r.f.gread, gread); /* the guest ring is not even read, nothing is posted */
    CHECK_EQ(r.f.gwrite, gwrite);
    CHECK_EQ(io_cqe(0).status, 0);
    io_run(&r, 27, &s); /* the last slot works */
    CHECK_EQ(r.f.n_submit, 1);
    CHECK_EQ(nvme_med_stats(&r.m)->bad_tag, 12);
}

/* the guest driver of the property tests: slots 0..27, a CQ it empties after every poll, out-of-order hardware completions */
struct slack {
    int live_slot[VANS_HW_TAGS + 2]; /* hardware tag -> guest slot, -1 when the tag is free */
    long freed_at[VANS_HW_TAGS + 2]; /* completion count when the tag was freed, -1000000 before the first use */
    u16 slot_cid[VANS_GUEST_TAGS];
    bool slot_busy[VANS_GUEST_TAGS];
    u32 nbusy, cq_idx, cq_phase;
    long completions, issued;
    u32 reuse_min;                   /* the smallest number of completions a tag rested between two submissions */
    u32 bad;                         /* property violations */
};

static void slack_init(struct slack *g)
{
    memset(g, 0, sizeof(*g));
    for (u32 i = 0; i < VANS_HW_TAGS + 2; i++) {
        g->live_slot[i] = -1;
        g->freed_at[i] = -1000000;
    }
    g->cq_phase = 1;
    g->reuse_min = 0xFFFFFFFFu;
}

/* one command on the lowest free slot; the hardware must take it on a tag that is free and has rested SLACK completions */
static bool slack_submit(struct rig *r, struct slack *g)
{
    u32 slot = 0, tag, before = r->f.n_submit;
    while (slot < SLACK_D && g->slot_busy[slot])
        slot++;
    if (slot == SLACK_D)
        return false;
    g->slot_cid[slot] = (u16)(++g->issued);
    struct nvme_sqe s = io_sqe(0x02, g->slot_cid[slot], slot, 0, IO_DATA, 0);
    io_run(r, slot, &s);
    if (r->f.n_submit != before + 1) {
        g->bad++;
        return false;
    }
    tag = r->f.last_tag;
    if (tag < 2 || tag >= 2 + VANS_HW_TAGS || g->live_slot[tag] != -1) { /* outside 2..33 or live twice */
        g->bad++;
        return true;
    }
    if (g->completions - g->freed_at[tag] < SLACK)
        g->bad++;
    else if (g->completions - g->freed_at[tag] < g->reuse_min && g->freed_at[tag] >= 0)
        g->reuse_min = (u32)(g->completions - g->freed_at[tag]);
    CHECK_EQ(r->f.last_sqe.cdw0 >> 16, tag); /* the hardware CID is the hardware tag */
    g->live_slot[tag] = (int)slot;
    g->slot_busy[slot] = true;
    g->nbusy++;
    return true;
}

/* the hardware finishes tag, the mediator polls, the guest empties its CQ and moves its head */
static void slack_complete(struct rig *r, struct slack *g, u32 tag)
{
    int slot = g->live_slot[tag];
    CHECK(slot >= 0);
    CHECK(fake_ans_complete(&r->f, tag, 0, 0));
    CHECK_EQ(poll_at(r, (u64)g->completions + 1), 1);
    g->live_slot[tag] = -1;
    g->completions++;
    g->freed_at[tag] = g->completions;
    for (;;) {
        struct nvme_cqe c = io_cqe_at(QCQ_OFF, g->cq_idx);
        if (ST_PHASE(c) != g->cq_phase)
            break;
        CHECK_EQ(c.cid, g->slot_cid[slot]); /* the tag came back as its own slot's CID */
        CHECK_EQ(ST_SC(c), 0);
        g->slot_busy[slot] = false;
        g->nbusy--;
        if (++g->cq_idx == VANS_GUEST_TAGS) {
            g->cq_idx = 0;
            g->cq_phase ^= 1;
        }
        io_head(r, g->cq_idx);
    }
}

TEST(med_slack_hw_tag_rests_h_minus_d_completions_over_10000_commands)
{
    static struct rig r;
    static struct slack g;
    u32 seed = 12345, tags[VANS_HW_TAGS], n;
    io_up(&r);
    slack_init(&g);
    while (g.issued < 10000 || g.nbusy) {
        seed = seed * 1664525u + 1013904223u;
        n = 0;
        for (u32 t = 2; t < 2 + VANS_HW_TAGS; t++)
            if (g.live_slot[t] >= 0)
                tags[n++] = t;
        if (g.issued < 10000 && g.nbusy < SLACK_D && (n == 0 || (seed >> 24) % 4 != 0)) {
            slack_submit(&r, &g);
            continue;
        }
        slack_complete(&r, &g, tags[(seed >> 8) % n]); /* any in-flight tag: completions come back out of order */
    }
    CHECK_EQ(g.issued, 10000);
    CHECK_EQ(g.bad, 0);
    CHECK(g.reuse_min >= SLACK);
    CHECK_EQ(nvme_med_stats(&r.m)->rd, 10000);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(r.m.pool.live, 0);
    CHECK_EQ(r.m.pool.count, VANS_HW_TAGS);
}

/* guest slot t does not own hardware tag t + 2 any more: a slot refilled at once gets another tag */
TEST(med_slack_a_refilled_slot_does_not_get_its_tag_back)
{
    static struct rig r;
    io_up(&r);
    for (u32 t = 0; t < VANS_GUEST_TAGS; t++)
        io_read(&r, t, t + 1);
    u32 first = r.f.n_submit;
    CHECK_EQ(first, 28);
    CHECK(fake_ans_complete(&r.f, 2, 0, 0)); /* slot 0's tag */
    poll_at(&r, 1);
    io_head(&r, 1);
    io_read(&r, 0, 0x100);
    CHECK_EQ(r.f.n_submit, 29);
    CHECK(r.f.last_tag != 2);
    CHECK_EQ(r.f.last_tag, 30); /* the four tags that never ran are older than the one just freed */
}

static u32 slack_load(struct rig *r, u32 n, u32 from)
{
    for (u32 t = 0; t < n; t++)
        io_read(r, t, from + t);
    return r->f.n_submit;
}

/* CC.EN 1 -> 0 with 20 commands out: their tags are orphans, a new queue never gets one of them, and every tag is back when the hardware has
 * answered every orphan */
TEST(med_slack_reset_mid_flight_returns_every_tag_exactly_once)
{
    static struct rig r;
    u32 got = 0;
    io_up(&r);
    slack_load(&r, 20, 1);
    for (u32 t = 0; t < 5; t++) /* five finish and are posted before the reset: their tags are already back */
        fake_ans_complete(&r.f, 2 + t, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.m.pool.count, 17); /* 12 never used + 5 freed */
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(r.m.inflight, 0);
    CHECK_EQ(__builtin_popcount(r.m.orphan), 15);
    CHECK_EQ(r.m.pool.live, r.m.orphan); /* the orphans are exactly the tags not in the free list */
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    for (u32 t = 0; t < 12; t++) { /* the new queue: 17 free tags, none of them an orphan; 12 are used */
        struct nvme_sqe s = io_sqe(0x02, 0x500 + t, 1, 0, IO_DATA, 0);
        memcpy(ram + SQ2_OFF + 64 * t, &s, sizeof(s));
        wr32(&r, VANS_LINEAR_IOSQ_DB, t);
        CHECK_EQ(r.f.n_submit, 20 + t + 1);
        CHECK(!(r.m.orphan >> (r.f.last_tag - 2) & 1));
        got |= 1u << (r.f.last_tag - 2);
    }
    CHECK_EQ(got & r.m.orphan, 0);
    for (u32 b = 0; b < 32; b++)
        if (r.m.orphan >> b & 1)
            CHECK(fake_ans_complete(&r.f, 2 + b, 0, 0)); /* the orphans come back */
    for (u32 b = 0; b < 32; b++)
        if (got >> b & 1)
            CHECK(fake_ans_complete(&r.f, 2 + b, 0, 0));
    poll_at(&r, 9);
    CHECK_EQ(r.m.orphan, 0);
    CHECK_EQ(r.m.pool.live, 0);
    CHECK_EQ(r.m.pool.count, VANS_HW_TAGS);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 15);
    CHECK(!nvme_med_busy(&r.m));
}

/* more orphans than free tags: the new commands wait (in flight, parked) and go out one by one as orphan tags come back, each on the tag that came back */
TEST(med_slack_no_free_tag_parks_the_command_until_an_orphan_returns)
{
    static struct rig r;
    io_up(&r);
    slack_load(&r, 28, 1); /* 28 out, tags 2..29 */
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(__builtin_popcount(r.m.orphan), 28);
    readmin(&r);
    create_cq(&r, 1, GQ, 1, CQ2_OFF);
    create_sq(&r, 1, GQ, 1, 1, SQ2_OFF);
    for (u32 t = 0; t < 6; t++) { /* 4 tags are free (30..33), 2 commands wait */
        struct nvme_sqe s = io_sqe(0x02, 0x600 + t, 1, 0, IO_DATA, 0);
        memcpy(ram + SQ2_OFF + 64 * t, &s, sizeof(s));
        wr32(&r, VANS_LINEAR_IOSQ_DB, t);
    }
    CHECK_EQ(r.f.n_submit, 28 + 4);
    CHECK_EQ(__builtin_popcount(r.m.deferred_mask), 2);
    CHECK_EQ(r.m.inflight, 0x3F);
    CHECK(nvme_med_busy(&r.m));
    fake_ans_complete(&r.f, 11, 0, 0); /* an orphan comes back */
    poll_at(&r, 1);
    CHECK_EQ(r.f.n_submit, 28 + 5);
    CHECK_EQ(r.f.last_tag, 11);
    CHECK_EQ(r.f.last_sqe.cdw10, 1);
    fake_ans_complete(&r.f, 5, 0, 0);
    poll_at(&r, 2);
    CHECK_EQ(r.f.n_submit, 28 + 6);
    CHECK_EQ(r.f.last_tag, 5);
    CHECK_EQ(r.m.deferred_mask, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->late, 2);
}

/* RTKit crash, SError containment and the shutdown the guest asks for: every tag goes back exactly once, when the hardware completes it */
static void slack_dead_then_hw_answers(struct rig *r, bool serr)
{
    io_up(r);
    slack_load(r, 10, 1);
    fake_ans_complete(&r->f, 3, 0, 0); /* one finished and is held or posted already */
    poll_at(r, 1);
    CHECK_EQ(r->m.pool.count, 22 + 1);
    if (serr)
        CHECK(nvme_med_serr(&r->m, 0x2f, 0x10003));
    else
        nvme_med_dead(&r->m);
    CHECK_EQ(r->m.inflight, 0);
    CHECK_EQ(__builtin_popcount(r->m.orphan), 9); /* the sent ones that did not finish: the hardware may still answer */
    CHECK_EQ(r->m.pool.live, r->m.orphan);
    for (u32 t = 0; t < 10; t++)
        if (t != 1)
            fake_ans_complete(&r->f, 2 + t, 0, 0);
    fake_ans_complete(&r->f, 3, 0, 0); /* delivered twice: counted, never freed twice */
    poll_at(r, 2);
    CHECK_EQ(r->m.orphan, 0);
    CHECK_EQ(r->m.pool.live, 0);
    CHECK_EQ(r->m.pool.count, VANS_HW_TAGS);
}

TEST(med_slack_dead_returns_every_tag_exactly_once)
{
    static struct rig r;
    slack_dead_then_hw_answers(&r, false);
}

TEST(med_slack_serr_returns_every_tag_exactly_once)
{
    static struct rig r;
    slack_dead_then_hw_answers(&r, true);
}

TEST(med_slack_shutdown_with_tags_out_returns_every_tag)
{
    static struct rig r;
    io_up(&r);
    slack_load(&r, 6, 1);
    wr32(&r, VANS_CC, 1 | (1u << 14)); /* SHN = normal shutdown */
    CHECK((rd32(&r, VANS_CSTS) >> 2 & 3) == 1);
    for (u32 t = 0; t < 6; t++)
        fake_ans_complete(&r.f, 2 + t, 0, 0);
    poll_at(&r, 1);
    CHECK((rd32(&r, VANS_CSTS) >> 2 & 3) == 2);
    CHECK_EQ(r.m.pool.live, 0);
    CHECK_EQ(r.m.pool.count, VANS_HW_TAGS);
}

/* a completion held for a full guest CQ has already freed its hardware tag (the hardware is done with it) */
TEST(med_slack_held_completion_has_freed_its_hw_tag)
{
    static struct rig r;
    io_up(&r);
    slack_load(&r, 28, 1);
    for (u32 t = 0; t < 28; t++)
        fake_ans_complete(&r.f, 2 + t, 0, 0);
    poll_at(&r, 1);
    CHECK_EQ(r.m.done_mask, 1u << 27); /* the 28th waits for room in the 28 entry CQ */
    CHECK_EQ(r.m.pool.live, 0);
    CHECK_EQ(r.m.pool.count, VANS_HW_TAGS);
    wr32(&r, VANS_CC, 0);
    CHECK_EQ(r.m.orphan, 0);
    CHECK_EQ(r.m.pool.live, 0);
}

/* a command the checks refuse never reaches the hardware and takes no hardware tag: the pool is as it was */
TEST(med_slack_a_refused_command_takes_no_hw_tag)
{
    static struct rig r;
    io_up(&r);
    struct nvme_sqe bad = io_sqe(0x02, 0x41, 0, 0, RESV_BASE, 0); /* PRP1 in an EL2 reservation */
    io_run(&r, 0, &bad);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(ST_SC(io_cqe(0)), 0x02);
    CHECK_EQ(r.m.pool.live, 0);
    CHECK_EQ(r.m.pool.count, VANS_HW_TAGS);
    io_head(&r, 1);
    io_read(&r, 0, 0x42);
    CHECK_EQ(r.f.last_tag, 2); /* still the head of the free list */
    CHECK_EQ(r.m.pool.live, 1);
}

/* ---- rehearsal (Task N6b): a NO_WRITE image whose guest WRITEs land in a RAM overlay ---- */

#ifdef NVME_REHEARSAL
static struct gpt_raw rgref;
static struct gpt_view rgview;
static struct wlog_map rgmap;
static u32 rn; /* guest commands since reh_up: the slot and the CQ position of the next one are rn % VANS_GUEST_TAGS */

static void reh_up(struct rig *r, u32 cap)
{
    gfx_m5(&rgref, &rgview, true);
    rgmap = (struct wlog_map){.v = &rgview, .raw = &rgref, .nsze = NSZE, .win_first = GFX_WIN_FIRST, .win_last = GFX_WIN_LAST};
    want_wmap = &rgmap;
    want_reh_cap = cap;
    rn = 0;
    io_up(r);
}

/* n blocks in the guest buffer, block b filled with fill + b */
static void reh_put(u32 n, u8 fill)
{
    for (u32 b = 0; b < n; b++)
        memset(ram + IO_DATA_OFF + 4096ull * b, (u8)(fill + b), 4096);
}

/* WRITE (n blocks from the guest buffer) or FLUSH (n == 0) as one command; the CQE the guest sees, with its CQ head advanced */
static struct nvme_cqe reh_cmd(struct rig *r, u64 lba, u32 n)
{
    u64 list[8];
    u32 slot = rn++ % VANS_GUEST_TAGS;
    for (u32 k = 1; k < n; k++)
        list[k - 1] = IO_DATA + 4096ull * k;
    list_put(IO_LIST_OFF, list, n > 1 ? n - 1 : 0);
    struct nvme_sqe s = n ? io_sqe(0x01, 0x300 + slot, lba, n - 1, IO_DATA, n == 1 ? 0 : n == 2 ? IO_DATA + 4096 : IO_LIST) : io_sqe(0x00, 0x300 + slot, 0, 0, 0, 0);
    io_run(r, slot, &s);
    struct nvme_cqe c = io_cqe(slot);
    io_head(r, (slot + 1) % VANS_GUEST_TAGS);
    return c;
}

/* READ of n blocks from lba into the guest buffer at byte offset off; the hardware's bytes are 0xD0 + b for block b */
static void reh_read(struct rig *r, u32 slot, u64 lba, u32 n, u32 off)
{
    static u64 now;
    u64 list[8];
    u32 pages = (off + 4096 * n + 4095) / 4096;
    for (u32 b = 0; b < n; b++)
        memset(ram + IO_DATA_OFF + off + 4096ull * b, (u8)(0xD0 + b), 4096);
    for (u32 k = 1; k < pages; k++)
        list[k - 1] = IO_DATA + 4096ull * k;
    list_put(IO_LIST_OFF, list, pages - 1);
    struct nvme_sqe s = io_sqe(0x02, 0x400 + slot, lba, n - 1, IO_DATA + off, pages == 1 ? 0 : pages == 2 ? IO_DATA + 4096 : IO_LIST);
    io_run(r, slot, &s);
    CHECK(fake_ans_complete(&r->f, r->f.last_tag, 0, 0));
    nvme_med_poll(&r->m, ++now);
}

static u32 count_lines(const char *prefix)
{
    u32 n = 0;
    for (u32 i = 0; i < nlog && i < 256; i++)
        n += !strncmp(logbuf[i], prefix, strlen(prefix));
    return n;
}

TEST(med_reh_write_never_reaches_hardware)
{
    static struct rig r;
    reh_up(&r, REH_TEST_CAP);
    for (u32 i = 0; i < 100; i++) {
        reh_put(1, (u8)i);
        CHECK_EQ(ST_SC(reh_cmd(&r, 100 + i % 8, 1)), 0); /* not a GPT LBA: the ring of the test holds 256 lines */
    }
    for (u32 i = 0; i < 10; i++)
        CHECK_EQ(ST_SC(reh_cmd(&r, 0, 0)), 0);
    CHECK_EQ(r.f.n_submit, 0);
    CHECK_EQ(r.f.hw_calls, 0);
    CHECK_EQ(nvme_med_stats(&r.m)->wr, 0);
    CHECK_EQ(med_reh_stats(&rig_reh)->writes, 100);
    CHECK_EQ(med_reh_stats(&rig_reh)->flushes, 10);
    CHECK(logged("nvme-reh: flush seq=10"));
}

TEST(med_reh_read_mixed_overlay_disk_prp_list)
{
    static struct rig r;
    reh_up(&r, REH_TEST_CAP);
    reh_put(1, 0xA1);
    CHECK_EQ(ST_SC(reh_cmd(&r, 10, 1)), 0);
    reh_put(1, 0xA2);
    CHECK_EQ(ST_SC(reh_cmd(&r, 12, 1)), 0);
    reh_read(&r, 20, 9, 5, 512); /* 9..13: six guest pages, the first at offset 512 */
    CHECK_EQ(ST_SC(io_cqe(20)), 0);
    for (u32 b = 0; b < 5; b++) {
        u8 want = b == 1 ? 0xA1 : b == 3 ? 0xA2 : (u8)(0xD0 + b);
        CHECK_EQ(ram[IO_DATA_OFF + 512 + 4096ull * b], want);
        CHECK_EQ(ram[IO_DATA_OFF + 512 + 4096ull * b + 4095], want);
    }
}

TEST(med_reh_full_posts_capacity_error)
{
    static struct rig r;
    reh_up(&r, 2);
    reh_put(3, 0x70);
    CHECK_EQ(ST_SC(reh_cmd(&r, 20, 3)), 0x81);
    CHECK(logged("nvme-reh: full lba=0x14 n=3"));
    reh_read(&r, 20, 20, 1, 0);
    CHECK_EQ(ram[IO_DATA_OFF], 0xD0); /* the disk's bytes: nothing of the refused command is in the overlay */
    CHECK_EQ(med_reh_stats(&rig_reh)->used_pages, 0);
}

TEST(med_reh_info_full_window)
{
    static struct rig r;
    reh_up(&r, REH_TEST_CAP);
    CHECK_EQ(r.m.info.win_first, 0);
    CHECK_EQ(r.m.info.win_last, NSZE - 1);
    CHECK_EQ(r.m.info.flags, VANS_INFO_WRITE_ENABLED | VANS_INFO_REHEARSAL);
}

TEST(med_reh_logs_classes_gpt_blocks_and_totals)
{
    static struct rig r;
    reh_up(&r, REH_TEST_CAP);
    reh_put(1, 0);
    memcpy(ram + IO_DATA_OFF, rgref.blk[2], 4096);
    ram[IO_DATA_OFF + 48] = 1; /* slot 0's attributes */
    CHECK_EQ(ST_SC(reh_cmd(&r, 2, 1)), 0);
    CHECK_STR(logbuf[0], "nvme-reh: w lba=0x2 n=1 class=PGPT-E seq=1");
    CHECK_EQ(count_lines("nvme-reh: blk 1 lba=2 off="), 128);
    CHECK(logged("nvme-reh: gpt slot 0 field attr"));
    nlog = 0;
    reh_put(1, 5);
    CHECK_EQ(ST_SC(reh_cmd(&r, GFX_WIN_FIRST + 5, 1)), 0);
    CHECK_EQ(nlog, 0); /* a WIN write is only counted */
    CHECK_EQ(rig_wtot.blocks[WLC_PGPT_E], 1);
    CHECK_EQ(rig_wtot.blocks[WLC_WIN], 1);
    med_io_tick(&r.m, 2000000);
    CHECK(logged("nvme-reh: agg PMBR=0/0 PGPT-H=0/0 PGPT-E=1/1 BGPT-E=0/0 BGPT-H=0/0 WIN=1/1"));
    nlog = 0;
    med_io_tick(&r.m, 4000000); /* the next window saw no write: a due window with nothing in it prints no aggregate line */
    CHECK_EQ(nlog, 0);
}
#endif

/* The firmware's memcpy is a byte loop: reading the entry first and its phase from the copy afterwards reads the CID (bytes 12-13) before the status (bytes 14-15). The
 * coprocessor completing the entry between the two byte groups gives a copy with the OLD CID and the NEW phase: the completion of one command is credited to the
 * tag that owned the slot a lap ago ("late" in the mediator) and the real command never completes. nvme_cq_peek must never return such a copy. */
static struct nvme_cqe race_ring[2];
static int race_fired, race_late_write;
static struct nvme_cqe race_new;
void nvme_cq_copy_hook(void *dst, const void *src, size_t n)
{
    const u8 *s = src;
    u8 *d = dst;
    size_t i = 0;
    for (; i < n; i++) {
        if (i == 14 && race_late_write && !race_fired) { /* between the CID and the status bytes */
            race_fired = 1;
            memcpy(&race_ring[0], &race_new, sizeof race_new);
        }
        d[i] = s[i];
    }
}

TEST(cq_peek_never_returns_the_old_cid_with_the_new_phase)
{
    struct nvme_cqe c;
    bool got;
    memset(race_ring, 0, sizeof race_ring);
    race_ring[0].cid = 31; /* the previous lap's occupant, phase 0 */
    memset(&race_new, 0, sizeof race_new);
    race_new.cid = 25;
    race_new.status = 1; /* this lap: phase 1, written whole */
    race_fired = 0, race_late_write = 1;
    got = nvme_cq_peek(race_ring, 0, 1, &c);
    CHECK(race_fired || !got); /* the hook only fires in the copy-first order */
    CHECK(!got || c.cid == 25); /* never the stale CID with a fresh phase */
    /* the next look finds the completed entry whole */
    race_late_write = 0;
    memcpy(&race_ring[0], &race_new, sizeof race_new); /* the coprocessor has finished the entry by now */
    CHECK(nvme_cq_peek(race_ring, 0, 1, &c));
    CHECK_EQ(c.cid, 25);
}
