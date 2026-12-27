/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC telemetry sampler and page (smc_telem.h). Pure. Read-only: the only SMC opcode used is READ_KEY.
 *
 * Shim reason: Windows has no SMC driver; exit path: a native Windows SMC/thermal driver. */
#include "smc_telem.h"
#include "smc_proto.h"
#include "smc_value.h"

/* Key evidence (all 'flt ' len 4 in the 3628-key walk of the M5 Pro, ./scratch/hwruns-archive/cpu-native-load/console-m1.log "smc: key"):
 * Tg08 Tg0a Tg0d Tg0g Tg0j (GPU die, also in the macOS smclog CSVs: 41.8 C idle, 71-72 C under CPU-only load), TCMb Tp00.. (CPU, macOS CSV 99 / 92 C at load),
 * F<n>Ac/F<n>Mx (fans, macOS CSV), Ts0P Ts1P TaLP TB0T TH0x TW0P (skin / ambient / battery / NAND / wireless, macOS CSV), the 77 P* power keys (walk only;
 * PSTR = PDTR = 6.863 W at EL2 idle; no macOS log of any P key exists, so which one is the GPU rail is NOT known, see SMC-TELEM.md).
 *
 * GPU: the five rows above, plus Tg1U Tg3B Tg3Z Tg3x, the ones that were hottest in the three macOS logs of 2026-11-13 (up to 5.3 C above the five). The Tg group follows the GPU and not only
 * the CPU: it is up to 12 C above the hottest Tp there. With the GPU off (EL2, before the guest) all Tg keys read about the same.
 *
 * Power source (types and lengths from the same walk; meaning from macOS' AppleSmartBatteryManager, whose command table binds the key to the property it sets): CHCE external connected,
 * CHSC is charging, B0UC current capacity and B0CM maximum capacity (79 of 100 on 2026-12-05), B0AV battery voltage in mV, B0AC instant amperage as a signed short in mA
 * (+4761 while charging that day). B0UC B0CM B0AC B0AV CHCE CHSC read on the M5 Pro on 2026-12-22 (plausible values, little-endian).
 *
 * Battery capacity (smct_add_battery_capacity, off by default): B0FC, B0DC, B0CT are 'ui16' of length 2 in the same key walk. The walk holds no value bytes for them, so
 * their BYTE ORDER IS NOT CONFIRMED (decoded little-endian like B0UC and B0AV), and mAh as the unit of B0FC / B0DC is an assumption. B0RM is never read: its byte order
 * depends on the SMC firmware.
 *
 * Lid: MSLD is 'ui8 ' of length 1 (flags 0xd0) in the walk, read here only. No capture of ours holds its value with the lid open or closed, so the POLARITY IS NOT
 * PROVED: the channel carries the raw byte. Other software (third party, not verified by us) reads non-zero as closed. */
