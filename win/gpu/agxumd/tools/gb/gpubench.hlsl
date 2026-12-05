// gpubench shaders: written once in HLSL, compiled to DXIL (dxc) for D3D12 and,
// via SPIR-V + SPIRV-Cross, to MSL for Metal.  SM 6.0, no wave ops, no 16-bit types.
// Register numbers are unique across register classes because the SPIR-V path maps
// "register(xN)" to binding N and the MSL path uses that binding as the Metal index:
//   b0  Globals  (constant buffer, all scenes)
//   b1  Draw     (4 dwords, per-draw constants: D3D12 root constants / Metal setBytes)
//   t2  Texture2D, s3 sampler
//   t4  StructuredBuffer (vertices / compute input 0)
//   u5  RWStructuredBuffer (compute output)
//   t6  StructuredBuffer (compute input 1)

cbuffer Globals : register(b0) {
    float4 tint;
    float4 xf0, xf1, xf2, xf3;   // rows of a 4x4 transform
    float4 params;               // x = ALU iterations / element count, y = a (saxpy) / group count (reduce)
};
cbuffer Draw : register(b1) { uint drawIndex; uint3 drawPad; };

struct Vtx { float4 pos; float4 col; };
StructuredBuffer<Vtx> verts : register(t4);
Texture2D<float4> tex0 : register(t2);
SamplerState smp0 : register(s3);

struct VSOut {
    float4 pos : SV_Position;
    float4 col : TEXCOORD0;
    float2 uv  : TEXCOORD1;
    nointerpolation uint inst : TEXCOORD2;
};

VSOut vs_tri(uint vid : SV_VertexID) {
    float2 p[3] = { float2(-0.7, -0.7), float2(0.0, 0.7), float2(0.7, -0.7) };
    VSOut o;
    o.pos = float4(p[vid], 0.5, 1.0);
    o.col = tint;
    o.uv = float2(0, 0);
    o.inst = 0;
    return o;
}

VSOut vs_vtx(uint vid : SV_VertexID) {
    Vtx v = verts[vid];
    VSOut o;
    o.pos = v.pos;
    o.col = v.col;
    o.uv = v.col.xy;
    o.inst = 0;
    return o;
}

VSOut vs_xf(uint vid : SV_VertexID) {
    Vtx v = verts[vid];
    VSOut o;
    o.pos = float4(dot(xf0, v.pos), dot(xf1, v.pos), dot(xf2, v.pos), dot(xf3, v.pos));
    o.col = v.col * tint;
    o.uv = v.col.xy;
    o.inst = 0;
    return o;
}

// 100x100 grid of tiny triangles, one Draw call each.
VSOut vs_draw(uint vid : SV_VertexID) {
    float2 p[3] = { float2(-0.007, -0.007), float2(0.0, 0.007), float2(0.007, -0.007) };
    uint cx = drawIndex % 100u, cy = drawIndex / 100u;
    float2 c = float2((cx + 0.5) * 0.02 - 1.0, (cy + 0.5) * 0.02 - 1.0);
    uint h = drawIndex * 2654435761u;
    VSOut o;
    o.pos = float4(c + p[vid], 0.5, 1.0);
    o.col = float4(((h >> 8) & 255u) / 255.0, ((h >> 16) & 255u) / 255.0, ((h >> 24) & 255u) / 255.0, 1.0);
    o.uv = float2(0, 0);
    o.inst = 0;
    return o;
}

// Full-screen triangle, instanced (overdraw) ; uv 0..1 over the screen.
VSOut vs_fill(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    VSOut o;
    o.pos = float4(p[vid], 0.5, 1.0);
    o.col = float4(0, 0, 0, 1);
    o.uv = float2((p[vid].x + 1.0) * 0.5, (1.0 - p[vid].y) * 0.5);
    o.inst = iid;
    return o;
}

float4 ps_col(VSOut i) : SV_Target { return i.col; }

float4 ps_tex(VSOut i) : SV_Target { return tex0.Sample(smp0, i.uv); }

float4 ps_fill(VSOut i) : SV_Target {
    float k = (float)i.inst;
    return float4(frac(k * 0.137) * 0.06, frac(k * 0.291) * 0.06, frac(k * 0.531) * 0.06, 0.0);
}

float4 ps_alu(VSOut i) : SV_Target {
    float v = i.uv.x, w = i.uv.y;
    int n = (int)params.x;
    for (int k = 0; k < n; k++) {
        v = v * 0.97 + sin(w + k * 0.05) * 0.03;
        w = w * 0.97 + cos(v + k * 0.07) * 0.03;
    }
    return float4(saturate(v * 2.0), saturate(w * 2.0), 0.5, 1.0);
}

// ---- compute ----
StructuredBuffer<float> inF0 : register(t4);
StructuredBuffer<float> inF1 : register(t6);
RWStructuredBuffer<float> outF : register(u5);
[numthreads(256, 1, 1)]
void cs_saxpy(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)params.x) outF[id.x] = params.y * inF0[id.x] + inF1[id.x];
}

StructuredBuffer<uint> inU : register(t4);
RWStructuredBuffer<uint> outU : register(u5);
groupshared uint sh[256];
// 1024 elements per group -> one partial sum per group.
[numthreads(256, 1, 1)]
void cs_reduce1(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint base = gid.x * 1024u + tid.x;
    uint s = inU[base] + inU[base + 256u] + inU[base + 512u] + inU[base + 768u];
    sh[tid.x] = s;
    GroupMemoryBarrierWithGroupSync();
    for (uint st = 128u; st > 0u; st >>= 1) {
        if (tid.x < st) sh[tid.x] += sh[tid.x + st];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u) outU[gid.x] = sh[0];
}
// one group sums the partials, result goes to outU[group count].
[numthreads(256, 1, 1)]
void cs_reduce2(uint3 tid : SV_GroupThreadID) {
    uint ng = (uint)params.y;
    uint s = 0u;
    for (uint k = tid.x; k < ng; k += 256u) s += outU[k];
    sh[tid.x] = s;
    GroupMemoryBarrierWithGroupSync();
    for (uint st = 128u; st > 0u; st >>= 1) {
        if (tid.x < st) sh[tid.x] += sh[tid.x + st];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u) outU[ng] = sh[0];
}

StructuredBuffer<uint4> inV : register(t4);
RWStructuredBuffer<uint4> outV : register(u5);
[numthreads(256, 1, 1)]
void cs_copy(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)params.x) outV[id.x] = inV[id.x];
}
