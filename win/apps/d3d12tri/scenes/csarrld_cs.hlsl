// d3d12scenes csarrld = gate e of CAPTURE-G-COMPILER.md section 15 (section 16: the UMD Texture2DArray view): the array-texture clamp words (compiler with AGX3C_ARRAY_CLAMP=1, agx3_binding.h AGX3_CS_ARR_XWORD 0xffff / AGX3_CS_ARR_LAYER_MAX 2047).
// t0 = a Texture2DArray<float4> of 4 layers, 8 x 8, R32G32B32A32_FLOAT, texel (x, y, layer) = float4(x, y, layer, 1). One thread per probe:
// probe k reads Load(int4(3, 5, L[k], 0)); D3D12 (and WARP) return 0 for a layer outside 0..3.
// Expected o[k]: L = 0, 1, 3 -> (3, 5, L, 1); L = 4, 2047, 2048, 65535, 70000, 0x7fffffff, -1 (0xffffffff) -> (0, 0, 0, 0).
// A pass proves: the umin / x-replacement sequence with the two words, and that x = 0xffff makes the hardware return 0. A failure at L = 4 alone is the hardware's own
// bounds check on the texture's layer count (not the words); a failure at 2048 / 65535 / 70000 says the words are not what Apple's driver writes.
Texture2DArray<float4> t : register(t0);
RWStructuredBuffer<float4> o : register(u0);
ByteAddressBuffer l : register(t1);     // the 10 probe layers L[k], written by the scene: 0, 1, 3, 4, 2047, 2048, 65535, 70000, 0x7fffffff, 0xffffffff
[numthreads(16,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
   if (id.x < 10)
      o[id.x] = t.Load(int4(3, 5, (int)l.Load(4 * id.x), 0));
}
