# gpubench

Our own GPU test and benchmark suite. The same scenes run on Windows (D3D12: our driver on the M5, WARP on
build-vm as the reference) and on macOS (Metal on the same M5 later), and a script compares performance and
correctness. Everything here is written from scratch (no engine); the only third-party code is the two tools
listed under Licences, neither is linked into the apps.

## How it fits together

```
shaders/gpubench.hlsl ──dxc -T *_6_0──────────► prebuilt/dxil/<entry>.dxil ──► gpubench_d3d12.exe  (Windows, x64 and arm64)
        (written once)  └─dxc -spirv──► prebuilt/spv/<entry>.spv ──SPIRV-Cross──► prebuilt/msl/<entry>.msl ──► gpubench_metal (macOS)
src/common.h   scene table, deterministic test data, hash, statistics, JSON (shared by both hosts)
src/d3d12bench.cpp   plain D3D12 host        src/metalbench.mm   Metal host
compare.py     table of ratios + pixel check
```

Shader conversion for Metal: **fallback path** (HLSL -> SPIR-V -> MSL with SPIRV-Cross). Apple's Metal Shader
Converter is not installed on the M1 and is a login-gated download; the M1 has only the command-line tools (no
`metal` compiler either), so MSL is compiled at run time with `newLibraryWithSource`. Binding convention that
makes both paths agree: `register(bN/tN/uN/sN)` numbers are unique across classes (b0 globals, b1 per-draw
constants, t2 texture, s3 sampler, t4 / u5 / t6 buffers); on D3D12 they are root parameters, on Metal SPIRV-Cross
turns the binding number into the Metal buffer/texture/sampler index (`--msl-decoration-binding`). Vertices
are fetched from a StructuredBuffer with `SV_VertexID` (vertex pulling), so no input layout / vertex descriptor
differs between the APIs. If Metal Shader Converter becomes available, only the shader build step changes.

## Scenes (`--list`)

| scene | what | RT | frames | work (for rates) |
|---|---|---|---|---|
| clear | 50 full clears per frame | 1280x720 | 120 | GB written |
| clear_4k | 20 clears | 3840x2160 | 60 | GB |
| triangle | one triangle, CBV colour | 1280x720 | 120 | |
| triangle_4k | same | 3840x2160 | 60 | |
| vertex_colors | 6-triangle fan, per-vertex colours | 1280x720 | 120 | |
| cbv_transform | same fan, 4x4 transform + tint from the CBV | 1280x720 | 120 | |
| depth | 3 intersecting quads, D32_FLOAT, LESS | 1280x720 | 120 | |
| tex_point / tex_linear | 64x64 RGBA8 checker+gradient texture magnified, point / linear sampler | 1280x720 | 120 | |
| many_draws_10k | 10000 draws of one small triangle (per-draw root constants / setBytes) | 1280x720 | 60 | Gdraw |
| fillrate_1080p / _4k | full-screen triangle x16 / x8 instances, additive blend (so tile-based GPUs cannot cull the overdraw) | 1080p / 4K | 60 / 30 | Gpix |
| alu_1080p | 128 sin/cos/mad iterations per pixel | 1920x1080 | 30 | Giter |
| compute_saxpy | out = 2*x + y, 4M floats, 10 dispatches per frame | | 30 | GB |
| compute_reduce | two-pass uint sum with groupshared + barriers, 8M elements | | 30 | GB |
| compute_copy | uint4 copy, 32 MB, 10 dispatches per frame | | 30 | GB |

Each scene: 3 warm-up frames (`--warmup`), then `frames` measured frames (`--frames N` overrides), one command
buffer per frame, waited for. The final render target (or output buffer) is read back once after the last frame.

## JSON (one line per scene)

`name, api ("d3d12"|"metal"), device, frames, w, h, gpu_ms_median, gpu_ms_p95, cpu_ms_median, cpu_ms_p95,
wall_ms_median, hash, expect, unit, work, ok, error`

