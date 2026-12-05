// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 (AVD-WDDM.md B1): pure logic, see agx_avd.h. Freestanding C (no libc beyond the types): the kernel build and the host tests share it. */
#include "agx_avd.h"
#ifndef CTL_CODE /* the IOCTL codes of the avdkmd contract, without an OS header (winioctl.h formula) */
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define FILE_DEVICE_UNKNOWN 0x22
#define METHOD_BUFFERED 0
#define METHOD_OUT_DIRECT 2
#define FILE_ANY_ACCESS 0
#endif
#include "core/avd_ioctl.h"
#include "core/avd_vp9.h"
#include "core/avd_av1.h"

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void zero(void *p, size_t n)
{
    uint8_t *b = p;
    while (n--)
        *b++ = 0;
}
static int same(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    while (n--)
        d |= (uint8_t)(*a++ ^ *b++);
    return d == 0;
}

/* ---- platform ---- */

const char *agx_avd_payload_parse(const uint8_t *p, size_t n, struct agx_avd_plat *o)
{
    unsigned i;
    if (!p || !o)
        return "null argument";
    zero(o, sizeof(*o));
    if (n != AGX_AVD_PAYLOAD_BYTES)
        return "payload is not 120 bytes";
    o->avd_base = le64(p + 0);
    o->avd_size = le64(p + 8);
    o->dart_base = le64(p + 16);
    o->dart_size = le64(p + 24);
    o->dkey_base = le64(p + 32);
    o->dkey_size = le64(p + 40);
    o->fw_base = le64(p + 48);
    o->fw_size = le64(p + 56);
    o->fw_version = le32(p + 64);
    for (i = 0; i < 32; i++)
        o->fw_sha256[i] = p[68 + i];
    for (i = 0; i < 3; i++)
        o->intid[i] = le32(p + 100 + 4 * i);
    o->flags = le32(p + 112);
    if (le32(p + 116) != 0)
        return "reserved word is not 0";
    if (o->flags & ~(uint32_t)AGX_AVD_F_SPLIT_WINDOW)
        return "unknown flag bits";
    if (o->avd_base != AGX_AVD_BASE || o->avd_size != AGX_AVD_SIZE)
        return "AVD window is not 0x2308000000 + 0x1404000 (the core addresses fixed PAs)";
    if (o->dart_base != AGX_AVD_DART_BASE || o->dart_size != AGX_AVD_DART_SIZE)
        return "dart-avd0 window is not 0x2309020000 + 0x20000";
    if (o->dkey_base != AGX_AVD_DKEY_BASE || o->dkey_size != AGX_AVD_DKEY_SIZE)
        return "DKEY window is not 0x2388090000 + 0x4000";
    if (o->intid[0] == o->intid[1] || o->intid[0] == o->intid[2] || o->intid[1] == o->intid[2])
        return "the three INTIDs are not distinct";
    if (o->fw_size != 0) {
        if (o->fw_base == 0 || (o->fw_base & 0x3fffu) || o->fw_base + o->fw_size < o->fw_base)
            return "firmware region is not a 16 KiB aligned, non-wrapping range";
        if (o->fw_size != AGX_AVD_FW_SIZE)
            return "firmware region is not 61432 bytes";
    }
    return 0;
}

const char *agx_avd_dsm_reply(const uint8_t *out, size_t len, struct agx_avd_plat *o)
{
    uint32_t length;
    if (!out || !o)
        return "null argument";
    if (len < AGX_AVD_DSM_OUT_BYTES)
        return "reply buffer too short";
    if (le32(out) != 0x426f6541u)
        return "signature is not BoeA";
    length = le32(out + 4);
    if (length < AGX_AVD_DSM_OUT_BYTES || length > len)
        return "Length outside [136, buffer]";
    if (le32(out + 8) != 1u)
        return "Count is not 1";
    if (le16(out + 12) != 2u)
        return "argument is not a BUFFER";
    if (le16(out + 14) != AGX_AVD_PAYLOAD_BYTES)
        return "BUFFER is not 120 bytes";
    return agx_avd_payload_parse(out + 16, AGX_AVD_PAYLOAD_BYTES, o);
}

static int covers(const struct agx_avd_crs_item *it, unsigned n, uint64_t base, uint64_t len)
{
    unsigned i;
    for (i = 0; i < n; i++)
        if (it[i].type == AGX_AVD_CRS_MEMORY && it[i].start == base && it[i].len == len)
            return 1;
    return 0;
}

