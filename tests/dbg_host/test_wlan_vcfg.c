// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_vcfg.c: the guest's configuration space of the passed Bluetooth function, against a fake real function. */
#include "dbg_test.h"
#include "wlan_vcfg.h"
#include <string.h>

#define BAR_IPA 0xb84000000ULL

static u32 real[1024];
static u32 nwr, last_wr_reg, last_wr_val;
static int msi_calls;
static bool msi_en;
static u64 msi_addr;
static u16 msi_dat;

static u32 rd(void *ctx, u32 reg) { return real[reg / 4]; }
static void wr(void *ctx, u32 reg, u32 val)
{
    nwr++;
    last_wr_reg = reg;
    last_wr_val = val;
    if (reg == 0x04)
        real[1] = (real[1] & 0xffff0000u) | (val & 0xffffu);
}
static void msi(void *ctx, bool en, u64 addr, u16 data)
{
    msi_calls++;
    msi_en = en;
    msi_addr = addr;
    msi_dat = data;
}

static struct wlan_vcfg v;
static const struct wlan_vcfg_ops o = {rd, wr, msi, NULL, NULL};

static void setup(void)
{
    memset(real, 0, sizeof real);
    /* run wlan2-i8: 01:00.2 vendor=0x106b device=0x1903 cmd/sts=0x00100000 class/rev=0x0d110001 hdr=0x00800000 subsys=0x1903106b */
    real[0] = 0x1903106b;
    real[1] = 0x00100000;
    real[2] = 0x0d110001;
    real[3] = 0x00800010;
    real[4] = 0x8400000c;
    real[0x2c / 4] = 0x1903106b;
    real[0x34 / 4] = 0x40;
    real[0x50 / 4] = 0x008b7005;
    real[0x100 / 4] = 0x1c010001;
    nwr = 0;
    msi_calls = 0;
    wlan_vcfg_init(&v, BAR_IPA, 0x10000);
    v.msi_shown = true; /* the tests below are of the shown capability; vcfg_msi_hidden_by_default covers init's state */
}

TEST(vcfg_msi_hidden_by_default)
{
    setup();
    wlan_vcfg_init(&v, BAR_IPA, 0x10000);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x06, 2) & 0x10, 0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x34, 1), 0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x50, 4), 0);
    wlan_vcfg_write(&v, &o, 0x54, 4, 0x01f10040);
    wlan_vcfg_write(&v, &o, 0x52, 2, 0x0001);
    CHECK_EQ(msi_calls, 0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x54, 4), 0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x52, 2), 0);
    CHECK_EQ(nwr, 0);
}

TEST(vcfg_identity_and_header)
{
    setup();
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x00, 4), 0x1903106b);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x00, 2), 0x106b);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x02, 2), 0x1903);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x0b, 1), 0x0d);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x0e, 1), 0x00); /* single function, type 0 */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x0c, 4), 0x00000010);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x2c, 4), 0x1903106b);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x3d, 1), 0); /* no INTx */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x06, 2) & 0x10, 0x10);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x34, 1), WLAN_VCFG_MSI_CAP);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x100, 4), 0); /* no extended capability */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x70, 4), 0);  /* PCIe and PM capabilities hidden */
    CHECK_EQ(nwr, 0);
}

TEST(vcfg_other_targets_absent)
{
    setup();
    CHECK_EQ(wlan_vcfg_read(&v, &o, 1u << 15, 4), 0xffffffff); /* device 1 */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 1u << 12, 2), 0xffff);     /* function 1 */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 1u << 20, 4), 0xffffffff); /* bus 1 */
    wlan_vcfg_write(&v, &o, 2u << 12 | 4, 4, 6);
    CHECK_EQ(nwr, 0);
    CHECK_EQ(v.cnt.absent, 4);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x02, 4), 0xffffffff); /* unaligned */
    CHECK_EQ(v.cnt.bad, 1);
}

TEST(vcfg_bar_sizing_and_assignment)
{
    setup();
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x10, 4), 0x8400000c);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x14, 4), 0xb);
    CHECK(wlan_vcfg_bar_home(&v));
    wlan_vcfg_write(&v, &o, 0x10, 4, 0xffffffff);
    wlan_vcfg_write(&v, &o, 0x14, 4, 0xffffffff);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x10, 4), 0xffff000c);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x14, 4), 0xffffffff);
    CHECK(!wlan_vcfg_bar_home(&v));
    wlan_vcfg_write(&v, &o, 0x10, 4, 0x84000000);
    wlan_vcfg_write(&v, &o, 0x14, 4, 0xb);
    CHECK(wlan_vcfg_bar_home(&v));
    CHECK_EQ(nwr, 0); /* the real BAR is never written */
    for (u32 r = 0x18; r <= 0x30; r += r == 0x28 ? 8 : 4) { /* BAR2-5, CardBus, ROM; 0x2c is the subsystem id */
        wlan_vcfg_write(&v, &o, r, 4, 0xffffffff);
        CHECK_EQ(wlan_vcfg_read(&v, &o, r, 4), 0);
    }
    CHECK_EQ(nwr, 0);
}

