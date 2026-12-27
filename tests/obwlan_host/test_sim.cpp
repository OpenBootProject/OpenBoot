// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The obwlan driver itself (win/network/obwlan-n1/kmdf/obwlan.cpp, unchanged) on this host: thin stand-ins for the kernel and the frameworks (fakewdk.h), a firmware that speaks the
 * real rings and messages in the driver's own buffer, the vendor capability of EL2, access points with moods, and a Windows that gives tasks at the times of the driver logs of
 * 2026-12-22. The clock is simulated: a day passes in a moment. What is checked: Windows gets an answer to every task inside its 30 s, no lock is taken twice, no device address
 * leaves the buffer, and whatever goes wrong the link comes back once the cause is gone. None of this is a result on hardware: the firmware's behaviour here is what the
 * logs and the protocol notes say, and a guess where they are silent (the interface restart, the function's reset). */
#include "fakewdk.h"
#define OBW_KVA_OK(va) 1
#include "../../win/network/obwlan-n1/kmdf/obwlan.cpp"

static int g_fails;
static const char *g_scene = "";
#define CHECK(c)                                                                                  \
    do {                                                                                          \
        if (!(c)) {                                                                               \
            printf("FAIL %s, line %d, at %.1f s: %s\n", g_scene, __LINE__, (double)ObwMs() / 1000, #c); \
            g_fails++;                                                                            \
        }                                                                                         \
    } while (0)

ULONGLONG g_now;
int g_irql, g_holds;
ULONG g_barMem[0x800];
WDI_TASK_CONNECT_PARAMETERS g_connect;
static WDFDEVICE g_dev;
static OBW_FDO *F(void) { return ObwGet(g_dev); }

/* ---- memory the chip can reach ---- */
#define DMA_OFF 0x10000000000ull
static struct { u8 *va; u64 pa; size_t n; } g_blk[4];
void *MmAllocateContiguousMemorySpecifyCache(size_t n, PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS, PHYSICAL_ADDRESS, int)
{
    static u64 next;

    for (auto &b : g_blk)
        if (!b.va) {
            b.va = (u8 *)aligned_alloc(PAGE_SIZE, n);
            memset(b.va, 0x5a, n);
            b.n = n;
            b.pa = (u64)lo.QuadPart + (next += 0x2000000);
            return b.va;
        }
    assert(!"a fourth buffer in one boot");
    return NULL;
}
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID p)
{
    PHYSICAL_ADDRESS a;

    a.QuadPart = 0;
    for (auto &b : g_blk)
        if (b.va && (u8 *)p >= b.va && (u8 *)p < b.va + b.n)
            a.QuadPart = (LONGLONG)(b.pa + (u64)((u8 *)p - b.va));
    return a;
}
BOOLEAN MmIsAddressValid(PVOID p) { return MmGetPhysicalAddress(p).QuadPart != 0; }
void *MmMapIoSpaceEx(PHYSICAL_ADDRESS, size_t, ULONG) { return g_barMem; }
static u8 *host(u64 dev, u32 n) /* what the firmware may touch: the driver's buffer, nothing else */
{
    for (auto &b : g_blk)
        if (b.va && dev + DMA_OFF >= b.pa && dev + DMA_OFF + n <= b.pa + b.n)
            return b.va + (dev + DMA_OFF - b.pa);
    assert(!"the chip was given an address outside the buffer");
    return NULL;
}

/* ---- the registry ---- */
struct RegVal { char path[128], name[40]; ULONG type, n; u8 d[1700]; };
static RegVal g_reg[2600];
static u32 g_nreg;
static struct { char path[128]; BOOLEAN vol; } g_keys[16];
static void narrow(const UNICODE_STRING *u, char *o, size_t cap)
{
    size_t i;

    for (i = 0; i < u->Length / 2u && i + 1 < cap; i++)
        o[i] = (char)u->Buffer[i];
    o[i] = 0;
}
static int key_at(const char *p)
{
    for (int i = 0; i < 16; i++)
        if (!strcmp(g_keys[i].path, p))
            return i;
    return -1;
}
static NTSTATUS key_open(const char *p, WDFKEY *k)
{
    *k = fk_new('k', NULL);
    snprintf((*k)->key, sizeof (*k)->key, "%s", p);
    return 0;
}
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE, ULONG which, ULONG, WDF_OBJECT_ATTRIBUTES *, WDFKEY *k) { return key_open(which == PLUGPLAY_REGKEY_DEVICE ? "DEV" : "DRV", k); }
NTSTATUS WdfRegistryCreateKey(WDFKEY, const UNICODE_STRING *n, ULONG, ULONG opt, ULONG *, WDF_OBJECT_ATTRIBUTES *, WDFKEY *k)
{
    char p[128];
    int i;

    narrow(n, p, sizeof p);
    if (key_at(p) < 0) {
        i = key_at("");
        assert(i >= 0);
        snprintf(g_keys[i].path, sizeof g_keys[i].path, "%s", p);
        g_keys[i].vol = opt == REG_OPTION_VOLATILE;
    }
    return key_open(p, k);
}
NTSTATUS WdfRegistryOpenKey(WDFKEY, const UNICODE_STRING *n, ULONG, WDF_OBJECT_ATTRIBUTES *, WDFKEY *k)
{
    char p[128];

    narrow(n, p, sizeof p);
    return key_at(p) < 0 ? STATUS_OBJECT_NAME_NOT_FOUND : key_open(p, k);
}
VOID WdfRegistryClose(WDFKEY k) { free(k); }
static RegVal *reg(const char *path, const char *name, int add)
{
    for (u32 i = 0; i < g_nreg; i++)
        if (!strcmp(g_reg[i].name, name) && !strcmp(g_reg[i].path, path))
            return &g_reg[i];
    if (!add)
        return NULL;
    assert(g_nreg < ARRAYSIZE(g_reg));
    snprintf(g_reg[g_nreg].path, 128, "%s", path);
    snprintf(g_reg[g_nreg].name, 40, "%s", name);
    return &g_reg[g_nreg++];
}
NTSTATUS WdfRegistryQueryValue(WDFKEY k, const UNICODE_STRING *n, ULONG cap, PVOID p, ULONG *got, ULONG *type)
{
    char nm[40];
    RegVal *v;

    narrow(n, nm, sizeof nm);
    v = reg(k->key, nm, 0);
    if (!v)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *got = v->n;
    *type = v->type;
    if (v->n > cap)
        return ST_(0x80000005u);
    memcpy(p, v->d, v->n);
    return 0;
}
NTSTATUS WdfRegistryAssignValue(WDFKEY k, const UNICODE_STRING *n, ULONG type, ULONG len, const void *p)
{
    char nm[40];
    RegVal *v;

    assert(!g_irql);
    narrow(n, nm, sizeof nm);
    if (!strcmp(k->key, "DEV") && nm[0] == 'L') /* the driver's own log is read from its memory here */
        return 0;
    v = reg(k->key, nm, 1);
    assert(len <= sizeof v->d);
    v->type = type;
    v->n = len;
    memcpy(v->d, p, len);
    return 0;
}
static void reg_dw(const char *path, const char *name, u32 val)
{
    RegVal *v = reg(path, name, 1);

    v->type = REG_DWORD;
    v->n = 4;
    memcpy(v->d, &val, 4);
}
#define RING_KEY "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\OpenBootLog"
static u32 ring_seq(void) { RegVal *v = reg(RING_KEY, "obwlan.Next", 0); return v ? *(u32 *)v->d : 0; }
static const char *ring_line(u32 seq) /* the line with that number, or "" */
{
    static char o[4][200];
    static int k;
    char nm[20], *p = o[k = (k + 1) & 3];
    RegVal *v;
    u32 i;

    snprintf(nm, sizeof nm, "obwlan.%03u", seq % 256);
    v = reg(RING_KEY, nm, 0);
    p[0] = 0;
    for (i = 0; v && i < v->n / 2; i++)
        p[i] = (char)((u16 *)v->d)[i], p[i + 1] = 0;
    return p[0] == '#' && (u32)atoi(p + 1) == seq ? p : "";
}
static u32 ring_count(u32 from, const char *what)
{
    u32 n = 0;

    for (u32 s = from + 1; s <= ring_seq(); s++)
        n += strstr(ring_line(s), what) != NULL;
    return n;
}

