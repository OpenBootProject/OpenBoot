// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rpl2bridge.c - see rpl2bridge.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rpl2bridge.h"
#include "agx_render_replay.h"
#include "agx_submit_abi.h"
#include "agx_user_block.h"
#include "agx_user_seen.h"

#define USC_BASE AGX_UMD_USC_EXEC_BASE
#define USC_WIN 0x100000000ull
#define HDR 0x40u

static uint32_t ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return ld32(p) | (uint64_t)ld32(p + 4) << 32; }
static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p + 4, (uint32_t)(v >> 32)); }

static int fail(char *err, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#include <stdarg.h>
static int fail(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (err && cap) {
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

uint32_t r2b_crc32(const void *data, size_t len)
{
    static uint32_t tab[256];
    static int have;
    const uint8_t *b = data;
    uint32_t crc = ~0u;

    if (!have) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
            tab[i] = c;
        }
        have = 1;
    }
    while (len--)
        crc = tab[(crc ^ *b++) & 0xff] ^ crc >> 8;
    return ~crc;
}

void r2b_crc_sidecar(const void *data, size_t len, char out[10]) { snprintf(out, 10, "%08x\n", r2b_crc32(data, len)); }

static const uint16_t addr_off[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_WORD_TABLE };

static int in_segs(const struct agx_rpl *r, uint64_t va, uint64_t size)
{
    uint64_t cur = va, end = va + size;

    if (size == 0)
        return 1;
    if (size > UINT64_MAX - va)
        return 0;
    while (cur < end) {
        int hit = 0;

        for (unsigned i = 0; i < r->nseg && !hit; i++) {
            struct agx_rpl_seg s;

            agx_rpl_seg_get(r, i, &s);
            if (cur >= s.gpu && cur - s.gpu < s.size) {
                cur = s.gpu + s.size;
                hit = 1;
            }
        }
        if (!hit)
            return 0;
    }
    return 1;
}


static const uint16_t zero_off[AGX_USER_ZERO_WORD_COUNT] = { AGX_USER_ZERO_WORD_TABLE };
static const uint8_t addr_zero_ok[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_ZERO_OK_TABLE };
static const uint16_t seen_off[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_OFF_TABLE };
static const uint8_t seen_cnt[AGX_USER_SEEN_WORD_COUNT] = { AGX_USER_SEEN_CNT_TABLE };
static const uint64_t seen_val[AGX_USER_SEEN_VALUE_COUNT] = { AGX_USER_SEEN_VAL_TABLE };

/* the words of a user block the validator would refuse, each named (offset, value, which rule); at most 12 are listed. Returns how many there are. The rules are the validator's
 * (check_user_block in agx_submit_abi.c) read again from the same generated tables: this reports, it decides nothing */
unsigned r2b_explain_user(const uint8_t *user, uint64_t user_va_max, char *out, size_t cap)
{
    unsigned n = 0, listed = 0;
    size_t o = 0;

#define REPORT(...) do { n++; if (listed < 12 && o < cap) { listed++; o += (size_t)snprintf(out + o, cap - o, __VA_ARGS__); } } while (0)
    if (cap)
        out[0] = 0;
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        uint64_t w = ld64(user + addr_off[i]);

        if (w == 0 && !addr_zero_ok[i])
            REPORT("word +0x%x is zero (address word that every captured scene has non-zero); ", (unsigned)addr_off[i]);
        else if (w != 0 && w >= user_va_max)
            REPORT("word +0x%x = 0x%llx is outside the user half (limit 0x%llx); ", (unsigned)addr_off[i], (unsigned long long)w, (unsigned long long)user_va_max);
    }
    for (unsigned i = 0; i < AGX_USER_ZERO_WORD_COUNT; i++) {
        uint64_t w = ld64(user + zero_off[i]);

        if (w != 0)
            REPORT("word +0x%x = 0x%llx must be zero; ", (unsigned)zero_off[i], (unsigned long long)w);
    }
    {
        unsigned k = 0;

        for (unsigned i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++) {
            uint64_t w = ld64(user + seen_off[i]);
            int found = 0;

            for (unsigned j = 0; j < seen_cnt[i]; j++)
                found |= seen_val[k + j] == w;
            if (!found) {
                REPORT("word +0x%x = 0x%llx is not one of the %u value(s) the 475 sets have (", (unsigned)seen_off[i], (unsigned long long)w, (unsigned)seen_cnt[i]);
                for (unsigned j = 0; j < seen_cnt[i] && j < 6 && o < cap; j++)
                    o += (size_t)snprintf(out + o, cap - o, "%s0x%llx", j ? " " : "", (unsigned long long)seen_val[k + j]);
                if (o < cap)
                    o += (size_t)snprintf(out + o, cap - o, "%s); ", seen_cnt[i] > 6 ? " ..." : "");
            }
            k += seen_cnt[i];
        }
    }
#undef REPORT
    if (n > listed && o < cap)
        snprintf(out + o, cap - o, "... %u more", n - listed);
    return n;
}

