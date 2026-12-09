// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_rtc.c - see agxumd_rtc.h.  Portable C; the compiler library is optional (-DAGXUMD_WITH_AGX3C). */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1      /* pthread_getattr_np (the stack of the calling thread, agx_bigstack_run_if_low) */
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include "agxumd_rtc.h"
#include "agxumd_gg.h"
#include "agxumd_fmt.h"
#include "agxumd_rtc_lock.h"
#include "agxumd_dcache.h"
#ifdef AGXUMD_WITH_AGX3C
#include "agx3c.h"
typedef char agx_rtc_msfix3_flags_check[(AGX_RTC_MS_A2C == AGX3_PK_A2C && AGX_RTC_MS_SMASK == AGX3_PK_SMASK && AGX_RTC_MS_SMASK_OUT == AGX3_PK_SMASK_OUT && AGX_RTC_MS_SMASK_SHIFT == AGX3_PK_SMASK_SHIFT) ? 1 : -1];   /* MSAAFIX3 */
typedef char agx_rtc_mscolor_flags_check[(AGX_RTC_MS_SAMPLES_SHIFT == AGX3_PK_SAMPLES_SHIFT) ? 1 : -1];   /* MSCOLOR */
#endif

/* agx3c_vs_base / agx3_rt_format values of third_party/agx3c (checked against the headers when the library is built in) */
#define VSB_COL 0u
#define VSB_NONE 1u
#define VSB_UV 2u
#define VSB_COL_UV 3u
#ifdef AGXUMD_WITH_AGX3C
typedef char rtf_check_[(AGX3_RTF_RGBA8_UNORM == 1 && AGX3_RTF_RG8_UNORM == 6 && AGX3_RTF_RGBA32_FLOAT == 7 && AGX3_RTF_BGRA8_SRGB == 8 && AGX3_RTF_RGBA16_FLOAT == 9 && AGX3_RTF_RG16_FLOAT == 10 &&
                         AGX3_RTF_R16_FLOAT == 11 && AGX3_RTF_R32_FLOAT == 12 && AGX3_RTF_R32_UINT == 13 && AGX3_RTF_RGB10A2_UNORM == 14 && AGX3_RTF_A8_UNORM == 15 &&
                         AGX3_RTF_RG11B10_FLOAT == 34 && AGX3_RTF_RGBA8_UINT == 35 && AGX3_RTF_RGB10A2_UINT == 43) ? 1 : -1];
typedef char tbw_check_[(AGX3_TEXBUF_WIDTH == 4096u) ? 1 : -1];   /* = AGX_TEXBUF_W of agxumd_d11state.c (round 21a) */
typedef char vsb_check_[(AGX3C_VSB_COL == VSB_COL && AGX3C_VSB_NONE == VSB_NONE && AGX3C_VSB_UV == VSB_UV && AGX3C_VSB_COL_UV == VSB_COL_UV) ? 1 : -1];
#endif

typedef struct rtc_entry {
    uint64_t hash;
    uint8_t *bytes;                    /* a copy of the container: the cache compares the bytes, not only the hash */
    size_t len;
    agx_rtc_key key;
    agx_rtc_prog prog;
} rtc_entry;

struct agx_rtc {
    agx_lock lock;
    rtc_entry **ent;                   /* pointers: the programs handed out stay put while the table grows */
    uint32_t n, cap;
    uint32_t compiles, hits;
    agx_rtc_log_fn log;
    void *log_user;
    char ovr_dir[260];                 /* AGXUMD_SHADER_OVERRIDE / ShaderOverridePath: "" = off (INTEGRATION.md 013) */
    agx_dcache *dc;                    /* SHADERCACHE (AGX_GG_SHADERCACHE): the on-disk cache; NULL = off (no file is touched) */
    char build_id[512];                /* SHADERCACHE: part of every disk key */
    uint32_t disk_hits;
};

/* ------------------------------------------------------------------------------------------------ */
/* the big-stack worker (agxumd_rtc.h)                                                                */
/* ------------------------------------------------------------------------------------------------ */
#if defined(_WIN32)
#define AGX_TLS __declspec(thread)
#else
#define AGX_TLS __thread
#endif
static AGX_TLS int bs_in_job;
static volatile long bs_jobs, bs_fallbacks;
static volatile size_t bs_peak;

typedef struct bs_job { void (*fn)(void *); void *arg; } bs_job;

#if defined(_WIN32)
static DWORD WINAPI bs_main(LPVOID p)
{
    bs_job *j = (bs_job *)p;
    MEMORY_BASIC_INFORMATION mbi;
    char probe;

    bs_in_job = 1;
    j->fn(j->arg);
    /* the committed, writable run that contains this frame: its size is how deep the job went (pages stay committed after use); a racing larger value is fine, it is a log figure */
    if (VirtualQuery(&probe, &mbi, sizeof mbi) == sizeof mbi && (size_t)mbi.RegionSize > bs_peak)
        bs_peak = (size_t)mbi.RegionSize;
    bs_in_job = 0;
    return 0;
}

static int bs_spawn(bs_job *j)
{
    HANDLE h = CreateThread(NULL, AGX_BIGSTACK_BYTES, bs_main, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);

    if (!h)
        return -1;
    (void)WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return 0;
}
#define BS_COUNT(v) InterlockedIncrement(&(v))
#else
#include <pthread.h>
static void *bs_main(void *p)
{
    bs_job *j = (bs_job *)p;

    bs_in_job = 1;
    j->fn(j->arg);
    bs_in_job = 0;
    return NULL;
}

static int bs_spawn(bs_job *j)
{
    pthread_attr_t at;
    pthread_t t;

    if (pthread_attr_init(&at) != 0)
        return -1;
    if (pthread_attr_setstacksize(&at, AGX_BIGSTACK_BYTES) != 0 || pthread_create(&t, &at, bs_main, j) != 0) {
        pthread_attr_destroy(&at);
        return -1;
    }
    pthread_attr_destroy(&at);
    (void)pthread_join(t, NULL);
    return 0;
}
#define BS_COUNT(v) __sync_fetch_and_add(&(v), 1)
#endif

int agx_bigstack_run(void (*fn)(void *), void *arg)
{
    bs_job j;

    j.fn = fn;
    j.arg = arg;
    if (bs_in_job) {
        fn(arg);
        return 1;
    }
    if (bs_spawn(&j) != 0) {
        (void)BS_COUNT(bs_fallbacks);
        fn(arg);
        return 1;
    }
    (void)BS_COUNT(bs_jobs);
    return 0;
}

#if defined(_MSC_VER)
#include <intrin.h>
#define BS_HERE() ((uintptr_t)_AddressOfReturnAddress())
#else
#define BS_HERE() ((uintptr_t)__builtin_frame_address(0))
#endif
/* bytes of stack left below the caller, or (size_t)-1 when not known */
static size_t bs_room(void)
{
    const uintptr_t here = BS_HERE();   /* not the address of a local: a sanitizer may move locals to a fake stack */
#if defined(_WIN32)
    ULONG_PTR lo = 0, hi = 0;

    GetCurrentThreadStackLimits(&lo, &hi);
    return here > (uintptr_t)lo ? (size_t)(here - (uintptr_t)lo) : 0;
#elif defined(__linux__)
    pthread_attr_t at;
    void *base = NULL;
    size_t sz = 0, room = (size_t)-1;

    if (pthread_getattr_np(pthread_self(), &at) == 0) {
        if (pthread_attr_getstack(&at, &base, &sz) == 0 && here > (uintptr_t)base)
            room = (size_t)(here - (uintptr_t)base);
        pthread_attr_destroy(&at);
    }
    return room;
#else
    (void)here;
    return (size_t)-1;
#endif
}

int agx_bigstack_run_if_low(void (*fn)(void *), void *arg, size_t need)
{
    size_t room = bs_room();

    if (room != (size_t)-1 && room >= need) {
        fn(arg);
        return 2;
    }
    return agx_bigstack_run(fn, arg);
}

void agx_bigstack_stats(uint32_t *jobs, uint32_t *fallbacks, size_t *peak_used)
{
    if (jobs)
        *jobs = (uint32_t)bs_jobs;
    if (fallbacks)
        *fallbacks = (uint32_t)bs_fallbacks;
    if (peak_used)
        *peak_used = bs_peak;
}

static void why_set(char *why, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!why || !cap)
        return;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

static void rlog(const agx_rtc *r, const char *fmt, ...)
{
    char buf[400];
    va_list ap;

    if (!r || !r->log)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    r->log(r->log_user, buf);
}

/* ------------------------------------------------------------------------------------------------ */
/* DXBC container signatures                                                                          */
/* ------------------------------------------------------------------------------------------------ */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* the payload of part `cc` of a 'DXBC' container, or NULL */
static const uint8_t *find_part(const uint8_t *b, size_t len, const char *cc, uint32_t *size)
{
    uint32_t n, i;

    if (len < 32 || memcmp(b, "DXBC", 4) != 0)
        return NULL;
    n = rd32(b + 28);
    if (n > 64 || 32u + 4u * n > len)
        return NULL;
    for (i = 0; i < n; i++) {
        uint32_t off = rd32(b + 32 + 4 * i), sz;

        if ((size_t)off + 8 > len)
            return NULL;
        sz = rd32(b + off + 4);
        if ((size_t)off + 8 + sz > len)
            return NULL;
        if (memcmp(b + off, cc, 4) == 0) {
            *size = sz;
            return b + off + 8;
        }
    }
    return NULL;
}

typedef struct sig_elem { char name[24]; uint32_t index, sv, reg; } sig_elem;

/* Parses an I/O signature part: 'xSG1' (32 byte elements with a stream and a minimum precision) or 'xSGN' (24 byte elements).  Returns the count or -1. */
static int parse_sig(const uint8_t *b, size_t len, const char *pre, sig_elem *out, uint32_t cap)
{
    char c1[5], c2[5];
    const uint8_t *p;
    uint32_t sz, cnt, i, stride, o_name, o_idx, o_sv, o_reg;
    int v1 = 1;

    snprintf(c1, sizeof c1, "%s1", pre);
    snprintf(c2, sizeof c2, "%sN", pre);
    p = find_part(b, len, c1, &sz);
    if (!p) {
        p = find_part(b, len, c2, &sz);
        v1 = 0;
    }
    if (!p)
        return -1;
    if (sz < 8)
        return -1;
    cnt = rd32(p);
    stride = v1 ? 32u : 24u;
    o_name = v1 ? 4u : 0u;
    o_idx = o_name + 4u;
    o_sv = o_idx + 4u;
    o_reg = o_sv + 8u;
    if (cnt > cap || 8u + (uint64_t)stride * cnt > sz)
        return -1;
    for (i = 0; i < cnt; i++) {
        const uint8_t *e = p + 8 + (size_t)stride * i;
        uint32_t no = rd32(e + o_name), k;

        if (no >= sz)
            return -1;
        for (k = 0; k < sizeof out[i].name - 1 && no + k < sz && p[no + k]; k++)
            out[i].name[k] = p[no + k];
        out[i].name[k] = 0;
        out[i].index = rd32(e + o_idx);
        out[i].sv = rd32(e + o_sv);
        out[i].reg = rd32(e + o_reg);
    }
    return (int)cnt;
}

