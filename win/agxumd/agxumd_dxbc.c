// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_dxbc.c - see agxumd_dxbc.h.  The COM calls are made through hand-written vtables so that the file needs only <windows.h>. */
#include "agxumd_dxbc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void seterr(char *err, size_t cap, const char *fmt, ...);

#if defined(_WIN32)
#include <windows.h>
#include <stdarg.h>

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } agx_guid;
/* CLSID_DxbcConverter 4900391E-B752-4EDD-A885-6FB76E25ADDB, IID_IDxbcConverter 5F956ED5-78D1-4B15-8247-F7187614A041 (DxbcConverter.h, DirectXShaderCompiler, projects/dxilconv/include) */
static const agx_guid CLSID_Conv = { 0x4900391e, 0xb752, 0x4edd, { 0xa8, 0x85, 0x6f, 0xb7, 0x6e, 0x25, 0xad, 0xdb } };
static const agx_guid IID_Conv = { 0x5f956ed5, 0x78d1, 0x4b15, { 0x82, 0x47, 0xf7, 0x18, 0x76, 0x14, 0xa0, 0x41 } };

typedef struct IBlob IBlob;
struct IBlobVtbl { HRESULT (STDMETHODCALLTYPE *QI)(IBlob *, const agx_guid *, void **); ULONG (STDMETHODCALLTYPE *AddRef)(IBlob *); ULONG (STDMETHODCALLTYPE *Release)(IBlob *);
                   LPVOID (STDMETHODCALLTYPE *GetBufferPointer)(IBlob *); SIZE_T (STDMETHODCALLTYPE *GetBufferSize)(IBlob *); };
struct IBlob { const struct IBlobVtbl *v; };

typedef struct IConv IConv;
struct IConvVtbl {
    HRESULT (STDMETHODCALLTYPE *QI)(IConv *, const agx_guid *, void **); ULONG (STDMETHODCALLTYPE *AddRef)(IConv *); ULONG (STDMETHODCALLTYPE *Release)(IConv *);
    HRESULT (STDMETHODCALLTYPE *Convert)(IConv *, LPCVOID dxbc, UINT32 size, LPCWSTR opts, LPVOID *dxil, UINT32 *dxil_size, LPWSTR *diag);
    HRESULT (STDMETHODCALLTYPE *ConvertInDriver)(IConv *, const UINT32 *bytecode, LPCVOID in, UINT32 nin, LPCVOID out, UINT32 nout, LPCVOID pc, UINT32 npc, LPCWSTR opts, IBlob **module, LPWSTR *diag);
};
struct IConv { const struct IConvVtbl *v; };

typedef HRESULT (WINAPI *create_fn)(const agx_guid *clsid, const agx_guid *iid, LPVOID *ppv);

static volatile LONG g_state;          /* 0 untried, 1 loading, 2 loaded, 3 failed */
static create_fn g_create;
static char g_loaderr[160];

