# agxdxil: DXIL input for our shader compiler (item 2 of the third list)

Host chain, run end to end on 2026-11-22 (nothing of it ran on hardware; no byte sent to the stick):

```
HLSL --dxc 1.9.2609 (-Od)--> DXBC container + DXIL part (signed) --dxil-spirv--> SPIR-V 1.6 --spvnorm.py--> SPIR-V
     --agx3c (Mesa spirv_to_nir -> NIR -> back end) + black-box assembler--> shader code record (.rec.bin)
     --dxil_cache.py--> shader cache AGXSHC01 keyed by FNV-1a 64 of the REAL container bytes
     --tests/agxumd_host: make bridge_dxil--> bridge container ub_tri3 (id 503)
```

Files: `fetch_build.sh` (downloads dxc + cmake, builds dxil-spirv, all under ./scratch/agxdxil-build), `dxil2rec.py` (the chain up to the records, writes
`./scratch/agxdxil-build/out/report.json`), `spvnorm.py`, `dxil_cache.py`, `hlsl/tri_vs.hlsl`, `hlsl/tri_ps.hlsl`. Test: `tests/agxumd_host/test_bridge_dxil.c`.
Run: `tools/agxdxil/fetch_build.sh; python3 -I tools/agxdxil/dxil2rec.py; make -C tests/agxumd_host bridge_dxil BRIDGE_DIR=<dir>`.
Everything skips visibly when ./scratch/agxdxil-build/out is absent.

## 1. Result

| stage | container | FNV-1a 64 (cache key) | record vs the GLSL path (./scratch/agxgen/s2/s2_r6_both_own.{vs,fs}.rec.bin) |
|---|---|---|---|
| pixel (`return col.bgra`) | 3048 bytes, parts SFI0 ISG1 OSG1 PSV0 STAT HASH DXIL | 4cffd7d70456775c | byte-identical (sha256 bf79cb99...), also equals ./scratch/agx3c-build/s2/pair_fs.fs.rec.bin |
| vertex (`pos.xy*pos.z`, colour passes) | 3264 bytes, same parts | 4416e074406ceb84 | byte-identical (sha256 d5ce74c8...), also equals pair_vs.vs.rec.bin |

The container is deterministic (same bytes on a rerun). `ub_tri3.rpl` (500008 bytes, crc 10a6cd13) is byte-identical to `ub_tri0.rpl`, so the expected-pixel
files are those of s2_r6_both_own (the test also checks the staged memory of the container against the set byte for byte, shader records included).

Why `-Od`: with the default optimisation DXC canonicalises `pos.xy * pos.z` to `z * x` (dxil-spirv prints `POSITION.z * POSITION.x`), and the back end keeps operand order, so the
two `op3312` of the vertex body come out with the sources swapped; that record (sha256 162fb21c...) is NOT identical (first differing byte 170 of the record = the two commuted multiplies,
every other byte equal). Same value for every input (IEEE multiply commutes), but a form no hardware run has seen. With `-Od` the order is x*z and the bytes are identical.
The pixel shader is the same record under both settings (the containers differ, only in HASH).

## 2. What the back end assumed of glslang output, and what was done (nothing weakened for the GLSL path)

The seam: `tools/agx3c/frag/compile.py` `compile_fragment` and `vertex.py` `compile_vertex` call `glsl_to_spv` / `glsl_vertex_to_spv`, then run `agx3c fragment|vertex FILE.spv`.
`dxil2rec.py` runs the compiler in a child interpreter and replaces those two functions there (compiler files untouched, ~/the generator tree read only); the GLSL
reference source is still passed as `src`, used only as the oracle of the compiler's own checks (interpreter vs GLSL evaluator for the vertex host check) and for the listing header.

