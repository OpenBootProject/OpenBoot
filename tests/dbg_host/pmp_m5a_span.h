/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Shared host fixture: plant the M5A-validated 58-tag span (openboot/src/dbg/dbg_pmp_m5b.c's pmp_m5b_m5a_tags,
 * hw/runs/pmp-m5a/probe-1.txt) into a buffer for the pmp_m5b/pmp_m5c pure and monitor tests. Static inline in a
 * header so every test group builds the identical span from the single firmware table. */
#ifndef PMP_M5A_SPAN_H
#define PMP_M5A_SPAN_H

#include "dbg/dbg_pmp_m5b.h"
#include <string.h>

/* span-relative payload offset of tag `idx` in the planted M5A span. */
static inline u32 pmp_m5a_payload_off(u32 idx)
{
    u32 off = 0;

    for (u32 i = 0; i < idx; i++)
        off += 8 + pmp_m5b_m5a_tags[i].size;
    return off + 8;
}

/* Plant the M5A span into span[0..DBG_PMP_M5B_SPAN_SIZE): every key, size and pinned payload from
 * pmp_m5b_m5a_tags, the per-boot GKTS/ECAP payloads from the arguments. The tag table fills the span exactly. */
static inline void pmp_m5a_span_plant(u8 *span, u64 gkts, u64 ecap)
{
    u32 off = 0;

    memset(span, 0, DBG_PMP_M5B_SPAN_SIZE);
    for (u32 i = 0; i < DBG_PMP_M5B_NTAGS; i++) {
        const struct pmp_m5b_m5a_tag *t = &pmp_m5b_m5a_tags[i];

        memcpy(span + off, t->key, 4);
        span[off + 4] = t->size;
        span[off + 5] = 0;
        span[off + 6] = 0;
        span[off + 7] = 0;
        for (u32 k = 0; k < t->size; k++) {
            if (i == DBG_PMP_M5B_GKTS_IDX)
                span[off + 8 + k] = (u8)(gkts >> (8 * k));
            else if (i == DBG_PMP_M5B_ECAP_IDX)
                span[off + 8 + k] = (u8)(ecap >> (8 * k));
            else
                span[off + 8 + k] = t->payload[k];
        }
        off += 8 + t->size;
    }
}

/* The observed per-boot values (hw/runs/pmp-m5a and pmp-m5a-ro2 probe-1.txt): raw M5A and the KC run. Only
 * GKTS/ECAP differ. */
#define PMP_M5A_GKTS 0xdbcd47df0ca6a300ULL
#define PMP_M5A_ECAP 0x3a41a97ee402667dULL
#define PMP_M5A_KC_GKTS 0xfb81c180cd8d006dULL /* the KC boot, pmp-m5a-ro2 */
#define PMP_M5A_KC_ECAP 0x727000740134160eULL

/* ---- the capture-proven fixture (independent of the firmware table) ---- */

/* The three M5A-family hwprobe captures (hw/runs/pmp-m5a, pmp-m5a-ro2, pmp-m5a-ro3, probe-1.txt) agree on every
 * tag except the two per-boot payloads GKTS (tag 0) and ECAP (tag 37); a diff of their tag lines shows only those
 * two. The per-boot payloads below are the RAW SPAN BYTES exactly as hwprobe prints them (memory order, first
 * byte first) — not a host-endian decode of the printed hex. */