static int name_is(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;

        if (x >= 'a' && x <= 'z')
            x = (char)(x - 32);
        if (y >= 'a' && y <= 'z')
            y = (char)(y - 32);
        if (x != y)
            return 0;
    }
    return *a == *b;
}

enum { SV_UNDEFINED = 0, SV_POSITION = 1, SV_VERTEXID = 6, SV_INSTANCEID = 8, SV_OTHER = 99 };

#ifdef AGXUMD_WITH_AGX3C
/* system-value class of a semantic name reported by the DXIL front end (a container's signature has the numeric value instead); only the compiler build reads names from dxil-spirv */
static uint32_t sv_of(const char *n)
{
    if (!(n[0] == 'S' || n[0] == 's') || !(n[1] == 'V' || n[1] == 'v') || n[2] != '_')
        return SV_UNDEFINED;
    if (name_is(n, "SV_Position"))
        return SV_POSITION;
    if (name_is(n, "SV_VertexID"))
        return SV_VERTEXID;
    if (name_is(n, "SV_InstanceID"))
        return SV_INSTANCEID;
    return SV_OTHER;
}
#endif

/* the register-only names of the DDI path (dxilconv ConvertInDriver): _in<k> / _out<k>, the register is in .index (agx3c_dxil.c sem_loc) */
static int reg_named(const char *n)
{
    return strncmp(n, "_in", 3) == 0 || strncmp(n, "_out", 4) == 0;
}

int agx_rtc_vs_key(const void *dxil, size_t len, agx_rtc_key *out, char *why, size_t whycap)
{
    return agx_rtc_vs_key_ex(dxil, len, NULL, 0, NULL, out, why, whycap);
}

static int lay_has_reg(const agx_rtc_vs_elem *lay, uint32_t nlay, uint32_t reg)
{
    for (uint32_t k = 0; k < nlay; k++)
        if (lay[k].input_register == reg)
            return 1;
    return 0;
}

int agx_rtc_vs_key_ex(const void *dxil, size_t len, const agx_rtc_vs_elem *lay, uint32_t nlay, const uint8_t *out_mask, agx_rtc_key *out, char *why, size_t whycap)
{
    sig_elem in[16], o[16];
    int nin, nout, i;
    unsigned has_col = 0, has_uv = 0;

    memset(out, 0, sizeof *out);
    out->stage = AGX_RTC_VS;
    nin = parse_sig((const uint8_t *)dxil, len, "ISG", in, 16);
    nout = parse_sig((const uint8_t *)dxil, len, "OSG", o, 16);
#ifdef AGXUMD_WITH_AGX3C
    if (nin < 0 || nout < 0) {          /* the runtime hands over the bare DXIL program: dxil-spirv reports the signature (names, registers) while it converts */
        static struct agx3c_sig io;      /* ~1.5 KB; agx_rtc_vs_key is called under the front's lock only */
        char err[200];

        if (agx3c_dxil_probe_io(dxil, len, &io, err, sizeof err) == 0) {
            nin = (int)io.nin;
            nout = (int)io.nout;
            for (i = 0; i < nin && i < 16; i++) {
                snprintf(in[i].name, sizeof in[i].name, "%s", io.in[i].name);
                in[i].index = io.in[i].index; in[i].sv = sv_of(io.in[i].name); in[i].reg = io.in[i].row;
            }
            for (i = 0; i < nout && i < 16; i++) {
                snprintf(o[i].name, sizeof o[i].name, "%s", io.out[i].name);
                o[i].index = io.out[i].index; o[i].sv = sv_of(io.out[i].name); o[i].reg = io.out[i].loc;                      /* the location agx3c gives the output when io_by_semantic is set (compile_now) */
            }
        } else {
            why_set(why, whycap, "the shader is neither a DXBC container with signatures nor a DXIL program dxil-spirv converts: %s", err);
            return -1;
        }
    }
#endif
    if (nin < 0 || nout < 0) {
        why_set(why, whycap, "the shader is not a DXBC container with input / output signatures (the vertex key is derived from them)");
        return -1;
    }
    for (i = 0; i < nin; i++) {
        uint32_t attr;

        if (in[i].sv == SV_VERTEXID || in[i].sv == SV_INSTANCEID)
            continue;                                  /* system values: no fetch (SR_VERTEXID, U8 / U9 of agx3_binding.h) */
        if (in[i].sv == SV_POSITION)
            in[i].sv = SV_UNDEFINED;                   /* LINES.md: SV_Position as a VERTEX INPUT is an ordinary attribute fetched from the layout element of that name (D3D: only
                                                        * VertexID / InstanceID are generated inputs); dwm's pipelines (agx-int-122, 6 per dwm) */
        if (in[i].sv != SV_UNDEFINED) {
            why_set(why, whycap, "vertex input %s: system value %u is not supported", in[i].name, in[i].sv);
            return -1;
        }
        if (reg_named(in[i].name)) {
            /* no semantic: the input register selects the attribute through the input layout (offset 0 / 16 / 32 of the base vertex), without a layout register k is attribute k */
            uint32_t r = in[i].index, k;

            attr = r;
            for (k = 0; lay && k < nlay; k++)
                if (lay[k].input_register == r)
                    break;
            if (lay) {
                if (k == nlay) {         /* D.17: no element: the input reads the D3D defaults (0, 0, 0, 1), nothing is fetched for it */
                    out->ndefaulted++;
                    continue;
                }
                attr = lay[k].offset == 0 ? 0u : lay[k].offset == 16 ? 1u : lay[k].offset == 32 ? 2u : 99u;
            }
            if (attr > 2) {
                why_set(why, whycap, "vertex input register %u: the base vertex has attributes at offsets 0, 16 and 32 only", r);
                return -1;
            }
            in[i].reg = r;
        } else if (lay && !lay_has_reg(lay, nlay, in[i].reg)) {
            out->ndefaulted++;                         /* D.17: a named input the layout has no element for: not fetched, it reads the D3D defaults (0, 0, 0, 1) */
            continue;
        } else if (in[i].index != 0) {
            why_set(why, whycap, "vertex input %s%u: only semantic index 0 is mapped to a base attribute", in[i].name, in[i].index);
            return -1;
        } else if (name_is(in[i].name, "POSITION") || name_is(in[i].name, "SV_Position"))
            attr = 0;
        else if (name_is(in[i].name, "COLOR"))
            attr = 1;
        else if (name_is(in[i].name, "TEXCOORD"))
            attr = 2;
        else {
            why_set(why, whycap, "vertex input semantic %s has no attribute in the base capture (POSITION, COLOR, TEXCOORD)", in[i].name);
            return -1;
        }
        if (out->nvin == AGX_RTC_MAX_MAP) {
            why_set(why, whycap, "more than %u vertex inputs", AGX_RTC_MAX_MAP);
            return -1;
        }
        out->vin[out->nvin][0] = in[i].reg;
        out->vin[out->nvin][1] = attr;
        out->nvin++;
    }
    out->vs_fetch = out->nvin != 0;
    for (i = 0; i < nout; i++) {
        uint32_t bv;

        if (o[i].sv == SV_POSITION)
            continue;
        if (o[i].sv != SV_UNDEFINED) {
            why_set(why, whycap, "vertex output %s: system value %u is not supported (the output block of the base is fixed)", o[i].name, o[i].sv);
            return -1;
        }
        if (reg_named(o[i].name)) {
            /* no semantic: the varying is told by its component mask (DDI signature): 3-4 components = the base's colour varying, 1-2 = the uv varying; no mask: register 1 colour, register 2 uv.  The pixel
             * shader's input register is the same number (agx3c location = register).  UNVERIFIED: a uv-only pair (location 1 in the pixel program, base varying 1 in the vertex) needs evidence from the pipe code */
            uint32_t r = o[i].index, m = (out_mask && r < 16) ? out_mask[r] & 15u : 0, nc = (m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1) + ((m >> 3) & 1);

            if (r == 0 || r > 2) {
                why_set(why, whycap, "vertex output register %u: the base vertex exports registers 1 and 2 only", r);
                return -1;
            }
            if (nc ? nc >= 3 : r == 1) {
                bv = 0;
                has_col = 1;
            } else {
                bv = 1;
                has_uv = 1;
            }
            if (out->nvout == AGX_RTC_MAX_MAP) {
                why_set(why, whycap, "more than %u vertex outputs", AGX_RTC_MAX_MAP);
                return -1;
            }
            out->vout[out->nvout][0] = o[i].index;
            out->vout[out->nvout][1] = bv;
            out->nvout++;
            continue;
        }
        if (o[i].index != 0) {
            why_set(why, whycap, "vertex output %s%u: only semantic index 0 is mapped to a base varying", o[i].name, o[i].index);
            return -1;
        }
        if (name_is(o[i].name, "COLOR")) {
            bv = 0;
            has_col = 1;
        } else if (name_is(o[i].name, "TEXCOORD")) {
            bv = 1;
            has_uv = 1;
        } else {
            why_set(why, whycap, "vertex output semantic %s has no varying in the base capture (COLOR, TEXCOORD)", o[i].name);
            return -1;
        }
        if (out->nvout == AGX_RTC_MAX_MAP) {
            why_set(why, whycap, "more than %u vertex outputs", AGX_RTC_MAX_MAP);
            return -1;
        }
        out->vout[out->nvout][0] = o[i].reg;
        out->vout[out->nvout][1] = bv;
        out->nvout++;
    }
    out->vs_base = has_col ? (has_uv ? VSB_COL_UV : VSB_COL) : (has_uv ? VSB_UV : VSB_NONE);
    return 0;
}


int agx_rtc_vfmt(uint32_t f, uint32_t *nc, uint32_t *by)
{
    static const struct { uint32_t dxgi, nc, by; int fmt; } t[] = {
        {2, 4, 16, 0}, {3, 4, 16, 0}, {4, 4, 16, 0}, {6, 3, 12, 0}, {7, 3, 12, 0}, {8, 3, 12, 0}, {16, 2, 8, 0}, {17, 2, 8, 0}, {18, 2, 8, 0}, {41, 1, 4, 0}, {42, 1, 4, 0}, {43, 1, 4, 0},
        {28, 4, 4, 1} /* AGX3C_VF_UNORM8X4 */, {87, 4, 4, 2} /* B8G8R8A8_UNORM: the BGRA order */, {88, 4, 4, 2} /* B8G8R8X8_UNORM: the same fetch (w is undefined in D3D11; vertex_formats masks it) */, {49, 2, 2, 3}, {35, 2, 4, 4}, {37, 2, 4, 5}, {11, 4, 8, 6}, {13, 4, 8, 7},
        {54, 1, 2, 8}, {34, 2, 4, 9}, {10, 4, 8, 10}, {24, 4, 4, 11},
        /* D3D11-PATH D.14 (agx3c.h AGX3C_VF_SINT16X2..SNORM8X4, forms of the G17X oracle): R16G16_SINT / UINT, R16G16B16A16_SINT / UINT, R8G8B8A8_SINT / UINT / SNORM */
        {38, 2, 4, 12}, {36, 2, 4, 13}, {14, 4, 8, 14}, {12, 4, 8, 15}, {32, 4, 4, 16}, {30, 4, 4, 17}, {31, 4, 4, 18},
        /* P9HANG round 25 (AGX3C_VF_UINT16X1 / SINT16X1 / UINT8X2, oracle v_ushortbits / v_shortbits / v_uchar2bits): R16_UINT, R16_SINT, R8G8_UINT (Windows Terminal's instance data) */
        {57, 1, 2, 19}, {59, 1, 2, 20}, {50, 2, 2, 21},
        /* GG2SPEC B.3 (AGX_GG_VFMT; agx3c.h AGX3C_VF_UNORM8X1..UINT10_10_10_2): R8_UNORM / R8_SNORM / R8_UINT / R8_SINT, R8G8_SNORM / R8G8_SINT, R16_UNORM / R16_SNORM, R11G11B10_FLOAT, R10G10B10A2_UINT */
        {61, 1, 1, 22}, {63, 1, 1, 23}, {62, 1, 1, 24}, {64, 1, 1, 25}, {51, 2, 2, 26}, {52, 2, 2, 27}, {56, 1, 2, 28}, {58, 1, 2, 29}, {26, 3, 4, 30}, {25, 4, 4, 31}};
    unsigned i;

    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].dxgi == f) {
            *nc = t[i].nc; *by = t[i].by;
            return t[i].fmt;
        }
    return -1;
}