| assumption | dxil-spirv output | handling |
|---|---|---|
| entry point `main` (hard-coded in be/agx3c_frag.c) | entry name = HLSL entry | `dxc -E main` |
| SPIR-V version / memory model | 1.6, `OpCapability VulkanMemoryModel`, `OpMemoryModel Logical Vulkan` | accepted by Mesa spirv_to_nir unchanged |
| user varying locations count from 0 (vertex ABI `Base.abi_out`: location 0 = the captured colour block) | location = signature register: COLOR0 is `Location 1` in both stages (SV_Position owns register 0 of the pixel input) | `spvnorm.py` renumbers user Output (vertex) / Input (fragment) Locations densely; without it the vertex stage is refused ("vertex output varying component 0 is not exported by the base capture's output block", measured). Fragment: the record is identical either way, only the json `location` of the varyings differs (1 vs 0) |
| vertex input locations = vertex buffer offset / 0x10 (pos 0, col 1, uv 2) | POSITION 0, COLOR 1 | none needed here; in general `dxil-spirv --vertex-input SEMANTIC LOCATION` |
| position as `gl_Position` | plain `BuiltIn Position` output variable | `nir_split_per_member_structs` is a no-op; fine |
| vec4 loads / stores | one `OpAccessChain` + load/store per component, unused `FragCoord` input | NIR scalarises / DCEs; identical output |
| uniform layout | not exercised: neither shader reads a constant buffer | NOT derived. The vertex path refuses UBOs anyway (Q27.1); for the pixel path the descriptor model dxil-spirv emits (descriptor set / binding, bindless, push constants via `--root-constant`) has no counterpart in the back end today |

Where the vertex path stops (for DXIL as for GLSL, the limit is the back end's, not dxil-spirv's): the vertex program is body code between a captured fetch template and a captured output block
(docs/VERTEX.md): attributes at offsets 0 / 0x10 / 0x20 with stride 0x30, user varyings location 0 (colour) and 1 (uv) only, no constant buffer (Q27.1), texture, control flow, vertex / instance
id, point size, buffer writes. Any HLSL vertex shader outside that (a cbuffer matrix is the obvious next one) stops in the compiler with its usual refusal, not in dxil-spirv.
DXBC SM5 input is not tried (dxil-spirv 34f0ff84 contains dxbc-spirv for it; unverified here).

