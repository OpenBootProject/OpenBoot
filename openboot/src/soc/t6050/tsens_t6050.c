/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tsens_t6050.c: T6050 CPU-cluster temperature sites and decode (plan Task BU3-1). Pure, integer only. Table source: ADT L5782
 * (70 rows of 56 bytes) and the static PMP cfg tables (verdict-r3 V/sites.txt, 1.2); all PROVEN. */
#include "types.h"
#include "tsens_t6050.h"

const u64 tsens_cluster_base[TSENS_NCLUSTER] = {0x210ee0000ULL, 0x211ee0000ULL, 0x212ee0000ULL};

/* { cluster, sub, idx, ADT id, cal64, ptd_bit, name } */
const struct tsens_site tsens_sites[TSENS_NSITES] = {
    {TSENS_PACC, 0,  0,  7,  872, 0x0c0, "Tp00ci"},
    {TSENS_PACC, 0,  1,  8, 1128, 0x0d0, "Tp00di"},
    {TSENS_PACC, 0,  2,  9,  872, 0x0e0, "Tp000i"},
    {TSENS_PACC, 0,  3, 10, 1128, 0x0f0, "Tp001i"},
    {TSENS_PACC, 0,  4, 11,  872, 0x100, "Tp00fi"},
    {TSENS_PACC, 0,  5, 12, 1128, 0x110, "Tp00gi"},
    {TSENS_PACC, 0,  6, 13,  872, 0x120, "Tp003i"},
    {TSENS_PACC, 0,  7, 14, 1128, 0x130, "Tp004i"},
    {TSENS_PACC, 0,  8, 15, 1240, 0x140, "Tp00ei"},
    {TSENS_PACC, 0,  9, 16, 1240, 0x150, "Tp002i"},
    {TSENS_PACC, 0, 10, 17, 1240, 0x160, "Tp00hi"},
    {TSENS_PACC, 0, 11, 18, 1240, 0x170, "Tp005i"},
    {TSENS_PACC, 1,  3, 19,  440, 0x1b0, "Tp00li"},
    {TSENS_PACC, 1,  4, 20,  440, 0x1c0, "Tp00mi"},
    {TSENS_PACC, 1,  6, 21,  657, 0x1e0, "Tp00oi"},
    {TSENS_PACC, 1,  7, 22,  657, 0x1f0, "Tp00pi"},
    {TSENS_PACC, 1, 10, 23,  657, 0x220, "Tp00si"},
    {TSENS_PACC, 2,  0, 24,  872, 0x230, "Tp009i"},
    {TSENS_PACC, 2,  1, 25, 1128, 0x240, "Tp00ai"},
    {TSENS_PACC, 2,  2, 26,  872, 0x250, "Tp006i"},
    {TSENS_PACC, 2,  3, 27, 1128, 0x260, "Tp007i"},
    {TSENS_PACC, 2,  4, 28, 1240, 0x270, "Tp00bi"},
    {TSENS_PACC, 2,  5, 29, 1240, 0x280, "Tp008i"},
    {TSENS_MACC0, 0,  0, 30,  872, 0x2c0, "Tm003i"},
    {TSENS_MACC0, 0,  1, 31, 1128, 0x2d0, "Tm004i"},
    {TSENS_MACC0, 0,  2, 32,  872, 0x2e0, "Tm000i"},
    {TSENS_MACC0, 0,  3, 33, 1128, 0x2f0, "Tm001i"},
    {TSENS_MACC0, 0,  4, 34,  872, 0x300, "Tm006i"},
    {TSENS_MACC0, 0,  5, 35, 1128, 0x310, "Tm007i"},
    {TSENS_MACC0, 0,  6, 36, 1240, 0x320, "Tm005i"},
    {TSENS_MACC0, 0,  7, 37, 1240, 0x330, "Tm002i"},
    {TSENS_MACC0, 0,  8, 38, 1240, 0x340, "Tm008i"},
    {TSENS_MACC0, 1,  3, 39,  587, 0x380, "Tm00li"},
    {TSENS_MACC0, 1,  4, 40,  587, 0x390, "Tm00mi"},
    {TSENS_MACC0, 2,  0, 41,  872, 0x3c0, "Tm009i"},
    {TSENS_MACC0, 2,  1, 42, 1128, 0x3d0, "Tm00ai"},
    {TSENS_MACC0, 2,  2, 43,  872, 0x3e0, "Tm00ci"},
    {TSENS_MACC0, 2,  3, 44, 1128, 0x3f0, "Tm00di"},
    {TSENS_MACC0, 2,  4, 45,  872, 0x400, "Tm00fi"},
    {TSENS_MACC0, 2,  5, 46, 1128, 0x410, "Tm00gi"},
    {TSENS_MACC0, 2,  6, 47, 1240, 0x420, "Tm00bi"},
    {TSENS_MACC0, 2,  7, 48, 1240, 0x430, "Tm00ei"},
    {TSENS_MACC0, 2,  8, 49, 1240, 0x440, "Tm00hi"},
    {TSENS_MACC1, 0,  0, 50,  872, 0x480, "Tm013i"},
    {TSENS_MACC1, 0,  1, 51, 1128, 0x490, "Tm014i"},
    {TSENS_MACC1, 0,  2, 52,  872, 0x4a0, "Tm010i"},
    {TSENS_MACC1, 0,  3, 53, 1128, 0x4b0, "Tm011i"},
    {TSENS_MACC1, 0,  4, 54,  872, 0x4c0, "Tm016i"},
    {TSENS_MACC1, 0,  5, 55, 1128, 0x4d0, "Tm017i"},
    {TSENS_MACC1, 0,  6, 56, 1240, 0x4e0, "Tm015i"},
    {TSENS_MACC1, 0,  7, 57, 1240, 0x4f0, "Tm012i"},
    {TSENS_MACC1, 0,  8, 58, 1240, 0x500, "Tm018i"},
    {TSENS_MACC1, 1,  3, 59,  587, 0x540, "Tm01li"},
    {TSENS_MACC1, 1,  4, 60,  587, 0x550, "Tm01mi"},
    {TSENS_MACC1, 2,  0, 61,  872, 0x580, "Tm019i"},
    {TSENS_MACC1, 2,  1, 62, 1128, 0x590, "Tm01ai"},
    {TSENS_MACC1, 2,  2, 63,  872, 0x5a0, "Tm01ci"},
    {TSENS_MACC1, 2,  3, 64, 1128, 0x5b0, "Tm01di"},
    {TSENS_MACC1, 2,  4, 65,  872, 0x5c0, "Tm01fi"},
    {TSENS_MACC1, 2,  5, 66, 1128, 0x5d0, "Tm01gi"},
    {TSENS_MACC1, 2,  6, 67, 1240, 0x5e0, "Tm01bi"},
    {TSENS_MACC1, 2,  7, 68, 1240, 0x5f0, "Tm01ei"},
    {TSENS_MACC1, 2,  8, 69, 1240, 0x600, "Tm01hi"},
};