uint32_t agx_rtc_float_comps(uint32_t f)
{
    switch (f) {
    case 2: return 4;       /* R32G32B32A32_FLOAT */
    case 6: return 3;       /* R32G32B32_FLOAT */
    case 16: return 2;      /* R32G32_FLOAT */
    case 41: return 1;      /* R32_FLOAT */
    default: return 0;
    }
}

/* General linking, the vertex side (VARYINGS.md).  The pixel program decides which components cross the stage boundary and in which order: its interpolation slot k + 1 is the vertex output 4 + k, so
 * the CF table is the identity ({flags, slot, slot}) for every shape and a varying the pixel program does not read is never exported.  The template coordinate varying (slots 1, 2) comes first. */
/* the vertex export list of a general key: interpolation slot s (1-based) of the pixel program -> (location, component); the template coordinate takes slots 1, 2 */
static int ps_export_list(const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap)
{
    uint32_t k, maxslot = 0;

    for (k = 0; k < nps; k++)
        if (ps[k].slot > maxslot)
            maxslot = ps[k].slot;
    if (ps_has_tex && maxslot < 2)
        maxslot = 2;
    if (maxslot > 32) {
        why_set(why, whycap, "the pixel program reads %u interpolation slots (limit 32)", maxslot);
        return -1;
    }
    for (k = 1; k <= maxslot; k++) {
        uint32_t j, found = 0;

        if (ps_has_tex && k <= 2) {
            out->vary[k - 1].location = ps_tex_loc;
            out->vary[k - 1].component = k - 1;
            continue;
        }
        for (j = 0; j < nps; j++)
            if (ps[j].slot == k) {
                out->vary[k - 1].location = ps[j].location;
                out->vary[k - 1].component = ps[j].component;
                found = 1;
            }
        if (!found) {
            why_set(why, whycap, "the pixel program's interpolation slots have a gap at slot %u", k);
            return -1;
        }
    }
    out->nvary = maxslot;
    return 0;
}

const uint8_t agx_rtc_gsk_bytes[8] = {'A', 'G', 'X', 'G', 'G', '6', 'G', '2'};

int agx_rtc_ptvs_key(uint32_t nout, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap)
{
    uint32_t i;

    memset(out, 0, sizeof *out);
    if (nout < 1 || nout > 8) {
        why_set(why, whycap, "passthrough vertex program of %u cells (1..8)", nout);
        return -1;
    }
    out->stage = AGX_RTC_VS;
    out->vs_generic = 1;
    out->vs_fetch = 1;
    out->vs_stride = 16u * nout;
    out->nattr = nout;
    for (i = 0; i < nout; i++) {
        out->attr[i].nir_loc = i;
        out->attr[i].offset = 16u * i;
        out->attr[i].ncomp = 4;
    }
    AGX_RTC_KX(out, AGX_RTC_X_PTVS) = nout;
    return ps_export_list(ps, nps, ps_has_tex, ps_tex_loc, out, why, whycap);
}

int agx_rtc_vs_key_general(const void *dxil, size_t len, const agx_rtc_attr_elem *lay, uint32_t nlay, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap)
{
    return agx_rtc_vs_key_slots(dxil, len, lay, nlay, NULL, ps, nps, ps_has_tex, ps_tex_loc, out, why, whycap);
}

int agx_rtc_vs_key_slots(const void *dxil, size_t len, const agx_rtc_attr_elem *lay, uint32_t nlay, const uint32_t *slot_stride, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap)
{
    sig_elem in[16], o[16];
    uint32_t slot_step[16], slot_ext[16], slot_seen = 0, tbl = 0;
    int nin, nout, i;
    uint32_t k, stride = 0, base_layout = 0;

    memset(out, 0, sizeof *out);
    out->stage = AGX_RTC_VS;
    out->vs_generic = 1;
    nin = parse_sig((const uint8_t *)dxil, len, "ISG", in, 16);
    nout = parse_sig((const uint8_t *)dxil, len, "OSG", o, 16);
    (void)nout;
#ifdef AGXUMD_WITH_AGX3C
    if (nin < 0 || nout < 0) {
        static struct agx3c_sig io;
        char err[200];

        if (agx3c_dxil_probe_io(dxil, len, &io, err, sizeof err) != 0) {
            why_set(why, whycap, "the shader is neither a DXBC container with signatures nor a DXIL program dxil-spirv converts: %s", err);
            return -1;
        }
        nin = (int)io.nin;
        for (i = 0; i < nin && i < 16; i++) {
            snprintf(in[i].name, sizeof in[i].name, "%s", io.in[i].name);
            in[i].index = io.in[i].index; in[i].sv = sv_of(io.in[i].name); in[i].reg = io.in[i].row;
        }
    }
#endif
    if (nin < 0) {
        why_set(why, whycap, "the shader is not a DXBC container with an input signature");
        return -1;
    }
    /* GG4U2 V.2: under AGX_GG_VSLOTS the slots are classified one by one (D3D11 validates that the elements of a slot agree); the table is used when the slot-0 program of 184 cannot serve the layout */
    memset(slot_step, 0, sizeof slot_step);
    memset(slot_ext, 0, sizeof slot_ext);
    for (k = 0; k < nlay; k++) {
        uint32_t vn, vb, e, s = lay[k].slot, st;
        int vf;

        if (s >= 16) {
            why_set(why, whycap, "input element %u is in vertex buffer slot %u (limit 15)", k, s);
            return -1;
        }
        st = lay[k].per_instance ? 1u + lay[k].step_rate : 0u;
        if (slot_seen >> s & 1u) {
            if (slot_step[s] != st) {
                why_set(why, whycap, "input element %u: vertex buffer slot %u mixes per-vertex and per-instance elements or two step rates", k, s);
                return -1;
            }
        } else {
            slot_seen |= 1u << s;
            slot_step[s] = st;
        }
        vf = agx_rtc_vfmt(lay[k].dxgi_format, &vn, &vb);
        e = lay[k].offset + (vf >= 0 ? vb : 4u);
        if (e > slot_ext[s])
            slot_ext[s] = e;
    }
    out->vs_stride1 = 0;                    /* P9HANG round 23's slot-0 / slot-1 form is the table mode below (GG4U2 V.2 classified every slot above) */
    out->vs_inst1 = 0;
    for (k = 0; k < nlay; k++) {
        if (lay[k].slot != 0)
            continue;
        if (!agx_rtc_float_comps(lay[k].dxgi_format) && lay[k].dxgi_format != 0) {
            /* only the elements the shader reads must be float32; the others only count for the stride */
        }
        {
            uint32_t vn, vb, e;
            int vf = agx_rtc_vfmt(lay[k].dxgi_format, &vn, &vb);

            e = lay[k].offset + (vf >= 0 ? vb : 4u);
            if (e > stride)
                stride = e;
        }
    }
    base_layout = nlay == 3 && lay[0].offset == 0 && lay[1].offset == 16 && lay[2].offset == 32 && agx_rtc_float_comps(lay[0].dxgi_format) == 4 && agx_rtc_float_comps(lay[1].dxgi_format) == 4 &&
                  agx_rtc_float_comps(lay[2].dxgi_format) == 2;
    out->vs_stride = base_layout ? 48u : stride;
    for (i = 0; i < nin; i++) {
        uint32_t nc;

        if (in[i].sv == SV_VERTEXID || in[i].sv == SV_INSTANCEID)
            continue;
        if (in[i].sv != SV_UNDEFINED && in[i].sv != SV_POSITION) {      /* LINES.md: SV_Position as a vertex input is an attribute (matched by its register below) */
            why_set(why, whycap, "vertex input %s: system value %u is not supported", in[i].name, in[i].sv);
            return -1;
        }
        for (k = 0; k < nlay; k++)
            if (lay[k].input_register == in[i].reg)
                break;
        if (k == nlay) {
            /* D.17: an input the layout has no element for reads the D3D defaults (0, 0, 0, 1) in the compiled program (agx3_isel vabi_default); D3D11 layouts bound through D3D11On12 do this */
            out->ndefaulted++;
            continue;
        }
        {
            uint32_t vb;
            int vf = agx_rtc_vfmt(lay[k].dxgi_format, &nc, &vb);

            if (vf < 0) {
                why_set(why, whycap, "vertex input %s%u: DXGI format %u has no fetch form (32-bit words, unorm8 / snorm8 / uint8 / sint8 x4, unorm16 / snorm16 / uint16 / sint16 x2 and x4, half, R10G10B10A2_UNORM, R16_UINT / SINT, R8G8_UINT; Metal has no R10G10B10A2_UINT)", in[i].name, in[i].index, lay[k].dxgi_format);
                return -1;
            }
            if (out->nattr == AGX_RTC_MAX_ATTR) {
                why_set(why, whycap, "more than %u vertex attributes", AGX_RTC_MAX_ATTR);
                return -1;
            }
            out->attr[out->nattr].fmt = (uint32_t)vf;
        }
        out->attr_slot[out->nattr] = lay[k].slot;
        if (lay[k].slot != 0 || slot_step[0] != 0 || (slot_stride && slot_stride[0] == AGX_RTC_STRIDE_ZERO))
            tbl = 1;
        out->attr[out->nattr].nir_loc = in[i].reg;
        out->attr[out->nattr].offset = lay[k].offset;
        out->attr[out->nattr].ncomp = nc;
        out->nattr++;
    }
    out->vs_fetch = out->nattr != 0;
    if (tbl) {
        uint32_t used = 0, a, s;

        for (a = 0; a < out->nattr; a++)
            used |= 1u << out->attr_slot[a];
        out->vs_tbl = 1;
        out->vs_nslot = 2;
        for (s = 0; s < 16; s++) {
            uint32_t sd = slot_stride ? slot_stride[s] : 0;

            if (!(used >> s & 1u))
                continue;
            if (s + 1 > out->vs_nslot)
                out->vs_nslot = s + 1;
            out->vs_slot_step[s] = slot_step[s];
            if (sd == AGX_RTC_STRIDE_ZERO) {          /* bound with stride 0: every vertex / instance reads the slot's first element */
                out->vs_slot_step[s] = 1;
                out->vs_slot_stride[s] = 0;
            } else
                out->vs_slot_stride[s] = sd ? sd : slot_ext[s];
        }
        out->vs_stride = 0;
        out->slot1_mask = out->vs_stride1 = out->vs_inst1 = 0;
    } else {
        if (slot_stride && slot_stride[0] && slot_stride[0] != AGX_RTC_STRIDE_ZERO)
            out->vs_stride = slot_stride[0];
        out->vs_stride1 = out->vs_inst1 = 0;
    }
    if (!out->slot1_mask)
        out->vs_stride1 = out->vs_inst1 = 0;
    return ps_export_list(ps, nps, ps_has_tex, ps_tex_loc, out, why, whycap);
}

