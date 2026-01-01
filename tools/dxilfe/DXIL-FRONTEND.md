# DXIL front end for the UMD: feasibility study and prototype (2026-11-23)

Question: how does the D3D12 UMD (Windows ARM64 DLL) turn the shaders it receives into the NIR that the
agx3c back end consumes, without a full LLVM in the DLL.
Answer: **path A works.** dxil-spirv (DXIL -> SPIR-V) + Mesa spirv_to_nir (SPIR-V -> NIR), both MIT, no LLVM.
Prototype `dxilfe` ran on Linux and on build-vm x64 with byte-identical output on 5 DXIL and 5 DXBC shaders; the
chain links for Windows ARM64 (not run). The compute shader went through the real back end to an AGX3 listing.
Code: a development stream, directory `tools/dxilfe/`.

## 1. What exists (item 1)

| piece | where | version | licence | state before this work |
|---|---|---|---|---|
| dxil-spirv | host `./scratch/agxdxil-build/src-dxil-spirv` (git origin github.com/HansKristian-Work/dxil-spirv) | HEAD `34f0ff84` (2026-11-20) + submodules: dxbc-spirv `d82d9eaa`, SPIRV-Cross `be71ee8c`, SPIRV-Tools `199cb207`, spirv-headers `c63848ec` | MIT (`LICENSE.MIT`) | host CMake build in `./scratch/agxdxil-build/build-dxil-spirv` (CLI `dxil-spirv` worked, dn-19d); ARM64 compile of 85 sources on build-vm `C:\build\agxdxil` (lib 45 MB) |
| Mesa NIR + vtn (spirv_to_nir) | host `./scratch/mesa` | `4b2e064a` (27.0.0-devel); the same pin as `tools/agx3c/build-mesa.sh` | MIT for 343 of the 352 compiled TUs, see below | host out-of-tree build `./scratch/agx3c-build/mesa` (libnir.a, libvtn.a; used by agx3c); ARM64 compile of 348 C + 4 C++ TUs, staged in `./scratch/agxdxil-build/stage-mesa` (lists `c.txt`, `cpp.txt`, generated files in `gen/`) and on build-vm `C:\build\agxdxil\mesa-stage` |
| DXC (HLSL -> DXIL) | build-vm `C:\dxc` (downloaded today from the official Microsoft release, `v1.9.2609`, asset `dxc_2026_09_29.zip`, dxc 1.9.2609.5). Not on this host (a Linux DXC tarball sits in `./scratch/agxdxil-build/dl-dxc`; **not run**). | | NCSA / Apache-2.0 with LLVM exception, tool only, never in the DLL | n/a |
| fxc | EWDK `E:\Program Files\Windows Kits\10\bin\10.0.28000.0\x64\fxc.exe` | | Microsoft SDK tool, tool only | used for the DXBC test inputs |

Licences of what would go into the DLL (every compiled source scanned for an SPDX tag or the MIT text):
- Mesa: 343 TUs MIT. Exceptions in the compiled set: `util/softfloat.c` (Berkeley SoftFloat 3e, BSD-3-style), `util/blake3/*` (BLAKE3, CC0-1.0 or Apache-2.0 per the upstream project; the text is not in the file header, **confirm in the tree**, `licenses/` of Mesa has Apache-2.0), `util/format/u_format_etc.c` (no header seen, Mesa MIT assumed, **to confirm**), `nir/nir_shader_bisect.c` (no header, Mesa MIT assumed). Mesa's `licenses/` also lists GPL-1.0+, GPL-2.0, SGI-B-2.0, BSL-1.0: none of those are in the 352 compiled files (checked: all other files carry the MIT text).
- dxil-spirv itself MIT. Linked pieces: `bc/` (own bitcode reader, MIT), `third_party/bc-decoder` (MIT, Baldur Karlsson), `third_party/glslang-spirv` SpvBuilder (BSD-3, LunarG/Google), `third_party/spirv-headers` (MIT, Khronos), `subprojects/dxbc-spirv` (MIT, P. Rebohle). SPIRV-Cross (Apache-2.0) and SPIRV-Tools (Apache-2.0) are **not** in the library, only in the CLI/tests.
- Nothing GPL / LGPL / MPL. Flag: BLAKE3 and softfloat need a THIRD-PARTY notice, nothing else is out of "MIT / BSD / Apache".

## 2. Choice of path (item 2)