Byte sources of THIS shader pair (from the compiler's own json, tools/agxdxil output `rec/*.json`):
* pixel: 17 instructions, all assembled by the black box (0 own-encoder, 0 verbatim: the own encoder can emit 1 of the 17 at the black box length); record header, preamble block and padding (168 bytes) are the captured template.
* vertex: 23 instructions: 8 captured verbatim (the `op612` copies of the output block, 60 bytes, E21.1: the black box drops the token field), 15 by the black box (fetch template text 4, body 2, `uvst` 8, `end` 1); record header 136 bytes captured template.

## 3. Feasibility on Windows ARM64 (facts with sources)

Run on the build VM (`ssh build-vm`, EWDK `x86_arm64` cross toolchain, MSVC 19.50.35724; no cmake / ninja on the VM, so plain `cl` + `lib`; directory C:\build\agxdxil only; nothing installed):

* **dxil-spirv** (34f0ff845eb7f1ca76ca8df5d1593d6913f19e9c, 2026-11-20): all 85 sources of the static-library target `dxil-spirv-c-static` (list from `ninja -t commands` of the host build) compile with
  `cl /std:c++17 /O2 /MT /EHs- /GR-` for ARM64 with 0 errors (200 warnings, mostly C4003 macro arguments), `lib` makes a 45 MB archive; the object machine type is AA64 and `dxil_spv_parse_dxil_blob` is an external
  symbol. NOT linked into an executable and NOT run (the VM cannot run what it cross-builds here; no test was made). Its CMakeLists has an MSVC branch (`/MP /DNOMINMAX` ...) and no ARM64 special case; README line 62 says only DXC's own Windows build lacks CMake support.
  Dependencies of the library target: no LLVM (own bitcode reader: `bc/` MIT, `third_party/bc-decoder` MIT Baldur Karlsson), glslang `SpvBuilder` (BSD-3-Clause style, copied into third_party), SPIRV-Headers (headers only),
  dxbc-spirv (MIT, doitsujin) for DXBC SM4/5. SPIRV-Tools (Apache-2.0) and SPIRV-Cross (Apache-2.0) are linked only by the CLI / tests (CMakeLists line 146), not by the library. Needs the C++ runtime (static, `/MT`: libcpmt) but built without exceptions / RTTI.
* **Mesa pieces our back end uses**: the Linux build links libnir, libvtn (spirv_to_nir), libcompiler, libmesa_util (+ simd / clflush / blake3 / c11 helpers). 356 translation units in that set (234 NIR, rest spirv / util / c11 / blake3); source size nir 5.1 MB, spirv 1.1 MB,
  util 3.1 MB (headers + generated included in the 31 MB staged tree, of which 19 MB are generated files). Mesa commit 4b2e064a (27.0.0-devel). ARM64 Windows: Mesa's own Windows CI builds x64 only (`.gitlab-ci/windows/mesa_init_msvc.ps1`: `-arch=x64`); its BLAKE3 has a NEON file for aarch64.
  My attempt: those 352 usable files (the .S assembler files and threads_posix.c left out, blake3 portable + NEON in) compile with `cl /std:c11 /experimental:c11atomics /Zc:preprocessor` (C) and `/std:c++17` (4 C++ files) for ARM64 with 0 errors, using only
  `/DHAVE_STRUCT_TIMESPEC /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DHAVE_GFX_COMPUTE /DMESA_DEBUG=0`; `lib` gives a 17.9 MB archive, and linking all objects into a DLL with `/noentry libcmt libvcruntime libucrt kernel32 advapi32 synchronization.lib`
  succeeds (rc 0, 6.5 MB). Caveats: the file list and the generated headers come from the Linux configuration (a Windows meson configuration may pick other util files), compile + link only, nothing run, the back end `be/*.c` (9.8 kLOC C) was not compiled for Windows (it uses fork / unistd / sys/wait in `agx3c_main.c`, `agx3c_frag.c`, `agx3c_s4.c`, so the driver-side entry has to be separated from the CLI).
  Static library via meson: the existing `tools/agx3c/build-mesa.sh` already builds exactly these as `.a` targets; a Windows meson cross file for ARM64 is NOT tried (no meson on the VM).
  C runtime inside a UMD DLL: static CRT (`/MT`, as agxumd.dll today) plus `synchronization.lib` (WaitOnAddress, used by Mesa's futex layer) and the UCRT; Mesa allocates with malloc/ralloc and uses threads (c11 threads over Win32) only in the util layer.
* **Licences** (what a shipped driver must do): dxil-spirv MIT; its bundled glslang builder BSD-3-Clause (copyright notice + disclaimer); SPIRV-Headers MIT-style Khronos licence; bc-decoder MIT; dxbc-spirv MIT (all: keep copyright + permission notices in the distribution).
  Mesa: most files MIT (131 of the SPDX-tagged ones in the staged set), 14 `Apache-2.0 OR MIT`, 3 `Apache-2.0`, c11 threads `BSL-1.0`, BLAKE3 upstream CC0-1.0 or Apache-2.0 (README of src/util/blake3); 254 of the compiled .c files carry no SPDX tag and
  were NOT audited one by one (docs/license.rst: "individual files may have their own licenses"; the licenses/ directory also lists GPL-1.0-or-later, GPL-2.0-only, SGI-B-2.0, which I did not find on the compiled set but did not rule out). Apache-2.0 adds NOTICE / patent terms.
  DXC is not shipped (offline test tool only, its archive carries LICENSE-MS.txt "Microsoft software license terms" and LLVM NCSA): the D3D12 runtime hands the driver the already compiled DXIL.

## 4. What of OUR compiler is not shippable on Windows today (the real blockers)

1. The stage drivers are Python (`tools/agx3c/frag/*.py`, `asm/*.py`, `enc/*.py`: about 7.8 kLOC): record writer, schedule adoption from captures (`snap`), validator, precedent tiers, vertex composition. A UMD cannot embed them: they would need to be re-written in C (or the cache stays offline, as now: that is the design of agxumd's `agx_shader_compile` TODO boundary).
2. The black-box assembler (`agx3mcasm.py` under ./scratch/agxmetal-g17x/emu/uv): produces every instruction byte of the pixel shader and 15 of 23 of the vertex shader. Not ours to ship / not reviewable; the own encoder (`enc/`) covers 1 of the 17 pixel instructions at the required length. This is the main blocker.
3. Verbatim captured instructions and records: the 8 `op612` of the vertex output block, the record header / preamble templates (168 + 136 bytes) and the fetch template. They are bytes of Apple's own driver output; shipping them is a legal and a provenance question for the maintainer, and they only exist for the captured vs_main variants.
4. glslang is NOT on the DXIL path (it only produced the GLSL oracle here); it remains a dependency of the GLSL path and the tests.
5. The back end (`be/*.c`) depends on Mesa NIR (MIT, see above) and a Linux build of it; a Windows ARM64 build is untested beyond the compile / link experiment above.
6. Coverage: one shader pair; no cbuffer / texture / control flow in a vertex shader, no DXBC SM5 test, descriptor mapping of dxil-spirv unhandled.
