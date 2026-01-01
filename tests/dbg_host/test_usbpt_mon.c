// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_usbpt.c: the text of `monitor usbpt` and of `monitor usbpt regs`. */
#include "dbg_test.h"
#include "dbg/dbg_usbpt.h"
#include <string.h>

TEST(format_no_ports)
{
    struct el2_usbpt_stat st;
    char buf[1024];

    memset(&st, 0, sizeof st);
    CHECK(dbg_usbpt_format(&st, buf, sizeof buf) == strlen(buf));
    CHECK(strncmp(buf, "usbpt: ports=0x0 ", 17) == 0);
    CHECK(strstr(buf, "usbpt: drd") == NULL);
    CHECK(strstr(buf, "usbpt: foreign=0 dart_touch=0\n") != NULL);
}

TEST(format_two_ports)
{
    struct el2_usbpt_stat st;
    char buf[2048];

    memset(&st, 0, sizeof st);
    st.l1_pa = 0x900000000ULL;
    st.l2_pages = 21;
    st.holes = 9;
    st.ranges = 11;
    st.hid = 1;
    st.cca = 1;
    st.vcpus = 3;
    st.base[1] = 0x702280000ULL;
    st.intid[1] = 0x3a0;
    st.vec[1] = 1451;
    st.fwd[1] = 7;
    st.eoi[1] = 6;
    st.base[2] = 0x702a80000ULL;
    st.intid[2] = 0x3a4;
    st.vec[2] = 1483;
    st.fwd[2] = 100;
    st.eoi[2] = 99;
    st.enabled = 4;
    st.fwd_vcpu[0] = 5;
    st.fwd_vcpu[1] = 0;
    st.fwd_vcpu[2] = 102;
    st.foreign = 2;
    st.dart_touch = 1;
    dbg_usbpt_format(&st, buf, sizeof buf);
    CHECK_STR(buf,
              "usbpt: ports=0x6 l1=0x900000000 l2=21 holes=9 ranges=11\n"
              "usbpt: drd1 intid 928 vec 0x5ab hid PNP0D15 cca 1 fwd=7 eoi=6 enabled=0\n"
              "usbpt: drd2 intid 932 vec 0x5cb hid PNP0D15 cca 1 fwd=100 eoi=99 enabled=1\n"
              "usbpt: fwd_by_vcpu 0=5 1=0 2=102\n"
              "usbpt: foreign=2 dart_touch=1\n"
              "usbpt: phykick drd1=0 (dropped 0) drd2=0 (dropped 0)\n");
    st.hid = 0;
    st.cca = 0;
    st.fwd_vcpu[16] = 9; /* the 17th vCPU of an INPUT_SVC=tick guest */
    st.vcpus = 17;
    dbg_usbpt_format(&st, buf, sizeof buf);
    CHECK(strstr(buf, " 16=9\n") != NULL && strstr(buf, " 17=") == NULL);
    st.vcpus = 40; /* never more than the EL2_USBPT_VCPUS counters */
    st.kick[2] = 3;
    st.kick_cancel[1] = 1;
    dbg_usbpt_format(&st, buf, sizeof buf);
    CHECK(strstr(buf, "usbpt: phykick drd1=0 (dropped 1) drd2=3 (dropped 0)\n") != NULL);
    CHECK(strstr(buf, "hid PNP0D10 cca 0") != NULL);
    CHECK(strstr(buf, " 16=9") != NULL && strstr(buf, " 31=0\n") != NULL && strstr(buf, " 32=") == NULL);
}

struct rf {
    u64 addr[32];
    u32 val[32];
    u32 n;
    u64 fault_at;
};

static int rf_rd(void *ctx, u64 addr, u32 *v)
{
    struct rf *f = ctx;
    u32 val = 0x1000 + f->n;

    if (addr == 0x702280000ULL)
        val = 0x02000020; /* CAPLENGTH 0x20, rest reserved */
    else if (addr == 0x702280004ULL)
        val = 0x03000000 | 0x47f; /* HCSPARAMS1 MaxPorts 3 */
    else if (addr == 0x702280018ULL)
        val = 0x3000;
    if (f->fault_at == addr)
        return 1;
    f->addr[f->n++] = addr;
    *v = val;
    return 0;
}