/* ---- access points ---- */
struct Ap { u8 bssid[6], band, chan; int rssi; BOOLEAN on; u32 refuse; u32 ms; u32 comeback; ULONGLONG asked; BOOLEAN mute; };
static Ap g_ap[4];
static Ap g_other = {{0x02, 0, 0, 0, 0, 9}, 1, 44, -70, 1}; /* a neighbour's network: never a candidate, always on the air unless the radio is deaf */
static void ap_reset(void)
{
    static const Ap def[4] = {{{0x02, 0, 0, 0, 0, 1}, 1, 44, -44, 1, 0, 200, 0, 0, 0},   /* near, 5 GHz */
                              {{0x02, 0, 0, 0, 0, 2}, 2, 85, -34, 1, 0, 200, 0, 0, 0},   /* near, 6 GHz */
                              {{0x02, 0, 0, 0, 0, 3}, 0, 6, -50, 1, 0, 200, 0, 0, 0},    /* near, 2.4 GHz */
                              {{0x02, 0, 0, 0, 0, 4}, 2, 37, -61, 1, 0, 1500, 0, 0, 0}}; /* far, 6 GHz */

    memcpy(g_ap, def, sizeof def);
}
static void ap_all(u32 refuse, BOOLEAN on)
{
    for (auto &a : g_ap) {
        a.refuse = refuse;
        a.on = on;
    }
}
static const u8 g_ssid[4] = {'n', 'e', 't', '1'};
static u32 beacon(const Ap *a, u8 *fr) /* an 802.11 beacon: WPA2 / WPA3 transition mode */
{
    const u8 *name = a == &g_other ? (const u8 *)"next" : g_ssid;
    static const u8 rsn[] = {0x30, 24, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 8, 0x80, 0};
    u32 n = 36;

    memset(fr, 0, 36);
    fr[0] = 0x80;
    memcpy(fr + 0x10, a->bssid, 6);
    fr[32] = 100;
    fr[n++] = 0;
    fr[n++] = sizeof g_ssid;
    memcpy(fr + n, name, sizeof g_ssid);
    n += sizeof g_ssid;
    memcpy(fr + n, rsn, sizeof rsn);
    return n + (u32)sizeof rsn;
}

/* ---- the firmware ---- */
struct Fw {
    u32 exec, ipc;
    u64 ctx;
    BOOLEAN silent;               /* takes and says nothing */
    BOOLEAN ifUp, trOpen[64];
    u32 st;                       /* 0 idle, 1 joining, 2 associated */
    u8 bssid[6];
    ULONGLONG joinAt, keyAt, discAt, scanAt, beaconAt;
    u32 joinCode, scanStatus, beaconN;
    u8 scanHandle;
    u16 mtrTail, trTail[64], crHead[OBW_NCR];
    u32 txMode;                   /* 0: frames are acknowledged, 1: nothing is completed, 2: nothing is acknowledged */
    u32 badStatus;                /* the link status query answers with this status */
    u32 late;                     /* the next response comes this many ms late */
    BOOLEAN badKey, once15;       /* the handshake fails always / once */
    u32 badReads, noData, noFrame; /* so many reads of the stage return all ones; so many opens of the data-rx ring are refused; so many completions are lost */
    struct { ULONGLONG at; u32 ring, len; u8 m[0x260]; } q[48];
    u32 nq, nConn, nIface, nReset;
};
static Fw fw;
static BOOLEAN g_irq, g_intrOn, g_offer, g_resetFails, g_noRestart, g_barDead; /* g_barDead: nobody answers at the registers, a read would be a bugcheck */
static ULONGLONG g_el2At;
static u32 g_el2State, g_el2Count;

