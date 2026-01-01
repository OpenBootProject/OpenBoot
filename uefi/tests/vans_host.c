// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See vans_host.h. Compiled with the openboot flags (no EDK2 headers): it includes the mediator's own. */
#include <string.h>
#include "fake_ans.h"
#include "vans_host.h"

#define OP_READ 0x02u
#define PAGE 4096u

static struct nvme_med med;
static struct fake_ans fake;
static struct nvme_med_cfg cfg;
static struct med_range ram_range = {PAGE, 1ull << 47};
static u8 idns[PAGE];
static u8 shadow[VANS_HW_TAGS * PAGE] __attribute__((aligned(PAGE)));
static const u8 *disk_bytes;
static u32 lba;
static u64 clock_us;
static u32 handled;
static bool hang;
static bool spi_level;
static u32 n_read, n_nonread, last_pages;

static bool g_read(void *ctx, u64 pa, void *buf, u32 len)
{
    memcpy(buf, (const void *)(uintptr_t)pa, len);
    return true;
}

static bool g_write(void *ctx, u64 pa, const void *buf, u32 len)
{
    memcpy((void *)(uintptr_t)pa, buf, len);
    return true;
}

static void g_spi(void *ctx, bool level)
{
    spi_level = level;
}

void vans_host_init(const uint8_t *disk, uint32_t lba_bytes, uint64_t nsze)
{
    struct nvme_med_hw hw;
    struct nvme_med_guest g;

    memset(&g, 0, sizeof(g)); /* nvme_med_guest grew an optional now_us: an uninitialised one is called */
    memset(&fake, 0, sizeof(fake));
    memset(idns, 0, sizeof(idns));
    memcpy(idns, &nsze, sizeof(nsze));
    memset(&cfg, 0, sizeof(cfg));
    cfg.ram = &ram_range;
    cfg.n_ram = 1;
    cfg.lba_bytes = lba_bytes;
    cfg.nsze = nsze;
    cfg.idns = idns;
    cfg.shadow = shadow;
    cfg.shadow_pa = (uintptr_t)shadow;
    fake_ans_ops(&fake, &hw, &g);
    g.ctx = NULL;
    g.read = g_read;
    g.write = g_write;
    g.spi = g_spi;
    nvme_med_init(&med, &cfg, &hw, &g);
    disk_bytes = disk;
    lba = lba_bytes;
    clock_us = 0;
    handled = 0;
    hang = false;
    spi_level = false;
    n_read = n_nonread = last_pages = 0;
}

void vans_host_set_hang(int h)
{
    hang = h;
}

void vans_host_corrupt_magic(uint32_t magic)
{
    med.info.magic = magic;
}

void vans_host_corrupt_version(uint32_t version)
{
    med.info.version = version;
}

void vans_host_set_window(uint64_t first, uint64_t last)
{
    med.info.win_first = first;
    med.info.win_last = last;
}

/* the hardware finished what fake_ans recorded last: a READ copies its LBAs through the checked PRPs (the shadow list for more than two pages) */
static void hardware(void)
{
    const struct nvme_sqe *s = &fake.last_sqe;
    u64 slba = s->cdw10 | ((u64)s->cdw11 << 32);
    u32 bytes = ((s->cdw12 & 0xFFFF) + 1) * lba, done = 0, pages;
    u64 prp = s->prp1;
    const u64 *list = NULL;
    u32 k = 0;

    if ((s->cdw0 & 0xFF) != OP_READ) {
        n_nonread++;
        if (!hang)
            fake_ans_complete(&fake, fake.last_tag, 0, 0x01);
        return;
    }
    n_read++;
    pages = (u32)((((s->prp1 & (PAGE - 1)) + bytes) + PAGE - 1) / PAGE);
    last_pages = pages;
    if (pages > 2)
        list = (const u64 *)(uintptr_t)s->prp2;
    while (done < bytes) {
        u32 room = PAGE - (u32)(prp & (PAGE - 1)), n = bytes - done < room ? bytes - done : room;
        memcpy((void *)(uintptr_t)prp, disk_bytes + slba * lba + done, n);
        done += n;
        k++;
        prp = pages == 2 ? s->prp2 : list ? list[k - 1] : 0;
    }
    if (!hang)
        fake_ans_complete(&fake, fake.last_tag, 0, 0);
}

static void settle(void)
{
    clock_us += 10;
    nvme_med_poll(&med, clock_us);
}

uint64_t vans_host_read(uint32_t off, uint32_t size)
{
    settle();
    return nvme_med_mmio_read(&med, off, size);
}

void vans_host_write(uint32_t off, uint32_t size, uint64_t val)
{
    settle();
    nvme_med_mmio_write(&med, off, size, val);
    if (fake.n_submit != handled) {
        handled = fake.n_submit;
        hardware();
    }
}

void vans_host_stats_get(struct vans_host_stats *s)
{
    const struct nvme_med_stats *st = nvme_med_stats(&med);

    memset(s, 0, sizeof(*s));
    s->n_submit = fake.n_submit;
    s->n_read = n_read;
    s->n_nonread = n_nonread;
    s->last_pages = last_pages;
    s->resets = (uint32_t)st->resets;
    s->dxe_wref = st->dxe_wref;
    s->admin = (uint32_t)st->adm;
    s->bad_dma = (uint32_t)st->bad_dma;
    s->bad_tag = (uint32_t)st->bad_tag;
    s->iosq_on = med.iosq_on;
    s->iocq_on = med.iocq_on;
    s->spi_level = spi_level;
    s->csts = med.csts;
}
