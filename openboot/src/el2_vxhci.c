/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the virtual xHCI: see el2_vxhci.h. Lock order: vx_lock before vgic_lock, never the reverse. */

#include "el2_vxhci.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "string.h"
#include "utils.h"
#include "vinput.h"
#include "vinput_page.h"
#ifdef OBMEDIA
#include "el2_obmedia.h"
#endif
#include "vkbd.h"
#include "vmsc.h"
#include "vusb_dev.h"
#include "vx_lock.h"
#include "vxhci.h"
#include "vxhci_regs.h"

static struct vxhci g_vx;
static struct vusb_dev g_vdev;
static struct vkbd g_kbd;
static struct vmsc g_msc; /* port 2, only when OBMEDIA loaded media; exit: no \OBMEDIA\ on the stick, no port */
static struct vinput_src g_vsrc;
static struct vinput_page g_vpage ALIGNED(4096);
static u32 g_vx_lock;
static u64 g_vx_ram_base, g_vx_ram_size; /* the guest RAM every DMA access is bounded to */
static bool g_vx_line;                   /* the SPI level last handed to the vGIC; under g_vx_lock */

/* The one interface of B2: the HID boot keyboard (subclass 1, protocol 1) on endpoint 1, 8-byte reports every 10 ms. */
static const struct vusb_iface g_kbd_ifaces[1] = {{1, 1, 1, 10, 8, vusb_kbd_report_desc, sizeof vusb_kbd_report_desc, &vkbd_ops, &g_kbd}};

/* Guest memory is the identity map of its IPAs: EL2 maps all DRAM write-back, and _CCA 1 makes the guest's buffers cacheable. An
 * access outside [ram_base, ram_base + ram_size), or one that wraps, is refused here: the register file then sets USBSTS.HCE. */
static bool vx_mem_rd(void *ctx, u64 ipa, void *dst, u32 len)
{
    (void)ctx;
    if (!vxhci_ipa_ok(g_vx_ram_base, g_vx_ram_size, ipa, len))
        return false;
    memcpy(dst, (const void *)(uintptr_t)ipa, len);
    return true;
}

static bool vx_mem_wr(void *ctx, u64 ipa, const void *src, u32 len)
{
    (void)ctx;
    if (!vxhci_ipa_ok(g_vx_ram_base, g_vx_ram_size, ipa, len))
        return false;
    memcpy((void *)(uintptr_t)ipa, src, len);
    return true;
}

static u64 vx_now_us(void)
{
    u64 per_us = mrs(CNTFRQ_EL0) / 1000000;

    return mrs(CNTPCT_EL0) / (per_us ? per_us : 1);
}

/* The SPI follows IMAN/INTE: called with g_vx_lock held after anything that can change vxhci_irq(). */
static void vx_line_update(void)
{
    bool l = vxhci_irq(&g_vx);

    if (l == g_vx_line)
        return;
    g_vx_line = l;
    el2_vgic_spi_line(VXHCI_INTID, l);
    if (l)
        g_vpage.c.irq_up++;
    else
        g_vpage.c.irq_down++;
}

void el2_vxhci_prepare(u64 ram_base, u64 ram_size, struct input_status *keys)
{
    static const struct vxhci_mem mem = {NULL, vx_mem_rd, vx_mem_wr};
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct vusb_dev *dev = &g_vdev;

    memset(&g_vpage, 0, sizeof g_vpage);
    g_vpage.magic = VINPUT_MAGIC;
    g_vpage.version = VINPUT_VERSION;
    g_vpage.intid = VXHCI_INTID;
    g_vpage.base = VXHCI_BASE;
    g_vpage.size = VXHCI_SIZE;
    g_vx_ram_base = ram_base;
    g_vx_ram_size = ram_size;
    g_vx_line = false;
    g_vx_lock = 0;
    vkbd_init(&g_kbd, &g_vpage);
    g_vsrc = (struct vinput_src){.keys = keys};
    if (!vusb_init(&g_vdev, g_kbd_ifaces, 1, VUSB_PID_B2, &g_vpage)) {
        printf("vxhci: device table refused\n");
        dev = NULL; /* the window stays, with an empty port */
    }
    vxhci_init(&g_vx, &mem, dev, &g_vpage, vx_now_us());
#ifdef OBMEDIA
    {
        u64 base, b0, b1;

        if (el2_obmedia_luns(&base, &b0, &b1)) { /* LUN 0 the install media, LUN 1 the driver disk, both read-only 512-byte-block images in RAM */
            const struct vmsc_lun luns[2] = {{(const u8 *)(uintptr_t)base, b0, 512, "Install media"},
                                             {(const u8 *)(uintptr_t)(base + b0), b1, 512, "Driver disk"}};

            vmsc_init(&g_msc, luns, 2);
            vxhci_attach_msc(&g_vx, &g_msc);
        }
    }
#endif
    asm volatile("dsb sy" ::: "memory");
    if (mb)
        mb->vinput = (u64)(uintptr_t)&g_vpage; /* write-back memory: written before the clean in the launch */
    printf("vxhci: window 0x%lx size 0x%lx intid %u, guest ram 0x%lx+0x%lx, keys %s\n", (u64)VXHCI_BASE, (u64)VXHCI_SIZE,
           (u32)VXHCI_INTID, ram_base, ram_size, keys ? "ring" : "none");
}

void el2_vxhci_tick(void)
{
    u64 now_us;

    if (!g_vx.pg) /* not prepared: no launch, or no window */
        return;
    if (!vx_trylock(&g_vx_lock)) {
        __atomic_fetch_add(&g_vpage.c.pump_busy, 1, __ATOMIC_RELAXED); /* the one counter written without the lock */
        return;
    }
    now_us = vx_now_us();
    vinput_poll(&g_vsrc, &g_vpage, &g_kbd);
    vxhci_pump(&g_vx, now_us); /* counts pumps itself */
    vx_line_update();
    vx_unlock(&g_vx_lock);
}

void el2_vxhci_gicd_write(u32 off, u32 size, u64 val)
{
    vx_lock(&g_vx_lock);
    if (g_vx.pg) {
        vxhci_gicd_write(&g_vx, off, size, val, vx_now_us());
        vx_line_update();
    }
    vx_unlock(&g_vx_lock);
}

enum el2_vgic_abort_result el2_vxhci_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;

    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (ipa < VXHCI_BASE || ipa >= VXHCI_BASE + VXHCI_SIZE)
        return EL2_VGIC_NOT_MINE;
    if (acc.write)
        val = acc.rt == 31 ? 0 : f->x[acc.rt] & (acc.size >= 8 ? ~0ULL : (1ULL << (8 * acc.size)) - 1);
    vx_lock(&g_vx_lock);
    if (acc.write)
        vxhci_write(&g_vx, (u32)(ipa - VXHCI_BASE), acc.size, val, vx_now_us());
    else
        val = vxhci_read(&g_vx, (u32)(ipa - VXHCI_BASE), acc.size, vx_now_us());
    vx_line_update();
    vx_unlock(&g_vx_lock);
    if (!acc.write && acc.rt != 31)
        f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    f->elr = el2_resume_elr(f->esr, f->elr); /* the one load/store is done: step past it */
    return EL2_VGIC_EMULATED;
}