static void fw_fresh(void)
{
    u32 n = fw.nReset;

    memset(&fw, 0, sizeof fw);
    fw.exec = 2;
    fw.nReset = n;
}
static void fw_post(u32 ring, const u8 *m, u32 len, u32 ms)
{
    assert(fw.nq < ARRAYSIZE(fw.q) && len <= sizeof fw.q[0].m);
    fw.q[fw.nq].at = g_now + (ULONGLONG)ms * 10000;
    fw.q[fw.nq].ring = ring;
    fw.q[fw.nq].len = len;
    memcpy(fw.q[fw.nq++].m, m, len);
}
static void fw_event(u32 id, u32 status, const u8 *body, u32 n, u32 ms)
{
    u8 m[0x260] = {OBW_ACI_EVT, 0x18};

    obw_p16(m + 0x0e, status);
    obw_p16(m + 0x10, 0x18 + n);
    obw_p32(m + 0x14, 0x80000000u | id);
    if (n)
        memcpy(m + 0x18, body, n);
    fw_post(OBW_RS, m, 0x18 + n, ms); /* aciw sends most events on the command pool */
}
static void fw_cmd(u32 cmd, u32 seq, const u8 *b, u32 n)
{
    u8 r[0x260] = {OBW_ACI_RSP, 0x18};
    u32 len = 0x18, st = 0, ms = 4;

    switch (cmd) {
    case 0x0000:
        len = 0xa8;
        obw_p32(r + 0x18, 0x11);
        strcpy((char *)r + 0x20, "sim");
        break;
    case 0x0001:
        st = fw.ifUp ? 322 : 0;
        break;
    case 0x0002:
        st = fw.ifUp ? 322 : 0;
        fw.ifUp = 1;
        fw.nIface++;
        break;
    case 0x0003:
        st = fw.ifUp ? 0 : 323;
        fw.ifUp = 0;
        fw.st = 0;
        fw.joinAt = fw.keyAt = 0;
        break;
    case 0x0013:
    case 0x002f: {
        static const u8 ch[4][4] = {{44, 1, 0, 0}, {85, 2, 0, 0}, {6, 0, 0, 0}, {37, 2, 0, 0}};

        r[0x18] = 4;
        memcpy(r + 0x19, ch, 16);
        len = 0x19 + 16;
        break;
    }
    case 0x000a:
        r[0x18] = 'U';
        r[0x19] = 'S';
        len = 0x1a;
        break;
    case 0x0014:
        st = fw.badStatus ? fw.badStatus : fw.st == 2 ? 0 : 329;
        if (!st) {
            len = 0x20 + 4 + 0x73;
            obw_p16(r + 0x20, 0x010c);
            obw_p16(r + 0x22, 0x73);
            r[0x25] = (u8)-44;
            r[0x24 + 0x10] = 44;
        }
        break;
    case 0x1000f:
        if (fw.scanAt) { /* one of an earlier device instance still runs */
            st = 350;
            break;
        }
        fw.scanHandle = b[0];
        fw.scanAt = g_now + 38000000;
        fw.scanStatus = 0;
        fw.beaconAt = g_now + 1000000;
        fw.beaconN = 0;
        break;
    case 0x10001:
        if (fw.scanAt) {
            fw.scanAt = g_now + 50000;
            fw.scanStatus = 1;
            fw.beaconAt = 0;
        }
        break;
    case 0x20000: { /* connect */
        Ap *a = NULL;

        fw.nConn++;
        if (fw.st) {
            st = 333;
            break;
        }
        if (!fw.ifUp) {
            st = 323;
            break;
        }
        for (auto &x : g_ap)
            if (!memcmp(x.bssid, b + 1, 6))
                a = &x;
        assert(a);
        fw.st = 1;
        memcpy(fw.bssid, a->bssid, 6);
        fw.joinCode = 0;
        fw.joinAt = g_now + (ULONGLONG)a->ms * 10000;
        if (a->mute)
            fw.joinAt = ~0ull;
        else if (!a->on) {
            fw.joinCode = 308;
            fw.joinAt = g_now + 15000000;
        } else if (a->refuse)
            fw.joinCode = a->refuse;
        else if (a->comeback) { /* the old association lives on for a while after the first question */
            if (!a->asked)
                a->asked = g_now;
            if (g_now < a->asked + (ULONGLONG)a->comeback * 10000) {
                fw.joinCode = 130;
                fw.joinAt = g_now + 500000;
            } else
                a->comeback = 0;
        }
        if (!fw.joinCode && (fw.badKey || fw.once15)) {
            fw.joinCode = 15;
            fw.joinAt = g_now + 9000000;
            fw.once15 = 0;
        }
        break;
    }
    case 0x20001:
        if (!fw.st)
            st = 326;
        else
            fw.discAt = g_now + 30000;
        fw.st = 0;
        fw.joinAt = fw.keyAt = 0;
        break;
    default:
        break;
    }
    (void)n;
    obw_p16(r + 0x0e, st);
    obw_p16(r + 0x10, len);
    obw_p16(r + 0x12, seq);
    obw_p32(r + 0x14, cmd);
    fw_post(OBW_RS, r, len, ms + fw.late);
    fw.late = 0;
}
static int fw_msg(const u8 *m)
{
    u32 id = obw_g16(m + 4);

    if (m[0] == 1) {
        if (fw.trOpen[id])
            return 0;
        if (id == OBW_ID_DRX_TR && fw.noData) {
            fw.noData--;
            return 0;
        }
        fw.trOpen[id] = 1;
        fw.trTail[id] = 0;
    } else if (m[0] == 2)
        fw.crHead[obw_g16(m + 6)] = 0;
    else if (m[0] == 3) {
        id = obw_g16(m + 2);
        if (!fw.trOpen[id])
            return 0;
        fw.trOpen[id] = 0;
    }
    return 1;
}
static void put_cd(u8 *e, u32 status, u32 ring, u32 tag, u32 len, u32 word)
{
    memset(e, 0, 16);
    e[0] = 1;
    e[1] = (u8)status;
    obw_p16(e + 2, ring);
    obw_p16(e + 4, tag);
    e[6] = (u8)len;
    e[7] = (u8)(len >> 8);
    obw_p32(e + 12, word);
}
static ULONGLONG fw_next(void) /* when something happens by itself */
{
    ULONGLONG t = ~0ull, k[5] = {fw.joinAt, fw.keyAt, fw.discAt, fw.scanAt, fw.beaconAt};

    if (fw.silent || fw.exec != 2)
        return t;
    for (u32 i = 0; i < 5; i++)
        if (k[i] && k[i] < t)
            t = k[i];
    for (u32 i = 0; i < fw.nq; i++)
        if (fw.q[i].at < t)
            t = fw.q[i].at;
    return t;
}
static void fw_tick(void)
{
    u8 *b;
    u16 h;

    if (g_el2At && g_now >= g_el2At) {
        g_el2At = 0;
        g_el2Count++;
        if (g_resetFails) {
            g_el2State = OBW_CAP_CTL_FAILED;
            g_barDead = 1;
        } else {
            g_barDead = 0;
            fw_fresh();
            fw.nReset++;
            g_el2State = OBW_CAP_CTL_DONE;
        }
    }
    if (fw.exec != 2 || fw.ipc != 2 || fw.silent)
        return;
    b = host(fw.ctx, OBW_TOTAL);
    h = (u16)obw_g16(b + OBW_IDX_TR_HEAD);
    assert(h < OBW_MSG_N);
    while (fw.mtrTail != h) {
        const u8 *e = b + OBW_MTR + 16 * fw.mtrTail;
        int ok = fw_msg(host(obw_g32(e + 4) | (u64)obw_g32(e + 8) << 32, OBW_MSG_SZ));

        put_cd(b + OBW_MCR + 16 * fw.crHead[0], ok ? 4 : 8, 0, obw_g16(e + 12), 0, 0);
        fw.crHead[0] = obw_next(fw.crHead[0], OBW_MSG_N);
        fw.mtrTail = obw_next(fw.mtrTail, OBW_MSG_N);
        obw_p16(b + OBW_IDX_CR_HEAD, fw.crHead[0]);
        obw_p16(b + OBW_IDX_TR_TAIL, fw.mtrTail);
        g_irq = 1;
    }
    if (fw.trOpen[OBW_RQ]) {
        h = (u16)obw_g16(b + OBW_IDX_TR_HEAD + 2 * OBW_RQ);
        assert(h < OBW_RING_N);
        while (fw.trTail[OBW_RQ] != h) {
            const u8 *e = b + obw_tr_off(OBW_RQ) + 16 * fw.trTail[OBW_RQ];
            const u8 *m = host(obw_g32(e + 4) | (u64)obw_g32(e + 8) << 32, OBW_CMD_SZ);

            put_cd(b + obw_cr_off(OBW_RQ) + 16 * fw.crHead[OBW_RQ], 4, OBW_RQ, obw_g16(e + 12), 0, 0);
            fw.crHead[OBW_RQ] = obw_next(fw.crHead[OBW_RQ], OBW_RING_N);
            fw.trTail[OBW_RQ] = obw_next(fw.trTail[OBW_RQ], OBW_RING_N);
            obw_p16(b + OBW_IDX_CR_HEAD + 2 * OBW_RQ, fw.crHead[OBW_RQ]);
            obw_p16(b + OBW_IDX_TR_TAIL + 2 * OBW_RQ, fw.trTail[OBW_RQ]);
            fw_cmd(obw_g32(m + 0x14), obw_g16(m + 0x12), m + 0x18, obw_g16(m + 0x10) - 0x18u);
        }
    }
    if (fw.discAt && g_now >= fw.discAt) {
        fw.discAt = 0;
        fw_event(OBW_EVT_DISCONN_COMPLETE, 0, NULL, 0, 0);
    }
    if (fw.joinAt && g_now >= fw.joinAt) {
        u8 body[0x60] = {0};

        fw.joinAt = 0;
        if (fw.joinCode)
            fw.st = 0;
        else {
            fw.st = 2;
            fw.keyAt = g_now + 100000;
        }
        fw_event(OBW_EVT_CONNECT_COMPLETE, fw.joinCode, body, sizeof body, 0);
    }
    if (fw.keyAt && g_now >= fw.keyAt) {
        u8 body[0x28] = {0, 0, 0, 0, 7};

        fw.keyAt = 0;
        fw_event(OBW_EVT_4WAY, 0, body, sizeof body, 0);
    }
    while (fw.beaconAt && g_now >= fw.beaconAt) {
        if (fw.beaconN >= 5)
            fw.beaconAt = 0;
        else {
            const Ap *a = fw.beaconN == 4 ? &g_other : &g_ap[fw.beaconN];

            fw.beaconN++;
            u8 m[0x260] = {OBW_ACI_MGT, 0x18}, *rt = m + 0x18;
            u32 fl = beacon(a, rt + 13);

            fw.beaconAt += 5000000;
            obw_p16(rt + 2, 13);
            obw_p32(rt + 4, 1u << 3 | 1u << 5);
            obw_p16(rt + 8, obw_chan_freq(a->chan, a->band));
            rt[12] = (u8)a->rssi;
            obw_p16(m + 0x10, 0x18 + 13 + fl);
            if (a->on)
                fw_post(OBW_MG, m, 0x18 + 13 + fl, 0);
        }
    }
    if (fw.scanAt && g_now >= fw.scanAt) {
        u8 body[9] = {(u8)fw.scanStatus, 0, 0, 0, 0, 0, 0, 0, fw.scanHandle};

        fw.scanAt = 0;
        fw_event(OBW_EVT_SCAN_COMPLETE, 0, body, sizeof body, 0);
    }
    for (u32 i = 0; i < fw.nq;) { /* what is due goes into the buffers the host has posted, in order */
        u32 id = fw.q[i].ring;
        u16 t = fw.trTail[id];

        if (fw.q[i].at > g_now || t == obw_g16(b + OBW_IDX_TR_HEAD + 2 * id)) {
            i++;
            continue;
        }
        const u8 *e = b + obw_tr_off(id) + 16 * t;

        memcpy(host(obw_g32(e + 4) | (u64)obw_g32(e + 8) << 32, fw.q[i].len), fw.q[i].m, fw.q[i].len);
        put_cd(b + obw_cr_off(id) + 16 * fw.crHead[id], 4, id, obw_g16(e + 12), fw.q[i].len, 0);
        fw.crHead[id] = obw_next(fw.crHead[id], OBW_RING_N);
        fw.trTail[id] = obw_next(t, OBW_RING_N);
        obw_p16(b + OBW_IDX_TR_TAIL + 2 * id, fw.trTail[id]);
        obw_p16(b + OBW_IDX_CR_HEAD + 2 * id, fw.crHead[id]);
        g_irq = 1;
        fw.nq--;
        memmove(&fw.q[i], &fw.q[i + 1], (fw.nq - i) * sizeof fw.q[0]);
    }
    for (u32 id = OBW_ID_DTX_MC; id < OBW_ID_DTX_UC + 4 && fw.txMode != 1; id++) { /* the frames of a ring end together: one completion names the last */
        h = (u16)obw_g16(b + OBW_IDX_TR_HEAD + 2 * id);
        if (!fw.trOpen[id] || h == fw.trTail[id])
            continue;
        fw.trTail[id] = h;
        if (fw.noFrame) {
            fw.noFrame--;
            continue;
        }
        put_cd(b + OBW_DTX_CR + 32 * fw.crHead[OBW_SLOT_DTX_CR], 4, id, (h - 1u) & (OBW_DTX_N - 1u), 0, fw.txMode == 2 || fw.st != 2 ? 0x44 : 0);
        fw.crHead[OBW_SLOT_DTX_CR] = obw_next(fw.crHead[OBW_SLOT_DTX_CR], OBW_DTX_CRN);
        obw_p16(b + OBW_IDX_CR_HEAD + 2 * OBW_SLOT_DTX_CR, fw.crHead[OBW_SLOT_DTX_CR]);
        g_irq = 1;
    }
}
ULONG sim_rd(ULONG off)
{
    CHECK(!g_barDead && !g_el2At);
    if (off == OBW_R_EXEC_STAGE && fw.badReads) {
        fw.badReads--;
        return ~0u;
    }
    return off == OBW_R_EXEC_STAGE ? fw.exec : off == OBW_R_IPC_STATUS ? fw.ipc : 0;
}
void sim_wr(ULONG off, ULONG v)
{
    static u32 lo, hi;

    CHECK(!g_barDead && !g_el2At);
    if (off == OBW_R_CTX_LO)
        lo = v;
    else if (off == OBW_R_CTX_HI)
        hi = v;
    else if (off == OBW_R_IPC_CONTROL && fw.exec == 2 && !fw.silent) {
        assert(v == fw.ipc + 1); /* 1 on a fresh function, then 2 */
        fw.ipc = v;
        fw.ctx = lo | (u64)hi << 32;
    }
}

