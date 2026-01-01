# VERTEX: the vertex stage of the compiler (s2a, the s2 design, 2026-11-22)

Engineering from the docs, the knowledge DB and the captures; the assembler is RUN as a black box; nothing here ran on hardware. Questions: the open-questions list E21.1, E23.1 .. E23.7, E24.x, Q27.1 .. Q27.4.

## 1. Use

```
make -C tools/agx3c be OUT=./scratch/agx3c-build/agx3c                                   # the binary has `agx3c vertex` (be/agx3c_frag.c)
python3 -m tools.agx3c.frag vertex SRC.vert -o DIR [--name X] [--base code/<item>]   # X.vs.s, X.vs.rec.bin, X.vs.json
python3 -m tools.agx3c.frag.s2products --out ./scratch/agx3c-build/s2                    # all s2 products
python3 -m tools.agx3c.frag.vcaptures                                                # rebuild frag/data/vertex_capture.json from the blob store
```
`SRC.vert` is GLSL 4.50. Inputs (the attributes of the captured `vs_main`, `Vtx { float pos[4]; float col[4]; float uv[2]; float pad[2]; }`, stride 0x30): `layout(location = 0) in vec4 pos` (byte offset 0),
`location = 1` `vec4 col` (0x10), `location = 2` `vec2 uv` (0x20). Outputs: `gl_Position` and the varyings `layout(location = 0) out vec4` (carries col in the captured block) and `location = 1` `vec2` (uv). The BASE capture is chosen
from the varyings the source writes (none: code/8fa00e6ba853a9fe = r_tri, 4 outputs; uv: code/dba086f48e3cc0ae, 6; col: code/c090d9489102e05c, 8; col + uv: code/4e5e44df53aa4cdc, 10 = r_mrt4's vertex program). Data other than
the attributes: a storage buffer at binding 0 IS the vertex buffer (`layout(std430, binding = 0) readonly buffer VB { vec4 data[]; } vb;`, base U0/8): the matrix rung reads `vb.data[9]` / `vb.data[10]` = bytes 0x90 / 0xa0, after the 3 vertices of the scene.

## 2. The program: three parts (json `bytes`, listing marks, `byte_sources`)

1. **fetch template** = the instructions of the base capture before its first `copy U <- R`: `rld R0, SR_VERTEXID`, `imadd32 R0_R1 = vid * 0x30 + U0/8` (op11721), the `lddev`s (op13588 float4 / op13570 float2, byte offset field 0 / 0x10 / 0x20).
   TEXT from the capture, bytes from the black box (they round-trip: 3 / 4 / 4 / 5 instructions). The registers they fill are the **live-in ABI** of the compiler: attribute (location, component) -> register.
2. **body** = compiler output (`agx3c vertex`, be/agx3_isel.c "s2a: vertex stage"): NIR vertex shader, `load_input` = the pinned live-in register, ALU / loads by the compute isel, `store_output` = a copy into a value pinned to the register the captured
   block reads (**live-out ABI**), kept alive to the end by a pseudo `VUSE`; no `end`, no output instruction. The register allocator (be/agx3_ra.c) honours pins (pinned values are placed first; a merge that would make two live pinned values share a
   register is refused; copies coalesce away when the registers agree, so `pos.xy * pos.z` is two `op3312` and nothing else). An attribute forwarded unchanged is first copied into a value of its own (a swizzle of the varyings is a permutation of
   pinned registers: `col.bgra` = one temporary and three copies). Vertex mode: modifier words are `#0x10` (last use) or `#0x0` (the hint `#0x20` is not used: the reference listing of the spike has `#0x0`); pure register moves become `op606 Rd, #0x20, Rs, #m`
   (4 bytes; the captured copy form of vs_geo; the back end's own move is the 12-byte `op11079`: E24.2); the first body instruction (or writer) that touches a register of a pending fetch gets the fetch's wait bit (token 8 / 1 of the capture: bit 23 + token);
   E24.3. Control flow, vertex id, point size, texture, buffer stores, a real uniform-buffer binding (Q27.1) are refused.
3. **output block** = the captured instructions from the first `op612` to `end`: the `op612 U<k> <- R` copies (token in the flags word: E21.1) are `capture-verbatim`, the `op17766` (uvst) and `end` are the captured text assembled by the black box (they round-trip). Output index i
   (position 0..3, then the varyings in the order of the block) reads the register the base's identity program writes there; the compiler pins to exactly those (`ABI` = `Base.abi_in` / `abi_out` of `frag/vertex.py`).

Record: base record header + preamble template, main program at +0x80, zero padding to the base size; a program that does not fit gets the next multiple of 0x40 with the u16 size updated and `record_size_differs_from_base: true`
(Q27.2: the generator re-derives the ESL size class and the program properties; the matrix rung needs 0x1c0 against the base's 0x140).

## 3. Checks
* validator (`vertex.validate`): verbatim bytes equal the capture; the output block equals the base's byte for byte; no U destination / E21.1 id in the body; every register the verbatim copies read is an ABI output register; every instruction that touches a
  register of a pending fetch carries its wait bit (whole program); the bytes decode (black box dis) to the composed instructions; one `end`.
* host check (`vertex.host_check`, `interp/vert.py`): the interpreter runs the final listing for 3 vertices x 40 random vertex buffers (and a fixed one) and compares every exported output with the plain-Python evaluation of the same GLSL (`frag/glsl_eval.py`, which
  now knows `gl_Position` and `vb.data[i]`), within 8 ulp. Model: `rld VERTEXID`, `imadd32`, `lddev`, `op612` copy into a per-lane staging register, `uvst` records the output; strict mode (last-use) is on.
* identity vertex shaders re-emit the four captured records byte for byte (tests).

## 4. Interface for the generator (json)
`stage`, `base_capture`, `record_size`, `base_record_size`, `record_size_differs_from_base`, `outputs` (= uvst count), `outputs_word` (n | n << 8), `vertex_outputs` (`[{index, kind position|varying, location, component, register, uvst_mask}]`),
`layout` (`vertex_stride`, `attributes` with registers, `varyings` with the attribute they carry, `buffer_binding_0`), `inputs_read`, `buffer_slots`, `byte_sources`, `verbatim` (capture item, scenes, offset, bytes, reason), `bytes`
(ranges of the record with the source of each instruction), `precedent`, `host_check`, `unproven`, and for the pair `pair` (section 5).

## 5. The both-ours pair (S2-6)
`pair_vs` (vs_col_scale.vert: the spike body on the 8-output base, colour passes) + `pair_fs` (the s1 program vary_swizzle: reads varying location 0, components 0..3 = fragment slots 1..4): the fragment reads exactly the four components the vertex writes
(vertex outputs 4..7 through the captured block); the contract is in `json["pair"]` of both products and checked by `s2products.check_pair`.

## 6. Unproven
No vertex program of ours has run. The template and the verbatim block are the capture's; the body is new code between them (precedent tiers per instruction: ALU forms of the body are fragment-stage hardware-pass forms or compute forms; `op606` with our modifiers and the
op13582 matrix loads are new in a vertex program). Registers above the base capture's (the matrix rung uses R0..R18 on a base that uses R0..R7: Q24.4). A record larger than the base (Q27.2). A real uniform-buffer binding has no capture (Q27.1).