const struct smct_key smct_keys[] = {
    {"Tg08", SMCT_CH_GPU, 250, 1500},
    {"Tg0a", SMCT_CH_GPU, 250, 1500},
    {"Tg0d", SMCT_CH_GPU, 250, 1500},
    {"Tg0g", SMCT_CH_GPU, 250, 1500},
    {"Tg0j", SMCT_CH_GPU, 250, 1500},
    {"Tg1U", SMCT_CH_GPU, 250, 1500},
    {"Tg3B", SMCT_CH_GPU, 250, 1500},
    {"Tg3Z", SMCT_CH_GPU, 250, 1500},
    {"Tg3x", SMCT_CH_GPU, 250, 1500},
    {"TVDG", SMCT_CH_GPU_HOT, 250, 1500},
    {"TCMb", SMCT_CH_CPU, 250, 1500},
    {"Tp00", SMCT_CH_CPU, 250, 1500},
    {"Tp04", SMCT_CH_CPU, 250, 1500},
    {"Tp08", SMCT_CH_CPU, 250, 1500},
    {"Tp0m", SMCT_CH_CPU, 250, 1500},
    {"Tp0p", SMCT_CH_CPU, 250, 1500},
    {"F0Ac", SMCT_CH_FAN0, 250, 1500},
    {"F1Ac", SMCT_CH_FAN1, 250, 1500},
    {"PSTR", SMCT_CH_PSYS, 500, 2500},
    {"PDTR", SMCT_CH_PDC, 500, 2500},
    {"CHCE", SMCT_CH_MAINS, 200, 2500},
    {"CHSC", SMCT_CH_CHARGING, 500, 2500},
    {"MSLD", SMCT_CH_LID, 200, 2500},
    {"B0AC", SMCT_CH_BATT_MA, 500, 2500},
    {"B0AV", SMCT_CH_BATT_MV, 1000, 5000},
    {"B0UC", SMCT_CH_BATT_PCT, 2000, 10000},
    {SMCT_KEY_FULL, SMCT_CH_NONE, 2000, 10000},
    {"Ts0P", SMCT_CH_SKIN, 1000, 5000},
    {"Ts1P", SMCT_CH_SKIN2, 1000, 5000},
    {"TaLP", SMCT_CH_AMBIENT, 1000, 5000},
    {"TB0T", SMCT_CH_BATTERY, 1000, 5000},
    {"TH0x", SMCT_CH_SSD, 1000, 5000},
    {"TW0P", SMCT_CH_WIFI, 1000, 5000},
    {"F0Mx", SMCT_CH_FAN0_MAX, 10000, 60000},
    {"F1Mx", SMCT_CH_FAN1_MAX, 10000, 60000},
    {"F0Mn", SMCT_CH_NONE, 10000, 60000},
    {"F1Mn", SMCT_CH_NONE, 10000, 60000},
    {"P3F2", SMCT_CH_NONE, 2000, 10000},
    {"P5SR", SMCT_CH_NONE, 2000, 10000},
    {"PCMC", SMCT_CH_NONE, 2000, 10000},
    {"PD3C", SMCT_CH_NONE, 2000, 10000},
    {"PDBC", SMCT_CH_NONE, 2000, 10000},
    {"PDBR", SMCT_CH_NONE, 2000, 10000},
    {"PFLR", SMCT_CH_NONE, 2000, 10000},
    {"PH0R", SMCT_CH_NONE, 2000, 10000},
    {"PHCR", SMCT_CH_NONE, 2000, 10000},
    {"PHPB", SMCT_CH_NONE, 2000, 10000},
    {"PHPC", SMCT_CH_NONE, 500, 10000},
    {"PHPM", SMCT_CH_NONE, 2000, 10000},
    {"PHPS", SMCT_CH_NONE, 2000, 10000},
    {"PIDR", SMCT_CH_NONE, 2000, 10000},
    {"PINC", SMCT_CH_NONE, 2000, 10000},
    {"PMVR", SMCT_CH_NONE, 2000, 10000},
    {"PN00", SMCT_CH_NONE, 2000, 10000},
    {"PP0b", SMCT_CH_NONE, 2000, 10000},
    {"PP1b", SMCT_CH_NONE, 2000, 10000},
    {"PP1l", SMCT_CH_NONE, 2000, 10000},
    {"PP2b", SMCT_CH_NONE, 2000, 10000},
    {"PP3b", SMCT_CH_NONE, 2000, 10000},
    {"PP4b", SMCT_CH_NONE, 2000, 10000},
    {"PP5l", SMCT_CH_NONE, 2000, 10000},
    {"PP7b", SMCT_CH_NONE, 2000, 10000},
    {"PP7l", SMCT_CH_NONE, 2000, 10000},
    {"PP9b", SMCT_CH_NONE, 2000, 10000},
    {"PP9l", SMCT_CH_NONE, 2000, 10000},
    {"PPBR", SMCT_CH_NONE, 2000, 10000},
    {"PPMC", SMCT_CH_NONE, 2000, 10000},
    {"PPSC", SMCT_CH_NONE, 2000, 10000},
    {"PPSM", SMCT_CH_NONE, 2000, 10000},
    {"PPal", SMCT_CH_NONE, 2000, 10000},
    {"PPbb", SMCT_CH_NONE, 2000, 10000},
    {"PPdb", SMCT_CH_NONE, 2000, 10000},
    {"PPeb", SMCT_CH_NONE, 2000, 10000},
    {"PPkl", SMCT_CH_NONE, 2000, 10000},
    {"PR0b", SMCT_CH_NONE, 2000, 10000},
    {"PR1b", SMCT_CH_NONE, 2000, 10000},
    {"PR2b", SMCT_CH_NONE, 2000, 10000},
    {"PR3b", SMCT_CH_NONE, 2000, 10000},
    {"PR3l", SMCT_CH_NONE, 2000, 10000},
    {"PR4b", SMCT_CH_NONE, 2000, 10000},
    {"PR7b", SMCT_CH_NONE, 2000, 10000},
    {"PR8l", SMCT_CH_NONE, 2000, 10000},
    {"PR9b", SMCT_CH_NONE, 2000, 10000},
    {"PR9l", SMCT_CH_NONE, 2000, 10000},
    {"PRal", SMCT_CH_NONE, 2000, 10000},
    {"PRbb", SMCT_CH_NONE, 2000, 10000},
    {"PRdb", SMCT_CH_NONE, 2000, 10000},
    {"PReb", SMCT_CH_NONE, 2000, 10000},
    {"PS0b", SMCT_CH_NONE, 2000, 10000},
    {"PS1b", SMCT_CH_NONE, 2000, 10000},
    {"PS2b", SMCT_CH_NONE, 2000, 10000},
    {"PS3b", SMCT_CH_NONE, 2000, 10000},
    {"PS4b", SMCT_CH_NONE, 2000, 10000},
    {"PS7b", SMCT_CH_NONE, 2000, 10000},
    {"PS7l", SMCT_CH_NONE, 2000, 10000},
    {"PS9b", SMCT_CH_NONE, 2000, 10000},
    {"PS9l", SMCT_CH_NONE, 2000, 10000},
    {"PSal", SMCT_CH_NONE, 2000, 10000},
    {"PSbb", SMCT_CH_NONE, 2000, 10000},
    {"PSbl", SMCT_CH_NONE, 2000, 10000},
    {"PSdb", SMCT_CH_NONE, 2000, 10000},
    {"PSdl", SMCT_CH_NONE, 2000, 10000},
    {"PSeb", SMCT_CH_NONE, 2000, 10000},
    {"PTHS", SMCT_CH_NONE, 2000, 10000},
    {"PW3C", SMCT_CH_NONE, 2000, 10000},
    {"PZC0", SMCT_CH_NONE, 2000, 10000},
    {"PZC1", SMCT_CH_NONE, 2000, 10000},
    {"PZCB", SMCT_CH_NONE, 2000, 10000},
    {"PZCU", SMCT_CH_NONE, 2000, 10000},
    {"PZD1", SMCT_CH_NONE, 2000, 10000},
    {"PZT0", SMCT_CH_NONE, 2000, 10000},
    {"Pb0f", SMCT_CH_NONE, 2000, 10000},
};
const u32 smct_nkeys = sizeof(smct_keys) / sizeof(smct_keys[0]);