/* ---- the bus: the vendor capability EL2 shows ---- */
static ULONG cfg_rd(PVOID, ULONG, PVOID p, ULONG off, ULONG n)
{
    u8 c[0x1c] = {9, 0, (u8)(g_offer ? 0x1c : 0x17), 1, 'O', 'B', 'W', 'L'};

    obw_p64(c + 8, DMA_OFF);
    memcpy(c + 0x10, "\x02\x10\x20\x30\x40\x50", 6);
    c[0x16] = (u8)(g_offer ? 3 : 1);
    if (g_offer)
        obw_p32(c + 0x18, g_el2State | g_el2Count << 8);
    for (u32 i = 0; i < n; i++)
        ((u8 *)p)[i] = off + i >= 0x60 && off + i < 0x60 + sizeof c ? c[off + i - 0x60] : 0;
    return n;
}
static ULONG cfg_wr(PVOID, ULONG, PVOID p, ULONG off, ULONG n)
{
    CHECK(g_offer && off == OBW_CAP + OBW_CAP_CTL && n == 4 && obw_g32((u8 *)p) == OBW_CAP_CTL_RESET); /* nothing else is ever written */
    g_el2At = g_now + 4000000;
    g_el2State = OBW_CAP_CTL_BUSY;
    return n;
}
static VOID cfg_put(PVOID) {}
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE, const GUID *, PINTERFACE i, USHORT, USHORT, PVOID)
{
    BUS_INTERFACE_STANDARD *b = (BUS_INTERFACE_STANDARD *)i;

    b->InterfaceDereference = cfg_put;
    b->GetBusData = cfg_rd;
    b->SetBusData = cfg_wr;
    return 0;
}

/* ---- objects and time ---- */
static WDFOBJECT g_obj[64]; /* the device's: freed with it */
static u32 g_nobj;
WDFOBJECT fk_new(int kind, const WDF_OBJECT_ATTRIBUTES *a)
{
    WDFOBJECT o = (WDFOBJECT)calloc(1, sizeof *o);

    o->kind = kind;
    if (a) {
        o->parent = a->ParentObject;
        if (a->ctx)
            o->ctx = calloc(1, a->ctx);
    }
    if (kind != 'k' && kind != 'm')
        g_obj[g_nobj++] = o;
    return o;
}
VOID WdfObjectDelete(WDFOBJECT o)
{
    free(o->mem);
    free(o);
}
VOID WdfWorkItemFlush(WDFWORKITEM w)
{
    for (u32 n = 0; w->armed; n++) {
        assert(n < 1000);
        w->armed = 0;
        w->fn(w);
    }
}
static BOOLEAN g_restart;
VOID WdfDeviceSetFailed(WDFDEVICE d, int act)
{
    CHECK(d == g_dev && act == WdfDeviceFailedAttemptRestart && !g_holds && !g_restart);
    g_restart = !g_noRestart;
}
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *, WDF_OBJECT_ATTRIBUTES *a, WDFDEVICE *d)
{
    *d = g_dev = fk_new('d', a);
    return 0;
}
static void irq(void)
{
    if (!g_irq || !g_intrOn)
        return;
    g_irq = 0;
    if (ObwIsr(F()->intrs[0], 0) && F()->intrs[0]->armed) {
        F()->intrs[0]->armed = 0;
        g_irql++;
        ObwDpc(F()->intrs[0], g_dev);
        g_irql--;
    }
}
void sim_wait(ULONGLONG t, BOOLEAN *ev)
{
    ULONGLONG end = g_now + t;

    fw_tick();
    irq();
    while (g_now < end && !(ev && *ev)) {
        g_now += end - g_now < 10000 ? end - g_now : 10000;
        fw_tick();
        irq();
    }
}