int agx_rtc_rt_format(uint32_t f)
{
    switch (f) {
    case 28: return 1;      /* R8G8B8A8_UNORM  -> AGX3_RTF_RGBA8_UNORM */
    case 87: return 2;      /* B8G8R8A8_UNORM  -> AGX3_RTF_BGRA8_UNORM */
    case 31: return 3;      /* R8G8B8A8_SNORM  -> AGX3_RTF_RGBA8_SNORM */
    case 29: return 4;      /* R8G8B8A8_UNORM_SRGB -> AGX3_RTF_RGBA8_SRGB */
    case 61: return 5;      /* R8_UNORM */
    case 49: return 6;      /* R8G8_UNORM */
    case 2:  return 7;      /* R32G32B32A32_FLOAT */
    case 88: return 2;      /* B8G8R8X8_UNORM: the bgra8 code (the X byte is stored as written) */
    case 91: return 8;      /* B8G8R8A8_UNORM_SRGB -> AGX3_RTF_BGRA8_SRGB */
    case 10: return 9;      /* R16G16B16A16_FLOAT -> AGX3_RTF_RGBA16_FLOAT */
    case 34: return 10;     /* R16G16_FLOAT */
    case 54: return 11;     /* R16_FLOAT */
    case 41: return 12;     /* R32_FLOAT */
    case 42: return 13;     /* R32_UINT (the compiler has the epilogue; the UMD does not build an integer target: agx_format_support) */
    case 24: return 14;     /* R10G10B10A2_UNORM -> AGX3_RTF_RGB10A2_UNORM */
    case 65: return 15;     /* A8_UNORM -> AGX3_RTF_A8_UNORM (round 21a: the r8 storage, the pixel's alpha stored) */
    default: break;
    }
    switch (f) {
    case 63: return 16;   /* R8_SNORM */
    case 51: return 17;   /* R8G8_SNORM */
    case 62: return 18;   /* R8_UINT */
    case 64: return 19;   /* R8_SINT */
    case 56: return 20;   /* R16_UNORM */
    case 58: return 21;   /* R16_SNORM */
    case 57: return 22;   /* R16_UINT */
    case 59: return 23;   /* R16_SINT */
    case 35: return 24;   /* R16G16_UNORM */
    case 37: return 25;   /* R16G16_SNORM */
    case 11: return 26;   /* R16G16B16A16_UNORM */
    case 13: return 27;   /* R16G16B16A16_SNORM */
    case 43: return 28;   /* R32_SINT */
    case 16: return 29;   /* R32G32_FLOAT */
    case 17: return 30;   /* R32G32_UINT */
    case 18: return 31;   /* R32G32_SINT */
    case 3:  return 32;   /* R32G32B32A32_UINT */
    case 4:  return 33;   /* R32G32B32A32_SINT */
    case 26: return 34;   /* R11G11B10_FLOAT */
    default: break;
    }
    if (f == 50)
        return 37;                         /* NV12PLANES: R8G8_UINT, the chroma plane of NV12, without the rest of INTRT */
    if (agx_gg_bits() & AGX_GG_INTRT) {    /* INTRT: the integer targets of several channels (agx3_binding.h AGX3_RTF_RGBA8_UINT .. RGB10A2_UINT) */
        switch (f) {
        case 30: return 35;   /* R8G8B8A8_UINT */
        case 32: return 36;   /* R8G8B8A8_SINT */
        case 50: return 37;   /* R8G8_UINT */
        case 52: return 38;   /* R8G8_SINT */
        case 36: return 39;   /* R16G16_UINT */
        case 38: return 40;   /* R16G16_SINT */
        case 12: return 41;   /* R16G16B16A16_UINT */
        case 14: return 42;   /* R16G16B16A16_SINT */
        case 25: return 43;   /* R10G10B10A2_UINT */
        default: break;
        }
    }
    return -1;
}

/* the D3D12 factor / operation numbers of a blend state (the checks of render target 0, shared with GG3B's targets 1..7) */
static int blend_numbers_ok(uint32_t op, uint32_t op_alpha, uint32_t src, uint32_t dst, uint32_t src_alpha, uint32_t dst_alpha)
{
    return !(op < 1 || op > 5 || op_alpha < 1 || op_alpha > 5 || src < 1 || src > 21 || dst < 1 || dst > 21 || src_alpha < 1 || src_alpha > 21 || dst_alpha < 1 || dst_alpha > 21 ||
             src == 12 || src == 13 || dst == 12 || dst == 13 || src_alpha == 12 || src_alpha == 13 || dst_alpha == 12 || dst_alpha == 13);
}

size_t agx_rtc_key_hash_len(const agx_rtc_key *k)
{
    uint32_t i;

    if (k->vs_tbl || k->ms_flags || k->stage == AGX_RTC_VSCS || k->stage == AGX_RTC_GSCS || k->stage == AGX_RTC_GSK || k->stage == AGX_RTC_HSCS || k->stage == AGX_RTC_DSCS || k->stage == AGX_RTC_TSK)
        return sizeof *k;
    for (i = 0; i < 8; i++)
        if (k->blend_t[i].enable | k->blend_t[i].op | k->blend_t[i].op_alpha | k->blend_t[i].src | k->blend_t[i].dst | k->blend_t[i].src_alpha | k->blend_t[i].dst_alpha | k->blend_t[i].write_mask)
            return sizeof *k;
    for (i = 0; i < 24; i++)
        if (k->typed_fmt[i])
            return sizeof *k;
    if (k->nclip | k->ncull | k->layer_loc | k->hwlayer | k->vpidx | k->primid_loc | k->vs_points | k->cullval_loc)
        return sizeof *k;
    return offsetof(agx_rtc_key, blend_t);
}

int agx_rtc_ps_key(const agx_rtc_pso *pso, agx_rtc_key *out, char *why, size_t whycap)
{
    uint32_t i;

    memset(out, 0, sizeof *out);
    out->stage = AGX_RTC_PS;
    if (pso)
        memcpy(out->typed_fmt, pso->typed_fmt, sizeof out->typed_fmt);
    if (pso && pso->num_rt == 0 && pso->dsv_format == 0) {
        /* CAPIMPL3 P2: no render target and no depth (a UAV-only draw, g4_psuav_noatt): every target format NONE (agx3c compiles the no-colour end; the front takes the program only when it
         * has side effects and no colour output) */
        out->no_depth_out = 1;
        return 0;
    }
    if (!pso || pso->num_rt == 0 || pso->num_rt > 8) {
        why_set(why, whycap, "pixel shader with %u render targets (the compiler stores 1..8)", pso ? pso->num_rt : 0);
        return -1;
    }
    for (i = 0; i < pso->num_rt; i++) {
        int f = agx_rtc_rt_format(pso->rtv_format[i]);

        if (pso->rtv_format[i] == 0) {    /* GG3R R.2: a NULL RTV slot: the pixel shader's output of that slot is dropped (AGX3_RTF_NONE) */
            out->rt_format[i] = 0;
            out->mixed_rt = 1;
            continue;
        }
        if (f < 0) {
            why_set(why, whycap, "render target %u: DXGI format %u is not a format of the binding contract", i, pso->rtv_format[i]);
            return -1;
        }
        out->rt_format[i] = (uint32_t)f;
    }
    if (pso->num_rt > 1)       /* GG3R R.2: several targets take the mixed-target epilogue (equal formats too: the same store structure as r_mrt4, any format with an epilogue) */
        out->mixed_rt = 1;
    out->no_depth_out = pso->dsv_format == 0 || !pso->depth_enable;     /* D3D: without a depth buffer or with the depth test off an SV_Depth output has no effect */
    if (pso->logic_enable) {
        why_set(why, whycap, "logic operations are not supported (no logic op exists in Metal either: no capture)");
        return -1;
    }
    if (pso->alpha_to_coverage && !AGX_A2C_OK(pso->sample_count)) {
        why_set(why, whycap, "alpha to coverage at %u samples (built at 1 sample, and at 4 with AGX_GG_MSAA: MSCOLOR2.md)", pso->sample_count);
        return -1;
    }
    if ((agx_gg_bits() & AGX_GG_MSAA) && (pso->sample_count == 2 || pso->sample_count == 4 || pso->sample_count == 8))
        out->ms_flags |= pso->sample_count << AGX_RTC_MS_SAMPLES_SHIFT;     /* MSCOLOR: the pixel program reads the coverage and stores the colour with it (agx3_binding.h AGX3_PK_SAMPLES); one-sample keys keep their bytes */
    {
        /* MSAAFIX3 (retired, PKG206): single-sample alpha to coverage = the alpha test at 0.5 (agx3_binding.h AGX3_PK_A2C); a multisample pipeline carries its D3D sample mask: a partial mask always takes the coverage frame
         * (AGX3_PK_SMASK), a full one only when the shader writes SV_Coverage (AGX3_PK_SMASK_OUT) */
        const uint32_t all = pso->sample_count > 1 && pso->sample_count <= 8 ? (1u << pso->sample_count) - 1u : 0u;

        if (pso->alpha_to_coverage)
            out->ms_flags |= AGX_RTC_MS_A2C;
        if (all)
            out->ms_flags |= ((pso->sample_mask & all) == all ? AGX_RTC_MS_SMASK_OUT : AGX_RTC_MS_SMASK) | (pso->sample_mask & all) << AGX_RTC_MS_SMASK_SHIFT;
    }
    {
        uint32_t wm = pso->write_mask & 15u;

        if (pso->write_mask && wm == 0) {
            why_set(why, whycap, "colour write mask 0 (no colour is written: not a shape of the generator)");
            return -1;
        }
        if (pso->num_rt == 1 && pso->rtv_format[0] == 65u && wm) {
            /* round 21a: an A8 target has one channel, alpha (D3D bit 8); it is the r channel of the r8 storage, so the mask of the key is all or nothing */
            if (!(wm & 8u)) {
                why_set(why, whycap, "colour write mask 0x%x on an A8_UNORM target leaves out alpha, its only channel (not a shape of the generator)", wm);
                return -1;
            }
            wm = 15u;
        }
        if (wm == 15u)
            wm = 0;                                  /* the untouched key: full mask */
        if (pso->blend_enable) {
            if (pso->blend_op < 1 || pso->blend_op > 5 || pso->blend_op_alpha < 1 || pso->blend_op_alpha > 5 || pso->blend_src < 1 || pso->blend_src > 21 || pso->blend_dst < 1 || pso->blend_dst > 21 ||
                pso->blend_src_alpha < 1 || pso->blend_src_alpha > 21 || pso->blend_dst_alpha < 1 || pso->blend_dst_alpha > 21 || pso->blend_src == 12 || pso->blend_src == 13 ||
                pso->blend_dst == 12 || pso->blend_dst == 13 || pso->blend_src_alpha == 12 || pso->blend_src_alpha == 13 || pso->blend_dst_alpha == 12 || pso->blend_dst_alpha == 13) {
                why_set(why, whycap, "blend state outside the D3D12 factor / operation numbers");
                return -1;
            }
            out->blend_enable = 1;
            out->blend_op = pso->blend_op;
            out->blend_op_alpha = pso->blend_op_alpha;
            out->blend_src = pso->blend_src;
            out->blend_dst = pso->blend_dst;
            out->blend_src_alpha = pso->blend_src_alpha;
            out->blend_dst_alpha = pso->blend_dst_alpha;
        }
        out->write_mask = wm;
    }
    if (pso->num_rt > 1) {
        /* GG3B (MRT + MRTBLEND): blending and a write mask of the targets 1..7 (the mixed epilogue of agx3c: every blended target reads its own tile bytes) */
        for (i = 1; i < pso->num_rt; i++) {
            const agx_rtc_blend_rt *b = &pso->blend_t[i];
            uint32_t wm = b->write_mask & 15u;

            if (pso->rtv_format[i] == 0)
                continue;                                /* a NULL slot has no blend state of its own */
            if (b->write_mask && wm == 0) {
                why_set(why, whycap, "render target %u: colour write mask 0 (no colour is written: not a shape of the generator)", i);
                return -1;
            }
            if (wm == 15u)
                wm = 0;
            if (b->enable) {
                if (!blend_numbers_ok(b->op, b->op_alpha, b->src, b->dst, b->src_alpha, b->dst_alpha)) {
                    why_set(why, whycap, "render target %u: blend state outside the D3D12 factor / operation numbers", i);
                    return -1;
                }
                out->blend_t[i].enable = 1;
                out->blend_t[i].op = b->op;
                out->blend_t[i].op_alpha = b->op_alpha;
                out->blend_t[i].src = b->src;
                out->blend_t[i].dst = b->dst;
                out->blend_t[i].src_alpha = b->src_alpha;
                out->blend_t[i].dst_alpha = b->dst_alpha;
            }
            out->blend_t[i].write_mask = wm;
        }
        if (out->blend_enable || out->write_mask)
            out->mixed_rt = 1;                           /* target 0 blends or is masked in a several-target pipeline: the mixed epilogue */
        for (i = 1; i < pso->num_rt; i++)
            if (out->blend_t[i].enable || out->blend_t[i].write_mask)
                out->mixed_rt = 1;
    }
    return 0;
}

