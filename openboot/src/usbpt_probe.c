/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* usbpt_probe writes:
 *   USBPT_PROBE_W_INTE_SET   USBCMD.INTE set
 *   USBPT_PROBE_W_IE_SET     IMAN(0).IE set
 *   USBPT_PROBE_W_IP_CLR     IMAN(0).IP cleared (RW1C)
 *   USBPT_PROBE_W_EINT_CLR   USBSTS.EINT cleared (RW1C)
 *   USBPT_PROBE_W_IE_CLR     IMAN(0).IE cleared
 *   USBPT_PROBE_W_INTE_CLR   USBCMD.INTE cleared
 *   USBPT_PROBE_W_AIC_EN_SET AIC CONFIG.ENABLE set, only when iBoot left it clear (as irq-apple-aic.c does at probe)
 *   USBPT_PROBE_W_AIC_CFG_RESTORE  AIC CONFIG written back to the word read before, before the halt
 *   USBPT_PROBE_W_DAIF_I_SET PSTATE.I set (msr daifset, #2) around the measurement, so the boot core's exc_irq cannot take the event before the probe's own IACK read
 *   USBPT_PROBE_W_DAIF_RESTORE DAIF written back to the value read before, before the halt
 * and the AIC MaskSet/MaskClr words of the ADT vectors of the probed port (aic_mask_irq, aic_unmask_irq). Every other access is a read:
 * no DART, PHY, PMGR, SPMI, disk or NVRAM write. */

#include "usbpt_probe.h"
#include "adt.h"
#include "aic.h"
#include "aic_regs.h"
#include "dbg/dbg_main.h"
#include "lifeline.h"
#include "memory.h"
#include "openboot_uefi_storage.h"
#include "openboot_usb_handover.h"
#include "usb.h"
#include "utils.h"

#define XHCI_CAPLENGTH 0x00
#define XHCI_HCSPARAMS1 0x04
#define XHCI_HCSPARAMS2 0x08
#define XHCI_HCCPARAMS1 0x10
#define XHCI_RTSOFF     0x18
#define XHCI_USBCMD     0x00
#define XHCI_USBSTS     0x04
#define XHCI_IMAN0      0x20
#define DWC3_GCTL       0xc110
#define DWC3_GSNPSID    0xc120
#define DWC3_GFLADJ     0xc630

#define USBCMD_INTE BIT(2)
#define USBSTS_EINT BIT(3)
#define IMAN_IP     BIT(0)
#define IMAN_IE     BIT(1)

/* interrupter 0 inside the runtime block */
#define XHCI_IMOD0 0x24
#define XHCI_ERDP0 0x38
/* AIC v2/v3 global CONFIG (irq-apple-aic.c AIC2_CONFIG, shared by both versions) */
#define AIC_CONFIG        0x14
#define AIC_CONFIG_ENABLE BIT(0)

/* op is the operational block, rt the runtime block; IMAN.IP and USBSTS.EINT are RW1C, so every other write keeps them at 0 */
#define USBPT_PROBE_W_INTE_SET(op) write32((op) + XHCI_USBCMD, read32((op) + XHCI_USBCMD) | USBCMD_INTE)
#define USBPT_PROBE_W_IE_SET(rt)   write32((rt) + XHCI_IMAN0, (read32((rt) + XHCI_IMAN0) & ~IMAN_IP) | IMAN_IE)
#define USBPT_PROBE_W_IP_CLR(rt)   write32((rt) + XHCI_IMAN0, read32((rt) + XHCI_IMAN0) | IMAN_IP)
#define USBPT_PROBE_W_EINT_CLR(op) write32((op) + XHCI_USBSTS, USBSTS_EINT)
#define USBPT_PROBE_W_IE_CLR(rt)   write32((rt) + XHCI_IMAN0, read32((rt) + XHCI_IMAN0) & ~(IMAN_IP | IMAN_IE))
#define USBPT_PROBE_W_INTE_CLR(op) write32((op) + XHCI_USBCMD, read32((op) + XHCI_USBCMD) & ~USBCMD_INTE)

#define USBPT_PROBE_W_AIC_EN_SET(cfg)       write32(aic->base + AIC_CONFIG, (cfg) | AIC_CONFIG_ENABLE)
#define USBPT_PROBE_W_AIC_CFG_RESTORE(cfg)  write32(aic->base + AIC_CONFIG, (cfg))

/* PSTATE only, no device register: IRQ stays pending in the AIC and in ISR_EL1 while it is set */
#define USBPT_PROBE_W_DAIF_I_SET()      __asm__ volatile("msr daifset, #2\n\tisb" ::: "memory")
#define USBPT_PROBE_W_DAIF_RESTORE(d)   __asm__ volatile("msr daif, %0\n\tisb" : : "r"((u64)(d)) : "memory")

#define L2_SPAN (32ULL << 20) /* what one 16 KiB DART L2 table maps */
#define DART_PAGE 0x4000ULL
#define DART_PAGE_SHIFT 14
#define DART_HOST_L1_SHIFT 25 /* the raw host's L1 index is IOVA[35:25], one TTBR: IOVA bits 36 and up are rejected (dart.c:640-644) */
#define DART_HOST_IAS 36
#define BOOT_PATH "/EFI/BOOT/BOOTAA64.EFI"

static bool node_reg(const char *path, u32 index, u64 *base)
{
    int trace[8];

    return adt_path_offset_trace(adt, path, trace) >= 0 && adt_get_reg(adt, trace, "reg", index, base, NULL) == 0;
}

/* "interrupts" of the node as little-endian u32s; the count, at most max */
static u32 node_irqs(const char *path, u32 *out, u32 max)
{
    int node = adt_path_offset(adt, path);
    u32 len = 0, n;
    const u8 *p;

    if (node < 0 || !(p = adt_getprop(adt, node, "interrupts", &len)))
        return 0;
    n = len / 4 < max ? len / 4 : max;
    for (u32 i = 0; i < n; i++)
        out[i] = p[4 * i] | (p[4 * i + 1] << 8) | (p[4 * i + 2] << 16) | ((u32)p[4 * i + 3] << 24);
    return n;
}

static void print_irqs(const u32 *v, u32 n)
{
    if (!n)
        printf("none");
    for (u32 i = 0; i < n; i++)
        printf("%s%u", i ? "," : "", v[i]);
}

static u64 aic_word(u64 reg_off, u64 stride, u32 vec, u32 shift)
{
    return aic->base + reg_off + (u64)(vec / aic->max_irq) * stride + ((u64)(vec % aic->max_irq) >> shift) * 4;
}

static u32 aic_mask_word(u32 vec)
{
    return read32(aic_word(aic->regs.mask_set, aic->intmaskset_stride, vec, 5));
}

/* HW_STATE follows MaskClr in the per-die block (irq-apple-aic.c layout): the line level at the AIC input, before routing and masking */
static u32 aic_hw_word(u32 vec)
{
    return read32(aic_word(aic->regs.mask_clr + (aic->max_irq >> 5) * 4, aic->intmaskclear_stride, vec, 5));
}

static void window_line(u64 win_base, u64 win_size)
{
    u64 l2 = (win_size + L2_SPAN - 1) / L2_SPAN;

    printf("usbpt-probe: window base=0x%llx size=0x%llx l2=%llu table=%llu\n", (unsigned long long)win_base,
           (unsigned long long)win_size, (unsigned long long)l2, (unsigned long long)((1 + l2) * DART_PAGE));
}

static void dart_lines(u32 drd)
{
    char path[24];
    u64 d0, d1;

    snprintf(path, sizeof(path), FMT_DART_PATH, drd);
    if (node_reg(path, 1, &d1)) {
        u32 p0 = read32(d1 + 0x00), p1 = read32(d1 + 0x04), p2 = read32(d1 + 0x08), tcr = read32(d1 + 0x1004);

        printf("usbpt-probe: drd%u dart1 p1=0x%x p2=0x%x protect=0x%x en=0x%x tcr1=0x%x ttbr1=0x%x\n", drd, p1, p2,
               read32(d1 + 0x200), read32(d1 + 0xc00), tcr, read32(d1 + 0x1404));
        /* +0x00/+0x04/+0x08 are PARAMS1/2/3 (apple-dart.c:45-49, 99-103), so the line above names p1=+0x04 and p2=+0x08. TCR bit 3 is FOUR_LEVEL. */
        printf("usbpt-probe: drd%u dart1 fields params1=0x%x page_shift=%u bypass_support=%u va_width=%u pa_width=%u ver=%u.%u tcr_translate=%u tcr_four_level=%u\n",
               drd, p0, (p0 >> 24) & 0xf, p1 & 1, (p2 >> 16) & 0x3f, (p2 >> 24) & 0x3f, (p2 >> 8) & 0xff, p2 & 0xff, tcr & 1,
               (tcr >> 3) & 1);
        /* what the raw host builds (openboot_usb_raw.c:245-264, 733-738; dart.c:640-644): the live TCR must read four_level=0 for it to apply */
        printf("usbpt-probe: drd%u dart1 raw-host levels=2+leaf (L1 iova[%u:%u], L2 iova[%u:%u], 16K leaf) ttbr_count=1 ias=%u va_gap=%d four_level=%u\n",
               drd, DART_HOST_IAS - 1, DART_HOST_L1_SHIFT, DART_HOST_L1_SHIFT - 1, DART_PAGE_SHIFT, DART_HOST_IAS,
               (int)((p2 >> 16) & 0x3f) - (int)DART_HOST_IAS, (tcr >> 3) & 1);
    } else
        printf("usbpt-probe: drd%u dart1 n/a\n", drd);
    if (node_reg(path, 0, &d0))
        printf("usbpt-probe: drd%u dart0 tcr1=0x%x ttbr1=0x%x\n", drd, read32(d0 + 0x1004), read32(d0 + 0x1404));
    else
        printf("usbpt-probe: drd%u dart0 n/a\n", drd);
}

static void xhci_lines(u32 drd, u64 base)
{
    char path[24];
    u64 pipe;
    u32 hcc1 = read32(base + XHCI_HCCPARAMS1);
    u32 off = (hcc1 >> 16) * 4;

    snprintf(path, sizeof(path), FMT_DRD_PATH, drd);
    printf("usbpt-probe: drd%u xhci hcs1=0x%x hcs2=0x%x hcc1=0x%x gsnpsid=0x%x gctl=0x%x gfladj=0x%x pipe0c=", drd,
           read32(base + XHCI_HCSPARAMS1), read32(base + XHCI_HCSPARAMS2), hcc1, read32(base + DWC3_GSNPSID),
           read32(base + DWC3_GCTL), read32(base + DWC3_GFLADJ));
    if (node_reg(path, 3, &pipe))
        printf("0x%x\n", read32(pipe + 0x0c));
    else
        printf("n/a\n");
    for (u32 i = 0; i < USBPT_PROBE_XECP_MAX && off; i++) {
        u32 dw = read32(base + off);

        printf("usbpt-probe: drd%u xecp id=%u off=0x%x dw=0x%x\n", drd, dw & 0xff, off, dw);
        off = (dw >> 8) & 0xff ? off + ((dw >> 8) & 0xff) * 4 : 0;
    }
}

/* xHCI interrupter-0 state and the AIC words of every vector: tells "xHCI never asserted" (iman.IP, usbsts.EINT, aic hw=0) from "reaches the AIC, not
 * delivered" (hw=1, no event) from "masked" (mask bit). All reads. */
static void state_lines(u32 drd, const char *tag, u64 op, u64 rt, const u32 *vec, u32 n)
{
    printf("usbpt-probe: drd%u state-%s usbcmd=0x%x usbsts=0x%x iman=0x%x imod=0x%x erdp=0x%llx aic-config=0x%x isr=0x%x daif=0x%x\n", drd, tag,
           read32(op + XHCI_USBCMD), read32(op + XHCI_USBSTS), read32(rt + XHCI_IMAN0), read32(rt + XHCI_IMOD0),
           (unsigned long long)read64(rt + XHCI_ERDP0), read32(aic->base + AIC_CONFIG), (u32)mrs(ISR_EL1), (u32)mrs(DAIF));
    for (u32 i = 0; i < n; i++) {
        u32 bit = vec[i] % aic->max_irq % 32, m = aic_mask_word(vec[i]), h = aic_hw_word(vec[i]);

        printf("usbpt-probe: drd%u aic-%s v=%u cfg=0x%x mask=0x%x(%u) hw=0x%x(%u)\n", drd, tag, vec[i],
               read32(aic_word(aic->regs.config, aic->extintrcfg_stride, vec[i], 0)), m, (m >> bit) & 1, h, (h >> bit) & 1);
    }
}

/* One 512-byte read through the volume of usb-drd<drd> alone (never another port's): the first sector of BOOTAA64.EFI. */
static bool read_media(u32 drd)
{
    u8 buf[512];
    struct openboot_uefi_volume *vol = usb_raw_port_volume(drd);

    return vol && openboot_uefi_volume_read_file(vol, BOOT_PATH, 0, buf, sizeof(buf)) == (int)sizeof(buf);
}

static void mask_all(const u32 *vec, u32 n)
{
    for (u32 i = 0; i < n; i++)
        aic_mask_irq(vec[i]);
}

/* The vector (flat index) of a hardware event, or ~0u for no event or another type. */
static u32 event_vector(u32 ev)
{
    if (FIELD_GET(AIC_EVENT_TYPE, ev) != AIC_EVENT_TYPE_HW)
        return ~0u;
    return FIELD_GET(AIC_EVENT_DIE, ev) * aic->max_irq + FIELD_GET(AIC_EVENT_NUM, ev);
}

struct irq_count {
    u32 vec;                          /* the vector that fired first, ~0u for none */
    u32 events;                       /* its hardware events */
    u32 other;                        /* everything else the AIC delivered */
    u32 ev;                           /* the raw event word of the first nonzero IACK read, 0 for none */
    u32 spins;                        /* IACK reads that returned 0 */
    u32 mask_pre[USBPT_PROBE_MAX_VEC];  /* mask words of vec[] read before the first IACK read */
    u32 mask_post[USBPT_PROBE_MAX_VEC]; /* the same words read right after the first nonzero IACK read */
    u32 hw_post[USBPT_PROBE_MAX_VEC];
    u32 isr_pre, isr_post;            /* ISR_EL1 before the first IACK read and right after the first nonzero one */
};

/* Polls the AIC for window_us, counting events: the first vector in vec[] seen is the port's line. Stops at its first event when stop_at_first.
 * The caller has PSTATE.I set, so every event on this core is read here and not by exc_irq. */
static void poll_events(const u32 *vec, u32 n, u32 window_us, bool stop_at_first, struct irq_count *c)
{
    u64 until = timeout_calculate(window_us);

    for (u32 i = 0; i < n; i++)
        c->mask_pre[i] = aic_mask_word(vec[i]);
    c->isr_pre = (u32)mrs(ISR_EL1);
    while (!timeout_expired(until)) {
        u32 ev = aic_ack();
        u32 v = event_vector(ev);
        bool ours = false;

        if (!ev) {
            c->spins++;
            continue;
        }
        if (!c->ev) {
            c->ev = ev;
            c->isr_post = (u32)mrs(ISR_EL1);
            for (u32 i = 0; i < n; i++) {
                c->mask_post[i] = aic_mask_word(vec[i]);
                c->hw_post[i] = aic_hw_word(vec[i]);
            }
        }
        for (u32 i = 0; i < n; i++)
            ours |= v == vec[i];
        if (ours && c->vec == ~0u)
            c->vec = v;
        if (ours && v == c->vec) {
            c->events++;
            if (stop_at_first)
                return;
        } else {
            c->other++;
        }
    }
}

/* What one IACK read showed: the raw word (type 1 = hardware, num = the vector), whether it auto-masked its vector (mask bit before 0, after 1),
 * and whether the core's IRQ line was up (isr bit 7) before and after. ev=0x0 means the read returned nothing for the whole window. */
static void ack_line(u32 drd, const char *phase, const struct irq_count *c, const u32 *vec, u32 n)
{
    u32 i = 0;

    for (; i < n; i++)
        if (vec[i] == c->vec)
            break;
    printf("usbpt-probe: drd%u ack-%s ev=0x%x die=%u type=%u num=%u spins=%u isr-pre=0x%x isr-post=0x%x", drd, phase, c->ev,
           (u32)FIELD_GET(AIC_EVENT_DIE, c->ev), (u32)FIELD_GET(AIC_EVENT_TYPE, c->ev), (u32)FIELD_GET(AIC_EVENT_NUM, c->ev), c->spins,
           c->isr_pre, c->isr_post);
    if (i < n) {
        u32 bit = vec[i] % aic->max_irq % 32;

        printf(" mask-pre=0x%x(%u) mask-post=0x%x(%u) hw-post=0x%x(%u) automask=%u", c->mask_pre[i], (c->mask_pre[i] >> bit) & 1,
               c->mask_post[i], (c->mask_post[i] >> bit) & 1, c->hw_post[i], (c->hw_post[i] >> bit) & 1,
               (u32)(((c->mask_post[i] >> bit) & 1) & ~((c->mask_pre[i] >> bit) & 1)));
    }
    printf("\n");
}

static void irq_measure(u32 drd, u64 base, const u32 *vec, u32 n)
{
    u64 op = base + (read32(base + XHCI_CAPLENGTH) & 0xff);
    u64 rt = base + (read32(base + XHCI_RTSOFF) & ~0x1fU);
    struct irq_count c = {~0u}, r = {~0u};
    u32 first_events = 0, retest_events = 0;
    u64 daif;
    bool level = false, read_ok;

    /* the check comes first: a port without media gets no write at all */
    if (!usb_raw_port_volume(drd)) {
        printf("usbpt-probe: drd%u no media\n", drd);
        return;
    }
    daif = mrs(DAIF);
    printf("usbpt-probe: drd%u core mpidr=0x%llx daif=0x%llx isr=0x%x\n", drd, (unsigned long long)mrs(MPIDR_EL1), (unsigned long long)daif,
           (u32)mrs(ISR_EL1));
    state_lines(drd, "pre", op, rt, vec, n);
    mask_all(vec, n);
    USBPT_PROBE_W_DAIF_I_SET();
    USBPT_PROBE_W_INTE_SET(op);
    USBPT_PROBE_W_IE_SET(rt);
    for (u32 i = 0; i < n; i++)
        aic_unmask_irq(vec[i]);
    state_lines(drd, "armed", op, rt, vec, n);
    /* phase arm: the line rose when INTE was set; with PSTATE.I set the event stays for this IACK read */
    poll_events(vec, n, USBPT_PROBE_ARM_US, true, &c);
    ack_line(drd, "arm", &c, vec, n);
    if (c.vec != ~0u) {
        /* IP is still set: a level line asserts again once unmasked, an edge does not */
        first_events = c.events;
        aic_mask_irq(c.vec);
        aic_unmask_irq(c.vec);
        poll_events(vec, n, USBPT_PROBE_RE_US, false, &c);
        level = c.events > first_events;
        retest_events = c.events - first_events;
    }
    state_lines(drd, "arm-done", op, rt, vec, n);
    /* phase read: the line goes down with IP and EINT, every vector is masked then unmasked clean, and a real transfer has to raise it again */
    USBPT_PROBE_W_IP_CLR(rt);
    USBPT_PROBE_W_EINT_CLR(op);
    mask_all(vec, n);
    for (u32 i = 0; i < n; i++)
        aic_unmask_irq(vec[i]);
    state_lines(drd, "cleared", op, rt, vec, n);
    read_ok = read_media(drd);
    state_lines(drd, "read", op, rt, vec, n);
    poll_events(vec, n, USBPT_PROBE_WAIT_US, true, &r);
    ack_line(drd, "read", &r, vec, n);
    state_lines(drd, "post", op, rt, vec, n);
    USBPT_PROBE_W_IP_CLR(rt);
    USBPT_PROBE_W_EINT_CLR(op);
    printf("usbpt-probe: drd%u irq v=", drd);
    if (c.vec == ~0u)
        printf("none");
    else
        printf("%u", c.vec);
    printf(" events=%u other=%u retest=%u trig=%s read-v=", c.events, c.other, retest_events, c.vec == ~0u ? "none" : level ? "level" : "edge");
    if (r.vec == ~0u)
        printf("none");
    else
        printf("%u", r.vec);
    printf(" read-events=%u read-other=%u core=0x%llx read=%s\n", r.events, r.other, (unsigned long long)mrs(MPIDR_EL1),
           read_ok ? "ok" : "failed");
    USBPT_PROBE_W_IE_CLR(rt);
    USBPT_PROBE_W_INTE_CLR(op);
    mask_all(vec, n);
    USBPT_PROBE_W_DAIF_RESTORE(daif);
}

static void probe_port(u32 drd)
{
    char path[24];
    u32 vec[USBPT_PROBE_MAX_VEC], dart_irq[USBPT_PROBE_MAX_VEC];
    u32 n, nd;
    u64 base;

    snprintf(path, sizeof(path), FMT_DRD_PATH, drd);
    n = node_irqs(path, vec, USBPT_PROBE_MAX_VEC);
    if (!node_reg(path, 0, &base)) {
        printf("usbpt-probe: drd%u reg[0] unreadable\n", drd);
        return;
    }
    snprintf(path, sizeof(path), FMT_DART_PATH, drd);
    nd = node_irqs(path, dart_irq, USBPT_PROBE_MAX_VEC);
    printf("usbpt-probe: drd%u adt irq=", drd);
    print_irqs(vec, n);
    printf(" dart-irq=");
    print_irqs(dart_irq, nd);
    printf("\n");
    dart_lines(drd);
    xhci_lines(drd, base);
    if (!aic) {
        printf("usbpt-probe: no aic\n");
        return;
    }
    irq_measure(drd, base, vec, n);
}

void usbpt_probe_run(u32 ports, u64 win_base, u64 win_size)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    u32 aic_cfg = aic ? read32(aic->base + AIC_CONFIG) : 0;

    window_line(win_base, win_size);
    if (aic) {
        printf("usbpt-probe: aic config=0x%x enable=%u\n", aic_cfg, (u32)!!(aic_cfg & AIC_CONFIG_ENABLE));
        /* irq-apple-aic.c sets ENABLE at probe and OpenBoot's aic_init never does; only a word that reads clear is written, and it is restored below */
        if (!(aic_cfg & AIC_CONFIG_ENABLE)) {
            USBPT_PROBE_W_AIC_EN_SET(aic_cfg);
            printf("usbpt-probe: aic config set to 0x%x for the probe\n", read32(aic->base + AIC_CONFIG));
        }
    }
    for (u32 drd = 0; drd < USB_PORT_COUNT; drd++)
        if (ports & (1u << drd))
            probe_port(drd);
    if (aic && !(aic_cfg & AIC_CONFIG_ENABLE)) {
        USBPT_PROBE_W_AIC_CFG_RESTORE(aic_cfg);
        printf("usbpt-probe: aic config restored to 0x%x\n", read32(aic->base + AIC_CONFIG));
    }
    printf("usbpt-probe: done, halting before launch\n");
    /* As nvme_s1_halt parks: the guest has not run, the log is cleaned to PoC and the boot core waits in wfe. The machine reset is the exit path. */
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;)
        sysop("wfe");
}