| | A: dxil-spirv + spirv_to_nir | B1: vkd3d-shader (Wine) | B2: DXC / LLVM reader | B3: own bitcode reader + DXIL op lowering to NIR |
|---|---|---|---|---|
| licence | MIT + BSD-3 + 2 small ones | LGPL-2.1+ (not acceptable) | NCSA / Apache+LLVM-exc. | ours |
| code that goes in the DLL | dxil-spirv 58 kLOC own + 11 kLOC bc + 104 kLOC dxbc-spirv (DXBC part), 85 sources; Mesa 348 TUs (NIR passes actually used pull ~1.1 MB code) | n/a | full LLVM (tens of MB): rejected by the task | 6-10 kLOC C [EST from SHADER-BACKEND.md], 3-4 weeks |
| dependencies | C++14, no exceptions, no RTTI, no LLVM (own bitcode reader), no SPIRV-Tools in the library | | LLVM | none |
| ARM64 MSVC | built here (see 4), zero source changes | | | |
| maturity on real D3D12 shaders | dxil-spirv is the DXIL front end of vkd3d-proton (project knowledge, not verified here); handles SM6.x incl. waves, 64-bit, RT, mesh. Its output is Vulkan-flavoured SPIR-V, so the NIR is Vulkan-flavoured too | | | none, every op is new |

Decision: **A.** It is the only candidate that is permissively licensed, LLVM-free and already working; it also contains
dxbc-spirv, so the same entry point accepts **DXBC (SM5.x)** containers (D3D12 hands the UMD DXBC for SM5.1 shaders and the caps we
report say SM5.1 and 6.0; with a DXIL-only chain half of the shaders would be refused). Tested, see 4.
Route B3 stays the fallback if code size or per-shader latency becomes a problem (it does not look like one, see 6).

What each path pulls in: A: Mesa `libnir` + `libvtn` + `libcompiler` + `libmesa_util` (ralloc, hash tables, blake3, softfloat, c11 threads shim; Windows: `synchronization.lib` for WaitOnAddress used by `util/futex.c`) and dxil-spirv's static library. The back end (agx3c, C, Mesa NIR based) already needs the same libnir, so NIR is linked once.

## 3. Test inputs (item 3), `tools/dxilfe/shaders/`

`vs_passthrough`, `ps_solid`, `ps_textured` (Texture2D + one SamplerState), `vs_cbuffer` (cbuffer with float4x4 + float4), `cs_small` (64 threads, StructuredBuffer in/out, groupshared array, barrier).
`.hlsl` + `.cso` (DXIL, SM6.0, DXC `-T vs_6_0 / ps_6_0 / cs_6_0 -E main`, `build.cmd`; container sizes 2664-4220 bytes) and, as the bonus SM5.1 set, `dxbc/*.dxbc` (fxc `vs_5_1 / ps_5_1 / cs_5_1`, `build-dxbc.cmd`).

## 4. Prototype `dxilfe` (item 4)

`tools/dxilfe/dxilfe.c` (about 330 lines of C): reads a container, `dxil_spv_parse_dxil_blob` (accepts DXIL and DXBC),
`dxil_spv_create_converter` + remappers + `converter_run` -> SPIR-V; `spirv_to_nir(NIR_SPIRV_VULKAN)`; then the same lowering that
`tools/agx3c/be/agx3c_frag.c:67-135` and `nir/agx3c_spirv.c` apply (variable initializers, returns, inline, vars to SSA, output temporaries, explicit io for
ubo/ssbo/shared/push, `nir_lower_io` with `use_interpolated_input_intrinsics`, io to scalar, system values, resource-handle lowering, ALU to scalar, a few
opt rounds); prints NIR; `--stats` appends one line per instruction kind; `--spv F` keeps the SPIR-V; `--uav-base N` shifts UAV bindings (agx3c slot
convention: slot 0 = input, slot 1 = output).
Binding model of the prototype: Vulkan set = register space, binding = register index, structured/raw buffers as SSBO, `SSBO_ALIGNMENT=1`
(no offset-buffer emulation). The real UMD replaces this with the root-signature layout.