static bool pa_rule(u32 cluster, u32 sub, u32 idx, u32 off, u64 *pa)
{
    if (!pa || cluster >= TSENS_NCLUSTER || sub >= TSENS_NSUB || idx >= TSENS_NIDX)
        return false;
    *pa = tsens_cluster_base[cluster] + (u64)TSENS_SUB_STRIDE * sub + off + (u64)TSENS_IDX_STRIDE * idx;
    return true;
}

bool tsens_sample_pa(u32 cluster, u32 sub, u32 idx, u64 *pa)
{
    return pa_rule(cluster, sub, idx, TSENS_SAMPLE_OFF, pa);
}

bool tsens_alarm_pa(u32 cluster, u32 sub, u32 idx, u64 *pa)
{
    return pa_rule(cluster, sub, idx, TSENS_ALARM_OFF, pa);
}

static s32 sx15(u32 v)
{
    v &= 0x7fffu;
    return (s32)v - (s32)((v & 0x4000u) << 1);
}

void tsens_decode(u32 raw, struct tsens_sample *s)
{
    if (!s)
        return;
    s->valid = (raw >> 31) & 1u;
    s->t64 = sx15(raw);
}

void tsens_decode_field(u16 field, struct tsens_sample *s)
{
    if (!s)
        return;
    s->valid = (field >> 15) & 1u;
    s->t64 = sx15(field);
}

s32 tsens_t64_to_mc(s32 t64)
{
    return (t64 * 125) / 8;
}

s32 tsens_cal_mc(s32 t64, u16 cal64)
{
    return tsens_t64_to_mc(t64 + (s32)cal64);
}

u16 tsens_ptd_field(u64 word, u16 ptd_bit)
{
    return (u16)(word >> (ptd_bit & 63u));
}

u32 tsens_ptd_entry(u16 ptd_bit)
{
    return (u32)ptd_bit >> 6;
}

bool tsens_max_cal_mc(const u32 *raw, const u16 *cal64, u32 n, s32 *max_mc, u32 *nvalid)
{
    s32 mx = 0;
    u32 nv = 0;

    if (!raw || !cal64 || !max_mc || !nvalid || n == 0)
        return false;
    for (u32 i = 0; i < n; i++) {
        struct tsens_sample s;
        s32 mc;

        tsens_decode(raw[i], &s);
        if (!s.valid)
            continue;
        mc = tsens_cal_mc(s.t64, cal64[i]);
        if (nv == 0 || mc > mx)
            mx = mc;
        nv++;
    }
    if (nv == 0)
        return false;
    *max_mc = mx;
    *nvalid = nv;
    return true;
}

bool tsens_site_proven(u32 cluster, u32 sub, u32 idx)
{
    static const u8 proven[9][3] = {
        {TSENS_PACC, 0, 0},  {TSENS_MACC0, 0, 0}, {TSENS_MACC1, 0, 0}, {TSENS_PACC, 1, 3},  {TSENS_PACC, 2, 0},
        {TSENS_MACC0, 1, 3}, {TSENS_MACC0, 2, 0}, {TSENS_MACC1, 1, 3}, {TSENS_MACC1, 2, 0},
    };

    for (u32 i = 0; i < 9; i++)
        if (proven[i][0] == cluster && proven[i][1] == sub && proven[i][2] == idx)
            return true;
    return false;
}