const char *agx_avd_crs_pick(const struct agx_avd_crs_item *it, unsigned n, const struct agx_avd_plat *p, struct agx_avd_crs *o)
{
    unsigned i, k, nirq = 0;
    uint32_t idx[64];
    if (!it || !p || !o)
        return "null argument";
    zero(o, sizeof(*o));
    for (i = 0; i < n; i++)
        if (it[i].type == AGX_AVD_CRS_INTERRUPT) {
            if (nirq < 64)
                idx[nirq] = it[i].vector;
            nirq++;
        }
    o->nirq = nirq;
    if (nirq > 64)
        return "more than 64 interrupt descriptors";
    if (nirq < 6)
        return "fewer than 6 interrupts (3 GPU lines + 3 AVD lines)";
    for (k = 0; k < 3; k++) {
        o->irq_index[k] = nirq - 3 + k;
        o->vector[k] = idx[nirq - 3 + k];
    }
    o->vectors_match = o->vector[0] == p->intid[0] && o->vector[1] == p->intid[1] && o->vector[2] == p->intid[2];
    if (!covers(it, n, p->dart_base, p->dart_size))
        return "dart-avd0 window missing from _CRS";
    if (!covers(it, n, p->dkey_base, p->dkey_size))
        return "DKEY window missing from _CRS";
    if (covers(it, n, p->avd_base, p->avd_size))
        return 0;
    {
        uint64_t hi = p->dart_base + p->dart_size;
        if (!covers(it, n, p->avd_base, p->dart_base - p->avd_base))
            return "AVD window missing from _CRS (neither whole nor the low half of the split form)";
        if (hi < p->avd_base + p->avd_size && !covers(it, n, hi, p->avd_base + p->avd_size - hi))
            return "AVD window high half (split form) missing from _CRS";
        o->split = 1;
    }
    return 0;
}

/* ---- sha256 (FIPS 180-4; same code as uefi AvdFwCore.c) ---- */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74,
    0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d,
    0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e,
    0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(uint32_t h[8], const uint8_t *b)
{
    uint32_t w[64], a, bb, c, d, e, f, g, hh, t1, t2;
    unsigned i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[4 * i] << 24) | ((uint32_t)b[4 * i + 1] << 16) | ((uint32_t)b[4 * i + 2] << 8) | b[4 * i + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; bb = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void agx_avd_sha256(const uint8_t *d, size_t n, uint8_t out[32])
{
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t tail[128];
    size_t full = n / 64, rest = n - 64 * full, tl, i;
    uint64_t bits = (uint64_t)n * 8;
    for (i = 0; i < full; i++)
        sha_block(h, d + 64 * i);
    zero(tail, sizeof(tail));
    for (i = 0; i < rest; i++)
        tail[i] = d[64 * full + i];
    tail[rest] = 0x80;
    tl = rest < 56 ? 64 : 128;
    for (i = 0; i < 8; i++)
        tail[tl - 1 - i] = (uint8_t)(bits >> (8 * i));
    sha_block(h, tail);
    if (tl == 128)
        sha_block(h, tail + 64);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(h[i] >> 8);
        out[4 * i + 3] = (uint8_t)h[i];
    }
}

/* ---- md5 (RFC 1321) ---- */