Commands (all from `tools/dxilfe/`):

    make                                                    # Linux build -> ./scratch/dxil-fe-wt/build/dxilfe  (links the existing dxil-spirv build + the agx3c Mesa build)
    ./check.sh                                              # 10 inputs vs expected/*.nir   -> 10 x PASS
    ../../build/dxilfe --stats shaders/cs_small.cso         # one shader
    make ./scratch/dxil-fe-wt/build/dxilfe-be                   # same chain + agx3c back end (objects from ./scratch/agx3c-build/agx3c/obj)
    ../../build/dxilfe-be --uav-base 1 shaders/cs_small.cso # NIR + AGX3 listing

build-vm (files in `C:\build\dxilfe`, scripts in `tools/dxilfe/win/`, inputs in `C:\build\dxilfe\sh`):

    scp tools/dxilfe/dxilfe.c tools/dxilfe/win/*.cmd build-vm:C:/build/dxilfe/
    ssh build-vm "cd /d C:\build\dxilfe && build-chain.cmd x64 && link-size.cmd x64"       # ~80 s per arch, 356 Mesa + 85 dxil-spirv TUs
    ssh build-vm "cd /d C:\build\dxilfe\sh && C:\build\dxilfe\x64\dxilfe.exe --stats cs_small.cso"

Result per shader (DXIL `.cso` and DXBC `.dxbc` both; line 1 of the output carries the path, the rest compared):

| shader | Linux | build-vm x64 | SPIR-V bytes | NIR instr. kinds after lowering |
|---|---|---|---|---|
| vs_passthrough | ok | ok, identical (cso and dxbc) | 1100 | 7 load_input, 8 store_output (scalar), 2 load_const |
| ps_solid | ok | ok, identical | 612 | 4 store_output (scalar), 4 load_const |
| ps_textured | ok | ok, identical | 1400 | 6 load_interpolated_input + load_barycentric_pixel, 4 fmul, 1 `tex` (texture/sampler derefs), 4 store_output |
| vs_cbuffer | ok | ok, identical | 2412 | 5 load_input, 5 load_ubo (vec4, range_base 0..64), 12 fmul, 12 fadd, 10 store_output |
| cs_small | ok | ok, identical | 1216 | load_ssbo, store_ssbo, 2 load_shared, store_shared, barrier, load_global_invocation_id, load_local_invocation_index, 3 iadd, imul, 3 ishl, iand |

The identity includes the `source_blake3` of the SPIR-V in the NIR header, i.e. SPIR-V and NIR are bit-for-bit the same on both OS.
Golden outputs: `tools/dxilfe/expected/<shader>.{cso,dxbc}.nir`.
The DXBC inputs give the same instruction kinds as DXIL (dxbc-spirv path, SM5.1 incl. cbuffer, texture, compute).

**Compute through the real back end (extra).** `dxilfe-be` hands the NIR of `cs_small` to `agx3_compile_shader` and prints the listing:
19 instructions, 5 registers, tgmem 256 bytes, `expected/cs_small.cso.agx3-listing.txt` (first DXIL -> AGX3 listing on this chain; interpreter run of it not done).
The four graphics shaders are refused by the back end, for reasons that are the known back-end gaps, not front-end ones (see 5).

**ARM64 (`build-chain.cmd arm64`, EWDK `x86_arm64`, MSVC, `/O1` Mesa, `/O2` dxil-spirv, `/MT`):**
compiles with no source change; static libraries `dxil-spirv.lib` 45.0 MB and `mesa-nir-vtn.lib` 17.9 MB (object code with debug-less symbols, not the DLL size);
`dxilfe.exe` for ARM64 **links with no unresolved symbol**, 6.15 MB (x64: 6.12 MB). Not run. What had to be set (all in `win/build-chain.cmd`, none in the sources): `/experimental:c11atomics /Zc:preprocessor` for the Mesa C files, `/EHs-c- /GR-` for dxil-spirv, `synchronization.lib` (futex), the generated Mesa sources (`gen\`) come from the Linux Mesa build (python mako), blake3: ARM64 uses the NEON file, x64 needs `BLAKE3_NO_SSE2/SSE41/AVX2/AVX512` and the NEON files dropped.
Command for later, on the ARM64 target (targethost): copy `C:\build\dxilfe\arm64\dxilfe.exe` and `tools/dxilfe/shaders\*.cso` and run `dxilfe.exe --stats vs_cbuffer.cso`, then compare with `expected/vs_cbuffer.cso.nir` ignoring line 1.

## 5. What the back end needs (item 5)

Back end entry: **in-process Mesa NIR**, not NIR-like text. `bool agx3_compile_shader(struct nir_shader *nir, struct agx3_func *out, struct agx3_shader_info *info, char *err, size_t errsz)`
(`tools/agx3c/be/agx3_ir.h:301`, `agx3_isel.c:2782`, a development stream `529f0f0c`). Callers build the NIR themselves: kernels with `nir_builder`
(`agx3c_main.c:234`), compute SPIR-V (`nir/agx3c_spirv.c`), fragment (`agx3c_frag.c:67`, `frag_spirv_to_nir`) and vertex (`agx3c_frag.c:284`) via `spirv_to_nir` with the same options and nearly the same pass list
as `dxilfe` (so the front-end output has the shape the back end expects). The output of the back end is a listing (`agx3_print_func`, `agx3_ir.h:263`), not bytes
(bytes: assembler / agx3enc, other stage). Compile options are the global `agx3_opts` plus `agx3c_run_pipeline` (`kernels/agx3c_kernels.h:91`) for idiv / continue / bool passes.

Coverage for the five shaders (ops that dxilfe leaves in the NIR):

| NIR op / intrinsic | seen in | back end (file:line in `be/`) | status |
|---|---|---|---|
| fadd, fmul, mov, vec2 | vs_cbuffer, ps_textured | `agx3_isel.c:2024`, `:2055`, `:1836` | handled |
| iadd, imul, ishl, iand | cs_small | `:1924`, `:1977`, `:2008`, `:1861`/`:1991` | handled (compute run through the back end: ok) |
| load_input / store_output (vertex, scalar) | vs_* | `:779`, `:789` (`vert_intrinsic`) | handled only inside the captured vertex template: component/slot rules at `:752`, `:799-814`; not tried by dxilfe-be (needs the stage driver `agx3c_frag.c:412`) |
| store_output (fragment) | ps_* | `:976` | needs a render-target format from the driver; dxilfe-be says "render target format '(none given)'" (formats tabled: rgba8_unorm only) |
| load_barycentric_pixel, load_interpolated_input | ps_textured | `:952`, `:954` | handled (smooth varyings) |
| `tex` (texture + sampler derefs) | ps_textured | `:2698-2704` | **gap**: refused in a fragment shader ("texture sample ... E21.1"); only the capture-derived template path exists. Also the deref-based texture/sampler binding must be lowered (our descriptor model, not done) |
| load_ubo | vs_cbuffer | `:1363-1364` | **gap**: "unsup ... R2_NOTE" (only push constants are modelled); also "matrix loads, uniform-buffer binding" in the vertex stage |
| load_ssbo / store_ssbo | cs_small | `:276-283` | handled |
| load_shared / store_shared | cs_small | `:289`, `:292` | handled (via explicit-io lowering done in dxilfe; the back end's own SPIR-V path does not do it and refuses shared arrays) |
| barrier | cs_small | `:1488` | handled |
| load_global_invocation_id, load_local_invocation_index | cs_small | `:1315`, `:1331` | handled |

Gaps that are not in the five shaders but follow from the chain: DXIL `discard` (demote/terminate: back end has `:1023-1026`), derivatives and sample-grad (`tex` family), integer divide (agx3c_lower_idiv exists), 16-bit min-precision ops (back end options say `support_16bit_alu=false`), wave ops (none in the back end), geometry / hull / domain / mesh (dxil-spirv converts them, the back end and driver have nothing), UAV counters, typed UAVs (`image_deref_*`, seen in the first dxilfe run when UAV/SRV remapping was left to the defaults).

## 6. Size and cost (estimates marked [EST])

Measured (ARM64, MSVC `/O1` Mesa, `/O2` dxil-spirv, `/MT`, including the CRT, with `dxilfe` main): exe 6.15 MB; code by origin from the link map: dxil-spirv 2.1 MB, Mesa NIR/vtn/util 1.1 MB, CRT 0.18 MB; the rest (about 2.7 MB) is read-only data (NIR opcode/constant-folding tables, `u_format` tables, SPIR-V tables, dxil-spirv tables).
[EST] DLL contribution of this chain after `/OPT:REF`, without `dxilfe`'s printers: **5-6 MB**; plus the agx3c back end about 0.3-0.5 MB (9.8 kLOC C).
[EST] if the DXBC reader is dropped (SM5.x unsupported): about 1 MB less (dxbc-spirv is 104 kLOC in the tree). If NIR printing/validation is excluded in release builds: 0.2-0.4 MB.
Time per shader was not measured (no profile, `-O0` debug Mesa on the host); not a risk for the study but to be measured before the shader-cache design.

Not done / not verified: no timing, no memory high-water mark, no fuzzing, no shader beyond the five (so most DXIL ops and features untested: waves, 64-bit, resource arrays, root constants, descriptor indexing), `spirv_to_nir` was run with the default capability set (`capabilities = NULL`; worked for these five, shaders needing more Vulkan capabilities may be refused: to test with a larger corpus), ARM64 binary not run.

## 7. Integration plan into the UMD (estimates, [EST])

1. **Library packaging (2-3 days).** A repo build recipe that produces `dxilfe`-chain static libs from pinned sources: dxil-spirv `34f0ff84` and Mesa `4b2e064a` (reference by path and version, **no submodule yet**; a submodule entry or a vendor-by-tarball with hashes is the maintainer's call; the third-party trees stay out of our tree). Today the Windows sources are staged tarballs (`./scratch/agxdxil-build/stage-vm/src.tar`, `stage-mesa.tar`) and the Mesa generated files come from a Linux meson run: a script that regenerates them (python + mako, or committed as a build artifact with the pin hash) is part of this step. NIR is linked once for the front end and the agx3c back end.
2. **API of the front end (2 days).** `agx_fe_compile(const void *container, size_t len, const agx_fe_layout *root_signature, agx_stage *, nir_shader **)`: the code of `dxilfe.c` (parse, convert, spirv_to_nir, lowering pipeline) with the binding model replaced by the root signature of the PSO (descriptor table / root constants / root CBV/SRV/UAV -> driver slots; dxil-spirv supports root constants and root descriptors via the remapper and `root_constant_word_count`). `dxil_spv_begin/end_thread_allocator_context` once per compile thread; `glsl_type_singleton` ref counted per compile (not in `DllMain`).
3. **Stage drivers (the largest part, weeks; unchanged by this study):** the back end's fragment/vertex stage drivers (`agx3c_frag.c`) take SPIR-V today and refuse most of what the five shaders contain (render-target format, texture sampling, UBO loads); they have to take `nir_shader*` from step 2 instead of a file. This is the E / F stage of SHADER-BACKEND.md section 2, not front-end work.
4. **Resources (3-5 days):** lower `texture_deref/sampler_deref` and `load_ubo` / `load_ssbo` index to our descriptor layout (a NIR pass over `load_vulkan_descriptor` handles, as `vert_lower_resource` does for compute); implement DXIL features that dxil-spirv emits as Vulkan extensions (BDA, descriptor heap) according to the chosen UMD binding design.
5. **Build for ARM64 in the driver tree (2 days):** the recipe of `win/build-chain.cmd` (flags above), `/MT` vs `/MD` decision (a UMD is loaded into every D3D12 process: prefer a private static CRT, no C++ exceptions, no RTTI), add a THIRD-PARTY notices file (MIT x3, BSD-3, BLAKE3, SoftFloat).
6. **Tests (3-5 days):** DXC-built corpus (the five plus a 30-50 shader set: loops, branches, derivatives, UAV atomics, integer divide, min16, wave ops), golden NIR via `check.sh`, x64 vs ARM64 identity on the target, run the ARM64 `dxilfe.exe` on targethost.
Total for front end and its build: about 2-3 weeks [EST]; the critical path stays the back-end stage drivers.

## 8. Could not do / open points

- ARM64 binary not run (no hardware/ssh to targethost by the rules); only the link was proven.
- No timing/size of the final DLL, only the exe probe (a DLL link with `/noentry` fails on the CRT without an entry point; an exe was linked instead).
- Linux build: the dxil-spirv and Mesa libraries were reused from the existing build directories (`./scratch/agxdxil-build/build-dxil-spirv`, `./scratch/agx3c-build/mesa`), compiled earlier from the same sources; only `dxilfe` itself was built today. The Linux host DXC tarball was not run (rule), DXC and fxc ran on build-vm.
- Licence confirmations pending (blake3 file header, `u_format_etc.c`, `nir_shader_bisect.c`).
- Vulkan-flavoured SPIR-V makes the NIR carry `vulkan_resource_index` / `load_vulkan_descriptor` / `deref` resources until our lowering pass; a direct DXIL-to-NIR (route B3) would not have that, at 3-4 weeks.