#define SMCT_HEARTBEAT_MS 500u
#define SMCT_TEMP_LO_MC (-40000)
#define SMCT_TEMP_HI_MC 150000
#define SMCT_FAN_HI_MILLI 30000000
#define SMCT_PWR_HI_MILLI 1000000000

static u32 ld(const u32 *p)
{
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}

static void st(u32 *p, u32 v)
{
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}

static const struct { u32 smc; u8 len; } g_types[] = {
    [SMCT_T_FLT] = {SMC_T_FLT, 4}, [SMCT_T_U8] = {SMC_T_UI8, 1}, [SMCT_T_U16] = {SMC_T_UI16, 2}, [SMCT_T_S16] = {SMC_T_SI16, 2},
};

/* the keys that are not 'flt ' */
static const struct { const char name[5]; u8 type; } g_ints[] = {
    {"CHCE", SMCT_T_U8}, {"CHSC", SMCT_T_U8}, {"MSLD", SMCT_T_U8}, {"B0AC", SMCT_T_S16}, {"B0AV", SMCT_T_U16}, {"B0UC", SMCT_T_U16}, {SMCT_KEY_FULL, SMCT_T_U8},
    {"B0FC", SMCT_T_U16}, {"B0DC", SMCT_T_U16}, {"B0CT", SMCT_T_U16},
};