void agx_rtc_cs_key(agx_rtc_key *out)
{
    memset(out, 0, sizeof *out);
    out->stage = AGX_RTC_CS;
    out->compact_slots = 1;
}

/* ------------------------------------------------------------------------------------------------ */
/* the cache and the call                                                                            */
/* ------------------------------------------------------------------------------------------------ */

agx_rtc *agx_rtc_create(agx_rtc_log_fn log, void *log_user)
{
    agx_rtc *r = (agx_rtc *)calloc(1, sizeof *r);

    if (!r)
        return NULL;
    AGX_LOCK_INIT(&r->lock);
    r->log = log;
    r->log_user = log_user;
    return r;
}

static void prog_free(agx_rtc_prog *p)
{
    free(p->code);
    free(p->record);
}

void agx_rtc_set_override_dir(agx_rtc *r, const char *dir)
{
    if (!r)
        return;
    snprintf(r->ovr_dir, sizeof r->ovr_dir, "%s", dir ? dir : "");
    if (r->ovr_dir[0])
        rlog(r, "rtc: shader override directory %s: a program <hash>.<vs|ps|cs>.bin there replaces the compiled one", r->ovr_dir);
}

static uint8_t *read_file(const char *path, size_t *len, size_t maxlen)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long n;

    *len = 0;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && (size_t)n <= maxlen && fseek(f, 0, SEEK_SET) == 0 && (b = (uint8_t *)malloc((size_t)n)) != NULL) {
        if (fread(b, 1, (size_t)n, f) == (size_t)n)
            *len = (size_t)n;
        else {
            free(b);
            b = NULL;
        }
    }
    fclose(f);
    return b;
}

/* Shader override (the compiler / UMD discriminator, INTEGRATION.md 013): <dir>/<hash 16 hex digits>.<vs|ps|cs>.bin holds the main program (the bytes our record carries at +0x80;
 * for compute the kernel body), e.g. Apple's program for the same HLSL (agxoracle) with its preamble cut off.  The record head (preamble, flags), the varying / binding metadata and
 * everything the UMD derives from them stay the compiled program's: the override must keep our binding contract.  An optional <same name>.gprs (decimal text) raises num_gprs.
 * 0 = no file (nothing changed), 1 = replaced, -1 = a file that cannot be used (logged, the compiled program stays). */