TEST(vcfg_command_forwarding)
{
    setup();
    real[1] = 0x00100000 | 0x01000000; /* a status RW1C bit set */
    wlan_vcfg_write(&v, &o, 0x04, 2, 0x0007);
    CHECK_EQ(nwr, 1);
    CHECK_EQ(last_wr_reg, 0x04);
    CHECK_EQ(last_wr_val, 0x0006); /* IO space dropped, status half written 0 */
    wlan_vcfg_write(&v, &o, 0x06, 2, 0xffff); /* status only: nothing forwarded */
    CHECK_EQ(nwr, 1);
    wlan_vcfg_write(&v, &o, 0x05, 1, 0x04); /* INTx disable as a byte: the memory/master bits stay */
    CHECK_EQ(last_wr_val, 0x0406);
}

TEST(vcfg_msi_shadow)
{
    setup();
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x50, 4), 0x00800005);
    wlan_vcfg_write(&v, &o, 0x54, 4, 0x01f10040);
    wlan_vcfg_write(&v, &o, 0x58, 4, 0x1);
    wlan_vcfg_write(&v, &o, 0x5c, 2, 0x00a0);
    CHECK_EQ(msi_calls, 0); /* nothing while disabled */
    wlan_vcfg_write(&v, &o, 0x52, 2, 0x0071); /* enable with MME 7: one vector only */
    CHECK_EQ(msi_calls, 1);
    CHECK(msi_en && msi_addr == 0x101f10040ULL && msi_dat == 0xa0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x52, 2), 0x0081);
    wlan_vcfg_write(&v, &o, 0x52, 2, 0);
    CHECK_EQ(msi_calls, 2);
    CHECK(!msi_en);
    CHECK_EQ(nwr, 0); /* the device's own MSI capability is the glue's */
}

/* msi_mmc: the capability offers 1 << msi_mmc messages, the guest's Multiple Message Enable is kept up to that */
TEST(vcfg_msi_multiple_messages)
{
    setup();
    v.msi_mmc = 4;
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x52, 2), 0x0088); /* 64-bit, 16 messages capable */
    wlan_vcfg_write(&v, &o, 0x54, 4, 0x01f10040);
    wlan_vcfg_write(&v, &o, 0x5c, 2, 0x00b0);
    wlan_vcfg_write(&v, &o, 0x52, 2, 0x0041); /* enable, 16 messages */
    CHECK_EQ(msi_calls, 1);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x52, 2), 0x00c9);
    CHECK_EQ((v.msi_ctrl >> 4) & 7, 4);
    wlan_vcfg_write(&v, &o, 0x52, 2, 0x0051); /* 32 asked: clamped to what is offered */
    CHECK_EQ((v.msi_ctrl >> 4) & 7, 4);
    wlan_vcfg_write(&v, &o, 0x52, 2, 0x0001); /* one message */
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x52, 2), 0x0089);
    CHECK_EQ(msi_calls, 3);
}

/* cmd_hold: memory space and bus master stay on in the real function whatever the guest writes (the module pages its memswap working copy
 * by DMA from the os stage on; a guest that clears bus master for BAR sizing or a failed start would abort it), and the guest reads back
 * what it wrote. */
TEST(vcfg_command_hold)
{
    setup();
    real[1] = 0x00100006; /* EL2 left memory and master on at the hand-over */
    v.cmd_hold = 0x0006;
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x04, 2), 0x0006);
    wlan_vcfg_write(&v, &o, 0x04, 2, 0x0000); /* pci.sys sizing a BAR */
    CHECK_EQ(last_wr_val, 0x0006);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x04, 2), 0x0000);
    CHECK_EQ(v.cnt.held, 1);
    wlan_vcfg_write(&v, &o, 0x04, 2, 0x0402);
    CHECK_EQ(last_wr_val, 0x0406);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x04, 2), 0x0402);
    CHECK_EQ(v.cnt.held, 2);
    wlan_vcfg_write(&v, &o, 0x04, 2, 0x0006);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x04, 2), 0x0006);
    CHECK_EQ(v.cnt.held, 2);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x06, 2), 0x0010); /* status: the real half */
}

/* the note hook (diagnostics): every guest write outside the command dword and BAR0 is reported with its byte offset, size, value and whether it
 * reached the real function; the command, BAR0 writes are not reported (the glue logs the command writes itself); a NULL hook changes nothing */
static struct {
    u32 n, off[16], size[16], val[16];
    bool fwd[16];
} nt;

static void note_cb(void *ctx, u32 off, u32 size, u32 val, bool fwd)
{
    if (nt.n < 16) {
        nt.off[nt.n] = off;
        nt.size[nt.n] = size;
        nt.val[nt.n] = val;
        nt.fwd[nt.n] = fwd;
    }
    nt.n++;
}

static const struct wlan_vcfg_ops on = {rd, wr, msi, note_cb, NULL};