static const struct smct_key g_batt_cap[] = {
    {"B0FC", SMCT_CH_BATT_FULL, 60000, 180000},
    {"B0DC", SMCT_CH_BATT_DESIGN, 60000, 180000},
    {"B0CT", SMCT_CH_BATT_CYCLES, 60000, 180000},
};

static u8 type_of(u32 key)
{
    for (u32 i = 0; i < sizeof g_ints / sizeof g_ints[0]; i++)
        if (smc_fourcc(g_ints[i].name) == key)
            return g_ints[i].type;
    return SMCT_T_FLT;
}

u32 smct_milli_c_to_dk(s32 milli_c)
{
    if (milli_c < SMCT_TEMP_LO_MC || milli_c > SMCT_TEMP_HI_MC)
        return 0;
    return (u32)((milli_c + 273150 + 50) / 100);
}

bool smct_channel_value(u32 ch, s32 milli, u32 *out)
{
    u32 v;

    if (ch >= SMCT_CH_COUNT)
        return false;
    if (ch <= SMCT_CH_WIFI || ch == SMCT_CH_GPU_HOT) {
        v = smct_milli_c_to_dk(milli);
        if (!v)
            return false;
    } else if (ch <= SMCT_CH_FAN1_MAX) {
        if (milli < 0 || milli > SMCT_FAN_HI_MILLI)
            return false;
        v = (u32)milli / 1000u;
    } else if (ch == SMCT_CH_MAINS || ch == SMCT_CH_CHARGING) {
        v = milli != 0;
    } else if (ch == SMCT_CH_BATT_MA) {
        v = (u32)(milli / 1000); /* two's complement */
    } else if (ch == SMCT_CH_BATT_PCT || ch == SMCT_CH_BATT_MV) {
        if (milli < 0)
            return false;
        v = (u32)milli / 1000u; /* BATT_PCT: still in B0UC units, publish() divides by the full value */
    } else if (ch == SMCT_CH_BATT_FULL || ch == SMCT_CH_BATT_DESIGN) {
        if (milli < 1000)
            return false; /* a capacity of nothing is no reading */
        v = (u32)milli / 1000u;
    } else if (ch == SMCT_CH_BATT_CYCLES || ch == SMCT_CH_LID) {
        if (milli < 0)
            return false;
        v = (u32)milli / 1000u;
    } else {
        if (milli < 0 || milli > SMCT_PWR_HI_MILLI)
            return false;
        v = (u32)milli;
    }
    *out = v;
    return true;
}

static bool fresh(const struct smct *t, u32 i, u64 now_ms)
{
    const struct smct_entry *e = &t->page->ent[i];

    return (e->flags & SMCT_EF_VALID) && (u32)now_ms - e->stamp_ms <= t->fresh_ms[i];
}

/* the whole page in one seqlock write: header, derived channels, mask */
static void publish(struct smct *t, u64 now_ms, u32 flags)
{
    struct smct_page *pg = t->page;
    u32 mask = 0, val[SMCT_CH_COUNT] = {0};

    for (u32 i = 0; i < t->n; i++) {
        u32 ch = pg->ent[i].ch, v;

        if (ch >= SMCT_CH_COUNT || !fresh(t, i, now_ms) || !smct_channel_value(ch, pg->ent[i].milli, &v))
            continue;
        if (!(mask & (1u << ch)) || v > val[ch])
            val[ch] = v;
        mask |= 1u << ch;
    }
    if (mask & (1u << SMCT_CH_BATT_PCT)) {
        u32 full = t->row_full != SMCT_IDLE && fresh(t, t->row_full, now_ms) ? (u32)pg->ent[t->row_full].milli / 1000u : 0u;

        val[SMCT_CH_BATT_PCT] = full ? val[SMCT_CH_BATT_PCT] * 100u / full : 101u;
        if (val[SMCT_CH_BATT_PCT] > 100u) /* no full value, or more than full: not a percentage */
            mask &= ~(1u << SMCT_CH_BATT_PCT);
    }
    if (flags & (SMCT_F_DEAD | SMCT_F_NOENG))
        mask = 0;
    st(&pg->seq, ld(&pg->seq) | 1u); /* odd: a write is open */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&pg->ts_ms, now_ms, __ATOMIC_RELAXED);
    st(&pg->flags, flags);
    for (u32 c = 0; c < SMCT_CH_COUNT; c++)
        st(&pg->ch[c], (mask >> c) & 1u ? val[c] : 0u);
    st(&pg->valid_mask, mask);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    st(&pg->seq, (ld(&pg->seq) | 1u) + 1u); /* even: stable again */
    t->pub_ms = now_ms;
}