/* why a segment is outside every arena window: names the window it starts in and by how much it ends past it */
static void seg_diag(const struct agx_rpl_seg *s, unsigned i, char *msg, size_t cap)
{
    static const uint64_t win[3][2] = { { 0, 0x80000u }, { 0x340000ull, 0x40000u }, { 1ull << 40, 0x580000u } };

    for (int w = 0; w < 3; w++)
        if (s->gpu >= win[w][0] && s->gpu < win[w][0] + win[w][1]) {
            snprintf(msg, cap, "segment %u (VA 0x%llx, 0x%x bytes, kind %u) starts in arena window %d [0x%llx, 0x%llx) and ends at 0x%llx: %llu bytes (0x%llx) past the window",
                     i, (unsigned long long)s->gpu, s->size, s->kind, w, (unsigned long long)win[w][0], (unsigned long long)(win[w][0] + win[w][1]), (unsigned long long)(s->gpu + s->size),
                     (unsigned long long)(s->gpu + s->size - win[w][0] - win[w][1]), (unsigned long long)(s->gpu + s->size - win[w][0] - win[w][1]));
            return;
        }
    snprintf(msg, cap, "segment %u (VA 0x%llx, 0x%x bytes, kind %u) starts in no arena window {0..0x80000, 0x340000+0x40000, 2^40+0x580000}", i, (unsigned long long)s->gpu, s->size, s->kind);
}

static int r2b_any_value;              /* set by r2b_convert_ex from hints->any_value for its own r2b_check */
static int r2b_own_buffer_ok;          /* set by r2b_convert_ex for a set staged in its own buffer (agx-rtsize): r2b_check then plans with agx_rpl_plan */