int agx_rtc_parse_uni(const char *t, uint32_t *w, unsigned max)
{
    unsigned n = 0;

    while (t && *t) {
        char *e = NULL;

        while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n' || *t == ',')
            t++;
        if (*t == '#') {                                   /* a comment to the end of the line */
            while (*t && *t != '\n')
                t++;
            continue;
        }
        if (!*t)
            break;
        if (n == max)
            return -1;
        if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
            unsigned long v = strtoul(t, &e, 16);

            w[n] = (uint32_t)v;
        } else {
            float f = strtof(t, &e);

            memcpy(&w[n], &f, 4);
        }
        if (!e || e == t || (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n' && *e != ','))
            return -1;
        n++;
        t = e;
    }
    return (int)n;
}

int agx_rtc_apply_override(agx_rtc *r, uint64_t hash, int stage, agx_rtc_prog *p)
{
    char path[400];
    const char *sx = stage == AGX_RTC_VS ? "vs" : stage == AGX_RTC_CS ? "cs" : "ps";
    uint8_t *b, *g, *rec = NULL;
    size_t n, gl, rsz = 0;
    int done = 0;

    if (!r || !r->ovr_dir[0])
        return 0;
    snprintf(path, sizeof path, "%s/%016llx.%s.bin", r->ovr_dir, (unsigned long long)hash, sx);
    b = read_file(path, &n, 0x10000);
    if (b && (n < 4 || (n & 1u) || b[n - 4] != 0x0e || b[n - 3] || b[n - 2] || b[n - 1])) {
        rlog(r, "rtc: OVERRIDE %s: %zu bytes that do not end with `end` (0e000000): ignored, the compiled program stays", path, n);
        free(b);
        return -1;
    }
    if (b && stage != AGX_RTC_CS) {
        if (!p->record || p->record_size < 0x80) {
            rlog(r, "rtc: OVERRIDE %s: the compiled program has no record head to keep: ignored", path);
            free(b);
            return -1;
        }
        rsz = (0x80 + n + 0x3f) & ~(size_t)0x3f;
        if (rsz > 0xffff || !(rec = (uint8_t *)calloc(1, rsz))) {
            free(b);
            return -1;
        }
        memcpy(rec, p->record, 0x80);
        memcpy(rec + 0x80, b, n);
        rec[0] = (uint8_t)rsz;
        rec[1] = (uint8_t)(rsz >> 8);
        p->record_grows = rsz > p->record_size;
        free(p->record);
        p->record = rec;
        p->record_size = rsz;
    }
    if (b) {
        free(p->code);
        p->code = b;
        p->code_size = n;
        done = 1;
        rlog(r, "rtc: OVERRIDE %s 0x%016llx: %zu program bytes from %s/%016llx.%s.bin replace the compiled ones (record %zu bytes)", stage == AGX_RTC_VS ? "vertex" : stage == AGX_RTC_CS ? "compute" : "pixel",
             (unsigned long long)hash, n, r->ovr_dir, (unsigned long long)hash, sx, p->record_size);
    }
    snprintf(path + strlen(path) - 4, 6, ".gprs");
    g = read_file(path, &gl, 16);
    if (g) {
        char t[17], *e = NULL;
        unsigned long v;

        memcpy(t, g, gl);
        t[gl] = 0;
        v = strtoul(t, &e, 10);
        if (e != t && v > p->num_gprs && v <= 128) {
            rlog(r, "rtc: OVERRIDE %s 0x%016llx: num_gprs %u -> %lu (%s; informational: no pipeline word carries it, PROGRAM-PROPS.md)", stage == AGX_RTC_VS ? "vertex" : stage == AGX_RTC_CS ? "compute" : "pixel",
                 (unsigned long long)hash, p->num_gprs, v, path);
            p->num_gprs = (unsigned)v;
            done = 1;
        }
        free(g);
    }
    if (stage == AGX_RTC_PS) {
        snprintf(path + strlen(path) - 5, 6, ".uni");
        g = read_file(path, &gl, 2048);
        if (g) {
            char *t = (char *)malloc(gl + 1);
            uint32_t w[28];
            int k = -1;

            if (t) {
                memcpy(t, g, gl);
                t[gl] = 0;
                k = agx_rtc_parse_uni(t, w, 28);
                free(t);
            }
            free(g);
            if (k <= 0) {
                rlog(r, "rtc: OVERRIDE %s: not 1..28 words (0x.. or floats): ignored", path);
                return done ? 1 : -1;
            }
            p->ovr_uni_n = (unsigned)k;
            memcpy(p->ovr_uni, w, 4u * (unsigned)k);
            done = 1;
            rlog(r, "rtc: OVERRIDE pixel 0x%016llx: %d uniform words for U4..U%d from %s (%s window): %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned long long)hash, k, 3 + k, path,
                 k > 8 ? "32-word" : k > 4 ? "12-word" : "8-word", w[0], k > 1 ? w[1] : 0, k > 2 ? w[2] : 0, k > 3 ? w[3] : 0, k > 4 ? w[4] : 0, k > 5 ? w[5] : 0, k > 6 ? w[6] : 0, k > 7 ? w[7] : 0);
        }
        /* P9HANG.md round 11: `<hash>.ps.pre` = 64 bytes for the record's preamble program (+0x40..+0x7f; Apple's dwm9lit has an empty one, `end` + nops, where ours is op610 R0L; end) */
        snprintf(path + strlen(path) - 4, 6, ".pre");
        g = read_file(path, &gl, 128);
        if (g) {
            if (gl != 0x40 || !p->record || p->record_size < 0x80)
                rlog(r, "rtc: OVERRIDE %s: %zu bytes (a preamble is 64) or no record head: ignored", path, gl);
            else {
                memcpy(p->record + 0x40, g, 0x40);
                p->ovr_pre = 1;
                done = 1;
                rlog(r, "rtc: OVERRIDE pixel 0x%016llx: preamble from %s (record +0x40..+0x7f, first word %02x%02x%02x%02x)", (unsigned long long)hash, path, g[0], g[1], g[2], g[3]);
            }
            free(g);
        }
    }
    return done;
}

void agx_rtc_destroy(agx_rtc *r)
{
    uint32_t i;

    if (!r)
        return;
    for (i = 0; i < r->n; i++) {
        prog_free(&r->ent[i]->prog);
        free(r->ent[i]->bytes);
        free(r->ent[i]);
    }
    free(r->ent);
    agx_dcache_close(r->dc);
    AGX_LOCK_FREE(&r->lock);
    free(r);
}

int agx_rtc_available(void)
{
#ifdef AGXUMD_WITH_AGX3C
    return 1;
#else
    return 0;
#endif
}

uint32_t agx_rtc_compiles(const agx_rtc *r) { return r ? r->compiles : 0; }
uint32_t agx_rtc_hits(const agx_rtc *r) { return r ? r->hits : 0; }
uint32_t agx_rtc_disk_hits(const agx_rtc *r) { return r ? r->disk_hits : 0; }

/* ------------------------------------------------------------------------------------------------ */
/* SHADERCACHE: the on-disk cache (agxumd_dcache.c)                                                  */
/* ------------------------------------------------------------------------------------------------ */

/* The environment knobs the compiler reads (getenv in tools/agx3c): each one can change the program, so its value is part of the disk key.  A new knob must be added here. */
static const char *const rtc_knobs[] = { "AGX3C_ARRAY_CLAMP", "AGX3C_DEBUG", "AGX3C_GS_NIR", "AGX3C_HOISTB", "AGX3C_IMGST_OLD", "AGX3C_MAXGPR", "AGX3C_NEST_APPLE", "AGX3C_NIR_DUMP",
                                         "AGX3C_NOCOMPACT", "AGX3C_NO_CONSTBUF", "AGX3C_PEEP", "AGX3C_SMPLO", "AGX3C_TEX8", "AGX3C_TEXENC_DEBUG", "AGX3C_TG_OLD", "AGX3C_VSEXP" };

int agx_rtc_set_disk_cache(agx_rtc *r, const char *dir, const char *fallback, uint64_t cap_bytes, const char *build_id)
{
    char mod[128];

    if (!r)
        return -1;
    agx_dcache_close(r->dc);
    r->dc = NULL;
    if (!dir || !dir[0])
        return 0;
    if (build_id)
        snprintf(r->build_id, sizeof r->build_id, "%s", build_id);
    else {
        agx_dcache_module_id(mod, sizeof mod);
#ifdef AGXUMD_WITH_AGX3C
        snprintf(r->build_id, sizeof r->build_id, "%s | %s | %s", mod, agx3c_build_stamp(), agx3c_header_hash());
#else
        snprintf(r->build_id, sizeof r->build_id, "%s | no compiler", mod);
#endif
    }
    r->dc = agx_dcache_open(dir, fallback, cap_bytes, r->log, r->log_user);
    if (r->dc)
        rlog(r, "rtc: shader disk cache on (%s), build id %s", agx_dcache_dir(r->dc), r->build_id);
    return r->dc ? 0 : -1;
}

/* the disk key: SHA-256 over the build id, the support bits, the compiler knobs, the program layout sizes, the compile key and the shader bytes */
static void disk_key(const agx_rtc *r, const void *dxil, size_t len, const agx_rtc_key *key, uint8_t out[AGX_DCACHE_KEY_BYTES])
{
    agx_sha256 s;
    uint64_t gg = agx_gg_bits(), n64 = len;
    uint32_t sizes[2] = { (uint32_t)sizeof(agx_rtc_key), (uint32_t)sizeof(agx_rtc_prog) };
    size_t i;

    agx_sha256_init(&s);
    agx_sha256_update(&s, "agxumd rtc disk key 1", 22);
    agx_sha256_update(&s, r->build_id, strlen(r->build_id) + 1);
    agx_sha256_update(&s, &gg, sizeof gg);
    for (i = 0; i < sizeof rtc_knobs / sizeof rtc_knobs[0]; i++) {
        const char *v = getenv(rtc_knobs[i]);

        agx_sha256_update(&s, rtc_knobs[i], strlen(rtc_knobs[i]) + 1);
        if (v)
            agx_sha256_update(&s, v, strlen(v) + 1);
        agx_sha256_update(&s, v ? "=" : "-", 1);
    }
    agx_sha256_update(&s, sizes, sizeof sizes);
    agx_sha256_update(&s, key, sizeof *key);
    agx_sha256_update(&s, &n64, sizeof n64);
    agx_sha256_update(&s, dxil, len);
    agx_sha256_final(&s, out);
}

/* the value: [u32 sizeof(agx_rtc_prog), u32 code_size, u32 record_size, u32 0] [the program struct with its two pointers zero] [code] [record] */
static int disk_store(agx_rtc *r, const uint8_t dk[AGX_DCACHE_KEY_BYTES], const agx_rtc_prog *p)
{
    size_t n = 16 + sizeof *p + p->code_size + p->record_size;
    uint8_t *v = (uint8_t *)malloc(n);
    uint32_t h[4];
    agx_rtc_prog q = *p;
    int rc;

    if (!v || p->code_size > 0xffffffffu || p->record_size > 0xffffffffu) {
        free(v);
        return -1;
    }
    h[0] = (uint32_t)sizeof *p; h[1] = (uint32_t)p->code_size; h[2] = (uint32_t)p->record_size; h[3] = 0;
    q.code = NULL;
    q.record = NULL;
    memcpy(v, h, sizeof h);
    memcpy(v + 16, &q, sizeof q);
    memcpy(v + 16 + sizeof q, p->code, p->code_size);
    if (p->record_size)
        memcpy(v + 16 + sizeof q + p->code_size, p->record, p->record_size);
    rc = agx_dcache_put(r->dc, dk, v, n);
    free(v);
    return rc;
}

/* 0 = *out is the stored program (its own code / record copies), -1 = no usable entry */
static int disk_load(agx_rtc *r, const uint8_t dk[AGX_DCACHE_KEY_BYTES], agx_rtc_prog *out)
{
    uint8_t *v = NULL;
    size_t n = 0;
    uint32_t h[4];
    agx_rtc_prog q;

    if (!agx_dcache_get(r->dc, dk, &v, &n))
        return -1;
    if (n < 16 + sizeof q)
        goto bad;
    memcpy(h, v, sizeof h);
    memcpy(&q, v + 16, sizeof q);
    /* the checksum and the key already match; these are the bounds the users of the program rely on */
    if (h[0] != sizeof q || h[3] != 0 || (size_t)h[1] + h[2] + 16 + sizeof q != n || q.code_size != h[1] || q.record_size != h[2] || q.nvarying > 32 || q.nbindings > 16 ||
        q.const_words > 64 || q.bl_ntex > 128 || q.bl_nsmp > 16 || q.ovr_pre || q.ovr_uni_n)
        goto bad;
    /* GG6T2: the tessellation / GS properties the planner sizes by and indexes with (agx3c's ranges: domain / partitioning 0..2, flags, <= 32 control points / cells, -1 = data dependent) */
    if (q.ts[0] > 2 || q.ts[1] > 2 || q.ts[2] > 1 || q.ts[3] > 1 || q.ts[4] > 32 || q.ts[5] > 33 || q.ts[6] > 32 || q.ts[7] > 32u + 16u * 32u + 16u * 32u * 33u ||
        q.gs_static[0] < -1 || q.gs_static[1] < -1 || q.gs_static[2] < -1 || q.gs_static[3] < -1)
        goto bad;
    q.code = (uint8_t *)malloc(h[1] ? h[1] : 1);
    q.record = (uint8_t *)malloc(h[2] ? h[2] : 1);
    if (!q.code || !q.record) {
        prog_free(&q);
        free(v);
        return -1;
    }
    memcpy(q.code, v + 16 + sizeof q, h[1]);
    memcpy(q.record, v + 16 + sizeof q + h[1], h[2]);
    free(v);
    *out = q;
    return 0;
bad:
    rlog(r, "rtc: a disk cache entry of a wrong shape was ignored");
    free(v);
    return -1;
}

#ifdef AGXUMD_WITH_AGX3C
static int compile_now(const void *dxil, size_t len, const agx_rtc_key *key, agx_rtc_prog *out, char *why, size_t whycap)
{
    struct agx3c_key k;
    struct agx3c_result res;
    uint32_t i;

    memset(&k, 0, sizeof k);
    memset(&res, 0, sizeof res);
    k.stage = key->stage == AGX_RTC_VS ? AGX3C_STAGE_VS : key->stage == AGX_RTC_CS || key->stage == AGX_RTC_GSK ? AGX3C_STAGE_CS : key->stage == AGX_RTC_VSCS ? AGX3C_STAGE_VS_CS :
              key->stage == AGX_RTC_GSCS ? AGX3C_STAGE_GS_CS : key->stage == AGX_RTC_HSCS ? AGX3C_STAGE_HS_CS : key->stage == AGX_RTC_DSCS ? AGX3C_STAGE_DS_CS :
              key->stage == AGX_RTC_TSK ? AGX3C_STAGE_CS : AGX3C_STAGE_PS;
    if (key->stage == AGX_RTC_HSCS || key->stage == AGX_RTC_DSCS) {   /* GG6T */
        k.ts_vs_nout = AGX_RTC_KX(key, AGX_RTC_X_TS_VS_NOUT); k.ts_ncp_in = AGX_RTC_KX(key, AGX_RTC_X_TS_NCP_IN); k.ts_cp_nout = AGX_RTC_KX(key, AGX_RTC_X_TS_CP_NOUT);
        k.ts_npc = AGX_RTC_KX(key, AGX_RTC_X_TS_NPC); k.ts_hs_ncp_out = AGX_RTC_KX(key, AGX_RTC_X_TS_NCP_OUT); k.ts_nout = AGX_RTC_KX(key, AGX_RTC_X_TS_NOUT);
        k.ts_ds_ib = AGX_RTC_KX(key, AGX_RTC_X_TS_DS_IB);
        k.ts_cp_sel = AGX_RTC_KX(key, AGX_RTC_X_TS_CP_SEL);
    }
    if ((key->stage == AGX_RTC_GSCS || key->stage == AGX_RTC_DSCS)) {   /* GEO3 PTVS0: clip / cull record cells of the DS / GS records */
        k.rec_nclip = key->nclip; k.rec_ncull = key->ncull;
    }
    if (key->stage == AGX_RTC_VSCS) { k.rec_nclip = key->nclip; k.rec_ncull = key->ncull; }   /* CLIPGS: the VS_CS record's clip / cull cells (GS input layout; 0 / 0 unless the bit is on) */
    if (key->stage == AGX_RTC_GSCS && key->vpidx)      /* GEO4 VPARRAY: the viewport index is the GS record's last cell */
        k.rec_vp = 1;
    if (key->stage == AGX_RTC_GSCS) {                   /* GG6G2 */
        k.gscs_count = AGX_RTC_KX(key, AGX_RTC_X_GS_COUNT); k.gscs_in_topo = AGX_RTC_KX(key, AGX_RTC_X_GS_IN_TOPO); k.gscs_vs_nout = AGX_RTC_KX(key, AGX_RTC_X_GS_VS_NOUT);
        k.gscs_nout = AGX_RTC_KX(key, AGX_RTC_X_GS_NOUT); k.gscs_rast = AGX_RTC_KX(key, AGX_RTC_X_GS_RAST);
        for (i = 0; i < 4; i++)
            k.gscs_buf_stream[i] = AGX_RTC_KX(key, AGX_RTC_X_GS_BS0 + i);
        k.gscs_in_nclip = AGX_RTC_KX(key, AGX_RTC_X_GS_IN_CLIP) & 0xffu; k.gscs_in_ncull = AGX_RTC_KX(key, AGX_RTC_X_GS_IN_CLIP) >> 8;   /* CLIPGS */
        k.gscs_primid = AGX_RTC_KX(key, AGX_RTC_X_GS_PRIMID);   /* GSPOINT GSPRIMID */
        k.gscs_layer = AGX_RTC_KX(key, AGX_RTC_X_GS_LAYER);     /* LAYERED4 GSLAYER (0 without the bit: the store stays refused) */
    }
    if (key->stage == AGX_RTC_VSCS || key->stage == AGX_RTC_GSCS) {   /* GG6S; GG6G2: the GS's SO entries */
        k.vscs_drop = key->vscs_drop; k.vscs_nout = key->vscs_nout; k.vscs_indexed = key->vscs_indexed; k.vscs_index16 = key->vscs_index16;
        k.vscs_so_prim = key->vscs_so_prim; k.vscs_so_strip = key->vscs_so_strip; k.vscs_so_nbuf = key->vscs_so_nbuf; k.vscs_nso = key->vscs_nso < 64u ? key->vscs_nso : 64u;
        for (i = 0; i < 4; i++)
            k.vscs_so_stride[i] = key->vscs_so_stride[i];
        for (i = 0; i < k.vscs_nso; i++) {
            k.vscs_so[i].buf = key->vscs_so[i].buf; k.vscs_so[i].cell = key->vscs_so[i].cell; k.vscs_so[i].comp0 = key->vscs_so[i].comp0;
            k.vscs_so[i].ncomp = key->vscs_so[i].ncomp; k.vscs_so[i].off = key->vscs_so[i].off;
        }
    }
    k.compact_slots = key->compact_slots;
    if ((key->stage == AGX_RTC_HSCS || key->stage == AGX_RTC_DSCS) && (agx_gg_bits() & AGX_GG_TSTEX))
        k.compact_slots = 2;         /* TSTEX: textures / samplers of a tess stage take compact set 1 / 2 slots, buffers keep binding = register */
    k.gg_mask = agx_gg_bits();       /* GG2SPEC B: the support bits of this process (a clear bit refuses the new forms exactly as before) */
    /* NV12PLANES: the 8-bit uint targets (R8_UINT 18, R8G8_UINT 37) take the compiler's integer epilogue (clamp) without the rest of INTRT's switches in the UMD */
    for (i = 0; i < 8; i++)
        if (key->rt_format[i] == 18u || key->rt_format[i] == 37u)
            k.gg_mask |= AGX_GG_INTRT;
    for (i = 0; i < 24; i++)
        k.typed_fmt[i] = key->typed_fmt[i];
    for (i = 0; i < 8; i++)
        k.pipeline.rt_format[i] = (enum agx3_rt_format)key->rt_format[i];
    if (key->no_depth_out)
        k.pipeline.flags |= AGX3_PK_NO_DEPTH_OUT;
    if (key->mixed_rt)
        k.pipeline.flags |= AGX3_PK_MIXED_RT;
    k.pipeline.flags |= key->ms_flags;      /* MSAAFIX3 (retired) */
    k.pipeline.blend.enable = (uint8_t)key->blend_enable;
    k.pipeline.blend.op = (uint8_t)key->blend_op;
    k.pipeline.blend.op_alpha = (uint8_t)key->blend_op_alpha;
    k.pipeline.blend.src = (uint8_t)key->blend_src;
    k.pipeline.blend.dst = (uint8_t)key->blend_dst;
    k.pipeline.blend.src_alpha = (uint8_t)key->blend_src_alpha;
    k.pipeline.blend.dst_alpha = (uint8_t)key->blend_dst_alpha;
    k.pipeline.blend.write_mask = (uint8_t)key->write_mask;
    for (i = 1; i < 8; i++) {                       /* GG3B: targets 1..7 (zero unless the MRT bit built the key) */
        k.pipeline.blend_t[i].enable = (uint8_t)key->blend_t[i].enable;
        k.pipeline.blend_t[i].op = (uint8_t)key->blend_t[i].op;
        k.pipeline.blend_t[i].op_alpha = (uint8_t)key->blend_t[i].op_alpha;
        k.pipeline.blend_t[i].src = (uint8_t)key->blend_t[i].src;
        k.pipeline.blend_t[i].dst = (uint8_t)key->blend_t[i].dst;
        k.pipeline.blend_t[i].src_alpha = (uint8_t)key->blend_t[i].src_alpha;
        k.pipeline.blend_t[i].dst_alpha = (uint8_t)key->blend_t[i].dst_alpha;
        k.pipeline.blend_t[i].write_mask = (uint8_t)key->blend_t[i].write_mask;
    }
    k.io_by_semantic = !(len >= 4 && memcmp(dxil, "DXBC", 4) == 0);      /* the bare program of the runtime: stage IO locations by semantic, as agx3c_dxil_probe_io reported them */
    k.vs_generic = key->vs_generic;
    k.vs_stride = key->vs_stride;
    k.vs_nattr = key->nattr;
    k.vs_slot1_mask = key->slot1_mask;
    k.vs_stride1 = key->slot1_mask ? key->vs_stride1 : 0;
    k.vs_inst1 = key->slot1_mask ? key->vs_inst1 : 0;
    if (key->vs_tbl) {                                  /* GG4U2 V.2: table mode */
        k.vs_nslot = key->vs_nslot;
        for (i = 0; i < 16; i++) {
            k.vs_slot[i].stride = key->vs_slot_stride[i];
            k.vs_slot[i].step = key->vs_slot_step[i];
        }
    }
    for (i = 0; i < key->nattr && i < AGX_RTC_MAX_ATTR; i++) {
        k.vs_attr[i].slot = key->attr_slot[i];
        k.vs_attr[i].nir_loc = key->attr[i].nir_loc;
        k.vs_attr[i].offset = key->attr[i].offset;
        k.vs_attr[i].ncomp = key->attr[i].ncomp;
        k.vs_attr[i].fmt = key->attr[i].fmt;
    }
    if (key->stage == AGX_RTC_VS && key->vs_generic && !key->nvin && AGX_RTC_KX(key, AGX_RTC_X_PTVS))
        k.vs_ptvs_exact = 1;     /* GEO3 PTVS0 */
    if (key->stage == AGX_RTC_VS) { k.vs_nclip = key->nclip; k.vs_ncull = key->ncull; k.vs_clip_loc = key->clip_loc; k.vs_cull_loc = key->cull_loc; k.vs_cullval_loc = key->cullval_loc; }   /* GEOMISC CLIPCULLU */
    if (key->stage == AGX_RTC_PS) k.ps_layer = key->layer_loc;     /* LAYERED4 GSLAYERPS */
    if (key->stage == AGX_RTC_VS) k.vs_points = key->vs_points;      /* GSPOINT POINTS */
    if (key->stage == AGX_RTC_PS) k.ps_primid = key->primid_loc;   /* GSPOINT GSPRIMID */
    if (key->stage == AGX_RTC_VS) { k.vs_hwlayer = key->hwlayer & 0xffu; k.vs_layer_n = key->hwlayer >> 8; }     /* LAYERED4 GSLAYERHW */
    if (key->stage == AGX_RTC_VS && key->vpidx) k.vs_vpidx = 1;      /* GEO4 VPARRAY: passthrough vertex program (needs vs_ptvs_exact above) */
    if (key->stage == AGX_RTC_PS && key->vpidx) k.ps_vpidx = 1;
    if (key->stage == AGX_RTC_PS) { k.ps_nclip = key->nclip; k.ps_ncull = key->ncull; k.ps_clip_loc = key->clip_loc; k.ps_cull_loc = key->cull_loc; k.ps_cullval_loc = key->cullval_loc; }
    k.vs_nvary = key->nvary;
    for (i = 0; i < key->nvary && i < 32; i++) {
        k.vs_vary[i].location = key->vary[i].location;
        k.vs_vary[i].component = key->vary[i].component;
    }
    k.vs_base = (enum agx3c_vs_base)key->vs_base;
    k.vs_fetch = (int)key->vs_fetch;
    k.nvin = key->nvin;
    for (i = 0; i < key->nvin && i < 8; i++) {
        k.vin[i].nir_loc = key->vin[i][0];
        k.vin[i].attr_loc = key->vin[i][1];
    }
    k.nvout = key->nvout;
    for (i = 0; i < key->nvout && i < 8; i++) {
        k.vout[i].nir_slot = key->vout[i][0];
        k.vout[i].base_varying = key->vout[i][1];
    }
#ifdef AGXUMD_RTC_COVLIST   /* coverage builds only (tools/agx3c/coverage): the listing for capg/roundtrip.py */
    k.want_listing = getenv("AGX3COV_LIST") != NULL;
#endif
    if (key->stage == AGX_RTC_GSCS || key->stage == AGX_RTC_HSCS || key->stage == AGX_RTC_DSCS)
        k.io_by_semantic = 0;       /* GG6G2: the GS's inputs / outputs keep the converter's register locations (record cell 1 + register); GG6T: the HS's / DS's too */
    if (key->stage == AGX_RTC_TSK ? agx3c_compile_tess_internal(AGX_RTC_KX(key, AGX_RTC_X_GSK), &k, &res) != 0 :
        key->stage == AGX_RTC_GSK ? agx3c_compile_gs_internal(AGX_RTC_KX(key, AGX_RTC_X_GSK), &k, &res) != 0 :
        key->stage == AGX_RTC_VS && key->vs_generic && !key->nvin && AGX_RTC_KX(key, AGX_RTC_X_PTVS) ? agx3c_compile_passthrough_vs(AGX_RTC_KX(key, AGX_RTC_X_PTVS), NULL, &k, &res) != 0 :
        agx3c_compile(dxil, len, AGX3C_INPUT_DXIL, &k, &res) != 0) {
        why_set(why, whycap, "agx3c refused: %.400s", res.error[0] ? res.error : "(no message)");
        return -1;
    }
    if ((key->stage == AGX_RTC_VS && res.stage != AGX3C_STAGE_VS) || (key->stage == AGX_RTC_PS && res.stage != AGX3C_STAGE_PS) || (key->stage == AGX_RTC_CS && res.stage != AGX3C_STAGE_CS) || (key->stage == AGX_RTC_VSCS && res.stage != AGX3C_STAGE_VS_CS) ||
        (key->stage == AGX_RTC_GSCS && res.stage != AGX3C_STAGE_GS_CS) || (key->stage == AGX_RTC_GSK && res.stage != AGX3C_STAGE_CS) ||
        (key->stage == AGX_RTC_HSCS && res.stage != AGX3C_STAGE_HS_CS) || (key->stage == AGX_RTC_DSCS && res.stage != AGX3C_STAGE_DS_CS) || (key->stage == AGX_RTC_TSK && res.stage != AGX3C_STAGE_CS)) {
        why_set(why, whycap, "the container is a stage %d shader, the pipeline slot wants %d", (int)res.stage, (int)key->stage);
        agx3c_result_free(&res);
        return -1;
    }
#ifdef AGXUMD_RTC_COVLIST
    if (res.listing && getenv("AGX3COV_LIST")) { FILE *lf = fopen(getenv("AGX3COV_LIST"), "w"); if (lf) { fputs(res.listing, lf); fclose(lf); } }
#endif
    memset(out, 0, sizeof *out);
    out->code = (uint8_t *)malloc(res.code_size ? res.code_size : 1);
    out->record = (uint8_t *)malloc(res.record_size ? res.record_size : 1);
    if (!out->code || !out->record || (!res.record && key->stage != AGX_RTC_CS && key->stage != AGX_RTC_VSCS && key->stage != AGX_RTC_GSCS && key->stage != AGX_RTC_GSK && key->stage != AGX_RTC_HSCS && key->stage != AGX_RTC_DSCS && key->stage != AGX_RTC_TSK)) {
        why_set(why, whycap, "out of memory or no record");
        prog_free(out);
        agx3c_result_free(&res);
        return -1;
    }
    memcpy(out->code, res.code, res.code_size);
    out->code_size = res.code_size;
    if (res.record)
        memcpy(out->record, res.record, res.record_size);
    out->record_size = res.record ? res.record_size : 0;
    out->num_gprs = res.num_gprs;
    out->frame_words = res.frame_words;
    out->nouts = res.nouts;
    out->nvarying = res.nvarying;
    out->blend_tile = res.blend_tile;
    out->blend_const = res.blend_const;
    out->has_tex = res.has_tex;
    out->tex_loc = res.tex_loc;
    out->bl_ntex = res.bl_ntex; out->bl_nsmp = res.bl_nsmp;         /* BINDLIM */
    out->vs_tex = res.vs_tex;                                       /* CAPIMPL2 */
    memcpy(out->bl_tex_reg, res.bl_tex_reg, sizeof out->bl_tex_reg);
    memcpy(out->bl_smp_reg, res.bl_smp_reg, sizeof out->bl_smp_reg);
    out->tex_reg1 = res.tex_reg1;
    out->smp_reg1 = res.smp_reg1;
    out->nbuf = res.nbuf;
    for (unsigned vi = 0; vi < res.nvarying && vi < 32; vi++) {
        out->varying[vi].slot = res.varying[vi].slot;
        out->varying[vi].location = res.varying[vi].location;
        out->varying[vi].component = res.varying[vi].component;
        out->varying[vi].mode = res.varying[vi].mode;
        out->varying[vi].cf = res.varying[vi].cf;
    }
    out->ninstr = res.ninstr;
    out->record_grows = res.record_grows;
    out->tgmem_bytes = res.tgmem_bytes;
    for (i = 0; i < 3; i++)
        out->local[i] = res.local_size[i];
    out->nbindings = res.nbindings < 16 ? res.nbindings : 16;
    for (i = 0; i < out->nbindings; i++) {
        out->binding[i].cls = res.binding[i].cls;
        out->binding[i].space = res.binding[i].space;
        out->binding[i].reg = res.binding[i].reg;
        out->binding[i].slot = res.binding[i].slot;
    }
    out->const_words = res.const_words <= 64 ? res.const_words : 0;
    memcpy(out->const_data, res.const_data, sizeof out->const_data);
    out->tex_pairs = res.tex_pairs;
    out->load_sampler = res.load_sampler;
    out->ustage_end = res.ustage_end;
    out->ps_gentex = res.ps_gentex;
    out->ps_zero_word = res.ps_zero_word;
    out->ms_loop = res.ms_loop;
    out->ps_depth_out = res.ps_depth_out;
    out->ps_tmask = res.ps_tmask;
    out->ps_uav = res.ps_uav;
    out->ps_img = res.ps_img;
    out->ps_img_form = res.ps_img_form;
    memcpy(out->gs_static, res.gs_static, sizeof out->gs_static);
    out->ts[0] = res.ts_domain; out->ts[1] = res.ts_part; out->ts[2] = res.ts_points; out->ts[3] = res.ts_ccw;
    out->ts[4] = res.ts_ncp_out; out->ts[5] = res.ts_cp_nout; out->ts[6] = res.ts_npc; out->ts[7] = res.ts_hs_stride;
    agx3c_result_free(&res);
    return 0;
}
#else
static int compile_now(const void *dxil, size_t len, const agx_rtc_key *key, agx_rtc_prog *out, char *why, size_t whycap)
{
    (void)dxil; (void)len; (void)key; (void)out;
    why_set(why, whycap, "the shader compiler (libagx3c) is not built into this binary");
    return -1;
}
#endif

typedef struct compile_job { const void *dxil; size_t len; const agx_rtc_key *key; agx_rtc_prog *out; char *why; size_t whycap; int rc; } compile_job;
static void compile_job_fn(void *p)
{
    compile_job *c = (compile_job *)p;

    c->rc = compile_now(c->dxil, c->len, c->key, c->out, c->why, c->whycap);
}

int agx_rtc_get(agx_rtc *r, const void *dxil, size_t len, uint64_t hash, const agx_rtc_key *key, const agx_rtc_prog **out, char *why, size_t whycap)
{
    uint32_t i;
    rtc_entry *e;
    int rc, from_disk = 0;
    uint8_t dk[AGX_DCACHE_KEY_BYTES];

    if (!r || !dxil || !len || !key || !out) {
        why_set(why, whycap, "bad arguments");
        return -1;
    }
    AGX_LOCK(&r->lock);
    for (i = 0; i < r->n; i++) {
        e = r->ent[i];
        if (e->hash == hash && e->len == len && memcmp(&e->key, key, sizeof *key) == 0 && memcmp(e->bytes, dxil, len) == 0) {
            r->hits++;
            *out = &e->prog;
            AGX_UNLOCK(&r->lock);
            return 0;
        }
    }
    e = (rtc_entry *)calloc(1, sizeof *e);
    if (!e) {
        AGX_UNLOCK(&r->lock);
        why_set(why, whycap, "out of memory");
        return -1;
    }
    {
        compile_job cj;

        if (r->dc) {                                      /* SHADERCACHE: the result of an earlier process */
            disk_key(r, dxil, len, key, dk);
            from_disk = disk_load(r, dk, &e->prog) == 0;
        }
        if (from_disk) {
            rc = 0;
            r->disk_hits++;
            rlog(r, "rtc: disk cache hit %s 0x%016llx: %zu code bytes, record %zu bytes", key->stage == AGX_RTC_VS ? "vertex" : key->stage == AGX_RTC_CS ? "compute" : "pixel", (unsigned long long)hash,
                 e->prog.code_size, e->prog.record_size);
        } else {
            cj.dxil = dxil; cj.len = len; cj.key = key; cj.out = &e->prog; cj.why = why; cj.whycap = whycap; cj.rc = -1;
            (void)agx_bigstack_run(compile_job_fn, &cj);
            rc = cj.rc;
            if (rc == 0 && r->dc)
                (void)disk_store(r, dk, &e->prog);       /* before the override: the disk holds the compiler's result only */
        }
    }
    if (rc == 0)
        (void)agx_rtc_apply_override(r, hash, (int)key->stage, &e->prog);
    if (rc == 0 && r->n == r->cap) {
        uint32_t ncap = r->cap ? r->cap * 2 : 8;
        rtc_entry **n = (rtc_entry **)realloc(r->ent, (size_t)ncap * sizeof *n);

        if (!n) {
            prog_free(&e->prog);
            why_set(why, whycap, "out of memory");
            rc = -1;
        } else {
            r->ent = n;
            r->cap = ncap;
        }
    }
    if (rc == 0) {
        e->bytes = (uint8_t *)malloc(len);
        if (!e->bytes) {
            prog_free(&e->prog);
            why_set(why, whycap, "out of memory");
            rc = -1;
        }
    }
    if (rc != 0) {
        free(e);
        AGX_UNLOCK(&r->lock);
        return -1;
    }
    memcpy(e->bytes, dxil, len);
    e->len = len;
    e->hash = hash;
    e->key = *key;
    r->ent[r->n++] = e;
    if (from_disk) {
        *out = &e->prog;
        AGX_UNLOCK(&r->lock);
        return 0;
    }
    r->compiles++;
    rlog(r, "rtc: compiled %s 0x%016llx: %zu code bytes, record %zu bytes%s, %u gprs, %u instructions",
         key->stage == AGX_RTC_VS ? "vertex" : key->stage == AGX_RTC_CS ? "compute" : "pixel", (unsigned long long)hash, e->prog.code_size, e->prog.record_size, e->prog.record_grows ? " (grown)" : "", e->prog.num_gprs, e->prog.ninstr);
    if (key->stage == AGX_RTC_VS && key->vs_generic) {   /* P9HANG.md round 6: the export block form (AGX3C_VSEXP: 1 = a staging word per output, else U0..U6 re-staged per group of 7) */
        const char *vx = getenv("AGX3C_VSEXP");
        const int distinct = (vx && strtoul(vx, NULL, 0) != 0) || (e->prog.nouts > 7 && e->prog.nouts <= 36);
        rlog(r, "rtc:   vertex exports %u, AGX3C_VSEXP %s, bit VSEXP on: %s", e->prog.nouts, vx && *vx ? vx : "default (0)",     /* VSEXP is retired (always on); the line keeps its text */

             distinct ? "one staging word per output" : e->prog.nouts > 7 ? "U0..U6 re-staged per group of 7" : "one group, no re-staging");
    }
    if (key->stage == AGX_RTC_PS) {
        uint32_t vi;

        {   /* P9HANG.md round 2: which sample form the compiler used (AGX3C_TEX8; it applies to programs with 5+ samples unless bit 0x80) */
            const char *t8 = getenv("AGX3C_TEX8");
            rlog(r, "rtc:   pixel staging words %u, AGX3C_TEX8 %s", e->prog.ustage_end, t8 && *t8 ? t8 : "default (0xc03)");
        }
        for (vi = 0; vi < e->prog.nvarying; vi++)
            rlog(r, "rtc:   pixel varying %u: slot %u location %u component %u", vi, e->prog.varying[vi].slot, e->prog.varying[vi].location, e->prog.varying[vi].component);
    }
    *out = &e->prog;
    AGX_UNLOCK(&r->lock);
    return 0;
}

int agx_rtc_pso_noalpha_blend(agx_rtc_pso *pso)
{
    int hit = 0;

    for (unsigned t = 0; t < (pso->num_rt && pso->num_rt <= 8 ? pso->num_rt : 1u); t++) {     /* GG3B: with MRT + MRTBLEND every target's blend state follows its own format */
        const agx_fmt *f = pso->num_rt ? agx_fmt_get(pso->rtv_format[t]) : NULL;
        uint32_t *fac[4] = { t ? &pso->blend_t[t].src : &pso->blend_src, t ? &pso->blend_t[t].dst : &pso->blend_dst, t ? &pso->blend_t[t].src_alpha : &pso->blend_src_alpha,
                             t ? &pso->blend_t[t].dst_alpha : &pso->blend_dst_alpha };

        if (!f || f->has_alpha)
            continue;
        for (unsigned i = 0; i < 4; i++) {
            if (*fac[i] == 7u) { *fac[i] = 2u; hit = 1; }           /* D3D12_BLEND_DEST_ALPHA -> ONE */
            else if (*fac[i] == 8u) { *fac[i] = 1u; hit = 1; }      /* D3D12_BLEND_INV_DEST_ALPHA -> ZERO */
        }
    }
    return hit;
}