bool smct_gpu_hottest(const struct smct *t, u64 now_ms, u32 max_age_ms, s32 *mc)
{
    u32 kinds = 0, dk;
    s32 max = INT32_MIN;

    if (!t || (ld(&t->page->flags) & (SMCT_F_DEAD | SMCT_F_NOENG | SMCT_F_LIVE)) != SMCT_F_LIVE)
        return false;
    for (u32 i = 0; i < t->n; i++) {
        const struct smct_entry *e = &t->page->ent[i];

        if ((e->ch != SMCT_CH_GPU && e->ch != SMCT_CH_GPU_HOT) || !(e->flags & SMCT_EF_SEEN))
            continue;
        if (!(e->flags & SMCT_EF_VALID) || e->errs || (u32)now_ms - e->stamp_ms > max_age_ms || !smct_channel_value(e->ch, e->milli, &dk))
            return false;
        kinds |= e->ch == SMCT_CH_GPU ? 1u : 2u;
        if (e->milli > max)
            max = e->milli;
    }
    if (kinds != 3u)
        return false;
    *mc = max;
    return true;
}

s32 smct_fan_temp(const struct smct *t, u64 now_ms, s32 t_eff_mc)
{
    u32 dk;

    if (!t || t_eff_mc == INT32_MAX || (ld(&t->page->flags) & (SMCT_F_DEAD | SMCT_F_NOENG)))
        return t_eff_mc;
    for (u32 i = 0; i < t->n; i++) {
        const struct smct_entry *e = &t->page->ent[i];

        if (e->ch == SMCT_CH_GPU && fresh(t, i, now_ms) && smct_channel_value(SMCT_CH_GPU, e->milli, &dk) && e->milli > t_eff_mc)
            t_eff_mc = e->milli;
    }
    return t_eff_mc;
}

static u32 live_flags(const struct smct *t)
{
    return SMCT_F_LID | SMCT_F_EVT | (t->page->reads_ok ? SMCT_F_LIVE : 0u);
}

void smct_init(struct smct *t, struct smct_page *pg, const char *gpu_pwr_key)
{
    u8 *z = (u8 *)t;
    u32 gpu_row = SMCT_IDLE;

    for (u32 i = 0; i < sizeof(*t); i++)
        z[i] = 0;
    z = (u8 *)pg;
    for (u32 i = 0; i < sizeof(*pg); i++)
        z[i] = 0;
    t->page = pg;
    t->cur = SMCT_IDLE;
    t->row_full = SMCT_IDLE;
    t->id = -1;
    pg->magic = SMCT_MAGIC;
    pg->flags = SMCT_F_LID | SMCT_F_EVT;
    pg->version = SMCT_VERSION;
    pg->size = SMCT_WIN_SIZE;
    pg->ent_off = SMCT_ENT_OFF;
    pg->ent_size = SMCT_ENT_SIZE;
    pg->stale_ms = SMCT_STALE_MS;
    for (u32 i = 0; i < smct_nkeys && i < SMCT_MAX_ENT; i++) {
        t->key[i] = smc_fourcc(smct_keys[i].name);
        t->period_ms[i] = smct_keys[i].period_ms;
        t->fresh_ms[i] = smct_keys[i].fresh_ms;
        t->type[i] = type_of(t->key[i]);
        if (t->key[i] == smc_fourcc(SMCT_KEY_FULL))
            t->row_full = i;
        pg->ent[i].key = t->key[i];
        pg->ent[i].ch = smct_keys[i].ch;
        t->n++;
    }
    if (gpu_pwr_key && gpu_pwr_key[0] && gpu_pwr_key[1] && gpu_pwr_key[2] && gpu_pwr_key[3]) {
        u32 k = smc_fourcc(gpu_pwr_key);

        for (u32 i = 0; i < t->n; i++)
            if (t->key[i] == k)
                gpu_row = i;
        if (gpu_row == SMCT_IDLE && t->n < SMCT_MAX_ENT) {
            gpu_row = t->n++;
            t->key[gpu_row] = k;
            pg->ent[gpu_row].key = k;
        }
        if (gpu_row != SMCT_IDLE) {
            pg->ent[gpu_row].ch = SMCT_CH_PGPU;
            t->period_ms[gpu_row] = 250;
            t->fresh_ms[gpu_row] = 1500;
        }
    }
    pg->nent = t->n;
}

