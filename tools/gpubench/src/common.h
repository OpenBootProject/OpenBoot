// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// gpubench: platform-neutral part shared by the D3D12 and Metal hosts:
// scene table, deterministic test data, hashing, statistics, JSON line output.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>

namespace gb {

enum Kind { K_CLEAR, K_DRAW, K_COMPUTE };
// vertex data set used by a draw scene
enum VData { VD_NONE, VD_HEX, VD_DEPTH, VD_QUAD };

struct Scene {
    const char* name;
    Kind kind;
    int w, h;            // render target size (draw/clear)
    int frames;          // measured frames (default)
    int repeat;          // clear: clears per frame; compute: rounds per frame
    // draw
    const char* vs; const char* ps;
    VData vdata;
    int draws, verts, instances;
    bool depth;
    int tex;             // 0 none, 1 point, 2 linear
    float tint[4];
    bool xform;          // rotate by 30 degrees about Z (CBV transform)
    float alu_iters;
    // compute
    const char* cs1; const char* cs2;
    uint32_t n;          // elements
    // work per frame, for rates
    const char* unit;
    double work;
    bool blend = false;  // additive blend (ONE, ONE): stops tile-based GPUs from culling hidden overdraw
};

static const float NOTINT[4] = {1, 1, 1, 1};

// work: clear = bytes, draw = pixels or draws, compute = bytes
inline const std::vector<Scene>& scenes() {
    static const std::vector<Scene> v = {
        // name, kind, w, h, frames, repeat,   vs, ps, vdata, draws, verts, inst, depth, tex, tint, xform, alu,  cs1, cs2, n, unit, work
        {"clear",            K_CLEAR, 1280, 720, 120, 50,  0, 0, VD_NONE, 0, 0, 0, false, 0, {1,1,1,1}, false, 0,   0, 0, 0, "GB", 1280.0*720*4*50},
        {"clear_4k",         K_CLEAR, 3840, 2160, 60, 20,  0, 0, VD_NONE, 0, 0, 0, false, 0, {1,1,1,1}, false, 0,   0, 0, 0, "GB", 3840.0*2160*4*20},
        {"triangle",         K_DRAW, 1280, 720, 120, 1, "vs_tri", "ps_col", VD_NONE, 1, 3, 1, false, 0, {0.9f,0.4f,0.1f,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"triangle_4k",      K_DRAW, 3840, 2160, 60, 1, "vs_tri", "ps_col", VD_NONE, 1, 3, 1, false, 0, {0.9f,0.4f,0.1f,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"vertex_colors",    K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_col", VD_HEX, 1, 18, 1, false, 0, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"cbv_transform",    K_DRAW, 1280, 720, 120, 1, "vs_xf", "ps_col", VD_HEX, 1, 18, 1, false, 0, {1.0f,0.9f,0.8f,1}, true, 0, 0, 0, 0, "Gpix", 0},
        {"depth",            K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_col", VD_DEPTH, 1, 18, 1, true, 0, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"tex_point",        K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_tex", VD_QUAD, 1, 6, 1, false, 1, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"tex_linear",       K_DRAW, 1280, 720, 120, 1, "vs_vtx", "ps_tex", VD_QUAD, 1, 6, 1, false, 2, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 0},
        {"many_draws_10k",   K_DRAW, 1280, 720, 60, 1, "vs_draw", "ps_col", VD_NONE, 10000, 3, 1, false, 0, {1,1,1,1}, false, 0, 0, 0, 0, "Gdraw", 10000},
        {"fillrate_1080p",   K_DRAW, 1920, 1080, 60, 1, "vs_fill", "ps_fill", VD_NONE, 1, 3, 16, false, 0, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 1920.0*1080*16, true},
        {"fillrate_4k",      K_DRAW, 3840, 2160, 30, 1, "vs_fill", "ps_fill", VD_NONE, 1, 3, 8, false, 0, {1,1,1,1}, false, 0, 0, 0, 0, "Gpix", 3840.0*2160*8, true},
        {"alu_1080p",        K_DRAW, 1920, 1080, 30, 1, "vs_fill", "ps_alu", VD_NONE, 1, 3, 1, false, 0, {1,1,1,1}, false, 128, 0, 0, 0, "Giter", 1920.0*1080*128},
        {"compute_saxpy",    K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, {1,1,1,1}, false, 0, "cs_saxpy", 0, 4u<<20, "GB", 4194304.0*12*10},
        {"compute_reduce",   K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, {1,1,1,1}, false, 0, "cs_reduce1", "cs_reduce2", 8u<<20, "GB", 8388608.0*4*10},
        {"compute_copy",     K_COMPUTE, 0, 0, 30, 10, 0, 0, VD_NONE, 0, 0, 0, false, 0, {1,1,1,1}, false, 0, "cs_copy", 0, 2u<<20, "GB", 2097152.0*32*10},
    };
    return v;
}

// work for draw scenes that is "pixels of coverage" is left at 0 in the table and not reported.

// ---- constants block (b0), 24 floats ----
struct Globals { float tint[4]; float xf[16]; float params[4]; };

inline Globals make_globals(const Scene& s) {
    Globals g; memset(&g, 0, sizeof g);
    memcpy(g.tint, s.tint, sizeof g.tint);
    float c = 0.8660254f, sn = 0.5f;           // 30 degrees
    float id[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    memcpy(g.xf, id, sizeof id);
    if (s.xform) { g.xf[0] = c; g.xf[1] = -sn; g.xf[4] = sn; g.xf[5] = c; }
    g.params[0] = s.kind == K_COMPUTE ? (float)(s.cs2 ? s.n : s.n) : s.alu_iters;
    g.params[1] = 2.0f;                         // saxpy a
    if (s.kind == K_COMPUTE && s.cs2) g.params[1] = (float)(s.n / 1024);   // reduce: group count
    return g;
}

struct Vtx { float pos[4]; float col[4]; };

inline std::vector<Vtx> make_vertices(VData d) {
    std::vector<Vtx> v;
    auto push = [&](float x, float y, float z, float r, float g, float b, float a) {
        Vtx t = {{x, y, z, 1}, {r, g, b, a}}; v.push_back(t);
    };
    if (d == VD_HEX) {
        const float cols[6][3] = {{1,0,0},{1,1,0},{0,1,0},{0,1,1},{0,0,1},{1,0,1}};
        for (int i = 0; i < 6; i++) {
            int j = (i + 1) % 6;
            float a0 = i * 3.14159265f / 3, a1 = j * 3.14159265f / 3;
            push(0, 0, 0.5f, 1, 1, 1, 1);
            push(0.7f * 0.5625f * cosf(a0), 0.7f * sinf(a0), 0.5f, cols[i][0], cols[i][1], cols[i][2], 1);
            push(0.7f * 0.5625f * cosf(a1), 0.7f * sinf(a1), 0.5f, cols[j][0], cols[j][1], cols[j][2], 1);
        }
    } else if (d == VD_DEPTH) {
        // C: tilted quad crossing the others, A: far, B: near; drawn in this order
        auto quad = [&](float x0, float y0, float x1, float y1, float zl0, float zl1, float r, float g, float b) {
            push(x0, y0, zl0, r, g, b, 1); push(x1, y0, zl1, r, g, b, 1); push(x1, y1, zl1, r, g, b, 1);
            push(x0, y0, zl0, r, g, b, 1); push(x1, y1, zl1, r, g, b, 1); push(x0, y1, zl0, r, g, b, 1);
        };
        quad(-0.8f, -0.6f, 0.8f, 0.6f, 0.2f, 0.9f, 0.2f, 0.9f, 0.3f);   // tilted
        quad(-0.6f, -0.8f, 0.4f, 0.4f, 0.7f, 0.7f, 0.9f, 0.2f, 0.2f);   // far
        quad(-0.2f, -0.4f, 0.7f, 0.8f, 0.5f, 0.5f, 0.2f, 0.3f, 0.9f);   // near
    } else if (d == VD_QUAD) {
        float x = 0.8f, y = 0.8f;
        auto pv = [&](float px, float py, float u, float w) { push(px, py, 0.5f, u, w, 0, 1); };
        pv(-x, y, 0, 0); pv(x, y, 1, 0); pv(x, -y, 1, 1);
        pv(-x, y, 0, 0); pv(x, -y, 1, 1); pv(-x, -y, 0, 1);
    }
    return v;
}

inline std::vector<uint32_t> make_texture(int& w, int& h) {
    w = h = 64;
    std::vector<uint32_t> t(w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint32_t r, g, b;
        if (((x / 8) + (y / 8)) & 1) { r = g = b = 255; }
        else { r = (uint32_t)(x * 4); g = (uint32_t)(y * 4); b = 128; }
        t[y * w + x] = r | (g << 8) | (b << 16) | (255u << 24);
    }
    return t;
}

// compute inputs (small integers: exact in fp32, so results are bit-identical everywhere)
inline std::vector<float> make_f0(uint32_t n) { std::vector<float> v(n); for (uint32_t i = 0; i < n; i++) v[i] = (float)((i * 7u + 3u) & 0xffffu); return v; }
inline std::vector<float> make_f1(uint32_t n) { std::vector<float> v(n); for (uint32_t i = 0; i < n; i++) v[i] = (float)((i * 13u + 5u) & 0xfffu); return v; }
inline std::vector<uint32_t> make_u(uint32_t n) { std::vector<uint32_t> v(n); for (uint32_t i = 0; i < n; i++) v[i] = (i * 7u + 3u) & 0xffffu; return v; }
inline std::vector<uint32_t> make_v4(uint32_t n) { std::vector<uint32_t> v((size_t)n * 4); for (size_t i = 0; i < v.size(); i++) v[i] = (uint32_t)(i * 2654435761u); return v; }

inline uint64_t fnv1a(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

inline double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (v.size() - 1) + 0.5);
    return v[i];
}

// the compute scenes' clear colour is irrelevant; render scenes clear to this
static const float CLEARCOL[4] = {0.1f, 0.1f, 0.15f, 1.0f};
static const float CLEAR_SCENE[4] = {0.25f, 0.5f, 0.75f, 1.0f};

// CPU-computed expected hash for compute scenes (0 = no CPU reference). Inputs are
// small integers, so fp32 results are exact and identical on every implementation.
inline uint64_t expected_hash(const Scene& s) {
    if (s.kind != K_COMPUTE) return 0;
    std::string c = s.cs1;
    uint32_t n = s.n;
    if (c == "cs_saxpy") {
        auto a = make_f0(n), b = make_f1(n);
        for (uint32_t i = 0; i < n; i++) a[i] = 2.0f * a[i] + b[i];
        return fnv1a(a.data(), (size_t)n * 4);
    }
    if (c == "cs_reduce1") {
        auto a = make_u(n);
        uint32_t ng = n / 1024;
        std::vector<uint32_t> o(ng + 1, 0);
        uint32_t tot = 0;
        for (uint32_t g = 0; g < ng; g++) { uint32_t t = 0; for (uint32_t k = 0; k < 1024; k++) t += a[g * 1024 + k]; o[g] = t; tot += t; }
        o[ng] = tot;
        return fnv1a(o.data(), o.size() * 4);
    }
    auto v = make_v4(n);
    return fnv1a(v.data(), v.size() * 4);
}

struct Result {
    std::string name, api, device, error;
    int frames = 0, w = 0, h = 0, inflight = 0;
    double gpu_med = 0, gpu_p95 = 0, cpu_med = 0, cpu_p95 = 0, wall_med = 0;
    uint64_t hash = 0;
    std::string unit; double work = 0;
    bool ok = true;
    uint64_t expect = 0;     // CPU reference hash, 0 if none
};

inline std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += c; } else if ((unsigned char)c < 32) o += ' '; else o += c; }
    return o;
}

inline std::string to_json(const Result& r) {
    char b[1024];
    snprintf(b, sizeof b,
        "{\"name\":\"%s\",\"api\":\"%s\",\"device\":\"%s\",\"frames\":%d,\"inflight\":%d,\"w\":%d,\"h\":%d,"
        "\"gpu_ms_median\":%.4f,\"gpu_ms_p95\":%.4f,\"cpu_ms_median\":%.4f,\"cpu_ms_p95\":%.4f,\"wall_ms_median\":%.4f,"
        "\"hash\":\"%016llx\",\"expect\":\"%016llx\",\"unit\":\"%s\",\"work\":%.1f,\"ok\":%s,\"error\":\"%s\"}",
        r.name.c_str(), r.api.c_str(), jesc(r.device).c_str(), r.frames, r.inflight, r.w, r.h,
        r.gpu_med, r.gpu_p95, r.cpu_med, r.cpu_p95, r.wall_med,
        (unsigned long long)r.hash, (unsigned long long)r.expect, r.unit.c_str(), r.work, r.ok ? "true" : "false", jesc(r.error).c_str());
    return b;
}

inline void write_ppm(const std::string& path, const uint8_t* rgba, int w, int h) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(w * 3);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) { row[x*3] = rgba[(y*w+x)*4]; row[x*3+1] = rgba[(y*w+x)*4+1]; row[x*3+2] = rgba[(y*w+x)*4+2]; }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
}