int r2b_check(const uint8_t *cont, size_t len, char *err, size_t errcap)
{
    const agx_submit_limits lim = { 0, 1ull << 41, USC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), r2b_any_value ? AGX_SUBMIT_LIM_REPLAY : 0u };
    struct agx_rpl r;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total, abi_off, abi_len;
    agx_submit_status vs;
    agx_submit_hdr h;
    agx_cmd_render head;
    const uint8_t *user;
    struct agx_rpl_seg rt = { 0 };
    int have_rt = 0;

    if (len > R2B_FILE_MAX)
        return fail(err, errcap, "file is %zu bytes: %zu over the monitor's load buffer AGX_RPLF_MAX (0x%x)", len, len - R2B_FILE_MAX, R2B_FILE_MAX);
    if (agx_rpl_open(&r, cont, len) != AGX_OK)
        return fail(err, errcap, "agx_rpl_open refused the container");
    if (r.nseg > AGX_RPL_MAXSEG)
        return fail(err, errcap, "%u segments: %u over the staging limit AGX_RPL_MAXSEG (%u)", r.nseg, r.nseg - AGX_RPL_MAXSEG, AGX_RPL_MAXSEG);
    if (r.nrel != 0)
        return fail(err, errcap, "nrel is %u, a bridge container has none", r.nrel);
    if (r.rec_len != AGX_USER_BLOCK_BYTES)
        return fail(err, errcap, "rec_len %u is not the user block (%u)", r.rec_len, AGX_USER_BLOCK_BYTES);
    if (!(ld32(cont + 0x0c) & 1))
        return fail(err, errcap, "header flag bit 0 (submission) clear");
    abi_off = ld32(cont + 0x2c);
    abi_len = ld32(cont + 0x30);
    if (abi_off < HDR || abi_len == 0 || abi_len > 0x10000u || (abi_len & 7) || (uint64_t)abi_off + abi_len > len)
        return fail(err, errcap, "abi_off 0x%x / abi_len 0x%x are not inside the file (agx_rplf_abi)", abi_off, abi_len);
    for (uint32_t i = 0; i < r.nseg; i++) {
        int64_t o;
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&r, i, &s);
        o = agx_rpl_arena_off(s.gpu, s.size);
        if (o < 0 && !r2b_own_buffer_ok)
        {
            char m[400];

            seg_diag(&s, i, m, sizeof m);
            return fail(err, errcap, "%s", m);
        }
        if (s.kind == AGX_RPL_SEG_RT && !have_rt) {
            rt = s;
            have_rt = 1;
        }
    }
    if (r2b_own_buffer_ok ? agx_rpl_plan(&r, 0, 0, dst, off, &total) != AGX_OK : agx_rpl_plan_arena(&r, dst, off, &total) != AGX_OK)
        return fail(err, errcap, "agx_rpl_plan_arena refused the container");
    vs = agx_submit_validate(cont + abi_off, abi_len, &lim);
    if (vs != AGX_SUBMIT_OK) {
        char why[900];

        why[0] = 0;
        if (len >= abi_off + abi_len && abi_len >= sizeof(agx_submit_hdr) + sizeof(agx_cmd_render) + AGX_USER_BLOCK_BYTES)
            (void)r2b_explain_user(cont + abi_off + sizeof(agx_submit_hdr) + sizeof(agx_cmd_render), lim.user_va_max, why, sizeof why);
        return fail(err, errcap, "agx_submit_validate: status %d (%s): %s", (int)vs, agx_submit_status_str(vs), why);
    }
    agx_abi_copy(&h, cont + abi_off, sizeof h);
    if (h.pass_count < 1 || h.pass_count > 2)
        return fail(err, errcap, "pass_count %u (this tool makes one pass, or two with a pre-pass record)", h.pass_count);
    for (uint32_t p = 0; p < h.pass_count; p++) {
    agx_abi_copy(&head, cont + abi_off + sizeof h + (size_t)p * AGX_RENDER_REC_BYTES, sizeof head);
    user = cont + abi_off + sizeof h + (size_t)p * AGX_RENDER_REC_BYTES + sizeof head;
    /* the core's staged checks (agx_gpu_submit.c submit_passes) */
    if (!in_segs(&r, head.vdm_stream.va, head.vdm_stream.size))
        return fail(err, errcap, "stream range 0x%llx+0x%x is not in staged memory", (unsigned long long)head.vdm_stream.va, head.vdm_stream.size);
    if (!in_segs(&r, head.state.va, head.state.size))
        return fail(err, errcap, "state range is not in staged memory");
    if (!in_segs(&r, head.shaders.va, head.shaders.size))
        return fail(err, errcap, "shaders range is not in staged memory");
    if (!in_segs(&r, head.color.va, head.color.size_bytes))
        return fail(err, errcap, "colour target range 0x%llx+0x%llx is not in staged memory", (unsigned long long)head.color.va, (unsigned long long)head.color.size_bytes);
    if (have_rt && head.color.va != rt.gpu)
        return fail(err, errcap, "the target is not the first render-target segment (0x%llx)", (unsigned long long)rt.gpu);
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        uint64_t w = ld64(user + addr_off[i]);

        if (w != 0 && !in_segs(&r, w, 1))
            return fail(err, errcap, "user block address word +0x%x = 0x%llx names memory that is not staged", (unsigned)addr_off[i], (unsigned long long)w);
    }
    if (ld32(user + AGX_USER_OFF_RENDER_WIDTH) != head.color.width || ld32(user + AGX_USER_OFF_RENDER_HEIGHT) != head.color.height)
        return fail(err, errcap, "render size of the user block (+0x498/+0x49c: %u x %u) differs from the target descriptor (%u x %u)", ld32(user + AGX_USER_OFF_RENDER_WIDTH),
                    ld32(user + AGX_USER_OFF_RENDER_HEIGHT), head.color.width, head.color.height);
    if ((uint64_t)head.color.width * head.color.height * agx_fmt_bpp(head.color.format) > head.color.size_bytes)
        return fail(err, errcap, "the target the user block asks for is larger than the target segment");
    }
    return 0;
}