TEST(vcfg_note_hook)
{
    setup();
    memset(&nt, 0, sizeof nt);
    real[0x0c / 4] = 0x00800010;
    wlan_vcfg_write(&v, &on, 0x04, 2, 0x0007);    /* command: not reported */
    wlan_vcfg_write(&v, &on, 0x06, 2, 0xffff);    /* status RW1C clear: part of the command dword, not reported, forwards nothing */
    CHECK_EQ(nwr, 1);
    wlan_vcfg_write(&v, &on, 0x10, 4, 0xffffffff); /* BAR0 sizing: not reported */
    wlan_vcfg_write(&v, &on, 0x14, 4, 0xffffffff);
    CHECK_EQ(nt.n, 0);

    wlan_vcfg_write(&v, &on, 0x0c, 2, 0x4020); /* cache line size and latency timer: forwarded as w & 0xffff */
    CHECK_EQ(nt.n, 1);
    CHECK_EQ(nt.off[0], 0x0c);
    CHECK_EQ(nt.size[0], 2);
    CHECK_EQ(nt.val[0], 0x4020);
    CHECK(nt.fwd[0]);
    CHECK_EQ(nwr, 2);
    CHECK_EQ(last_wr_reg, 0x0c);
    CHECK_EQ(last_wr_val, 0x4020);

    wlan_vcfg_write(&v, &on, 0x0e, 1, 0x80); /* header type byte: no lane of the forwarded half */
    CHECK_EQ(nt.n, 2);
    CHECK_EQ(nt.off[1], 0x0e);
    CHECK_EQ(nt.val[1], 0x80);
    CHECK(!nt.fwd[1]);
    CHECK_EQ(nwr, 2);

    wlan_vcfg_write(&v, &on, 0x3c, 1, 0x0b); /* interrupt line: kept in EL2 */
    CHECK_EQ(nt.n, 3);
    CHECK(!nt.fwd[2]);
    CHECK_EQ(nt.val[2], 0x0b);
    CHECK_EQ(nwr, 2);

    wlan_vcfg_write(&v, &on, 0x84, 4, 0x12345678); /* the PCIe capability is hidden: dropped */
    CHECK_EQ(nt.n, 4);
    CHECK_EQ(nt.off[3], 0x84);
    CHECK_EQ(nt.size[3], 4);
    CHECK_EQ(nt.val[3], 0x12345678);
    CHECK(!nt.fwd[3]);
    CHECK_EQ(nwr, 2);
    CHECK_EQ(v.cnt.dropped, 1);

    wlan_vcfg_write(&v, &on, 0x5c, 2, 0x00a0); /* MSI data: kept in EL2, not forwarded */
    CHECK_EQ(nt.n, 5);
    CHECK_EQ(nt.off[4], 0x5c);
    CHECK_EQ(nt.val[4], 0x00a0);
    CHECK(!nt.fwd[4]);
    CHECK_EQ(nwr, 2);

    wlan_vcfg_write(&v, &on, 1u << 12 | 4, 4, 6); /* another function: absent, not the function's write: not reported */
    CHECK_EQ(nt.n, 5);
    CHECK_EQ(nt.val[2] & ~0xffu, 0); /* the value is the size's lanes only */

    nt.n = 0;
    wlan_vcfg_write(&v, &o, 0x0c, 2, 0x1010); /* NULL hook: no call, same forwarding */
    wlan_vcfg_write(&v, &o, 0x84, 4, 1);
    CHECK_EQ(nt.n, 0);
    CHECK_EQ(last_wr_reg, 0x0c);
    CHECK_EQ(last_wr_val, 0x1010);
}

/* wifi1: a second instance answers for device 1 only, and its vendor capability follows the MSI capability in the list */
TEST(vcfg_device_number_and_vendor_capability)
{
    static const u8 vs[20] = {1, 'O', 'B', 'W', 'L', 0, 0, 0, 0, 0, 1, 0, 0, 0xc0, 0xc7, 0xdb, 0x1a, 0x88, 0x64, 1};
    u64 d1 = 1u << 15;

    setup();
    v.dev = 1;
    v.vs_len = sizeof vs;
    memcpy(v.vs, vs, sizeof vs);
    CHECK_EQ(wlan_vcfg_read(&v, &o, 0x00, 4), 0xffffffffu); /* device 0 is not this instance's */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x00, 4), 0x1903106bu);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 1u << 12, 4), 0xffffffffu); /* its function 1 is absent */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x34, 1), WLAN_VCFG_MSI_CAP);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x50, 2), 0x6005); /* MSI, next = the vendor capability */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x60, 4), 0x01170009u); /* id 9, end of list, length 3 + 20, version 1 */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x64, 4), 0x4c57424fu); /* 'OBWL' */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x68, 4), 0);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x6c, 4), 0x100); /* the offset 2^40 */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x70, 4), 0x1adbc7c0u);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x74, 4), 0x00016488u);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x78, 4), 0);
    wlan_vcfg_write(&v, &o, d1 | 0x64, 4, 0); /* read-only */
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x64, 4), 0x4c57424fu);
    /* without MSI the capability is the list's head */
    v.msi_shown = false;
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x34, 1), WLAN_VCFG_VS_CAP);
    CHECK_EQ(wlan_vcfg_read(&v, &o, d1 | 0x06, 2) & 0x10, 0x10);
}