#define PMP_M5A_NCAPTURES 3u
static const u8 pmp_m5a_gkts_raw[PMP_M5A_NCAPTURES][8] = {
    {0xdb, 0xcd, 0x47, 0xdf, 0x0c, 0xa6, 0xa3, 0x00}, /* pmp-m5a    tag[0] payload=0xdbcd47df0ca6a300 */
    {0xfb, 0x81, 0xc1, 0x80, 0xcd, 0x8d, 0x00, 0x6d}, /* pmp-m5a-ro2 tag[0] payload=0xfb81c180cd8d006d */
    {0x3c, 0x00, 0x9b, 0x6f, 0xa2, 0x1e, 0xb4, 0xdc}, /* pmp-m5a-ro3 tag[0] payload=0x3c009b6fa21eb4dc */
};
static const u8 pmp_m5a_ecap_raw[PMP_M5A_NCAPTURES][8] = {
    {0x3a, 0x41, 0xa9, 0x7e, 0xe4, 0x02, 0x66, 0x7d}, /* pmp-m5a    tag[37] payload=0x3a41a97ee402667d */
    {0x72, 0x70, 0x00, 0x74, 0x01, 0x34, 0x16, 0x0e}, /* pmp-m5a-ro2 tag[37] payload=0x727000740134160e */
    {0x21, 0x6e, 0x62, 0xd1, 0xee, 0x15, 0x98, 0x6c}, /* pmp-m5a-ro3 tag[37] payload=0x216e62d1ee15986c */
};

/* The tag table exactly as the pmp-m5a probe-1.txt capture shows it: keys, payload sizes and raw payload bytes
 * (memory order). ro2/ro3 are identical except the two payloads above. This is the ground truth the firmware
 * pmp_m5b_m5a_tags is pinned against; a table regression must not be able to move a pinned value. */