static void note(struct r2b_info *info, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(struct r2b_info *info, const char *fmt, ...)
{
    size_t n = strlen(info->notes);
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(info->notes + n, sizeof info->notes - n, fmt, ap);
    va_end(ap);
}

int r2b_convert(const uint8_t *set, size_t set_len, uint8_t **out, size_t *out_len, struct r2b_info *info, char *err, size_t errcap)
{
    return r2b_convert_ex(set, set_len, NULL, out, out_len, info, err, errcap);
}

int r2b_convert_ex(const uint8_t *set, size_t set_len, const struct r2b_head_hints *hints, uint8_t **out, size_t *out_len, struct r2b_info *info, char *err, size_t errcap)
{
    struct r2b_info local;
    struct agx_rpl r;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total, doff[AGX_RPL_MAXSEG] = { 0 }, dlen[AGX_RPL_MAXSEG] = { 0 }, dstart[AGX_RPL_MAXSEG] = { 0 };
    struct agx_rpl_stats st;
    uint8_t *stage = NULL, rec[AGX_USER_BLOCK_BYTES], *b = NULL, blob[AGX_SUBMIT_SIZE(2)];
    struct agx_rpl_seg seg[AGX_RPL_MAXSEG], rt = { 0 };
    agx_cmd_render head, head0;
    agx_submit_builder sb;
    size_t blen, data, seg_off, abi_pos, tot;
    int have_rt = 0, rc = -1, stream_seg = -1, own_buffer = 0;
    uint64_t sva;
    char cerr[400];

    if (!info)
        info = &local;
    memset(info, 0, sizeof *info);
    info->set_len = (uint32_t)set_len;
    if (agx_rpl_open(&r, set, set_len) != AGX_OK)
        return fail(err, errcap, "agx_rpl_open refused the set");
    if (r.rec_len != AGX_USER_BLOCK_BYTES)
        return fail(err, errcap, "the set has no user block of %u bytes (rec_len %u)", AGX_USER_BLOCK_BYTES, r.rec_len);
    if (r.nseg > AGX_RPL_MAXSEG)
        return fail(err, errcap, "%u segments: %u over the staging limit AGX_RPL_MAXSEG (%u)", r.nseg, r.nseg - AGX_RPL_MAXSEG, AGX_RPL_MAXSEG);
    for (uint32_t i = 0; i < r.nseg; i++) {
        agx_rpl_seg_get(&r, i, &seg[i]);
        if (agx_rpl_arena_off(seg[i].gpu, seg[i].size) < 0)
        {
            char m[400];

            /* agx-rtsize: a set that does not fit the arena windows (a target above ~2 MiB) is staged by the monitor in its own buffer (agx_rpl_plan, identity bases): allowed when the caller says so */
            if (hints && hints->own_buffer_ok) {
                own_buffer = 1;
            } else {
                seg_diag(&seg[i], i, m, sizeof m);
                return fail(err, errcap, "%s", m);
            }
        }
        if (seg[i].kind == AGX_RPL_SEG_RT && !have_rt) {
            rt = seg[i];
            have_rt = 1;
        }
    }
    if (!have_rt && hints && hints->rt_size) { /* round 13: a private target (no CPU mapping, zero fill): named by the caller, checked to be staged below */
        rt.gpu = hints->rt_va;
        rt.size = hints->rt_size;
        have_rt = 1;
    }
    if (!have_rt)
        return fail(err, errcap, "the set has no render-target segment (kind 2)");
    if (own_buffer ? agx_rpl_plan(&r, 0, 0, dst, off, &total) != AGX_OK : agx_rpl_plan_arena(&r, dst, off, &total) != AGX_OK)
        return fail(err, errcap, "%s refused the set (overlapping segments?)", own_buffer ? "agx_rpl_plan" : "agx_rpl_plan_arena");
    stage = calloc(1, own_buffer ? total : AGX_RPL_ARENA_BYTES);
    if (!stage)
        return fail(err, errcap, "out of memory");
    memset(&st, 0, sizeof st);
    if (agx_rpl_apply(&r, dst, off, stage, rec, &st) != AGX_OK) {
        rc = fail(err, errcap, "agx_rpl_apply refused the set");
        goto done;
    }
    info->relocs = st.relocs;
    info->unresolved = st.unresolved;
    info->bad_sites = st.bad;
    info->nrel_applied = r.nrel;
    if (st.bad) {
        rc = fail(err, errcap, "%u relocation site(s) refused by agx_rpl_apply (first: %u)", st.bad, st.bad_first);
        goto done;
    }
    info->nseg = r.nseg;

    /* ---- the segment bodies from the staged image: trimmed to the non-zero extent, 16-byte aligned ends (as bridge_emit) ---- */
    seg_off = HDR + AGX_USER_BLOCK_BYTES;
    data = (seg_off + (size_t)r.nseg * 32 + 15) & ~(size_t)15;
    for (uint32_t i = 0; i < r.nseg; i++) {
        const uint8_t *m = stage + off[i];
        uint32_t first = 0, last = 0;

        for (uint32_t j = 0; j < seg[i].size; j++)
            if (m[j]) {
                if (!last)
                    first = j;
                last = j + 1;
            }
        if (last) {
            first &= ~15u;
            last = (last + 15) & ~15u;
            if (last > seg[i].size)
                last = seg[i].size;
            dstart[i] = first;
            dlen[i] = last - first;
            doff[i] = (uint32_t)data;
            data += dlen[i];
        }
    }
    data = (data + 7) & ~(size_t)7;

    /* ---- the record head: from the set's own words ---- */
    sva = ld64(rec + AGX_USER_OFF_STREAM_VA);
    for (uint32_t i = 0; i < r.nseg; i++)
        if (sva >= seg[i].gpu && sva - seg[i].gpu < seg[i].size) {
            stream_seg = (int)i;
            break;
        }
    if (stream_seg < 0) {
        rc = fail(err, errcap, "user block word +0x0 (stream_va 0x%llx) is in no segment", (unsigned long long)sva);
        goto done;
    }
    memset(&head, 0, sizeof head);
    head.hdr.render_barrier = head.hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
    head.vdm_stream.va = sva;
    head.vdm_stream.size = (uint32_t)(seg[stream_seg].gpu + seg[stream_seg].size - sva);
    /* state: the user block names no extent of it; the core only checks that a named range is staged: absent (size 0).  shaders: the largest code-heap segment (kind 3) inside the USC window
     * that does not overlap the stream segment or the target (the validator refuses overlaps); absent when there is none */
    {
        int best = -1;

        for (uint32_t i = 0; i < r.nseg; i++) {
            const uint64_t a = seg[i].gpu, e = seg[i].gpu + seg[i].size;

            if (seg[i].kind != AGX_RPL_SEG_HEAP || a < USC_BASE || e > USC_BASE + USC_WIN)
                continue;
            if ((a < sva + head.vdm_stream.size && sva < e) || (a < rt.gpu + rt.size && rt.gpu < e))
                continue;
            if (best < 0 || seg[i].size > seg[best].size)
                best = (int)i;
        }
        if (best >= 0) {
            head.shaders.va = seg[best].gpu;
            head.shaders.size = seg[best].size;
        }
    }
    head.color.va = rt.gpu;
    head.color.size_bytes = rt.size;
    head.color.width = ld32(rec + AGX_USER_OFF_RENDER_WIDTH);
    head.color.height = ld32(rec + AGX_USER_OFF_RENDER_HEIGHT);
    head.color.format = hints && hints->target_format ? hints->target_format : AGX_FMT_RGBA8_UNORM;     /* agx-rtsize: the generator's format (the set cannot say it) */
    head.color.pitch_bytes = head.color.width * agx_fmt_bpp(head.color.format);
    head.color.samples = head.color.layers = 1;
    /* layout: the target segment holds a tag plane behind the data plane (size > w * h * 4) = compressed; exactly w * h * 4 = linear */
    head.color.layout = rt.size > (uint64_t)head.color.width * head.color.height * agx_fmt_bpp(head.color.format) ? AGX_LAYOUT_COMPRESSED : AGX_LAYOUT_LINEAR;
    head.load_action = AGX_LOAD_LOAD;
    if (hints && !hints->set_policy) {                /* the generator's policy (rpl2bridge.h r2b_head_hints) */
        head.load_action = hints->load_action;
        memcpy(head.clear_rgba, hints->clear_rgba, sizeof head.clear_rgba);
        head.state.va = hints->state_va;
        head.state.size = hints->state_size;
        head.shaders.va = hints->shaders_va;
        head.shaders.size = hints->shaders_size;
    }
    head.utile_w = ld32(rec + AGX_USER_OFF_TILE_WIDTH);
    head.utile_h = ld32(rec + AGX_USER_OFF_TILE_HEIGHT);
    note(info, "AGX UNRESOLVED(load-action): the set does not say it, LOAD with clear_rgba 0 (the core ignores both; the user block's background program decides). ");
    note(info, "AGX UNRESOLVED(target-format): RGBA8_UNORM assumed (the set's target is %ux%u, %llu bytes; the sidecar of the set names the format). ", head.color.width, head.color.height, (unsigned long long)rt.size);
    if (head.state.size == 0)
        note(info, "state range absent (the user block names no extent). ");
    if (head.shaders.size == 0)
        note(info, "shaders range absent (no code-heap segment in the USC window clear of stream and target). ");

    if (hints && hints->pre_rec) { /* round 13: the pre-pass record (the source pass of a two-record job): the same policy, its own stream and target */
        const uint64_t pva = ld64(hints->pre_rec + AGX_USER_OFF_STREAM_VA);
        int ps = -1;

        for (uint32_t i = 0; i < r.nseg; i++)
            if (pva >= seg[i].gpu && pva - seg[i].gpu < seg[i].size) {
                ps = (int)i;
                break;
            }
        if (ps < 0) {
            rc = fail(err, errcap, "pre-pass user block word +0x0 (stream_va 0x%llx) is in no segment", (unsigned long long)pva);
            goto done;
        }
        head0 = head;
        head0.vdm_stream.va = pva;
        head0.vdm_stream.size = (uint32_t)(seg[ps].gpu + seg[ps].size - pva);
        head0.color.va = hints->pre_rt_va;
        head0.color.size_bytes = hints->pre_rt_size;
        head0.color.width = ld32(hints->pre_rec + AGX_USER_OFF_RENDER_WIDTH);
        head0.color.height = ld32(hints->pre_rec + AGX_USER_OFF_RENDER_HEIGHT);
        head0.color.pitch_bytes = head0.color.width * agx_fmt_bpp(head0.color.format);
        head0.color.layout = hints->pre_rt_size > (uint64_t)head0.color.width * head0.color.height * agx_fmt_bpp(head0.color.format) ? AGX_LAYOUT_COMPRESSED : AGX_LAYOUT_LINEAR;
        head0.utile_w = ld32(hints->pre_rec + AGX_USER_OFF_TILE_WIDTH);
        head0.utile_h = ld32(hints->pre_rec + AGX_USER_OFF_TILE_HEIGHT);
        note(info, "pre-pass record: stream 0x%llx, target 0x%llx+0x%x. ", (unsigned long long)pva, (unsigned long long)hints->pre_rt_va, hints->pre_rt_size);
    }
    if (agx_submit_begin(&sb, blob, sizeof blob, USC_BASE) != 0 || (hints && hints->pre_rec && agx_submit_add_render(&sb, &head0, hints->pre_rec) != 0) ||
        agx_submit_add_render(&sb, &head, rec) != 0 || agx_submit_finish(&sb, &blen) != 0) {
        rc = fail(err, errcap, "the ABI builder refused the record");
        goto done;
    }
    tot = data + blen;
    abi_pos = data;
    b = calloc(1, tot);
    if (!b) {
        rc = fail(err, errcap, "out of memory");
        goto done;
    }
    memcpy(b, "AGXRPL01", 8);
    w32(b + 8, 1);
    w32(b + 0x0c, 1);
    w32(b + 0x10, r.nseg);
    w32(b + 0x14, 0);
    w32(b + 0x18, HDR);
    w32(b + 0x1c, AGX_USER_BLOCK_BYTES);
    w32(b + 0x20, (uint32_t)seg_off);
    w32(b + 0x24, (uint32_t)(seg_off + (size_t)r.nseg * 32));
    w32(b + 0x28, (uint32_t)tot);
    w32(b + 0x2c, (uint32_t)abi_pos);
    w32(b + 0x30, (uint32_t)blen);
    memcpy(b + HDR, rec, AGX_USER_BLOCK_BYTES);
    for (uint32_t i = 0; i < r.nseg; i++) {
        uint8_t *s = b + seg_off + 32 * (size_t)i;

        w64(s, dst[i]);
        w32(s + 8, seg[i].size);
        w32(s + 12, doff[i]);
        w32(s + 16, dlen[i]);
        w32(s + 20, dstart[i]);
        w32(s + 24, seg[i].kind);
        w32(s + 28, seg[i].call);
        if (dlen[i])
            memcpy(b + doff[i], stage + off[i] + dstart[i], dlen[i]);
    }
    memcpy(b + abi_pos, blob, blen);

    info->out_len = (uint32_t)tot;
    info->abi_off = (uint32_t)abi_pos;
    info->abi_len = (uint32_t)blen;
    info->width = head.color.width;
    info->height = head.color.height;
    info->tile_w = head.utile_w;
    info->tile_h = head.utile_h;
    info->rt_va = head.color.va;
    info->rt_size = head.color.size_bytes;
    info->stream_va = head.vdm_stream.va;
    info->stream_size = head.vdm_stream.size;
    info->shaders_va = head.shaders.va;
    info->shaders_size = head.shaders.size;
    info->layout = head.color.layout;
    r2b_own_buffer_ok = own_buffer;
    r2b_any_value = hints && hints->any_value;
    {
        const int chk = r2b_check(b, tot, cerr, sizeof cerr);

        r2b_own_buffer_ok = 0;
        r2b_any_value = 0;
        if (chk != 0) {
            rc = fail(err, errcap, "%s", cerr);
            goto done;
        }
    }
    *out = b;
    *out_len = tot;
    b = NULL;
    rc = 0;
done:
    free(b);
    free(stage);
    return rc;
}
