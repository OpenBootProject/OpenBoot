/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dwc3 half of obusbc: host role, the Apple tunables, the reset sequence and the soft reset. Offsets below 0xc100 (xHCI) never
 * appear here. Pure: no library calls. */
#include "obusbc.h"

#define G os, OBUSBC_W_DWC3
#define CFG os, OBUSBC_W_CONFIG
#define PIPE os, OBUSBC_W_PIPE

#define GUSB2PHYCFG 0xc200 /* DWC3_GUSB2PHYCFG(0) */
#define GUSB3PIPECTL 0xc2c0
#define GCTL 0xc110
#define DCTL 0xc704
#define DCTL_CSFTRST (1u << 30)
#define CONFIG_BUSY 0x8000u

void obusbc_dwc3_host_role(const struct obusbc_os *os)
{
    obusbc_rmw(G, GCTL, 0x3000, 0x1000); /* PRTCAPDIR OTG -> HOST, src: openboot_usb_raw.c:1067 */
}

void obusbc_dwc3_host_tunables(const struct obusbc_os *os)
{
    obusbc_rmw(PIPE, 0x44, 0x4, 0x4);                    /* src: openboot_usb_raw.c:196 */
    obusbc_rmw(G, 0xc164, 0x2, 0);                       /* src: openboot_usb_raw.c:197 */
    obusbc_rmw(G, 0xc104, 0x0001ef00, 0x00002f00);       /* src: openboot_usb_raw.c:198 */
    obusbc_rmw(G, 0xc11c, 0x00000100, 0);                /* src: openboot_usb_raw.c:199 */
    obusbc_rmw(G, 0xc12c, 0x000a07ff, 0x000800c8);       /* src: openboot_usb_raw.c:200 */
    obusbc_rmw(G, 0xc200, 0x02000100, 0x02000100);       /* src: openboot_usb_raw.c:201 */
    obusbc_rmw(G, 0xc604, 0x00001000, 0);                /* src: openboot_usb_raw.c:202 */
    obusbc_rmw(G, 0xc628, 0xff0000ff, 0x06000006);       /* src: openboot_usb_raw.c:203 */
    obusbc_rmw(G, 0xc62c, 0xff0000ff, 0x08000008);       /* src: openboot_usb_raw.c:204 */
    obusbc_rmw(G, 0xc680, 0xffffffff, 0x6f000006);       /* src: openboot_usb_raw.c:205 */
    obusbc_rmw(G, 0xc684, 0xffffffff, 0x00060000);       /* src: openboot_usb_raw.c:206 */
    obusbc_rmw(G, 0xcd40, 0x00ff0000, 0x001e0000);       /* src: openboot_usb_raw.c:207 */
    obusbc_rmw(CFG, 0x20, 0xff, 0x1b);                   /* src: openboot_usb_raw.c:208 */
    obusbc_rmw(G, 0xc680, 0x2000, 0);                    /* src: openboot_usb_raw.c:209 */
    obusbc_rmw(G, GUSB2PHYCFG, 0x40, 0);                 /* src: openboot_usb_raw.c:210 */
    obusbc_rmw(G, GUSB3PIPECTL, 0x20000, 0);             /* src: openboot_usb_raw.c:211 */
}

/* The raw host runs this as the xHCI controller's reset hook, after host_role and before the xHC reset. A CONFIG bit 0x8000
 * that stays set for 50 ms returns TIMEOUT (the raw host went on without the last three writes). */
int obusbc_dwc3_reset(const struct obusbc_os *os)
{
    obusbc_rmw(G, 0xcd38, 0xffff0000, 0x0f800000);       /* src: openboot_usb_raw.c:172 */
    obusbc_rmw(G, 0xcd38, 0x0000ffff, 0x00000f80);       /* src: openboot_usb_raw.c:173 */
    obusbc_rmw(G, 0xcd3c, 0xffff0000, 0x0fc00000);       /* src: openboot_usb_raw.c:174 */
    obusbc_rmw(G, 0xcd3c, 0x0000ffff, 0x00000fc0);       /* src: openboot_usb_raw.c:175 */
    obusbc_rmw(G, 0xcd40, 0x00ff0000, 0x00140000);       /* src: openboot_usb_raw.c:176 */
    obusbc_rmw(G, 0xcd40, 0x0000ff00, 0x00000a00);       /* src: openboot_usb_raw.c:177 */
    obusbc_rmw(G, 0xcd40, 0x000000ff, 0x00000010);       /* src: openboot_usb_raw.c:178 */
    obusbc_rmw(G, GCTL, 0xfff80000, 0x00680000);         /* src: openboot_usb_raw.c:179 */
    obusbc_rmw(G, GCTL, 0, 0x2);                         /* src: openboot_usb_raw.c:180 */
    obusbc_rmw(G, GUSB2PHYCFG, 0x40, 0);                 /* src: openboot_usb_raw.c:181 */
    obusbc_rmw(G, GUSB3PIPECTL, 0x20000, 0);             /* src: openboot_usb_raw.c:182 */
    obusbc_rmw(G, GCTL, 0x3000, 0x1000);                 /* src: openboot_usb_raw.c:183 */
    u32 waited = 0;
    while (os->rd32(os->ctx, OBUSBC_W_CONFIG, 0) & CONFIG_BUSY) { /* src: openboot_usb_raw.c:185 */
        if (waited++ == OBUSBC_CONFIG_WAIT_MS)
            return OBUSBC_ERR_TIMEOUT;
        os->delay_us(os->ctx, 1000);
    }
    obusbc_rmw(G, GUSB3PIPECTL, 0, 0x20000);             /* src: openboot_usb_raw.c:188 */
    obusbc_rmw(G, GUSB2PHYCFG, 0, 0x40);                 /* src: openboot_usb_raw.c:189 */
    obusbc_rmw(PIPE, 0x20, 0, 0x8000);                   /* src: openboot_usb_raw.c:190 */
    return OBUSBC_OK;
}

/* DCTL.CSFTRST set, polled clear (usb_dwc3_regs.h:137,219; AR Q1 "core init with soft reset"). UNRESOLVED (gate G4):
 * the raw host has no soft reset of its own, so the poll step and the 100 ms bound are the Linux class, not a measured value. */
int obusbc_dwc3_soft_reset(const struct obusbc_os *os)
{
    obusbc_rmw(G, DCTL, 0, DCTL_CSFTRST);
    for (u32 waited = 0; os->rd32(os->ctx, OBUSBC_W_DWC3, DCTL) & DCTL_CSFTRST; waited += 100) {
        if (waited >= OBUSBC_SOFTRESET_US)
            return OBUSBC_ERR_TIMEOUT;
        os->delay_us(os->ctx, 100);
    }
    return OBUSBC_OK;
}

void obusbc_dwc3_cfg_tunables(const struct obusbc_os *os, const struct obusbc_cfg *cfg)
{
    for (u32 i = 0; i < cfg->ntun; i++) {
        const struct obusbc_tunable *t = &cfg->tun[i];
        obusbc_rmw(os, (enum obusbc_win)t->win, t->off, t->mask, t->val);
    }
}
