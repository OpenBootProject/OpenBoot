/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See wlan_vcfg.h. */
#include "wlan_vcfg.h"

#define CMD_FWD_MASK 0x0546u /* memory space, bus master, parity error response, SERR, INTx disable */
#define STS_CAP_LIST (1u << 20)
#define MSI_64BIT 0x0080u

void wlan_vcfg_init(struct wlan_vcfg *v, u64 bar_ipa, u32 bar_size)
{
    *v = (struct wlan_vcfg){.bar_ipa = bar_ipa, .bar_size = bar_size, .int_line = 0xff};
    v->bar_lo = ((u32)bar_ipa & ~(bar_size - 1) & ~0xfu) | 0xc;
    v->bar_hi = (u32)(bar_ipa >> 32);
}

bool wlan_vcfg_bar_home(const struct wlan_vcfg *v)
{
    return ((((u64)v->bar_hi << 32) | v->bar_lo) & ~0xfULL) == v->bar_ipa;
}

/* the guest's view of the aligned word at reg (dev 0 fn 0 of bus 0) */
static u32 word(const struct wlan_vcfg *v, const struct wlan_vcfg_ops *o, u32 reg)
{
    switch (reg) {
    case 0x00:
    case 0x08:
    case 0x2c:
        return o->rd(o->ctx, reg);
    case 0x04: {
        u32 r = (o->rd(o->ctx, reg) & ~STS_CAP_LIST) | (v->msi_shown || v->vs_len ? STS_CAP_LIST : 0);

        if (v->cmd_hold && v->cmd_written)
            r = (r & ~(u32)v->cmd_hold) | (v->cmd_guest & v->cmd_hold);
        return r;
    }
    case 0x0c:
        return o->rd(o->ctx, reg) & 0xffffu;
    case 0x10:
        return v->bar_lo;
    case 0x14:
        return v->bar_hi;
    case 0x34:
        return v->msi_shown ? WLAN_VCFG_MSI_CAP : v->vs_len ? WLAN_VCFG_VS_CAP : 0;
    case 0x3c:
        return v->int_line;
    case WLAN_VCFG_MSI_CAP:
        if (!v->msi_shown)
            return 0;
        return ((u32)(MSI_64BIT | ((v->msi_mmc & 7u) << 1) | (v->msi_ctrl & 0x71)) << 16) | (v->vs_len ? WLAN_VCFG_VS_CAP << 8 : 0) | 0x05u;
    case WLAN_VCFG_MSI_CAP + 4:
        return v->msi_shown ? v->msi_lo : 0;
    case WLAN_VCFG_MSI_CAP + 8:
        return v->msi_shown ? v->msi_hi : 0;
    case WLAN_VCFG_MSI_CAP + 12:
        return v->msi_shown ? v->msi_data : 0;
    default:
        if (v->vs_len && reg >= WLAN_VCFG_VS_CAP && reg < WLAN_VCFG_VS_CAP + 4 + WLAN_VCFG_VS_MAX) {
            u8 b[4] = {0, 0, 0, 0};

            for (u32 i = 0; i < 4; i++) {
                u32 k = reg - WLAN_VCFG_VS_CAP + i;

                b[i] = k == 0 ? 0x09 : k == 1 ? 0 : k == 2 ? (u8)(3 + v->vs_len) : k - 3 < v->vs_len ? v->vs[k - 3] : 0;
            }
            return b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
        }
        return 0;
    }
}

/* bus 0, device v->dev, function 0, a size of 1, 2 or 4 that is naturally aligned: the register offset; else -1 */
static int decode(const struct wlan_vcfg *v, u64 off, u32 size)
{
    if (off >> 20 || ((off >> 12) & 0xff) != (u32)v->dev << 3)
        return -1;
    if ((size != 1 && size != 2 && size != 4) || (off & (size - 1)))
        return -2;
    return (int)(off & 0xfff);
}

static u32 lanes(u32 size)
{
    return size == 4 ? ~0u : (1u << (8 * size)) - 1;
}

