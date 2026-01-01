/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Early J716 ACE/HPM debug-USB setup over SPMI gen4, without ADT/heap/IRQs. */

#ifdef DBG6

#include "types.h"
#include "utils.h"

#pragma clang section text=".boot_exec.dbg6hpm"

#define SPMI_OPC_WAKEUP   0x13
#define SPMI_OPC_EXT_WRITE 0x00
#define SPMI_OPC_EXT_READ  0x20
#define SPMI_OPC_ZERO_WRITE 0x80

#define SPMI_STATUS       0x200
#define SPMI_CMD          0x210
#define SPMI_REPLY        0x220
#define SPMI_CMD_ACTIVE   BIT(15)
#define SPMI_REPLY_ACK    BIT(15)
#define SPMI_RX_EMPTY     BIT(30)
#define SPMI_TX_EMPTY     BIT(14)

#define TPS_REG_MODE        0x03
#define TPS_REG_CMD1        0x08
#define TPS_REG_DATA1       0x09
#define TPS_REG_POWER_STATE 0x20
#define TPS_CMD_INVALID     0x444d4321
#define TPS_MODE_DBMA       ((u32)'D' | ((u32)'B' << 8) | ((u32)'M' << 16) | ((u32)'a' << 24))
#define TPS_SPMI_SELECT     0x00
#define TPS_SPMI_DATA       0x20
#define TPS_SPMI_SELECT_TRIG BIT(7)
static u8 dbg6_hpm_addr = 0x0c;

static uintptr_t spmi_base;

static int spmi_wait_rx(void)
{
    for (u32 i = 0; i < 1000; i++) {
        if (!(read32(spmi_base + SPMI_STATUS) & SPMI_RX_EMPTY))
            return 0;
        udelay(10);
    }
    return -1;
}

static int spmi_raw(u8 addr, u8 opc, u16 extra, const u8 *in, size_t in_len,
                    u8 *out, size_t out_len)
{
    if (addr != (addr & MASK(4)) || out_len > 16)
        return -1;
    if (!(read32(spmi_base + SPMI_STATUS) & SPMI_TX_EMPTY))
        return -2;
    while (!(read32(spmi_base + SPMI_STATUS) & SPMI_RX_EMPTY))
        (void)read32(spmi_base + SPMI_REPLY);

    write32(spmi_base + SPMI_CMD,
            FIELD_PREP(GENMASK(31, 16), extra) | SPMI_CMD_ACTIVE |
                FIELD_PREP(GENMASK(14, 8), addr) | FIELD_PREP(GENMASK(7, 0), opc));
    for (size_t i = 0; i < in_len;) {
        u32 data = 0;
        for (size_t j = 0; j < 4 && i < in_len;)
            data |= (u32)in[i++] << (j++ * 8);
        write32(spmi_base + SPMI_CMD, data);
    }

    if (spmi_wait_rx())
        return -3;
    u32 reply = read32(spmi_base + SPMI_REPLY);
    if (FIELD_GET(GENMASK(7, 0), reply) != opc || FIELD_GET(GENMASK(14, 8), reply) != addr)
        return -4;

    for (size_t i = 0; i < out_len;) {
        if (read32(spmi_base + SPMI_STATUS) & SPMI_RX_EMPTY)
            return -5;
        u32 data = read32(spmi_base + SPMI_REPLY);
        for (size_t j = 0; j < 4 && i < out_len;)
            out[i++] = data >> (j++ * 8);
    }
    if (FIELD_GET(GENMASK(31, 16), reply) != MASK(out_len))
        return -6;
    if (!out_len && !(reply & SPMI_REPLY_ACK))
        return -7;
    return 0;
}

static int spmi_reg0_write(u8 addr, u8 value)
{
    return spmi_raw(addr, SPMI_OPC_ZERO_WRITE | value, value << 8, NULL, 0, NULL, 0);
}

static int spmi_ext_read(u8 addr, u8 reg, u8 *buf, size_t len)
{
    if (!len || len > 16)
        return -1;
    return spmi_raw(addr, SPMI_OPC_EXT_READ | (len - 1), reg, NULL, 0, buf, len);
}

static int spmi_ext_write(u8 addr, u8 reg, const u8 *buf, size_t len)
{
    if (!len || len > 16)
        return -1;
    return spmi_raw(addr, SPMI_OPC_EXT_WRITE | (len - 1), reg, buf, len, NULL, 0);
}

static int tps_select_reg(u8 reg)
{
    if (spmi_reg0_write(dbg6_hpm_addr, reg))
        return -1;
    u8 val = ~reg;
    for (u32 i = 0; i < 1000; i++) {
        if (spmi_ext_read(dbg6_hpm_addr, TPS_SPMI_SELECT, &val, 1))
            return -2;
        if (val == reg)
            return 0;
        if (val != (reg | TPS_SPMI_SELECT_TRIG))
            return -3;
        mdelay(1);
    }
    return -4;
}

static int tps_read_reg(u8 reg, u8 *data, size_t len)
{
    if (tps_select_reg(reg))
        return -1;
    if (spmi_ext_read(dbg6_hpm_addr, TPS_SPMI_DATA, data, len))
        return -2;
    return len;
}