static const struct pmp_m5b_m5a_tag pmp_m5a_capture_tags[DBG_PMP_M5B_NTAGS] = {
    {{'G', 'K', 'T', 'S'}, 8, {0xdb, 0xcd, 0x47, 0xdf, 0x0c, 0xa6, 0xa3, 0x00}}, /* 0: GKTS */
    {{'D', 'I', 'V', 'D'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 1: DIVD */
    {{'P', 'A', 'C', 'D'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 2: PACD */
    {{'S', 'T', 'S', 'D'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 3: STSD */
    {{'S', 'T', 'S', 'B'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 4: STSB */
    {{'S', 'T', 'S', 'U'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 5: STSU */
    {{'S', 'T', 'S', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 6: STSP */
    {{'S', 'X', 'G', 'A'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 7: SXGA */
    {{'T', 'S', 'E', 'T'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 8: TSET */
    {{'D', 'I', 'D', 'B'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 9: DIDB */
    {{'E', 'C', 'R', 'T'}, 4, {0x01, 0x00, 0x00, 0x00}}, /* 10: ECRT */
    {{'V', 'E', 'T', 'R'}, 4, {0x01, 0x00, 0x00, 0x00}}, /* 11: VETR */
    {{'D', 'R', 'V', 'O'}, 4, {0x01, 0x00, 0x00, 0x00}}, /* 12: DRVO */
    {{'D', 'H', 'C', 'D'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 13: DHCD */
    {{'_', 'C', 'M', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 14: _CMP */
    {{'V', 'C', 'M', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 15: VCMP */
    {{'B', 'C', 'M', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 16: BCMP */
    {{'M', 'C', 'M', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 17: MCMP */
    {{'X', 'C', 'M', 'P'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 18: XCMP */
    {{'R', 'A', 'V', 'C'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 19: RAVC */
    {{'D', 'W', 'W', 'B'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 20: DWWB */
    {{'E', 'P', 'M', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}}, /* 21: EPMP */
    {{'L', 'L', 'T', 'R'}, 1, {0x01}}, /* 22: LLTR */
    {{'A', 'R', 'c', 'M'}, 4, {0x00, 0x40, 0x00, 0x00}}, /* 23: ARcM */
    {{'D', 'I', 'L', 'S'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 24: DILS */
    {{'S', 'R', 'S', 'A'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 25: SRSA */
    {{'G', 'F', 'C', 'M'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 26: GFCM */
    {{'S', 'S', 'S', 'C'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 27: SSSC */
    {{'q', 'F', '8', 'v'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 28: qF8v */
    {{'L', 'R', 'S', 'D'}, 1, {0x00}}, /* 29: LRSD */
    {{'S', 'V', 'S', 'D'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 30: SVSD */
    {{'L', 'C', 'S', 'D'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 31: LCSD */
    {{'Z', 'S', 'T', 'R'}, 4, {0x00, 0x10, 0x0f, 0x00}}, /* 32: ZSTR */
    {{'B', 'P', 'T', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 33: BPTP */
    {{'T', 'N', 'G', 'I'}, 1, {0x00}}, /* 34: TNGI */
    {{'o', 'e', 'N', 'S'}, 1, {0x00}}, /* 35: oeNS */
    {{'S', 'E', 'B', 'C'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 36: SEBC */
    {{'E', 'C', 'A', 'P'}, 8, {0x3a, 0x41, 0xa9, 0x7e, 0xe4, 0x02, 0x66, 0x7d}}, /* 37: ECAP */
    {{'B', 'V', 'T', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 38: BVTP */
    {{'s', 'P', '1', 'T'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 39: sP1T */
    {{'B', 't', 'p', 'G'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 40: BtpG */
    {{'S', 't', 'p', 'G'}, 8, {0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 41: StpG */
    {{'B', 'l', 'p', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 42: BlpP */
    {{'S', 'P', 'T', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 43: SPTP */
    {{'S', 'Z', 'S', 'D'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 44: SZSD */
    {{'L', 'Z', 'S', 'D'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 45: LZSD */
    {{'S', '2', 'x', 'G'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 46: S2xG */
    {{'S', 'N', 'U', 'T'}, 8, {0x08, 0x9d, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00}}, /* 47: SNUT */
    {{'Z', 'N', 'U', 'T'}, 4, {0xa0, 0x06, 0x00, 0x00}}, /* 48: ZNUT */
    {{'O', 'T', 'T', 'R'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 49: OTTR */
    {{'_', 'C', 'O', 'S'}, 4, {0x50, 0x60, 0x00, 0x00}}, /* 50: _COS */
    {{'R', 'C', 'O', 'S'}, 4, {0x11, 0x00, 0x00, 0x00}}, /* 51: RCOS */
    {{'d', 'A', 'p', 'C'}, 8, {0x00, 0x00, 0x80, 0x84, 0x02, 0x00, 0x00, 0x00}}, /* 52: dApC */
    {{'d', 'A', 'r', 'W'}, 8, {0x00, 0x00, 0xe0, 0x84, 0x02, 0x00, 0x00, 0x00}}, /* 53: dArW */
    {{'f', 'V', 'E', 'D'}, 1, {0x00}}, /* 54: fVED */
    {{'G', 'L', 'F', 'p'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 55: GLFp */
    {{'A', 'B', 'O', 'I'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, /* 56: ABOI */
    {{'Z', 'S', 'O', 'I'}, 4, {0x00, 0x00, 0x00, 0x00}}, /* 57: ZSOI */
};

/* Plant the span exactly as capture `cap` (0..PMP_M5A_NCAPTURES-1) showed it: keys, payload sizes and pinned
 * payloads from pmp_m5a_capture_tags, the GKTS/ECAP payloads from the per-boot raw bytes. The table fills the
 * span exactly (58*8 + 321 payload bytes = 0x311). */
static inline void pmp_m5a_span_plant_capture(u8 *span, u32 cap)
{
    u32 off = 0;

    memset(span, 0, DBG_PMP_M5B_SPAN_SIZE);
    for (u32 i = 0; i < DBG_PMP_M5B_NTAGS; i++) {
        const struct pmp_m5b_m5a_tag *t = &pmp_m5a_capture_tags[i];

        memcpy(span + off, t->key, 4);
        span[off + 4] = t->size;
        span[off + 5] = 0;
        span[off + 6] = 0;
        span[off + 7] = 0;
        for (u32 k = 0; k < t->size; k++) {
            if (i == DBG_PMP_M5B_GKTS_IDX)
                span[off + 8 + k] = pmp_m5a_gkts_raw[cap][k];
            else if (i == DBG_PMP_M5B_ECAP_IDX)
                span[off + 8 + k] = pmp_m5a_ecap_raw[cap][k];
            else
                span[off + 8 + k] = t->payload[k];
        }
        off += 8 + t->size;
    }
}

/* the M5B/M5C patch targets at their M5A indices */
#define PMP_M5A_DIDB_IDX 9
#define PMP_M5A_DIVD_IDX 1
#define PMP_M5A__CMP_IDX 14
#define PMP_M5A_VCMP_IDX 15
#define PMP_M5A_BCMP_IDX 16
#define PMP_M5A_MCMP_IDX 17

/* hw/runs/pmp-m5a/probe-1.txt tag lines, verbatim: key, size, payload hex in memory order (as printed) */
static const struct { const char *key; u32 size; const char *hex; } pmp_m5a_probe_rows[58] = {
    {"GKTS", 8, "dbcd47df0ca6a300"},
    {"DIVD", 4, "00000000"},
    {"PACD", 4, "00000000"},
    {"STSD", 4, "00000000"},
    {"STSB", 4, "00000000"},
    {"STSU", 4, "00000000"},
    {"STSP", 4, "00000000"},
    {"SXGA", 4, "00000000"},
    {"TSET", 4, "00000000"},
    {"DIDB", 4, "00000000"},
    {"ECRT", 4, "01000000"},
    {"VETR", 4, "01000000"},
    {"DRVO", 4, "01000000"},
    {"DHCD", 4, "00000000"},
    {"_CMP", 4, "00000000"},
    {"VCMP", 4, "00000000"},
    {"BCMP", 4, "00000000"},
    {"MCMP", 4, "00000000"},
    {"XCMP", 4, "00000000"},
    {"RAVC", 4, "00000000"},
    {"DWWB", 4, "00000000"},
    {"EPMP", 8, "0000000000010000"},
    {"LLTR", 1, "01"},
    {"ARcM", 4, "00400000"},
    {"DILS", 8, "0000000000000000"},
    {"SRSA", 8, "0000000000000000"},
    {"GFCM", 8, "0000000000000000"},
    {"SSSC", 8, "0000000000000000"},
    {"qF8v", 4, "00000000"},
    {"LRSD", 1, "00"},
    {"SVSD", 8, "0000000000000000"},
    {"LCSD", 8, "0000000000000000"},
    {"ZSTR", 4, "00100f00"},
    {"BPTP", 8, "0000000000000000"},
    {"TNGI", 1, "00"},
    {"oeNS", 1, "00"},
    {"SEBC", 8, "0000000000000000"},
    {"ECAP", 8, "3a41a97ee402667d"},
    {"BVTP", 8, "0000000000000000"},
    {"sP1T", 8, "0000000000000000"},
    {"BtpG", 8, "0000000000000000"},
    {"StpG", 8, "0040000000000000"},
    {"BlpP", 8, "0000000000000000"},
    {"SPTP", 8, "0000000000000000"},
    {"SZSD", 8, "0000000000000000"},
    {"LZSD", 8, "0000000000000000"},
    {"S2xG", 8, "0000000000000000"},
    {"SNUT", 8, "089d070100000000"},
    {"ZNUT", 4, "a0060000"},
    {"OTTR", 8, "0000000000000000"},
    {"_COS", 4, "50600000"},
    {"RCOS", 4, "11000000"},
    {"dApC", 8, "0000808402000000"},
    {"dArW", 8, "0000e08402000000"},
    {"fVED", 1, "00"},
    {"GLFp", 8, "0000000000000000"},
    {"ABOI", 8, "0000000000000000"},
    {"ZSOI", 4, "00000000"},
};

#endif