/* ---- Windows ---- */
static struct {
    BOOLEAN tries, answers;    /* gives connect tasks by itself; connects when the extension asks for it */
    BOOLEAN conn, scan, code10, hasKey, user;
    BOOLEAN wired, wiredDue;   /* Windows has its network over a cable; the extension's answer to the driver's question is on its way */
    u32 tx, taskTx, scanTx, second, round;
    ULONGLONG taskAt, nextAt, scanNext, abortAt, upAt;
    u32 nTask, nUp, nFail, nDown, nAsk, nWhy, nRestart, maxMs, lastCode, lastFlags, lastJoins;
    WIFIREQUEST req[8];
} W;
static void win_send(UINT16 id, const u8 *tlv, u32 n)
{
    WIFIREQUEST r = NULL;

    for (auto &q : W.req) {
        if (!q)
            q = (WIFIREQUEST)calloc(1, sizeof *q);
        if (!q->busy || q->done) {
            r = q;
            break;
        }
    }
    assert(r); /* eight requests nobody has completed */
    memset(r, 0, sizeof *r);
    r->busy = 1;
    r->id = id;
    r->len = OBW_WDI_HDR + n;
    r->cap = sizeof r->b;
    assert(r->len <= r->cap);
    obw_p32(r->b + 8, ++W.tx);
    if (n)
        memcpy(r->b + OBW_WDI_HDR, tlv, n);
    ObwSendCommand(g_dev, r);
}
static void win_key(void) /* the extension's pre-association */
{
    u8 t[4 + OBW_IHV_SECRET_LEN];
    struct obw_ihv_secret s;

    memset(&s, 0, sizeof s);
    s.kind = OBW_IHV_KIND_PASS;
    s.ssidLen = sizeof g_ssid;
    memcpy(s.ssid, g_ssid, sizeof g_ssid);
    s.passLen = 9;
    memcpy(s.pass, "not-a-key", 9);
    memset(s.pmk, 0x11, 32);
    obw_tlv(t, OBW_IHV_TLV, OBW_IHV_SECRET_LEN);
    (void)obw_ihv_put_secret(t + 4, &s);
    win_send(WDI_IHV_REQUEST, t, sizeof t);
}
static void win_connect(void)
{
    static WDI_CONNECT_BSS_ENTRY_CONTAINER e[4];
    static u8 fr[4][128];
    static WDI_AUTH_ALGORITHM auth = WDI_AUTH_ALGO_WPA3_SAE;
    static WDI_CIPHER_ALGORITHM uni = WDI_CIPHER_ALGO_CCMP;
    static WDI_BYTE_BLOB ssid;
    u32 n = 0;

    CHECK(!W.taskTx);
    for (auto &a : g_ap)
        if (a.on) {
            u32 fl = beacon(&a, fr[n]);

            memset(&e[n], 0, sizeof e[n]);
            memcpy(e[n].BSSID.Address, a.bssid, 6);
            e[n].BeaconFrame.pElements = fr[n] + 24;
            e[n].BeaconFrame.ElementCount = fl - 24;
            e[n].ChannelInfo.ChannelNumber = a.chan;
            e[n].ChannelInfo.BandId = (int)obw_wdi_band(a.band);
            e[n].SignalInfo.RSSI = a.rssi;
            n++;
        }
    if (!n) { /* the network is not there: Windows has nothing to connect to and looks again later */
        W.nextAt = g_now + 600000000;
        return;
    }
    memset(&g_connect, 0, sizeof g_connect);
    ssid.pElements = (u8 *)g_ssid;
    ssid.ElementCount = sizeof g_ssid;
    g_connect.ConnectParameters.SSIDList.SimpleAssign(&ssid, 1);
    g_connect.ConnectParameters.AuthenticationAlgorithms.SimpleAssign(&auth, 1);
    g_connect.ConnectParameters.UnicastCipherAlgorithms.SimpleAssign(&uni, 1);
    g_connect.PreferredBSSEntryList.SimpleAssign(e, n);
    W.nextAt = 0;
    W.nTask++;
    W.taskAt = g_now;
    win_send(WDI_TASK_CONNECT, NULL, 0);
    W.taskTx = W.tx;
}
static void win_failed(void) /* a second task 3.75 s later, then the pauses of the log: 10.8, 14.6, 64.5 s, then a minute */
{
    static const u32 gap[4] = {10800, 14600, 64500, 60000};

    W.nFail++;
    W.taskTx = 0;
    W.abortAt = 0;
    if (!W.second) {
        W.second = 1;
        W.nextAt = g_now + 37500000;
    } else {
        W.second = 0;
        W.nextAt = W.tries ? g_now + gap[W.round < 3 ? W.round : 3] * 10000ull : 0;
        W.round++;
    }
}
VOID sim_assoc(const WDI_ASSOCIATION_RESULT_CONTAINER *r) { W.lastCode = r->AssociationResultParameters.StatusCode; }
VOID WifiDeviceReceiveIndication(WDFDEVICE, UINT16 id, WDFMEMORY m)
{
    const u8 *p = (const u8 *)m->mem;
    NTSTATUS st = (NTSTATUS)obw_g32(p + 4);
    u32 tx = obw_g32(p + 8);
    struct obw_ihv_event ev;

    switch (id) {
    case WDI_INDICATION_CONNECT_COMPLETE:
        CHECK(W.taskTx && tx == W.taskTx);
        if ((g_now - W.taskAt) / 10000 > W.maxMs)
            W.maxMs = (u32)((g_now - W.taskAt) / 10000);
        W.lastJoins = F()->conn.tries;
        if (NT_SUCCESS(st)) {
            W.taskTx = 0;
            W.abortAt = 0;
            W.conn = 1;
            W.nUp++;
            W.upAt = g_now;
            W.second = W.round = 0;
        } else
            win_failed();
        break;
    case WDI_INDICATION_DISASSOCIATION:
        CHECK(W.conn);
        W.conn = 0;
        W.nDown++;
        W.second = W.round = 0;
        W.scanNext = g_now + 600000000;
        if (W.tries) { /* WifiCx's reconnect job: at once, 10 s for it */
            W.nextAt = g_now + 200000;
            W.abortAt = g_now + 100000000;
        }
        break;
    case WDI_INDICATION_DISCONNECT_COMPLETE:
        W.conn = 0;
        break;
    case WDI_INDICATION_SCAN_COMPLETE:
        CHECK(W.scan && tx == W.scanTx);
        W.scan = 0;
        break;
    case WDI_INDICATION_IHV_EVENT:
        if (!obw_ihv_get_event(p + OBW_WDI_HDR + 4, 200, &ev))
            break;
        if (ev.code == OBW_IHV_EV_RECONNECT && (ev.flags & OBW_IHV_R_LEFT)) { /* only: is a cable the reason? */
            W.nWhy++;
            if (W.wired)
                W.wiredDue = 1;
        } else if (ev.code == OBW_IHV_EV_RECONNECT) {
            W.nAsk++;
            if (W.wired) /* the extension's answer comes as a request of its own */
                W.wiredDue = 1;
            else if (W.answers && !W.taskTx && !W.conn)
                W.nextAt = g_now + 3000000;
        } else if (ev.code == OBW_IHV_EV_RESULT)
            W.lastFlags = ev.flags;
        break;
    default:
        break;
    }
}
static void win_answers(void) /* a task the driver did not take: no completion follows */
{
    for (auto &q : W.req)
        if (q && q->busy && q->done) {
            q->busy = 0;
            if (!NT_SUCCESS(q->st) && q->id == WDI_TASK_CONNECT && W.taskTx == obw_g32(q->b + 8))
                win_failed();
            if (!NT_SUCCESS(q->st) && q->id == WDI_TASK_SCAN && W.scan && W.scanTx == obw_g32(q->b + 8))
                W.scan = 0;
        }
}
static void win_tick(void)
{
    if (W.wiredDue) {
        u8 t[4 + OBW_IHV_REQ_MIN];

        W.wiredDue = 0;
        obw_tlv(t, OBW_IHV_TLV, OBW_IHV_REQ_MIN);
        (void)obw_ihv_put_simple(t + 4, OBW_IHV_ELSEWHERE);
        win_send(WDI_IHV_REQUEST, t, sizeof t);
    }
    win_answers();
    if (W.taskTx)
        CHECK(g_now - W.taskAt <= 300000000ull); /* WifiCx takes the adapter down after 30 s */
    if (W.abortAt && g_now >= W.abortAt) {
        W.abortAt = 0;
        if (W.taskTx) {
            u8 t[4 + 10];

            obw_tlv(t, 0x2b, 10);
            obw_p32(t + 4, WDI_TASK_CONNECT);
            obw_p32(t + 8, W.taskTx);
            obw_p16(t + 12, 0);
            win_send(WDI_ABORT_TASK, t, sizeof t);
        }
    }
    if (W.nextAt && g_now >= W.nextAt && !W.taskTx && !W.conn && !W.scan && !W.user) {
        if (!W.second)
            win_key();
        win_connect();
    }
    if (!W.conn && !W.taskTx && !W.scan && g_now >= W.scanNext) {
        W.scan = 1;
        W.scanNext = g_now + 600000000;
        win_send(WDI_TASK_SCAN, NULL, 0);
        W.scanTx = W.tx;
    }
}

static void show(void)
{
    if (g_dev)
        for (u32 i = F()->logN > 40 ? F()->logN - 40 : 0; i < F()->logN; i++)
            printf("    %s\n", F()->log[i]);
}