static int tps_write_reg(u8 reg, const u8 *data, size_t len)
{
    if (tps_select_reg(reg))
        return -1;
    if (spmi_ext_write(dbg6_hpm_addr, TPS_SPMI_DATA, data, len))
        return -2;
    return len;
}

static int tps_command(const char *cmd, const u8 *in, size_t in_len, u8 *out, size_t out_len)
{
    if (in_len && tps_write_reg(TPS_REG_DATA1, in, in_len) < 0)
        return -1;
    if (tps_write_reg(TPS_REG_CMD1, (const u8 *)cmd, 4) < 0)
        return -1;

    for (u32 i = 0; i < 10000; i++) {
        u32 status;
        if (tps_read_reg(TPS_REG_CMD1, (u8 *)&status, 4) != 4)
            return -1;
        if (status == TPS_CMD_INVALID)
            return -1;
        if (!status)
            break;
        udelay(100);
        if (i == 9999)
            return -1;
    }

    if (out_len && tps_read_reg(TPS_REG_DATA1, out, out_len) != (int)out_len)
        return -1;
    return 0;
}

static int tps_lock_status(void)
{
    u32 status;
    if (tps_read_reg(TPS_REG_CMD1, (u8 *)&status, 4) != 4)
        return -1;
    return status ? -1 : 0;
}

static int tps_powerup(void)
{
    u8 state;
    if (tps_read_reg(TPS_REG_POWER_STATE, &state, 1) != 1)
        return -1;
    if (!state)
        return 0;

    const u8 data = 0;
    if (tps_command("SSPS", &data, 1, NULL, 0))
        return -5;
    if (tps_read_reg(TPS_REG_POWER_STATE, &state, 1) != 1)
        return -6;
    return state ? -7 : 0;
}

int dbg6_hpm_powerup(uintptr_t base)
{
    dbg6_hpm_addr = 0x0c;
    spmi_base = base;
    if (spmi_raw(dbg6_hpm_addr, SPMI_OPC_WAKEUP, 0, NULL, 0, NULL, 0))
        return -10;
    mdelay(10);
    return tps_powerup();
}

int dbg6_hpm_powerup_port(uintptr_t base, u8 addr)
{
    dbg6_hpm_addr = addr & 0xf;
    spmi_base = base;
    if (spmi_raw(dbg6_hpm_addr, SPMI_OPC_WAKEUP, 0, NULL, 0, NULL, 0))
        return -10;
    mdelay(10);
    return tps_powerup();
}

int dbg6_hpm_read_port_reg(u8 reg, u8 *data, size_t len)
{
    if (!spmi_base || !data || !len || len > 16)
        return -1;
    return tps_read_reg(reg, data, len);
}

int dbg6_hpm_enable_debugusb(void)
{
    const u8 key[4] = {'6', '1', '7', 'J'};
    const u8 key_null[4] = {0};
    const u8 vdm[] = {0x06, 0x46, 0x82, 0x01};
    u8 out = 0;
    u8 en = 1;
    u32 mode = 0;

    if (tps_lock_status()) {
        if (tps_command("Gaid", NULL, 0, NULL, 0))
            return -1;
        mdelay(20);
    }
    if (tps_command("LOCK", key, 4, &out, 1) || (out & 0xf))
        return -2;
    if (tps_command("DBMa", &en, 1, &out, 1) || (out & 0xf))
        return -3;
    if (tps_read_reg(TPS_REG_MODE, (u8 *)&mode, 4) != 4 || mode != TPS_MODE_DBMA)
        return -4;
    if (tps_command("DVEn", vdm, sizeof(vdm), &out, 1) || (out & 0xf))
        return -5;

    en = 0;
    if (tps_command("DBMa", &en, 1, NULL, 0))
        return -6;
    if (tps_command("LOCK", key_null, 4, NULL, 0))
        return -7;
    return 0;
}

int dbg6_hpm_disable_apple_debugusb(void)
{
    const u8 key[4] = {'6', '1', '7', 'J'};
    const u8 key_null[4] = {0};
    const u8 vdm_exit[] = {0x06, 0x46, 0x82, 0x03}; /* action 0x4606 + EXIT bit 25 */
    u8 out = 0;
    u8 en = 1;

    if (tps_lock_status()) {
        if (tps_command("Gaid", NULL, 0, NULL, 0))
            return -1;
        mdelay(20);
    }
    if (tps_command("LOCK", key, 4, &out, 1) || (out & 0xf))
        return -2;
    if (tps_command("DBMa", &en, 1, &out, 1) || (out & 0xf))
        return -3;
    if (tps_command("DVEn", vdm_exit, sizeof(vdm_exit), &out, 1) || (out & 0xf))
        return -4;

    en = 0;
    if (tps_command("DBMa", &en, 1, NULL, 0))
        return -5;
    if (tps_command("LOCK", key_null, 4, NULL, 0))
        return -6;
    return 0;
}

#pragma clang section text=""

#endif