struct Opts {
    std::string filter, out, dump, shaders;
    int frames = 0, warmup = 3;
    int inflight = 0;               // d3d12: --inflight N = N frames in flight (N allocators / lists, no per-frame wait, no per-frame timestamps); 0 = submit + wait per frame
    bool list = false;
    std::string adapter = "warp";   // d3d12: warp | hw | index
};

inline bool scene_selected(const Opts& o, const char* name) {
    if (o.filter.empty()) return true;
    size_t p = 0;
    while (p <= o.filter.size()) {
        size_t q = o.filter.find(',', p); if (q == std::string::npos) q = o.filter.size();
        std::string t = o.filter.substr(p, q - p);
        if (!t.empty() && strstr(name, t.c_str())) return true;
        p = q + 1;
    }
    return false;
}

inline Opts parse_args(int argc, char** argv) {
    Opts o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--scene") o.filter = next();
        else if (a == "--out") o.out = next();
        else if (a == "--dump") o.dump = next();
        else if (a == "--shaders") o.shaders = next();
        else if (a == "--frames") o.frames = atoi(next().c_str());
        else if (a == "--warmup") o.warmup = atoi(next().c_str());
        else if (a == "--adapter") o.adapter = next();
        else if (a == "--inflight") o.inflight = atoi(next().c_str());
        else if (a == "--list") o.list = true;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); exit(2); }
    }
    return o;
}

} // namespace gb