static int load_once(void)
{
    LONG s = g_state;

    if (s == 2) return 1;
    if (s == 3) return 0;
    if (InterlockedCompareExchange(&g_state, 1, 0) == 0) {
        HMODULE m = LoadLibraryExW(L"dxilconv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);   /* System32 only: never the application directory or PATH */

        if (!m) {
            snprintf(g_loaderr, sizeof g_loaderr, "dxilconv.dll not loadable from System32 (error %lu)", GetLastError());
            InterlockedExchange(&g_state, 3);
            return 0;
        }
        g_create = (create_fn)(void *)GetProcAddress(m, "DxcCreateInstance");
        if (!g_create) {
            snprintf(g_loaderr, sizeof g_loaderr, "dxilconv.dll has no DxcCreateInstance");
            InterlockedExchange(&g_state, 3);
            return 0;
        }
        InterlockedExchange(&g_state, 2);
        return 1;
    }
    while (g_state == 1) Sleep(1);       /* another thread is loading: this is rare and short, and only at the first shader */
    return g_state == 2;
}

int agx_dxbc_available(void) { return load_once(); }

static void diag_text(LPWSTR d, char *err, size_t cap, const char *prefix, HRESULT hr)
{
    char tmp[200] = "";

    if (d) {
        WideCharToMultiByte(CP_UTF8, 0, d, -1, tmp, (int)sizeof tmp - 1, NULL, NULL);
        CoTaskMemFree(d);
    }
    seterr(err, cap, "%s: HRESULT 0x%08lx %s", prefix, (unsigned long)hr, tmp);
}

int agx_dxbc_convert(const void *bytes, size_t len, const agx_dxbc_sigs *sigs, void **out, size_t *out_len, char *err, size_t errcap)
{
    IConv *c = NULL;
    HRESULT hr;
    int rc = 0;
    int container;

    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!bytes || len < 8 || !out || !out_len) { seterr(err, errcap, "bad arguments"); return AGX_DXBC_E_ARG; }
    container = memcmp(bytes, "DXBC", 4) == 0;
    if (!container && !sigs) { seterr(err, errcap, "a bare DXBC token stream needs its signatures"); return AGX_DXBC_E_ARG; }
    if (!container && (size_t)((const uint32_t *)bytes)[1] * 4 > len) { seterr(err, errcap, "token stream shorter than its length token"); return AGX_DXBC_E_ARG; }
    if (!load_once()) { seterr(err, errcap, "%s", g_loaderr); return AGX_DXBC_E_UNAVAILABLE; }
    hr = g_create(&CLSID_Conv, &IID_Conv, (LPVOID *)&c);
    if (FAILED(hr) || !c) { seterr(err, errcap, "DxcCreateInstance(CLSID_DxbcConverter): HRESULT 0x%08lx", (unsigned long)hr); return AGX_DXBC_E_UNAVAILABLE; }
    if (container) {
        LPVOID dxil = NULL;
        UINT32 dsz = 0;
        LPWSTR diag = NULL;

        hr = c->v->Convert(c, bytes, (UINT32)len, NULL, &dxil, &dsz, &diag);
        if (FAILED(hr) || !dxil) {
            diag_text(diag, err, errcap, "IDxbcConverter::Convert", hr);
            rc = AGX_DXBC_E_CONVERT;
        } else {
            *out = malloc(dsz);
            if (!*out) rc = AGX_DXBC_E_NOMEM, seterr(err, errcap, "out of memory");
            else { memcpy(*out, dxil, dsz); *out_len = dsz; }
            if (diag) CoTaskMemFree(diag);
        }
        if (dxil) CoTaskMemFree(dxil);
    } else {
        IBlob *blob = NULL;
        LPWSTR diag = NULL;

        hr = c->v->ConvertInDriver(c, (const UINT32 *)bytes, sigs->in, sigs->nin, sigs->out, sigs->nout, sigs->pc, sigs->npc, NULL, &blob, &diag);
        if (FAILED(hr) || !blob) {
            diag_text(diag, err, errcap, "IDxbcConverter::ConvertInDriver", hr);
            rc = AGX_DXBC_E_CONVERT;
        } else {
            size_t n = blob->v->GetBufferSize(blob);
            const uint8_t *bc = (const uint8_t *)blob->v->GetBufferPointer(blob);

            /* ConvertInDriver returns the bare LLVM bitcode ('BC' 0xC0DE); the rest of the chain (and the runtime's own DXIL form) is the DxilProgramHeader + bitcode */
            if (n >= 4 && memcmp(bc, "BC\xc0\xde", 4) == 0) {
                uint32_t type = ((const uint32_t *)bytes)[0] >> 16;      /* D3D10_SB program type: 0 pixel, 1 vertex, 2 geometry, 3 hull, 4 domain, 5 compute */
                uint32_t h[6];
                size_t total = (sizeof h + n + 3) & ~(size_t)3;     /* SizeInUint32 counts whole words */

                *out = calloc(1, total);
                if (!*out) { rc = AGX_DXBC_E_NOMEM; seterr(err, errcap, "out of memory"); }
                else {
                    h[0] = (type << 16) | (6u << 4) | 0u;              /* ProgramVersion: the module is SM 6.0 */
                    h[1] = (uint32_t)((total + 3) / 4);                /* SizeInUint32 */
                    h[2] = 0x4C495844u;                                /* 'DXIL' */
                    h[3] = 0x100u;                                     /* DxilVersion 1.0 */
                    h[4] = 16;                                         /* BitcodeOffset from the DxilBitcodeHeader */
                    h[5] = (uint32_t)n;                                /* BitcodeSize */
                    memcpy(*out, h, sizeof h);
                    memcpy((uint8_t *)*out + sizeof h, bc, n);
                    *out_len = total;
                }
            } else {
                *out = malloc(n);
                if (!*out) { rc = AGX_DXBC_E_NOMEM; seterr(err, errcap, "out of memory"); }
                else { memcpy(*out, bc, n); *out_len = n; }
            }
            if (diag) CoTaskMemFree(diag);
        }
        if (blob) blob->v->Release(blob);
    }
    c->v->Release(c);
    return rc;
}

#else  /* not Windows: the converter is an OS component, there is none here */

