vs_cbuffer.cso, ps_textured.cso: dxc output of tools/dxilfe/shaders/{vs_cbuffer,ps_textured}.hlsl of a development stream (the containers the compiler branch's byte-equality tests use).
The reference program / record bytes (X.code.bin, X.rec.bin) are produced by tools/agx3c/native/ref_all.py (Python + black box path) and are NOT committed: they contain captured bytes.
Point AGX3C_REF_DIR at a directory holding them (m2_vs, m2_ps, vs_cbuffer, ps_textured); without it the compare tests SKIP.
Captured bytes (the macOS capture headers that some agxumd and agxkmd host tests would compare against) are not part of the public tree: those tests are left out or skipped, and contributors capture their own.
{dwm_vs,quad_vs}.ddi.dxil: bare DXIL programs from dxilconv ConvertInDriver (the D3D11On12 / DDI path: no semantic names, _in<k> / _out<k>) of tools/dxbcfe/shaders/{dwm_vs,quad_vs}.hlsl compiled by fxc vs_5_0.
{dwm_vs,quad_vs}.conv.dxil: the same shaders through IDxbcConverter::Convert (DXIL containers with named signatures).  Made on build-vm by tools/dxbcfe/run.sh.