* `gpu_ms`: D3D12 timestamp queries at the start and end of the frame's command list; Metal
  `GPUEndTime - GPUStartTime` of the frame's command buffer.
* `cpu_ms`: CPU time to record and submit the frame (no waiting); `wall_ms`: record + submit + wait.
* `--inflight N` (d3d12 only, `inflight` in the JSON): N command allocators / lists in a ring and a fence value per frame, the CPU waits only for the frame that last used the slot (a real app's 2-3 frames in flight). No per-frame timestamps (`gpu_ms` 0). `wall_ms` = median interval between successive ExecuteCommandLists returns (the steady-state frame time at that depth); stderr also prints frames / total time including the drain. Hash as before.
* `hash`: FNV-1a 64 of the final RGBA8 image (rows unpadded, row 0 = top) or of the compute output buffer.
* `expect`: CPU-computed hash for the compute scenes (inputs are small integers, so fp32 results are exact);
  `ok` is false when the output differs from it. Render scenes have no CPU reference; the WARP reference is it.
* `--dump DIR` writes `<scene>.ppm` for render scenes.
* Caveat for the numbers: Apple GPUs clear/shade tiles on chip, so `clear` and opaque overdraw can look far
  cheaper than on an immediate-mode GPU; this is a real difference, not a bug.

## Build and run

Windows (on build-vm; EWDK on E:, `C:\tools\ewdk-env.cmd`):
```
build-shaders.cmd          :: only after editing shaders/ (needs a DXC release with SPIR-V: C:\gpubench\tools\dxc\bin\x64\dxc.exe,
                           :: v1.9.2609 from the DirectXShaderCompiler releases; the SDK's dxc.exe has no SPIR-V codegen)
build-win.cmd x64          :: out\x64\gpubench_d3d12.exe + out\x64\dxil\   (arm64 for the M5: build-win.cmd arm64)
out\x64\gpubench_d3d12.exe --adapter warp --out ref\warp.jsonl --dump ref\warp-dump
```
`--adapter warp|hw|<index>` (default warp; `hw` = first non-software adapter, i.e. our driver on the M5).
`--scene a,b` (substring filter), `--shaders DIR`, `--list`. Source is at `C:\gpubench\gpubench` on build-vm
(copied by tar over ssh; the repo copy is the master).

macOS (command-line tools are enough; no cmake, no Xcode):
```
./build-mac.sh            # builds SPIRV-Cross once (clang++), prebuilt/spv -> build/msl, then build/gpubench_metal
build/gpubench_metal --out m1.jsonl --dump m1-dump
```
On the M1 the tree is `~/gpubench/gpubench` (built there, smoke test only).

Compare:
```
python3 compare.py ref/warp.jsonl m5-d3d12.jsonl --ref-dump WARPDUMPS --test-dump M5DUMPS
python3 compare.py m5-metal.jsonl m5-d3d12.jsonl ...          # macOS as the reference for speed
```
Output per scene: GPU ms of both sides, ratio test/ref (above 1 = test slower), rates in G<unit>/s, CPU ratio, and
the check: `HASH=` identical, `PIX ok max d, p% > tol` (rasteriser rounding differs; default tolerance 3/255, fail
above 0.5 % of pixels), `PIX BAD`, or for compute `CPU ok/BAD`. Exit code 1 if anything is BAD or failed.

Tolerance class `unorm8 +-1`: triangle, triangle_4k, vertex_colors, cbv_transform and depth hash differently on WARP
and on exact-conversion implementations (M1 Metal, our driver) only because WARP rounds `float32(c*255)` to nearest
even (0.9f -> 230, 0.3f -> 76) while the exact value gives 229 / 77; a few interpolated pixels differ by 1 as well.
Max per-channel difference is 1 on every pixel. Without dumps compare.py prints "hash differs, tolerance class
unorm8 +-1" for them; `--alt-ref ref/m1.jsonl` reports `HASH=` when our hash equals the Metal one. With dumps the
normal `PIX` check (tolerance 3) applies.

## Reference results kept in the repo

`ref/warp.jsonl` (WARP, x64 exe on build-vm) and `ref/m1.jsonl` (M1 Pro, smoke test). The image dumps are
209 MB and are not in git: `./scratch/gpubench-ref/warp-dump`, `./scratch/gpubench-ref/m1-dump` on the dev host, and
`C:\gpubench\gpubench\ref\warp-dump` on build-vm; regenerate with the command above.
State at creation: WARP vs M1 Metal: identical hash on clear, tex_point, many_draws, fillrate and all three
compute scenes; every other scene within 2/255 on 0.000 % of pixels (the hashes differ only in rounding).

## Not covered yet

Vertex input layouts (vertex pulling only), MSAA, mip chains and anisotropy, constant-buffer descriptor tables,
indirect draws, multiple queues, geometry/tessellation, wave intrinsics (SM 6.0 only), 16-bit types, resource
upload speed, and Metal 4 specific paths. Metal timings use the shared-storage buffers of Apple silicon (no
managed copies). Scenes touching the driver bring-up list in M2-PREP (section 31 was not yet written when this
was made) can be added to `src/common.h` plus one HLSL entry.

## Licences

* Our code (this directory): same licence as the repository.
* DirectXShaderCompiler v1.9.2609 (build-time tool on build-vm, not distributed): University of Illinois/NCSA
  (LLVM) licence, a permissive BSD-style licence.
* SPIRV-Cross (build-time tool, built on the macOS machine, not distributed or linked): Apache-2.0.
* No other third-party code. D3D12 / Metal are system APIs.

## macOS vs ours (M5 Pro, 2026-11-24)

Ours = agx-int-024 (KMD 1.4.94.0), ref/m5-ours-024.jsonl; macOS Metal on the same M5 Pro, ref/m5-metal.jsonl (default frame counts and sizes, prebuilt/msl shaders compiled at run time). Compare wall and cpu, not gpu_ms: on Windows gpu_ms is CPU-side QPC at the ExecuteCommandLists boundaries. On the ours side cpu is about equal to wall (the CPU waits per frame); Metal cpu is record+submit only. Per-frame wall is dominated by a fixed ~4 ms floor in ours (triangle 4.3 ms vs 0.26 ms), so the gap is per-frame submit/fence latency, not GPU throughput. Hashes: identical on all comparable scenes except alu_1080p (sin/cos precision; differs from WARP too).

|scene|ours wall ms|metal wall ms|ours/metal|ours cpu ms|metal cpu ms|ours fps|metal fps|
|---|---|---|---|---|---|---|---|
|clear|4.260|1.822|2.3x|4.258|0.340|235|549|
|clear_4k|8.020|0.710|11.3x|8.019|0.082|125|1409|
|triangle|4.311|0.256|16.9x|4.308|0.005|232|3914|
|triangle_4k|7.690|0.254|30.3x|7.688|0.005|130|3939|
|vertex_colors|4.323|0.197|21.9x|4.321|0.005|231|5066|
|cbv_transform|4.497|0.188|23.9x|4.490|0.005|222|5322|
|depth|4.562|0.190|24.0x|4.558|0.006|219|5271|
|tex_point|8.396|0.254|33.1x|8.392|0.005|119|3939|
|tex_linear|8.398|0.188|44.6x|8.391|0.005|119|5316|
|many_draws_10k|refused (0x887a0005)|1.155|-|-|0.414|-|866|
|fillrate_1080p|6.013|0.358|16.8x|6.010|0.005|166|2796|
|fillrate_4k|10.370|0.556|18.7x|10.368|0.005|96|1800|
|alu_1080p|7.274|1.842|3.9x|7.271|0.022|137|543|
|compute_saxpy|42.191|2.651|15.9x|42.188|0.013|24|377|
|compute_reduce|57.339|1.407|40.7x|57.334|0.018|17|711|
|compute_copy|55.962|2.604|21.5x|55.958|0.013|18|384|

Metal System Trace of fillrate_1080p: ./scratch/gpubench-ref/mst-fillrate.trace (also ~/gpubench-bm on the M5 macOS).