/* ---- the device's life ---- */
static CM_PARTIAL_RESOURCE_DESCRIPTOR g_mem;
static WDFCMRESLIST g_res;
static void dev_free(void)
{
    if (!g_dev)
        return;
    free(g_dev->ctx);
    g_dev->ctx = NULL;
    for (u32 i = 0; i < g_nobj; i++) {
        if (g_obj[i] != g_dev)
            free(g_obj[i]->ctx);
        free(g_obj[i]);
    }
    g_nobj = 0;
    g_dev = NULL;
}
static void dev_start(void)
{
    static struct { CM_PARTIAL_RESOURCE_DESCRIPTOR d[2]; } res;
    NETADAPTER_INIT ai;
    NTSTATUS s;

    (void)g_mem;
    g_res = (WDFCMRESLIST)&res;
    res.d[0].Type = CmResourceTypeMemory;
    res.d[0].u.Memory.Length = sizeof g_barMem;
    res.d[1].Type = CmResourceTypeInterrupt;
    res.d[1].Flags = CM_RESOURCE_INTERRUPT_MESSAGE;
    res.d[1].u.MessageInterrupt.Raw.MessageCount = 16;
    s = ObwDeviceAdd(NULL, NULL);
    assert(NT_SUCCESS(s));
    s = ObwPrepareHardware(g_dev, g_res, g_res);
    if (!NT_SUCCESS(s)) { /* problem code 10 */
        ObwReleaseHardware(g_dev, g_res);
        ObwDeviceCleanup(g_dev);
        dev_free();
        W.code10 = 1;
        return;
    }
    ObwD0Entry(g_dev, WdfPowerDeviceD3Final);
    g_intrOn = 1;
    s = ObwCreateAdapter(g_dev, &ai);
    assert(NT_SUCCESS(s));
    W.nextAt = W.tries ? g_now + 45000000 : 0;
    W.scanNext = g_now + 5000000;
}
static void dev_stop(void)
{
    if (!g_dev)
        return;
    ObwD0Exit(g_dev, WdfPowerDeviceD3Final);
    g_intrOn = 0;
    ObwReleaseHardware(g_dev, g_res);
    for (auto &q : W.req)
        CHECK(!q || !q->busy || q->done); /* nothing of Windows' is left lying */
    win_answers();
    CHECK(!W.taskTx);
    if (W.taskTx)
        show();
    ObwDeviceCleanup(g_dev);
    dev_free();
    W.conn = W.scan = 0;
    W.taskTx = 0;
    W.second = W.round = 0;
    W.abortAt = W.nextAt = 0;
}
static void boot(void) /* a new boot: the chip is fresh, the volatile keys are gone, the ring stays */
{
    u32 i, k;

    if (g_dev) { /* the power went: nobody was asked */
        g_intrOn = 0;
        dev_free();
    }
    for (i = k = 0; i < g_nreg; i++) {
        int at = key_at(g_reg[i].path);

        if (at >= 0 && g_keys[at].vol)
            continue;
        if (k != i)
            g_reg[k] = g_reg[i];
        k++;
    }
    memset(&g_reg[k], 0, (g_nreg - k) * sizeof g_reg[0]);
    g_nreg = k;
    for (auto &x : g_keys)
        if (x.vol)
            memset(&x, 0, sizeof x);
    for (auto &b : g_blk) {
        free(b.va);
        memset(&b, 0, sizeof b);
    }
    for (auto &q : W.req)
        if (q)
            q->busy = 0;
    fw_fresh();
    g_el2At = 0;
    g_barDead = 0;
    g_el2State = g_el2Count = 0;
    g_irq = g_restart = 0;
    g_irql = g_holds = 0;
    g_now = 80000000;
    memset((void *)&W, 0, offsetof(decltype(W), req));
    W.tries = W.answers = 1;
    dev_start();
}
static void run_ms(ULONGLONG ms)
{
    ULONGLONG end = g_now + ms * 10000;

    while (g_now < end) {
        ULONGLONG t = fw_next(), k;

        if (g_el2At && g_el2At < t)
            t = g_el2At;
        if (g_dev) {
            for (WDFTIMER x : {F()->timer, F()->wake})
                if (x->armed && x->due < t)
                    t = x->due;
            k = W.nextAt && !W.taskTx && !W.conn && !W.scan && !W.user ? W.nextAt : ~0ull;
            t = k < t ? k : t;
            t = W.abortAt && W.abortAt < t ? W.abortAt : t;
            t = !W.conn && !W.taskTx && !W.scan && W.scanNext < t ? W.scanNext : t;
        }
        g_now = t <= g_now ? g_now + 1000 : t < end ? t : end;
        fw_tick();
        if (!g_dev)
            continue;
        irq();
        WdfWorkItemFlush(F()->work);
        for (WDFTIMER x : {F()->timer, F()->wake})
            if (x->armed && g_now >= x->due) {
                x->armed = 0;
                x->fn(x);
            }
        WdfWorkItemFlush(F()->work);
        win_tick();
        WdfWorkItemFlush(F()->work);
        assert(!g_holds && !g_irql);
        if (g_restart) { /* pci.sys takes the device away and finds it again */
            g_restart = 0;
            W.nRestart++;
            dev_stop();
            g_now += 10000000;
            fw_tick();
            dev_start();
        }
    }
}
static void run(double s) { run_ms((ULONGLONG)(s * 1000)); }
static double until_up(double max) /* seconds until Windows is connected, or -1 */
{
    ULONGLONG t0 = g_now;

    while (!W.conn && (double)(g_now - t0) / 1e7 < max)
        run_ms(20);
    return W.conn ? (double)(g_now - t0) / 1e7 : -1;
}
/* traffic: n frames from Windows, as its queue callback sends them */
static void tx(u32 n)
{
    OBW_FDO *f = F();
    u8 d[60] = {0x08, 0x01};
    KIRQL q;

    memcpy(d + 4, f->conn.bssid, 6);
    d[16] = 2;
    d[24] = d[25] = 0xaa;
    d[26] = 3;
    d[30] = 8;
    KeAcquireSpinLock(&f->txLock, &q);
    ObwDtxReap(f);
    while (n-- && f->txOpen)
        (void)ObwDtxSend(f, d, sizeof d);
    for (auto &r : f->dtx)
        if (r.dirty) {
            r.dirty = FALSE;
            *ObwIdx(f, OBW_IDX_TR_HEAD, r.id) = r.head;
        }
    KeReleaseSpinLock(&f->txLock, q);
}
static void traffic(double s) /* two frames out and three in, every second */
{
    for (u32 i = 0; i < (u32)s; i++) {
        if (W.conn && g_dev) {
            tx(2);
            if (fw.txMode == 0 && fw.st == 2)
                F()->nRxFrames += 3;
        }
        run(1);
    }
}
static void scene(const char *name) /* a fresh machine */
{
    static int last;

    if (g_fails != last)
        show();
    last = g_fails;
    g_scene = name;
    g_offer = g_resetFails = g_noRestart = 0;
    g_other.on = 1;
    ap_reset();
    memset(g_reg, 0, sizeof g_reg);
    memset(g_keys, 0, sizeof g_keys);
    g_nreg = 0;
    reg_dw("DRV", "PreferredBand", OBW_PREF_5);
    boot();
}
static void ok(const char *fmt, ...)
{
    char b[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf("  %-34s %s\n", g_scene, b);
}

static void scenes(void)
{
    double t;
    u32 n;

    scene("a clean boot");
    t = until_up(60);
    CHECK(t > 0 && t < 6 && W.nTask == 1 && F()->conn.chan == 44);
    traffic(86400);
    CHECK(W.nUp == 1 && W.nDown == 0 && W.nRestart == 0 && ring_seq() == 2);
    ok("link after %.1f s, a day with traffic: %u losses", t, W.nDown);
    W.maxMs = 0;

    scene("a day without traffic");
    until_up(60);
    run(86400);
    CHECK(W.nUp == 1 && W.nDown == 0 && W.nRestart == 0);
    ok("%u losses", W.nDown);

    scene("a reboot, old association");
    g_ap[0].comeback = 1000; /* hostapd's default for the question to the old association */
    t = until_up(60);
    CHECK(W.nTask == 1 && F()->conn.chan == 44 && W.nFail == 0);
    ok("comeback 1 s: %.1f s after the task's start, the same access point", (double)(W.upAt - W.taskAt) / 1e7);
    scene("a reboot, old association");
    g_ap[0].comeback = 3700;
    until_up(60);
    CHECK(W.nTask == 1 && F()->conn.chan == 44 && W.nFail == 0 && W.upAt - W.taskAt < 80000000);
    ok("comeback 3.7 s: %.1f s", (double)(W.upAt - W.taskAt) / 1e7);

    scene("a reboot, old association");
    for (auto &a : g_ap) /* one access point with all its bands, and a slow one */
        a.comeback = 10000;
    until_up(60);
    CHECK(W.nTask == 1 && W.nFail == 0);
    ok("comeback 10 s on every band: %.1f s", (double)(W.upAt - W.taskAt) / 1e7);

    scene("12-22: 6 GHz refuses");
    reg_dw("DRV", "PreferredBand", OBW_PREF_6);
    boot();
    g_ap[1].refuse = 137;
    g_ap[3].refuse = 308;
    until_up(60);
    CHECK(W.nTask == 1 && F()->conn.chan == 44);
    ok("one task, %u joins, %.1f s", W.lastJoins, (double)(W.upAt - W.taskAt) / 1e7);

    /* the machine's own surroundings (its logs of 2026-12-22 and 23, 31 starts): the near access point declines every join, on 5 and on 6 GHz (107 of 107 with 137); the far one takes
     * us or wants to be asked again (15 of 44). 0.6.4 tried one per task, the strongest first, and remembered a failed one only when it was not Windows' first */
    for (u32 back : {0u, 1000u, 3700u, 12000u}) {
        scene("12-23: the near access point declines, always");
        g_ap[0].band = 1; g_ap[0].chan = 149; g_ap[0].rssi = -35; g_ap[0].refuse = 137;
        g_ap[1].band = 2; g_ap[1].chan = 85; g_ap[1].rssi = -36; g_ap[1].refuse = 137;
        g_ap[2].band = 2; g_ap[2].chan = 69; g_ap[2].rssi = -52;
        g_ap[3].band = 1; g_ap[3].chan = 161; g_ap[3].rssi = -58; g_ap[3].comeback = back; /* on 149 too; another number so that the check can tell them apart */
        boot();
        g_ap[0].refuse = g_ap[1].refuse = 137;
        g_ap[3].comeback = back;
        g_ap[3].asked = 0;
        t = until_up(60);
        CHECK(t > 0 && W.nTask == 1 && (F()->conn.chan == 161 || (back > 10000 && F()->conn.chan == 69)));
        ok("comeback %.1f s: one task, %u joins, link %.1f s after it began, channel %u", back / 1000.0, W.lastJoins, (double)(W.upAt - W.taskAt) / 1e7, F()->conn.chan);
    }

    scene("everybody refuses for 12 hours");
    ap_all(137, 1);
    n = ring_seq();
    run(43200);
    CHECK(!W.conn && W.maxMs < 20000 && W.nAsk == 0 && W.nRestart >= 10 && W.nRestart <= 16 && !W.code10);
    CHECK(strstr(ring_line(n + 1), "join-refused") && strstr(ring_line(n + 1), "code 137")); /* the beginning of the night is still there */
    CHECK(ring_seq() - n < 250);
    ap_all(0, 1);
    t = until_up(300);
    CHECK(t > 0 && t <= 65);
    ok("%u tasks, %u device restarts, %u ring lines; link %.0f s after they take us again", W.nTask, W.nRestart, ring_seq() - n, t);

    scene("the network is away for 12 hours");
    until_up(60);
    ap_all(0, 0);
    fw.st = 0;
    fw_event(OBW_EVT_CONNECTION_LOSS, 0, (const u8 *)"\0\0\0\0\0\0\0", 7, 0);
    run(43200);
    CHECK(!W.conn && W.nDown == 1 && W.nRestart == 0);
    ap_all(0, 1);
    t = until_up(300);
    CHECK(t > 0 && t < 70);
    ok("no restart; link %.0f s after it is back", t);

    scene("the radio hears nothing");
    until_up(60);
    ap_all(0, 0);
    g_other.on = 0;
    fw.st = 0;
    run(1000);
    CHECK(!W.conn && W.nRestart == 1 && ring_count(0, "interface-restart") >= 1);
    g_other.on = 1;
    ap_all(0, 1);
    CHECK(until_up(300) > 0);
    ok("the interface after 5 min, the device after 10");

    scene("the access point throws us out");
    until_up(60);
    run(100);
    fw.st = 0;
    fw_event(OBW_EVT_CONNECTION_LOSS, 0, (const u8 *)"\7\0\0\0\0\0\0", 7, 0);
    run_ms(100);
    CHECK(!W.conn);
    t = until_up(60);
    run(2); /* the ring is written once a second */
    CHECK(t >= 0 && t < 3 && ring_count(0, "link-lost code 7") == 1);
    ok("link again after %.1f s", t);

    scene("the firmware forgets the link");
    until_up(60);
    traffic(100);
    fw.st = 0; /* no event: only its status knows */
    run(20);
    CHECK(W.nDown == 1 && W.conn && ring_count(0, "b 3") == 1);
    ok("noticed, link again %.1f s later", (double)(W.upAt - W.taskAt) / 1e7);

    scene("frames are never completed");
    until_up(60);
    traffic(100);
    fw.txMode = 1;
    n = W.nUp;
    traffic(13);
    CHECK(W.nDown == 1);
    fw.txMode = 0;
    t = until_up(60);
    CHECK(t >= 0 && t < 60);
    ok("given up after 10 s, link again after %.1f s", t);

    scene("nothing is acknowledged");
    until_up(60);
    traffic(100);
    fw.txMode = 2;
    traffic(20);
    CHECK(W.nDown >= 1 && ring_count(0, " b 5") >= 1);
    fw.txMode = 0;
    CHECK(until_up(60) >= 0);
    ok("given up after 15 s");

    scene("a status nobody understands");
    until_up(60);
    fw.badStatus = 336; /* while frames get through the link stays */
    traffic(3600);
    CHECK(W.nDown == 0);
    ok("an hour with traffic: %u losses", W.nDown);

    scene("the firmware is silent for 3 min");
    until_up(60);
    run(100);
    fw.silent = 1;
    run(20);
    CHECK(!W.conn && F()->fault && ring_count(0, "firmware-silent") == 1);
    run(160);
    CHECK(W.nRestart == 0 && !W.code10);
    fw.silent = 0;
    t = until_up(200);
    CHECK(t > 0 && t < 130 && !F()->fault);
    traffic(100);
    CHECK(W.conn);
    ok("no reset offered: asked again and again, link %.0f s after it speaks", t);

    scene("the firmware is dead, EL2 resets");
    g_offer = 1;
    boot();
    until_up(60);
    run(100);
    fw.silent = 1;
    t = 0;
    while (W.conn && t < 60) {
        run(1);
        t++;
    }
    t += until_up(120);
    CHECK(W.conn && W.nRestart == 1 && fw.nReset >= 1 && t < 60);
    ok("noticed, reset, link: %.0f s", t);
    run(100);
    fw.exec = 3; /* a crash */
    run(5);
    CHECK(!W.conn);
    t = until_up(200);
    CHECK(t > 0 && fw.nReset >= 2);
    ok("a crash (exec_stage 3): link again after %.0f s", t);

    scene("a chip no reset helps");
    g_offer = 1;
    boot();
    until_up(60);
    run(100);
    n = ring_seq();
    for (u32 i = 0; i < 43200; i++) { /* it comes back from every reset and dies again after some seconds */
        if (fw.ipc == 2 && F()->sup.downAt && g_now / 10000 - F()->sup.downAt > 8000)
            fw.exec = 3;
        run(1);
    }
    CHECK(!W.conn && !W.code10 && W.nRestart >= 60 && W.nRestart <= 90 && ring_seq() - n < 120);
    t = until_up(900);
    CHECK(t >= 0);
    ok("12 hours: %u restarts, %u ring lines, link %.0f s after it stays alive", W.nRestart, ring_seq() - n, t);

    scene("a bad read of the stage");
    until_up(60);
    run(100);
    fw.badReads = 1;
    traffic(60);
    CHECK(W.nDown == 0 && !F()->fault);
    fw.exec = 3; /* and a stage that is gone for some seconds and back, with the transport as it was */
    traffic(5);
    CHECK(!W.conn && F()->fault);
    fw.exec = 2;
    t = until_up(300);
    CHECK(t > 0 && t < 150 && !F()->fault && W.nRestart == 0);
    traffic(100);
    CHECK(W.conn);
    ok("one: nothing happens; five seconds: link again after %.0f s, no restart", t);

    scene("a start with a slow firmware");
    until_up(60);
    run(100);
    dev_stop();
    fw.late = 5000; /* the start's first command gets no answer in time */
    dev_start();
    CHECK(!W.code10 && until_up(60) > 0);
    ok("the second try of the start's commands works");

    scene("the data rings do not open");
    fw_fresh();
    dev_stop();
    fw_fresh();
    fw.noData = 3; /* at the start with 2048 and with 1024 elements, and once more */
    dev_start();
    CHECK(!W.code10 && !F()->dataOk);
    CHECK(until_up(120) > 0 && F()->dataOk);
    traffic(60);
    CHECK(W.nDown == 0);
    ok("the next connect opens them");

    scene("the restart does not come");
    ap_all(137, 1);
    g_noRestart = 1;
    run(3600);
    CHECK(W.nRestart == 0 && F()->devs >= 3 && !F()->fault);
    g_noRestart = 0;
    ap_all(0, 1);
    CHECK(until_up(120) > 0);
    ok("%u asked for, none came, and the driver goes on", F()->devs);

    scene("one completion is lost");
    until_up(60);
    traffic(60);
    fw.noFrame = 1;
    tx(1);
    run(3600);
    CHECK(W.nDown == 0);
    traffic(60);
    CHECK(W.nDown == 0);
    ok("an idle hour and traffic after it: %u losses", W.nDown);

    scene("a connect while the link is left");
    until_up(60);
    run(100);
    W.nextAt = 0;
    win_send(WDI_TASK_DISCONNECT, NULL, 0);
    WdfWorkItemFlush(F()->work);
    W.conn = 0;
    win_key();
    win_connect(); /* before the DisconnComplete */
    run(3);
    CHECK(W.conn && W.nFail == 0 && W.lastJoins == 1);
    ok("the join waits for the end of the leave");

    scene("a crash, no reset offered");
    until_up(60);
    fw.exec = 3;
    run(43200);
    CHECK(!W.conn && W.nRestart == 0 && !W.code10 && ring_count(0, "firmware-silent code 3") == 1);
    ok("the adapter stays, the ring says why (a reboot is needed)");
    boot();
    CHECK(until_up(60) > 0 && ring_count(0, " b2 ") >= 1);

    scene("a dead chip at the start");
    g_offer = 1;
    fw.exec = 3;
    dev_stop();
    dev_start();
    CHECK(!W.code10 && until_up(60) > 0 && fw.nReset >= 1);
    g_resetFails = 1;
    fw.exec = 3;
    dev_stop();
    dev_start();
    CHECK(W.code10);
    W.code10 = 0;
    dev_start(); /* somebody enables the device again: its registers are left alone, the next reset fails too */
    CHECK(W.code10);
    g_resetFails = W.code10 = 0;
    dev_start(); /* and one that works brings it back */
    CHECK(!W.code10 && until_up(60) > 0);
    ok("reset inside the start; one that fails ends in code 10, the next that works brings it back");

    scene("Windows does not try");
    W.tries = 0;
    W.nextAt = 0;
    t = until_up(600);
    CHECK(t > 0 && t < 90 && W.nAsk == 1);
    ok("asked once, link after %.0f s", t);
    scene("Windows does not answer either");
    W.tries = W.answers = 0;
    W.nextAt = 0;
    run(43200);
    CHECK(W.nAsk > 100 && W.nRestart == 0); /* no network was ever named: nothing to restart for */
    ok("asked %u times in 12 hours", W.nAsk);

    scene("Windows has its network over a cable");
    until_up(60); /* the network is known and stays in reach: without the answer the ladder would restart the device again and again */
    run(100);
    W.tries = W.answers = 0;
    W.wired = 1;
    fw.st = 0;
    fw_event(OBW_EVT_CONNECTION_LOSS, 0, (const u8 *)"\7\0\0\0\0\0\0", 7, 0);
    run(43200);
    CHECK(!W.conn && W.nAsk > 100 && W.nRestart == 0 && ring_count(0, "interface-restart") == 0 && ring_count(0, "wired-network") >= 1);
    W.wired = 0;
    W.tries = 1;
    W.nextAt = g_now + 10000000; /* the cable goes: Windows connects by itself */
    t = until_up(60);
    CHECK(t > 0 && t < 10);
    ok("nothing restarted in 12 hours; link %.0f s after the cable is gone", t);

    scene("Windows lets the link go for a cable");
    until_up(60);
    run(100);
    W.tries = 0;
    W.wired = 1;
    win_send(WDI_TASK_DISCONNECT, NULL, 0); /* as its policy does it when a cable is plugged in */
    run(43200);
    CHECK(!W.conn && W.nWhy >= 1 && W.nAsk > 100 && W.nRestart == 0 && ring_count(0, "interface-restart") == 0);
    W.wired = 0; /* the cable goes, and Windows forgets about Wi-Fi: the driver asks */
    t = until_up(400);
    CHECK(t > 0 && t < 320);
    ok("link %.0f s after the cable is gone, Windows did nothing by itself", t);

    scene("the user disconnects");
    until_up(60);
    run(100);
    W.user = 1;
    win_send(WDI_TASK_DISCONNECT, NULL, 0);
    run(43200);
    CHECK(!W.conn && W.nAsk == 0 && W.nWhy == 2 && W.nRestart == 0 && ring_count(0, "disconnect-by-windows") == 1);
    ok("left alone for 12 hours");
    reg_dw("DEV", "Supervise", OBW_SUP_DEFAULT | OBW_SUP_ALWAYS);
    W.user = 0;
    W.nextAt = 0;
    CHECK(until_up(400) > 0 && W.nAsk >= 1);

    scene("the radio goes off");
    until_up(60);
    {
        u8 t0[5];

        obw_tlv(t0, OBW_TLV_RADIO_PARAMS, 1);
        t0[4] = 0;
        W.user = 1;
        win_send(WDI_TASK_SET_RADIO_STATE, t0, 5);
        W.conn = 0;
        run(43200);
        CHECK(W.nAsk == 0 && W.nRestart == 0);
        t0[4] = 1;
        win_send(WDI_TASK_SET_RADIO_STATE, t0, 5);
        W.user = 0;
        W.nextAt = g_now + 10000000;
        CHECK(until_up(60) > 0);
    }
    ok("quiet, and back when it is on");

    scene("a device restart by hand");
    until_up(60);
    run(100);
    reg_dw("DEV", "SupTest", OBW_ST_DEVICE);
    run(3);
    CHECK(W.nRestart == 1 && !W.conn);
    t = until_up(60);
    CHECK(t > 0 && ring_count(0, " start code") == 2);
    run(100);
    CHECK(W.nRestart == 1); /* the value is still there: not again */
    ok("the transport is taken over, link after %.1f s", t);

    scene("a wrong key");
    fw.badKey = 1;
    run(3600);
    CHECK(W.nUp == 0 && fw.nConn >= 50 && fw.nConn <= W.nTask && (W.lastFlags & OBW_IHV_R_KEY) && W.nRestart == 0);
    ok("%u logins in %u tasks and an hour, no restart", fw.nConn, W.nTask);
    scene("a handshake that fails once");
    until_up(60);
    run(100);
    fw.st = 0;
    fw.once15 = 1;
    fw_event(OBW_EVT_CONNECTION_LOSS, 0, (const u8 *)"\7\0\0\0\0\0\0", 7, 0);
    run_ms(100);
    n = W.nFail;
    t = until_up(60);
    CHECK(t >= 0 && t < 5 && W.nFail == n);
    ok("the key has worked before: next access point in the same task, %.1f s", t);

    scene("a late response");
    until_up(60);
    run(100);
    fw.late = 3500;
    traffic(600);
    CHECK(W.nDown == 0 && F()->cmdLost == 0 && !F()->fault);
    ok("one command given up, its answer dropped, link stays");

    scene("an abort inside the pause");
    ap_all(130, 1);
    g_ap[0].comeback = 1;
    for (n = 0; n < 1000 && F()->conn.state != OBW_C_NEXT; n++)
        run_ms(10);
    CHECK(W.taskTx != 0 && F()->conn.state == OBW_C_NEXT);
    W.abortAt = g_now + 10000;
    run_ms(50);
    CHECK(!W.taskTx);
    ok("the task ends at once");

    scene("a driver that never connects");
    reg_dw("DEV", "SupTest", OBW_ST_REFUSE);
    boot();
    run(1800);
    CHECK(!W.conn && W.nUp == 0 && fw.nConn == 0 && W.maxMs < 20000);
    ok("%u tasks, no join sent (the trial of the way back)", W.nTask);

    scene("a power cut");
    until_up(60);
    n = ring_seq();
    g_ap[0].comeback = 1000;
    boot();
    CHECK(until_up(60) > 0 && strstr(ring_line(n + 1), " b2 ") && strstr(ring_line(n + 1), "start"));
    CHECK(strstr(ring_line(1), " b1 "));
    ok("the ring goes on: %.60s..", ring_line(n + 1));
}

/* anything at any time, for hours; then everything is well again, and the link has to come up */
static void fuzz(u32 seed)
{
    char nm[40];
    u32 i, k;
    double t;

    snprintf(nm, sizeof nm, "at random, seed %u", seed);
    scene(nm);
    srand(seed);
    g_offer = rand() & 1;
    boot();
    for (i = 0; i < 400; i++) {
        Ap *a = &g_ap[rand() & 3];

        switch (rand() % 25) {
        case 0: a->refuse = (u32[]){0, 130, 137, 308, 1, 134, 333}[rand() % 7]; break;
        case 1: a->on = rand() & 1; break;
        case 2: a->comeback = (u32)(rand() % 12000); a->asked = 0; break;
        case 3: a->mute = (rand() & 3) == 0; break;
        case 4: ap_all(0, 1); break;
        case 5: ap_all(137, 1); break;
        case 6: fw.st = 0; break;
        case 7: if (fw.st == 2) { fw.st = 0; fw_event(OBW_EVT_CONNECTION_LOSS, 0, (const u8 *)"\7\0\0\0\0\0\0", 7, (u32)rand() % 50); } break;
        case 8: fw_event(OBW_EVT_DISCONN_COMPLETE, 0, NULL, 0, (u32)rand() % 2000); break; /* one nobody asked for */
        case 9: fw.txMode = (u32)rand() % 3; break;
        case 10: fw.txMode = 0; break;
        case 11: fw.silent = 1; break;
        case 12: case 13: fw.silent = 0; break;
        case 14: if (g_offer) fw.exec = 3; break;
        case 15: fw.late = (u32)rand() % 7000; break;
        case 16: reg_dw("DEV", "SupTest", (u32)(rand() & 0x0f)); break;
        case 17: fw.once15 = 1; break;
        case 18: if (g_dev) { dev_stop(); run_ms(500); dev_start(); } break;
        case 19: W.tries = rand() & 1; break;
        case 20: if (g_dev && W.conn) win_send(WDI_TASK_DOT11_RESET, NULL, 0), W.conn = 0; break;
        case 21: if (g_dev && W.taskTx) W.abortAt = g_now; break;
        case 22: fw.badReads = (u32)rand() % 6; break;
        case 23: fw.noFrame = (u32)rand() % 4; break;
        case 24: fw.noData = (u32)rand() % 5; break;
        }
        k = (u32)rand() % 5;
        if (k < 2)
            run_ms((ULONGLONG)(rand() % 3000));
        else if (k < 4)
            traffic(rand() % 40);
        else
            run(rand() % 400);
        if (W.code10) { /* the chip was dead at a start and nobody could reset it, or it was silent: a reboot */
            CHECK(!g_offer || fw.silent || fw.exec != 2 || fw.nReset);
            ap_reset();
            boot();
        }
    }
    reg_dw("DEV", "SupTest", 0);
    ap_reset();
    fw.silent = 0;
    fw.txMode = fw.badStatus = fw.late = fw.badReads = fw.noData = fw.noFrame = 0;
    fw.once15 = 0;
    W.tries = W.answers = 1;
    if (!W.nextAt && !W.conn && !W.taskTx)
        W.nextAt = g_now + 600000000;
    if (!W.conn)
        t = until_up(3600);
    else
        t = 0;
    if (t > 300) { /* rather long: why? */
        for (u32 q = ring_seq() > 12 ? ring_seq() - 12 : 1; q <= ring_seq(); q++)
            printf("    ring: %s\n", ring_line(q));
        show();
    }
    CHECK(t >= 0);
    traffic(600);
    CHECK(W.conn && F()->conn.state == OBW_C_UP && fw.st == 2);
    ok("%u tasks, %u links, %u losses, %u restarts, %u resets; well again after %.0f s", W.nTask, W.nUp, W.nDown, W.nRestart, fw.nReset, t);
}

int main(int argc, char **argv)
{
    u32 n = argc > 1 ? (u32)atoi(argv[1]) : 30;

    if (argc > 2) /* one random run: 0 <seed> */
        fuzz((u32)atoi(argv[2]));
    else
        scenes();
    for (u32 i = 1; i <= n; i++)
        fuzz(i);
    if (g_fails)
        show();
    printf(g_fails ? "obwlan_host sim: %d FAILED\n" : "obwlan_host sim: ALL PASS\n", g_fails);
    return g_fails != 0;
}