TEST(format_regs_math)
{
    struct el2_usbpt_stat st;
    struct rf f = {0};
    char buf[1024];
    u64 op = 0x702280000ULL + 0x20, rt = 0x702280000ULL + 0x3000;

    memset(&st, 0, sizeof st);
    st.base[1] = 0x702280000ULL;
    CHECK(dbg_usbpt_format_regs(&st, rf_rd, &f, buf, sizeof buf) == strlen(buf));
    CHECK(strstr(buf, "usbpt: drd1 usbcmd=0x") == buf);
    CHECK(strstr(buf, " portsc1=0x") && strstr(buf, " portsc3=0x") && !strstr(buf, " portsc4="));
    /* three header reads, then usbcmd, usbsts, config, dcbaap lo/hi, erdp0 lo/hi, three PORTSC */
    CHECK_EQ(f.addr[3], op);
    CHECK_EQ(f.addr[4], op + 4);
    CHECK_EQ(f.addr[5], op + 0x38);
    CHECK_EQ(f.addr[6], op + 0x30);
    CHECK_EQ(f.addr[7], op + 0x34);
    CHECK_EQ(f.addr[8], rt + 0x38);
    CHECK_EQ(f.addr[9], rt + 0x3c);
    CHECK_EQ(f.addr[10], op + 0x400);
    CHECK_EQ(f.addr[11], op + 0x410);
    CHECK_EQ(f.addr[12], op + 0x420);
    CHECK_EQ(f.n, 13);
}

TEST(format_regs_fault)
{
    struct el2_usbpt_stat st;
    struct rf f = {0};
    char buf[512];

    memset(&st, 0, sizeof st);
    st.base[2] = 0x702280000ULL;
    f.fault_at = 0x702280004ULL;
    dbg_usbpt_format_regs(&st, rf_rd, &f, buf, sizeof buf);
    CHECK_STR(buf, "usbpt: drd2 <fault 0x702280004>\n");
}

TEST(format_truncation)
{
    struct el2_usbpt_stat st;
    char buf[200];

    memset(&st, 0, sizeof st);
    st.base[1] = 0x702280000ULL;
    st.base[2] = 0x702a80000ULL;
    for (size_t cap = 1; cap < 120; cap++) {
        size_t n;

        memset(buf, 'X', sizeof buf);
        n = dbg_usbpt_format(&st, buf, cap);
        CHECK(buf[cap] == 'X');
        if (cap >= 2) {
            CHECK(n == strlen(buf) && n < cap);
            CHECK(buf[n - 1] == '\n');
        } else {
            CHECK(n == 0);
        }
    }
}

struct df {
    u64 addr[64];
    u32 n;
};

static int df_rd(void *ctx, u64 addr, u32 *v)
{
    struct df *f = ctx;

    f->addr[f->n++] = addr;
    *v = addr == 0x702a28000ULL + 0x8008 ? 0x661d5000 : addr == 0x702a28000ULL + 0x8004 ? 0x21241 : addr == 0x7022ac118ULL ? 0x7e800011 : 0;
    return 0;
}

TEST(format_dart)
{
    struct el2_usbpt_stat st;
    struct df f = {0};
    char buf[1024];

    memset(&st, 0, sizeof st);
    st.base[2] = 0x7022a0000ULL;
    st.dart[2][0] = 0x702a28000ULL;
    st.dart[2][1] = 0x702a80000ULL;
    CHECK(dbg_usbpt_format_dart(&st, df_rd, &f, buf, sizeof buf) == strlen(buf));
    CHECK(strstr(buf, "usbpt: drd2 dart0 0x702a28000 tcr=0x0/0x0 ttbr=0x0/0x0 en=0x0 rec=0x21241,0x661d5000,"));
    CHECK(strstr(buf, "usbpt: drd2 dart1 0x702a80000 "));
    CHECK(strstr(buf, "usbpt: drd2 dwc3 gsts=0x7e800011 buserr=0x0"));
    /* reads only: the first five of an instance are TCR 0x1000/0x1004, TTBR 0x1400/0x1404, ENABLE_STREAMS 0xc00 */
    CHECK_EQ(f.addr[0], 0x702a28000ULL + 0x1000);
    CHECK_EQ(f.addr[4], 0x702a28000ULL + 0xc00);
    CHECK_EQ(f.addr[5], 0x702a28000ULL + 0x8004);
    CHECK_EQ(f.n, 2 * (5 + 11) + 3);
    st.base[2] = 0;
    CHECK_EQ(dbg_usbpt_format_dart(&st, df_rd, &f, buf, sizeof buf), 1);
}