static const uint32_t KMD5[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122,
    0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6,
    0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60,
    0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
    0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
static const uint8_t RMD5[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void md5_block(uint32_t h[4], const uint8_t *b)
{
    uint32_t m[16], a = h[0], bb = h[1], c = h[2], d = h[3];
    unsigned i;
    for (i = 0; i < 16; i++)
        m[i] = le32(b + 4 * i);
    for (i = 0; i < 64; i++) {
        uint32_t f, t;
        unsigned g;
        if (i < 16) { f = (bb & c) | (~bb & d); g = i; }
        else if (i < 32) { f = (d & bb) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = bb ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (bb | ~d); g = (7 * i) & 15; }
        t = d;
        d = c;
        c = bb;
        bb = bb + ROL(a + f + KMD5[i] + m[g], RMD5[i]);
        a = t;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d;
}

void agx_avd_md5(const uint8_t *d, size_t n, uint8_t out[16])
{
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint8_t tail[128];
    size_t full = n / 64, rest = n - 64 * full, tl, i;
    uint64_t bits = (uint64_t)n * 8;
    for (i = 0; i < full; i++)
        md5_block(h, d + 64 * i);
    zero(tail, sizeof(tail));
    for (i = 0; i < rest; i++)
        tail[i] = d[64 * full + i];
    tail[rest] = 0x80;
    tl = rest < 56 ? 64 : 128;
    for (i = 0; i < 8; i++)
        tail[tl - 8 + i] = (uint8_t)(bits >> (8 * i));
    md5_block(h, tail);
    if (tl == 128)
        md5_block(h, tail + 64);
    for (i = 0; i < 4; i++) {
        out[4 * i] = (uint8_t)h[i];
        out[4 * i + 1] = (uint8_t)(h[i] >> 8);
        out[4 * i + 2] = (uint8_t)(h[i] >> 16);
        out[4 * i + 3] = (uint8_t)(h[i] >> 24);
    }
}

/* ---- firmware ---- */

static const uint8_t allow0[32] = {0x5e, 0xd0, 0x39, 0x8a, 0x50, 0x61, 0x7b, 0x9c, 0x4f, 0x97, 0xa2, 0x07, 0x7a, 0xab, 0x7e, 0x86,
                                   0x30, 0x7c, 0xe6, 0x1c, 0xe1, 0xda, 0xb1, 0x0c, 0xb9, 0x5a, 0x56, 0xa5, 0x7b, 0xe6, 0x22, 0xca};

const char *agx_avd_fw_check(const uint8_t *blob, size_t n, const struct agx_avd_plat *p, const uint8_t *extra)
{
    uint8_t dg[32];
    if (!blob || !p)
        return "no firmware";
    if (p->fw_size == 0)
        return "the FD published no firmware (fw_size 0)";
    if (n != AGX_AVD_FW_SIZE)
        return "firmware is not 61432 bytes";
    if (le32(blob) != 0x10012000u || le32(blob + 4) != 0x275u)
        return "vector table is not SP 0x10012000 / reset 0x275";
    agx_avd_sha256(blob, n, dg);
    if (!same(dg, p->fw_sha256, 32))
        return "sha256 of the region differs from the payload's digest";
    if (same(dg, allow0, 32)) {
        if (p->fw_version != AGX_AVD_FW_VERSION)
            return "payload version is not 0x990bfe27 for the allowlisted blob";
        return 0;
    }
    if (extra && same(dg, extra, 32))
        return 0;
    return "sha256 not on the allowlist (AgxAvdFwAllow adds one)";
}

_Bool agx_avd_probe(const struct agx_avd_probe_ops *ops, const struct agx_avd_crs_item *it, unsigned n, struct agx_avd_probe *r)
{
    uint64_t out[(AGX_AVD_DSM_OUT_BYTES + 7) / 8 + 2];
    unsigned nargs;
    const char *why = "_DSM(4) evaluation failed (no AVD record on this image)";
    if (!r)
        return 0;
    zero(r, sizeof(*r));
    if (!ops || !ops->dsm || !ops->fw_fetch || !ops->fw_free) {
        r->step = "dsm";
        r->why = "no evaluator";
        return 0;
    }
    if (ops->step)
        ops->step(ops->ctx, "dsm");
    for (nargs = 4; nargs >= 3; nargs--) {
        int32_t st;
        zero(out, sizeof(out));
        st = ops->dsm(ops->ctx, nargs, (uint8_t *)out, (uint32_t)sizeof(out));
        r->status = st;
        if (st >= 0) {
            why = agx_avd_dsm_reply((const uint8_t *)out, sizeof(out), &r->plat);
            break;
        }
    }
    if (why) {
        r->step = "dsm";
        r->why = why;
        return 0;
    }
    if (ops->step)
        ops->step(ops->ctx, "crs");
    why = agx_avd_crs_pick(it, n, &r->plat, &r->crs);
    if (why) {
        r->step = "crs";
        r->why = why;
        return 0;
    }
    if (r->plat.fw_size != AGX_AVD_FW_SIZE) {
        r->step = "fw-map";
        r->why = "no firmware region in the record (FD found no usable avdm3 file)";
        return 0;
    }
    if (ops->step)
        ops->step(ops->ctx, "fw-map");
    why = ops->fw_fetch(ops->ctx, r->plat.fw_base, AGX_AVD_FW_SIZE, &r->fw);
    if (why || !r->fw) {
        r->fw = 0;
        r->step = "fw-map";
        r->why = why ? why : "firmware fetch returned no buffer";
        return 0;
    }
    if (ops->step)
        ops->step(ops->ctx, "fw-check");
    why = agx_avd_fw_check((const uint8_t *)r->fw, AGX_AVD_FW_SIZE, &r->plat, 0);
    if (why) {
        ops->fw_free(ops->ctx, r->fw);
        r->fw = 0;
        r->step = "fw-check";
        r->why = why;
        return 0;
    }
    return 1;
}

/* ---- power ---- */

void agx_avd_pm_init(struct agx_avd_pm *pm, uint32_t idle_ms)
{
    zero(pm, sizeof(*pm));
    pm->st = AGX_AVD_PW_OFF;
    pm->idle_ms = idle_ms ? idle_ms : AGX_AVD_IDLE_MS;
}

enum agx_avd_pm_act agx_avd_pm_work(const struct agx_avd_pm *pm)
{
    if (pm->st == AGX_AVD_PW_ON)
        return AGX_AVD_ACT_NONE;
    if (pm->st == AGX_AVD_PW_FAILED)
        return AGX_AVD_ACT_REFUSE;
    return AGX_AVD_ACT_POWER_ON;
}

void agx_avd_pm_powered(struct agx_avd_pm *pm, _Bool ok, uint64_t now_ms)
{
    if (ok) {
        pm->st = AGX_AVD_PW_ON;
        pm->on_n++;
        pm->fail_streak = 0;
        pm->last_ms = now_ms;
        return;
    }
    pm->fail_n++;
    pm->fail_streak++;
    pm->st = pm->fail_streak >= AGX_AVD_PM_MAX_FAILS ? AGX_AVD_PW_FAILED : AGX_AVD_PW_OFF;
}

void agx_avd_pm_done(struct agx_avd_pm *pm, uint64_t now_ms, _Bool hw_lost)
{
    pm->last_ms = now_ms;
    if (hw_lost && pm->st == AGX_AVD_PW_ON) {
        pm->st = AGX_AVD_PW_OFF; /* the core halted the M3 and wrote the power words back: the next job runs the cold sequence again */
        pm->off_n++;
    }
}

enum agx_avd_pm_act agx_avd_pm_tick(const struct agx_avd_pm *pm, uint64_t now_ms, _Bool queue_empty)
{
    if (pm->st != AGX_AVD_PW_ON || !queue_empty)
        return AGX_AVD_ACT_NONE;
    return now_ms >= pm->last_ms + pm->idle_ms ? AGX_AVD_ACT_POWER_OFF : AGX_AVD_ACT_NONE;
}

void agx_avd_pm_off(struct agx_avd_pm *pm)
{
    if (pm->st == AGX_AVD_PW_ON)
        pm->off_n++;
    if (pm->st != AGX_AVD_PW_FAILED)
        pm->st = AGX_AVD_PW_OFF;
}

uint32_t agx_avd_pm_sleep_ms(const struct agx_avd_pm *pm, uint64_t now_ms, _Bool queue_empty)
{
    uint64_t due;
    if (!queue_empty)
        return 0;
    if (pm->st != AGX_AVD_PW_ON)
        return 0xffffffffu;
    due = pm->last_ms + pm->idle_ms;
    return now_ms >= due ? 0 : (uint32_t)(due - now_ms);
}

/* ---- queue ---- */

void agx_avd_q_init(struct agx_avd_q *q) { zero(q, sizeof(*q)); }

/* dxgkrnl fence ids increase per node; a 32-bit wrap is handled by the signed difference */
static int fence_after(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

int agx_avd_q_push(struct agx_avd_q *q, uint32_t fence, uint32_t kind, void *payload, uint32_t len)
{
    struct agx_avd_req *r;
    if (q->n == AGX_AVD_Q_MAX)
        return -1;
    if ((q->submitted != 0 || q->completed != 0) && !fence_after(fence, q->submitted))
        return -2;
    r = &q->r[(q->head + q->n) % AGX_AVD_Q_MAX];
    r->fence = fence;
    r->kind = kind;
    r->payload = payload;
    r->len = len;
    q->n++;
    q->submitted = fence;
    return 0;
}

_Bool agx_avd_q_take(struct agx_avd_q *q, struct agx_avd_req *out)
{
    if (q->n == 0 || q->run_valid)
        return 0;
    *out = q->r[q->head];
    q->head = (q->head + 1) % AGX_AVD_Q_MAX;
    q->n--;
    q->running = out->fence;
    q->run_valid = 1;
    return 1;
}

void agx_avd_q_done(struct agx_avd_q *q)
{
    if (!q->run_valid)
        return;
    q->completed = q->running;
    q->run_valid = 0;
}

unsigned agx_avd_q_preempt(struct agx_avd_q *q, struct agx_avd_req *out, unsigned cap, _Bool *wait)
{
    unsigned k = 0;
    while (q->n) {
        if (k < cap)
            out[k] = q->r[q->head];
        k++;
        q->head = (q->head + 1) % AGX_AVD_Q_MAX;
        q->n--;
    }
    q->submitted = q->run_valid ? q->running : q->completed;
    *wait = q->run_valid;
    return k;
}

_Bool agx_avd_q_drop_running(struct agx_avd_q *q)
{
    if (!q->run_valid)
        return 0;
    q->run_valid = 0;
    q->submitted = q->completed;
    return 1;
}

uint32_t agx_avd_q_reset(struct agx_avd_q *q, struct agx_avd_req *out, unsigned cap, unsigned *nout)
{
    unsigned k = 0;
    if (q->run_valid) {
        if (k < cap) { /* the running job's payload is the worker's: kind ~0 says "do not free" */
            out[k].fence = q->running;
            out[k].kind = 0xffffffffu;
            out[k].payload = 0;
            out[k].len = 0;
        }
        k++;
        q->run_valid = 0;
    }
    while (q->n) {
        if (k < cap)
            out[k] = q->r[q->head];
        k++;
        q->head = (q->head + 1) % AGX_AVD_Q_MAX;
        q->n--;
    }
    *nout = k;
    q->completed = q->submitted;
    return q->submitted;
}

/* ---- job ---- */

int agx_avd_job_kind(const void *priv, uint32_t len, uint32_t *why)
{
    const uint8_t *p = priv;
    uint32_t codec;
    *why = AGX_AVD_JOB_OK;
    if (len == 0)
        return AGX_AVD_K_NOP;
    if (!p || len < sizeof(struct agx_avd_job)) {
        *why = AGX_AVD_JOB_E_SHORT;
        return -1;
    }
    if (le32(p) != AGX_AVD_JOB_MAGIC) {
        *why = AGX_AVD_JOB_E_MAGIC;
        return -1;
    }
    if (le32(p + 4) != AGX_AVD_JOB_VERSION) {
        *why = AGX_AVD_JOB_E_VERSION;
        return -1;
    }
    if (le32(p + 8) != len || len > AGX_AVD_JOB_PRIV_MAX) {
        *why = AGX_AVD_JOB_E_SIZE;
        return -1;
    }
    codec = le32(p + 12);
    if (codec == AGX_AVD_CODEC_NOP)
        return AGX_AVD_K_NOP;
    if (codec > AGX_AVD_CODEC_AV1) {
        *why = AGX_AVD_JOB_E_CODEC;
        return -1;
    }
    if (codec != AGX_AVD_CODEC_H264) {
        *why = AGX_AVD_JOB_E_CODEC_LATER; /* VP9 / AV1: the self-test escape only, until their fp VA checks exist on this path */
        return -1;
    }
    return AGX_AVD_K_DECODE; /* B1 part 2: the layout and the fp are checked by agx_avd_h264_parse / _build on the worker */
}

const char *agx_avd_job_why_str(uint32_t why)
{
    switch (why) {
    case AGX_AVD_JOB_OK: return "ok";
    case AGX_AVD_JOB_E_SHORT: return "shorter than the job header";
    case AGX_AVD_JOB_E_MAGIC: return "magic is not AVJ1";
    case AGX_AVD_JOB_E_VERSION: return "version is not 1";
    case AGX_AVD_JOB_E_SIZE: return "header size differs from the private data size (or above 64 KiB)";
    case AGX_AVD_JOB_E_CODEC: return "unknown codec";
    case AGX_AVD_JOB_E_NO_MIRROR: return "the process has no dart-avd0 mirror (system context, or the mirror could not be built)";
    case AGX_AVD_JOB_E_CODEC_LATER: return "VP9 / AV1 decode jobs are not accepted on node 1 yet";
    case AGX_AVD_JOB_E_LAYOUT: return "job layout (sizes, counts, reserved fields)";
    case AGX_AVD_JOB_E_FP: return "the fp fails validateAvcFields or the section counts";
    case AGX_AVD_JOB_E_DRM: return "fp 0x450 (DRM) is set";
    case AGX_AVD_JOB_E_VA: return "an fp address is not mapped in the process or points into the kernel range";
    case AGX_AVD_JOB_E_BITSTREAM: return "the bitstream range is not mapped";
    case AGX_AVD_JOB_E_STATUS_VA: return "status_va is misaligned, crosses a page or is not mapped";
    case AGX_AVD_JOB_E_RANGE: return "a cache range is bad or not mapped";
    case AGX_AVD_JOB_E_POWER: return "AVD could not be powered on";
    case AGX_AVD_JOB_E_PROCESS: return "the process is being destroyed";
    default: return "?";
    }
}

/* ---- escape ---- */

static int path_ok(const uint16_t *p)
{
    unsigned i;
    for (i = 0; i < AGX_AVD_ESC_PATH; i++)
        if (p[i] == 0)
            return i > 2;
    return 0;
}

static int ioctl_is_step(uint32_t c)
{
    return c == IOCTL_AVD_POWER_READ || c == IOCTL_AVD_POWER_ON || c == IOCTL_AVD_IDENTITY || c == IOCTL_AVD_INIT || c == IOCTL_AVD_FW_LOAD ||
           c == IOCTL_AVD_MCPU_START || c == IOCTL_AVD_START_CMD || c == IOCTL_AVD_POWER_RESTORE;
}
static int ioctl_is_decode(uint32_t c) { return c == IOCTL_AVD_DECODE || c == IOCTL_AVD_DECODE_SEQ || c == IOCTL_AVD_DECODE_VP9 || c == IOCTL_AVD_DECODE_AV1; }

const char *agx_avd_esc_check(const struct agx_avd_esc *e, size_t size)
{
    if (!e || size < sizeof(*e))
        return "escape buffer smaller than struct agx_avd_esc";
    if (e->magic != AGX_AVD_ESC_MAGIC || e->version != AGX_AVD_ESC_VERSION)
        return "magic / version";
    switch (e->op) {
    case AGX_AVD_ESC_OP_STATUS:
    case AGX_AVD_ESC_OP_POWER_OFF:
    case AGX_AVD_ESC_OP_POWER_ON:
        return 0;
    case AGX_AVD_ESC_OP_IOCTL:
        if (!path_ok(e->out_path))
            return "out_path is not a NUL-terminated path";
        if (ioctl_is_step(e->ioctl))
            return 0; /* FW_LOAD uses the copy the KMD made at StartDevice; its input (a path) is ignored */
        if (!ioctl_is_decode(e->ioctl))
            return "ioctl is not one of the avdkmd codes";
        if (!path_ok(e->in_path))
            return "in_path is not a NUL-terminated path";
        if (e->in_bytes == 0 || e->in_bytes > AGX_AVD_ESC_MAX_IN)
            return "in_bytes outside 1 .. 256 MiB";
        return 0;
    default:
        return "unknown op";
    }
}

uint64_t agx_avd_esc_out_bytes(uint32_t ioctl, const void *in, uint32_t in_len)
{
    if (ioctl_is_step(ioctl))
        return sizeof(struct avd_result);
    if (!in)
        return 0;
    if (ioctl == IOCTL_AVD_DECODE) {
        const struct avd_dec_in *d = in;
        if (in_len < sizeof(*d))
            return 0;
        return sizeof(struct avd_dec_out) + (uint64_t)d->out_size;
    }
    if (ioctl == IOCTL_AVD_DECODE_SEQ) {
        const struct avd_seq_in *s = in;
        if (in_len < sizeof(*s) || s->nframes > AVD_SEQ_FRAMES_MAX)
            return 0;
        return sizeof(struct avd_seq_out) + (uint64_t)s->nframes * ((uint64_t)s->out_size + s->ref_dump);
    }
    if (ioctl == IOCTL_AVD_DECODE_VP9) {
        const struct avd_v9_in *v = in;
        if (in_len < sizeof(*v) || v->nframes > AVD_SEQ_FRAMES_MAX)
            return 0;
        return sizeof(struct avd_seq_out) + (uint64_t)v->nframes * ((uint64_t)v->out_size + ((v->flags & AVD_V9_F_DUMP_COUNTS) ? AVD_V9_COUNTS_BYTES : 0u));
    }
    if (ioctl == IOCTL_AVD_DECODE_AV1) {
        const struct avd_a1_in *a = in;
        if (in_len < sizeof(*a) || a->nframes > AVD_SEQ_FRAMES_MAX)
            return 0;
        return sizeof(struct avd_seq_out) + (uint64_t)a->nframes * ((uint64_t)a->out_size + ((a->flags & AVD_A1_F_DUMP_CDF) ? AVD_A1_CDF : 0u));
    }
    return 0;
}