int agx_dxbc_available(void) { return 0; }
int agx_dxbc_convert(const void *bytes, size_t len, const agx_dxbc_sigs *sigs, void **out, size_t *out_len, char *err, size_t errcap)
{
    (void)bytes; (void)len; (void)sigs;
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    seterr(err, errcap, "dxilconv.dll is a Windows component (not available on this host)");
    return AGX_DXBC_E_UNAVAILABLE;
}
#endif

void agx_dxbc_free(void *p) { free(p); }

/* PSINARR (LINKAGE2): a pixel input array (`float4 color[3] : COLOR` -> dcl_indexrange v1.xyzw 3) reaches ConvertInDriver as one single-row element per register (the D3D12 DDI entry has no row
 * count, no name) and a dynamically indexed read then folds to the first row.  IDxbcConverter::Convert on a container does group them: entries of one name with consecutive semantic indices
 * under a dcl_indexrange become ONE element with rows = count (fxc's ISGN COLOR 0..2 -> `COLOR rows 3`, hex test of vkd3d shader-interstage-interface :221).  This builds that container from the
 * tokens and the DDI signatures: SHEX + ISGN + OSGN, the range's entries named "_in<ordinal of the first>" with indices 0..n-1, every other entry "_in<ordinal>" (the "_in" names keep the register as the
 * location, agx3c_dxil.c sem_in), SV_Position by its name, the outputs SV_Target<reg>.  Only plain shapes (pixel program, input system values 0 / POSITION, output system values 0); anything else is
 * left to ConvertInDriver (0 = no input index range or not this shape; 1 = *out is a malloc'ed container, release with agx_dxbc_free). */
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }


/* the DXBC container checksum (the modified MD5 over everything behind the hash field; dxilconv's Convert refuses a container whose hash is wrong, E_FAIL) */
static uint32_t dxh_rol(uint32_t v, uint32_t s) { return v << s | v >> (32 - s); }
static void dxh_block(uint32_t st[4], const uint8_t *b)
{
    static const uint32_t K[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u };
    static const uint8_t S[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
    uint32_t M[16], a = st[0], bb = st[1], c = st[2], d = st[3], i;

    for (i = 0; i < 16; i++)
        M[i] = (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24;
    for (i = 0; i < 64; i++) {
        uint32_t f, g, t;

        if (i < 16) { f = (bb & c) | (~bb & d); g = i; }
        else if (i < 32) { f = (d & bb) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = bb ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (bb | ~d); g = (7 * i) & 15; }
        f += a + K[i] + M[g];
        a = d; d = c; c = bb;
        t = dxh_rol(f, S[(i >> 4) * 4 + (i & 3)]);
        bb += t;
    }
    st[0] += a; st[1] += bb; st[2] += c; st[3] += d;
}
void agx_dxbc_hash(const uint8_t *data, size_t size, uint8_t out[16])      /* data = the container from byte 20 on */
{
    uint32_t st[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u }, i;
    size_t full = size / 64 * 64, n = size - full;
    uint8_t blk[64];

    for (i = 0; i < full; i += 64)
        dxh_block(st, data + i);
    memset(blk, 0, sizeof blk);
    if (n >= 56) {
        memcpy(blk, data + full, n); blk[n] = 0x80;
        dxh_block(st, blk);
        memset(blk, 0, sizeof blk);
        put32(blk, (uint32_t)(size * 8)); put32(blk + 60, (uint32_t)(size * 2) | 1u);
    } else {
        put32(blk, (uint32_t)(size * 8)); memcpy(blk + 4, data + full, n); blk[4 + n] = 0x80; put32(blk + 60, (uint32_t)(size * 2) | 1u);
    }
    dxh_block(st, blk);
    for (i = 0; i < 4; i++)
        put32(out + 4 * i, st[i]);
}

static size_t sig_part(uint8_t *p, const agx_dxbc_sig_entry *e, const uint32_t *idx, const char (*nm)[16], uint32_t n, int rw)
{
    /* ISGN / OSGN payload: count, 8, n * 24-byte elements (name offset, semantic index, system value, component type, register, mask | rwmask << 8), then the names */
    uint32_t i, no = 8 + 24 * n, at = no;
    size_t sz;

    for (i = 0; i < n; i++) {
        size_t l = strlen(nm[i]) + 1;
        if (p) {
            put32(p + 8 + 24 * i, at); put32(p + 12 + 24 * i, idx[i]); put32(p + 16 + 24 * i, nm[i][0] == 'S' && nm[i][3] == 'P' ? 1u : 0u);
            put32(p + 20 + 24 * i, e[i].component_type ? e[i].component_type : 3u); put32(p + 24 + 24 * i, e[i].reg);
            put32(p + 28 + 24 * i, (uint32_t)e[i].mask | ((nm[i][0] == 'S' && nm[i][3] == 'P') || !rw ? 0u : (uint32_t)e[i].mask << 8));
            memcpy(p + at, nm[i], l);
        }
        at += (uint32_t)l;
    }
    sz = (at + 3u) & ~3u;
    if (p) { put32(p, n); put32(p + 4, 8); memset(p + at, 0xab, sz - at); }
    return sz;
}

/* the DXIL part of a container: *off / *len = the payload (DxilProgramHeader + bitcode), the bare form the rest of the chain takes (what ConvertInDriver's result is wrapped into).  1 = found. */
int agx_dxbc_dxil_part(const void *bytes, size_t n, size_t *off, size_t *len)
{
    const uint8_t *c = (const uint8_t *)bytes;
    uint32_t cnt, i;

    if (!c || n < 36 || memcmp(c, "DXBC", 4))
        return 0;
    cnt = (uint32_t)c[28] | (uint32_t)c[29] << 8 | (uint32_t)c[30] << 16 | (uint32_t)c[31] << 24;
    for (i = 0; i < cnt && 32 + 4 * (size_t)i + 4 <= n; i++) {
        const uint8_t *q = c + 32 + 4 * i;
        size_t o = (size_t)q[0] | (size_t)q[1] << 8 | (size_t)q[2] << 16 | (size_t)q[3] << 24, sz;

        if (o + 8 > n)
            return 0;
        sz = (size_t)c[o + 4] | (size_t)c[o + 5] << 8 | (size_t)c[o + 6] << 16 | (size_t)c[o + 7] << 24;
        if (!memcmp(c + o, "DXIL", 4) && o + 8 + sz <= n) {
            *off = o + 8; *len = sz;
            return 1;
        }
    }
    return 0;
}

int agx_dxbc_wrap_ps_arrays(const void *bytes, size_t len, const agx_dxbc_sigs *sigs, void **out, size_t *out_len)
{
    const uint32_t *tk = (const uint32_t *)bytes;
    uint32_t lo[8], cnt[8], nr = 0, i, k, m, nin, nout;
    uint32_t idx[64], oidx[64];
    char nm[64][16], onm[64][16];
    size_t nw, tsz, isz, osz, total;
    uint8_t *c, *w;

    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!bytes || !sigs || !out || !out_len || len < 8 || (tk[0] >> 16) != 0u || !sigs->in || !sigs->nin || sigs->nin > 64u || !sigs->nout || !sigs->out || sigs->nout > 64u || sigs->npc)
        return 0;
    nw = len / 4;
    if (tk[1] > nw)
        return 0;
    for (i = 2; i < tk[1];) {
        uint32_t op = tk[i] & 0x7ffu, l = op == 0x35u ? (i + 1 < tk[1] ? tk[i + 1] : 0) : tk[i] >> 24 & 0x7fu;

        if (!l || i + l > tk[1])
            return 0;
        if (op == 0x5bu && l == 4u && (tk[i + 1] >> 12 & 0xffu) == 1u && !(tk[i + 1] >> 31) && tk[i + 3] > 1u) {     /* dcl_indexrange on an input register */
            if (nr >= 8)
                return 0;
            lo[nr] = tk[i + 2]; cnt[nr] = tk[i + 3]; nr++;
        }
        i += l;
    }
    if (!nr)
        return 0;
    nin = sigs->nin;
    memset(idx, 0, sizeof idx);
    for (k = 0; k < nin; k++) {
        const agx_dxbc_sig_entry *e = &sigs->in[k];
        int inr = -1;

        if (e->system_value > 1u || e->stream)
            return 0;
        for (m = 0; m < nr; m++)
            if (e->reg >= lo[m] && e->reg < lo[m] + cnt[m])
                inr = (int)m;
        if (e->system_value == 1u) {
            if (inr >= 0)
                return 0;
            snprintf(nm[k], sizeof nm[k], "SV_Position");
        } else if (inr >= 0) {
            uint32_t first = nin, j;

            for (j = 0; j < nin; j++)       /* the ordinal of the range's first entry names the whole element */
                if (sigs->in[j].reg == lo[inr]) { first = j; break; }
            if (first == nin || e->mask != sigs->in[first].mask || e->component_type != sigs->in[first].component_type)
                return 0;
            snprintf(nm[k], sizeof nm[k], "_in%u", first); idx[k] = e->reg - lo[inr];
        } else
            snprintf(nm[k], sizeof nm[k], "_in%u", k);
    }
    for (m = 0; m < nr; m++) {             /* every register of a range has exactly one entry */
        for (i = 0; i < cnt[m]; i++) {
            uint32_t seen = 0;
            for (k = 0; k < nin; k++)
                seen += sigs->in[k].reg == lo[m] + i;
            if (seen != 1u)
                return 0;
        }
    }
    nout = sigs->nout;
    memset(oidx, 0, sizeof oidx);
    for (k = 0; k < nout; k++) {
        if (sigs->out[k].system_value != 0u || sigs->out[k].reg > 7u)
            return 0;
        snprintf(onm[k], sizeof onm[k], "SV_Target"); oidx[k] = sigs->out[k].reg;
    }
    tsz = (size_t)tk[1] * 4;
    isz = sig_part(NULL, sigs->in, idx, (const char (*)[16])nm, nin, 1);
    osz = sig_part(NULL, sigs->out, oidx, (const char (*)[16])onm, nout, 0);
    total = 32 + 3 * 4 + 3 * 8 + tsz + isz + osz;
    c = (uint8_t *)calloc(1, total);
    if (!c)
        return 0;
    memcpy(c, "DXBC", 4); put32(c + 20, 1); put32(c + 24, (uint32_t)total); put32(c + 28, 3);
    w = c + 32 + 12;
    put32(c + 32, (uint32_t)(w - c)); memcpy(w, (tk[0] >> 4 & 0xfu) >= 5u ? "SHEX" : "SHDR", 4); put32(w + 4, (uint32_t)tsz); memcpy(w + 8, tk, tsz); w += 8 + tsz;
    put32(c + 36, (uint32_t)(w - c)); memcpy(w, "ISGN", 4); put32(w + 4, (uint32_t)isz); sig_part(w + 8, sigs->in, idx, (const char (*)[16])nm, nin, 1); w += 8 + isz;
    put32(c + 40, (uint32_t)(w - c)); memcpy(w, "OSGN", 4); put32(w + 4, (uint32_t)osz); sig_part(w + 8, sigs->out, oidx, (const char (*)[16])onm, nout, 0); w += 8 + osz;
    agx_dxbc_hash(c + 20, total - 20, c + 4);
    *out = c; *out_len = total;
    return 1;
}

int agx_dxbc_gs_out_sig(const uint32_t *tok, size_t nwords, agx_dxbc_sig_entry *out, uint32_t cap)
{
    size_t i, end;
    uint32_t n = 0, stream = 0;

    if (!tok || nwords < 2 || (tok[0] >> 16) != 2u)              /* D3D10_SB_GEOMETRY_SHADER */
        return 0;
    end = tok[1] < nwords ? tok[1] : nwords;
    for (i = 2; i < end;) {
        const uint32_t op = tok[i] & 0x7ffu;
        size_t len = op == 0x35u ? (i + 1 < end ? tok[i + 1] : 0) : (tok[i] >> 24) & 0x7fu;   /* customdata: the length is the next token */

        if (len == 0 || i + len > end)
            return -1;
        if (op == 0x8fu && len >= 3)                             /* dcl_stream m<n> */
            stream = tok[i + 2];
        if (op == 0x65u || op == 0x66u || op == 0x67u) {         /* dcl_output, dcl_output_sgv, dcl_output_siv */
            const uint32_t opnd = tok[i + 1], ext = opnd >> 31, reg_at = 2u + ext;
            const uint32_t name = op == 0x65u ? 0u : (len > reg_at + 1u ? tok[i + reg_at + 1] & 0xffffu : 0u);
            agx_dxbc_sig_entry *e;

            if (((opnd >> 12) & 0xffu) != 2u || ((opnd >> 20) & 3u) != 1u || len <= reg_at)   /* o<reg>: one immediate index */
                goto next;
            if (n >= cap)
                return -1;
            e = &out[n++];
            memset(e, 0, sizeof *e);
            e->system_value = name;
            e->reg = tok[i + reg_at];
            e->mask = (uint8_t)(((opnd & 3u) == 2u && ((opnd >> 2) & 3u) == 0u) ? (opnd >> 4) & 15u : 15u);
            e->stream = (uint8_t)stream;
            e->component_type = (name == 4u || name == 5u || name == 6u || name == 7u || name == 8u || name == 10u) ? 1u : 3u;   /* D3D10_SB_NAME_*: array / viewport index, ids, sample index */
        }
next:
        i += len;
    }
    return (int)n;
}

#include <stdarg.h>
static void seterr(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!err || !cap) return;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}