void smct_add_battery_capacity(struct smct *t)
{
    for (u32 i = 0; i < sizeof g_batt_cap / sizeof g_batt_cap[0] && t->n < SMCT_MAX_ENT; i++) {
        u32 r = t->n++;

        t->key[r] = smc_fourcc(g_batt_cap[i].name);
        t->period_ms[r] = g_batt_cap[i].period_ms;
        t->fresh_ms[r] = g_batt_cap[i].fresh_ms;
        t->type[r] = type_of(t->key[r]);
        t->page->ent[r].key = t->key[r];
        t->page->ent[r].ch = g_batt_cap[i].ch;
    }
    t->page->nent = t->n;
}

static void fail(struct smct *t, u32 i, int rc)
{
    struct smct_entry *e = &t->page->ent[i];

    if (e->errs < 0xff)
        e->errs++;
    if (e->errs >= 3)
        e->flags &= (u16)~SMCT_EF_VALID;
    t->page->reads_err++;
    if (rc == SMC_ENG_ETIMEDOUT)
        t->page->timeouts++;
}

/* the in-flight key finished (reply, error or timeout) */
static void done(struct smct *t, u32 i, int rc, u64 reply, u64 now_ms)
{
    struct smct_entry *e = &t->page->ent[i];
    struct smc_reply d;
    u8 b[4];
    s32 milli = 0;
    u32 unused;

    if (rc != 1) {
        fail(t, i, rc);
        return;
    }
    smc_dec_reply(reply, &d);
    if (d.result != 0 || smc_reply_len(&d) != g_types[t->type[i]].len) {
        fail(t, i, 0);
        return;
    }
    smc_small_data(d.value, g_types[t->type[i]].len, b);
    if (smc_val_decode_milli(g_types[t->type[i]].smc, b, g_types[t->type[i]].len, false, &milli) != SMC_VAL_OK) {
        fail(t, i, 0);
        return;
    }
    e->errs = 0;
    e->flags |= SMCT_EF_SEEN;
    if (e->ch != SMCT_CH_NONE && !smct_channel_value(e->ch, milli, &unused)) {
        e->flags |= SMCT_EF_RANGE; /* implausible for its channel: not a value */
        e->flags &= (u16)~SMCT_EF_VALID;
        t->page->reads_err++;
        return;
    }
    e->flags = (u16)((e->flags & ~SMCT_EF_RANGE) | SMCT_EF_VALID);
    e->milli = milli;
    e->stamp_ms = (u32)now_ms;
    t->page->reads_ok++;
}

void smct_poll(struct smct *t, struct smc_engine *e, u64 now_ms, bool idle)
{
    u32 acts = 0, flags;
    bool changed = false;

    if (!e || e->dead) {
        flags = (e ? SMCT_F_DEAD : SMCT_F_NOENG) | live_flags(t);
        if (!t->started || ld(&t->page->flags) != flags || now_ms - t->pub_ms >= SMCT_HEARTBEAT_MS) {
            t->started = true;
            publish(t, now_ms, flags);
        }
        t->id = -1;
        t->cur = SMCT_IDLE;
        return;
    }
    if (t->id >= 0) {
        u64 reply = 0;
        int rc = smc_eng_poll(e, (u8)t->id, &reply);

        acts++;
        if (rc != 0) { /* 1 reply, <0 error or timeout: the key is finished either way */
            done(t, t->cur, rc, reply, now_ms);
            t->id = -1;
            t->cur = SMCT_IDLE;
            changed = true;
        }
    }
    if (t->id < 0 && idle) {
        for (u32 k = 0; k < t->n; k++) {
            u32 i = (t->cursor + k) % t->n;
            u64 cmd;
            u8 id = 0;
            int rc;

            if (now_ms < t->due_ms[i])
                continue;
            if (smc_enc_read_key(t->key[i], g_types[t->type[i]].len, &cmd) != 0) {
                t->due_ms[i] = now_ms + t->period_ms[i];
                continue;
            }
            rc = smc_eng_submit(e, cmd, &id);
            acts++;
            if (rc == SMC_ENG_EBUSY) {
                t->page->busy++; /* no free ID or the mailbox is full: nothing changed, the row stays due */
                break;
            }
            t->due_ms[i] = now_ms + t->period_ms[i];
            t->cursor = (i + 1) % t->n;
            if (rc == 0) {
                t->id = (s8)id;
                t->cur = i;
            } else {
                fail(t, i, rc); /* EIO (dead) or a refusal: counted, retried at its next period */
                changed = true;
            }
            break;
        }
    }
    if (acts > t->acts_max)
        t->acts_max = acts;
    flags = live_flags(t);
    if (changed || !t->started || now_ms - t->pub_ms >= SMCT_HEARTBEAT_MS) {
        t->started = true;
        publish(t, now_ms, flags);
    }
}

