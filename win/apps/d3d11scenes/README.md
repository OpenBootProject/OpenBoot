# d3d11scenes

Offscreen D3D11 scene suite for the Apple M5 Pro GPU driver (D3D11On12 on agxumd). 64x64 RGBA8 targets, deterministic, compared with WARP pictures (same .rgba reference format and hard/edge rule as win/apps/d3d12tri/d3d12scenes).

Scenes: clear, tri_vc (vertex colours), cbuf (constant buffer transform, UpdateSubresource between draws), texquad (4x4 point), texquad_lin (2x2 linear), blend (alpha), depth (D32 LESS), cs_sbuf (CS writes a structured UAV buffer, CPU check), copy_roundtrip (UpdateSubresource full + box, CopyResource, readback, exact check), staging_map (Map WRITE on STAGING, CopyResource, Map READ, exact check), map_dynamic (WRITE_DISCARD vertex + constant buffer).

Shaders are fxc SM5 DXBC on purpose (shaders/*.hlsl, `gen_shaders.sh` -> dxbc_shaders.h): D3D11On12 hands the DXBC to the UMD, which converts it with dxilconv.

    d3d11scenes.exe --adapter warp --dump DIR [scene ...]    write references (build-vm)
    d3d11scenes.exe --adapter ours --ref DIR [scene ...]     VendorId 0x100473c; exit 0 only when all pass; PPM per scene in --outdir
    d3d11scenes.exe --adapter warp --ref DIR                 WARP against its own references
    --adapter N picks an index; --list-scenes

Build and references: `scenes.sh OUTDIR` (build-vm, x64 + arm64, WARP refs from x64). Prints D3D11CreateDevice HRESULT and feature level first.