static void note(const struct wlan_vcfg_ops *o, u32 off, u32 size, u32 val, bool forwarded)
{
    if (o->note)
        o->note(o->ctx, off, size, val & lanes(size), forwarded);
}

u32 wlan_vcfg_read(struct wlan_vcfg *v, const struct wlan_vcfg_ops *o, u64 off, u32 size)
{
    int reg = decode(v, off, size);

    if (reg < 0) {
        if (reg == -1)
            v->cnt.absent++;
        else
            v->cnt.bad++;
        return lanes(size == 1 || size == 2 ? size : 4);
    }
    v->cnt.reads++;
    return (word(v, o, (u32)reg & ~3u) >> (8 * (reg & 3))) & lanes(size);
}

void wlan_vcfg_write(struct wlan_vcfg *v, const struct wlan_vcfg_ops *o, u64 off, u32 size, u32 val)
{
    int r = decode(v, off, size);
    u32 reg, sh, m, w;
    bool msi_was = v->msi_ctrl & 1;

    if (r < 0) {
        if (r == -1)
            v->cnt.absent++;
        else
            v->cnt.bad++;
        return;
    }
    v->cnt.writes++;
    reg = (u32)r & ~3u;
    sh = 8 * ((u32)r & 3);
    m = lanes(size) << sh;
    w = (word(v, o, reg) & ~m) | ((val << sh) & m);
    switch (reg) {
    case 0x04:
        v->cnt.cmd_writes++;
        if (m & 0xffffu) {
            u32 cur = o->rd(o->ctx, 0x04) & 0xffffu;

            if (v->cmd_hold) {
                v->cmd_guest = (u16)w;
                v->cmd_written = true;
                if ((w & v->cmd_hold) != v->cmd_hold)
                    v->cnt.held++;
            }
            o->wr(o->ctx, 0x04, (cur & ~CMD_FWD_MASK) | (w & CMD_FWD_MASK) | v->cmd_hold); /* status half 0: no RW1C bit is cleared */
        }
        return;
    case 0x0c:
        note(o, (u32)r, size, val, (m & 0xffffu) != 0);
        if (m & 0xffffu)
            o->wr(o->ctx, 0x0c, w & 0xffffu);
        return;
    case 0x10:
        v->cnt.bar_writes++;
        v->bar_lo = (w & ~(v->bar_size - 1) & ~0xfu) | 0xc;
        return;
    case 0x14:
        v->cnt.bar_writes++;
        v->bar_hi = w;
        return;
    case 0x3c:
        note(o, (u32)r, size, val, false);
        v->int_line = (u8)w;
        return;
    default:
        break;
    }
    note(o, (u32)r, size, val, false); /* MSI (kept here) and everything dropped: none of it reaches the function */
    if (!v->msi_shown || reg < WLAN_VCFG_MSI_CAP || reg > WLAN_VCFG_MSI_CAP + 12) {
        v->cnt.dropped++;
        return;
    }
    switch (reg) {
    case WLAN_VCFG_MSI_CAP:
        v->msi_ctrl = (u16)((w >> 16) & 0x71);
        if (((v->msi_ctrl >> 4) & 7) > v->msi_mmc)
            v->msi_ctrl = (u16)((v->msi_ctrl & 1) | (v->msi_mmc << 4));
        break;
    case WLAN_VCFG_MSI_CAP + 4:
        v->msi_lo = w & ~3u;
        break;
    case WLAN_VCFG_MSI_CAP + 8:
        v->msi_hi = w;
        break;
    case WLAN_VCFG_MSI_CAP + 12:
        v->msi_data = (u16)w;
        break;
    default:
        v->cnt.dropped++;
        return;
    }
    v->cnt.msi_writes++;
    if (o->msi_changed && ((v->msi_ctrl & 1) || msi_was))
        o->msi_changed(o->ctx, v->msi_ctrl & 1, ((u64)v->msi_hi << 32) | v->msi_lo, v->msi_data);
}