void smct_guest_read(struct smct *t)
{
    __atomic_store_n(&t->ev_read, 1u, __ATOMIC_RELAXED);
}

/* the signalled channels as one word: a valid bit and 8 value bits each (percent <= 100, mains and charging 0 or 1, the lid a raw byte) */
static u64 ev_state(const struct smct_page *pg, u64 now_ms)
{
    static const u8 chs[] = {SMCT_CH_LID, SMCT_CH_MAINS, SMCT_CH_CHARGING, SMCT_CH_BATT_PCT};
    u64 ts = __atomic_load_n(&pg->ts_ms, __ATOMIC_RELAXED), s = 0;
    u32 mask = ld(&pg->valid_mask);

    if (!ts || (now_ms >= ts && now_ms - ts > SMCT_STALE_MS))
        mask = 0; /* what a guest load would see */
    for (u32 i = 0; i < sizeof chs; i++)
        if ((mask >> chs[i]) & 1u)
            s |= (u64)(0x100u | (ld(&pg->ch[chs[i]]) & 0xffu)) << (9u * i);
    return s;
}

bool smct_event_due(struct smct *t, u64 now_ms)
{
    bool due = false;

    if (!__atomic_load_n(&t->ev_read, __ATOMIC_RELAXED) || __atomic_exchange_n(&t->ev_lock, 1u, __ATOMIC_ACQUIRE))
        return false;
    u64 s = ev_state(t->page, now_ms);

    if (!t->ev_armed) { /* the baseline: what the guest is reading now */
        t->ev_armed = true;
        t->ev_armed_ms = now_ms;
        t->ev_state = s;
    } else if (!t->ev_sig_ms || now_ms - t->ev_sig_ms >= SMCT_EV_MIN_MS) {
        bool makeup = !t->ev_made_up && now_ms - t->ev_armed_ms >= SMCT_EV_MAKEUP_MS;

        if (s != t->ev_state || makeup) {
            due = true;
            t->ev_state = s;
            t->ev_sig_ms = now_ms ? now_ms : 1;
            if (makeup)
                t->ev_made_up = true;
        }
    }
    __atomic_store_n(&t->ev_lock, 0u, __ATOMIC_RELEASE);
    return due;
}

bool smct_win_read(const struct smct *t, u64 now_ms, u32 off, u32 width, u64 *val)
{
    const struct smct_page *pg = t->page;
    const u32 *w = (const u32 *)pg;
    u64 ts = __atomic_load_n(&pg->ts_ms, __ATOMIC_RELAXED);
    bool stale = pg->magic == SMCT_MAGIC && ts != 0 ? (now_ms >= ts && now_ms - ts > SMCT_STALE_MS) : true;
    u64 v = 0;

    if ((width != 4 && width != 8) || (off & (width - 1u)) != 0 || off > SMCT_WIN_SIZE - width)
        return false;
    for (u32 k = 0; k < width / 4; k++) {
        u32 o = off + 4 * k, x = ld(&w[o / 4]);

        if (stale && o >= SMCT_CH_OFF && o <= SMCT_VALID_OFF)
            x = 0; /* a stale page has no valid channel, whatever it still holds */
        v |= (u64)x << (32 * k);
    }
    *val = v;
    return true;
}
