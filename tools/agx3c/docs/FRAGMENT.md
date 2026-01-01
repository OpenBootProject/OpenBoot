# FRAGMENT: the fragment-shader stage of the compiler (s1a / S1b1 / S1c, 2026-11-21)

. Goal: render sets can carry fragment code "compiled by our compiler from a source description": GLSL fragment source ->
NIR -> back end -> listing -> black-box bytes -> code record in the layout the design found. Engineering from docs, the knowledge DB and the captures only; the assembler is RUN as a black
box; nothing was run on hardware. Report with the per-program tables.

## 1. Use

```
make -C tools/agx3c be OUT=./scratch/agx3c-build/agx3c                      # the binary now has `agx3c fragment` (be/agx3c_frag.c)
python3 -m tools.agx3c.frag fragment SRC.glsl --rt-format rgba8_unorm -o DIR [--name X] [--consts ldimm|uniform] [--no-snap]
python3 -m tools.agx3c.frag.products --out ./scratch/agx3c-build/s1         # the products of the generator's first batch
python3 -m tools.agx3c.frag.captures                                    # rebuild frag/data/render_capture.json from the blob store
python3 -m tools.agx3c.frag.tier build                                  # rebuild tests/data/render_precedent_db.json
AGX3C_BIN=... OUT=... GLSLANG=...                                       # environment: binary (default $OUT/agx3c), glslangValidator
```
`SRC.glsl` is GLSL 4.50 (`#version 450`), one `layout(location = 0) out vec4`, inputs `layout(location = N) in` (smooth), `gl_FragCoord.xy`, `gl_FrontFacing`. Output of one compile (X = name):

| file | content |
|---|---|
| `X.fs.s` | the final listing (what the black box assembled), header lines say where the schedule comes from |
| `X.fs.generic.s` | the back end's own listing before capture-schedule adoption (section 4) |
| `X.fs.rec.bin` | the complete code record: u16 size at +0, zeros, 64-byte preamble block at +0x40, main program at +0x80, zeros to a multiple of 0x40 |
| `X.fs.json` | the interface for the generator (section 3) |
| `X.fs.own.rec.bin` | twin record with long forms of OUR encoder, only when the own encoder can emit one under the twin rules (asm/twin.py) and the interpreter agrees: none of the products has one (the render ids are outside the encoder's zero-mismatch gate; ldimm has no longer form with precedent) |

A refused compile prints `NAME: error: unsupported: ...` on stderr, exits 1 and writes nothing.

## 2. Pipeline

`glslangValidator -V -S frag` -> SPIR-V -> `agx3c fragment` (`be/agx3c_frag.c`): `spirv_to_nir(MESA_SHADER_FRAGMENT)`, outputs through temporaries, system values, `nir_lower_wpos_center` +
`nir_lower_frag_coord_to_pixel_coord` (single sample: the sample position is the pixel centre), `nir_lower_io` with interpolated-input intrinsics, scalar I/O, `nir_lower_flrp`, the stage-1 NIR
pipeline of S0 -> a whole-shader scan for the refusals -> `agx3_compile_shader` in fragment mode (`be/agx3_isel.c`, section "s1a": the same isel, RA, last use, waits, validators as compute) ->
`X.fs.agx3s` + `X.fs.info.json` -> Python: capture-schedule adoption (`frag/snap.py`), "legalize" (`frag/compile.py`), black box (`asm/blackbox.py`), validator (`frag/validate.py`), record
(`frag/record.py`), precedent rows (`frag/tier.py` + `asm/precedent.py`), json.

Isel in fragment mode (everything else is the compute isel; every instruction is in the table `be/agx3_table.c` with the captured operand shape):

| NIR | emitted | capture |
|---|---|---|
| `load_interpolated_input` (smooth, pixel) | once per program `op2550` (w state) + `op3664` (1 / w), then per used (location, component) `op2559 #slot` + `op3248 #slot` (perspective multiply); slot = 1-based rank of (location, component) among the components read | fs_vary code/e903c53751da5bb3 |
| `load_pixel_coord` -> `u2f32` | `op14980 SR_TP_IN_GRID_X/Y` + `op12104 #4` (u32 -> f32, hardware-proven in compute) | fs_pos code/b350b6bfe17f3b02 |
| `fadd x, code` | `op1028 Rd, #0x20, #code, Rs, #m` (immediate form, only the five codes) | fs_pos |
| `fmul x, 1/64` | `op3320 Rd, #0x20, #0x1, Rs, #m` (only this constant) | fs_pos |
| `load_front_face` + `b32csel(ff, codeA, codeB)` per component | `op14981 T.L = SR_BACKFACE`, `op12416 T.H = (T.L == 0) ? A : B`, `op12416 T.L = ...`, `op10251 P.L = pack(T.H, T.L)` (only both components of the low pair) | fs_front code/4af078dad9100bc9 |
| `store_output` FRAG_RESULT_DATA0 | packs: `op10256` (code, code), `op10246` (register / uniform, register / uniform), `op10248` (register / uniform, code; high half only), then `op14764 #1 #0x200`, `op14764 #2 #0xc`, `op13971 R, #0x10, #mask, ...`, `op14763 #0x20c`, `op706` | every capture |
| float constants outside the five codes | `op12715` (ldimm, compute precedent) and a register pack; or with `--consts uniform` the constants become uniform window sources `U<n>/4` of the pack (n ascending by value: the order of the only capture), listed in the json | fs_layer code/6a06918f9959eaaf |
| the first instruction | gets 0x40 in its flags word (section 6) | census |
| ALU, control flow | the compute forms of BACKEND.md (`op1020 3312 2212 10605 443 ... 11169 602 597 478 ...`) | compute kernels; NOT captured in fragment programs |

Two back-end fixes this stage needed (both in the shared files, behaviour of compute unchanged): `agx3_lastuse.c` no longer treats a write of the OTHER half of a register as a redefinition of the
half that is read (fs_front reads R0L twice while the first compare writes R0H: the first read got `#0x10` and would have zeroed the half the second read needs); and the packs of one
register are emitted back to back (the liveness of `agx3_live.c` treats a half-register write as a full definition, so the register looks dead between the two halves).

## 3. The json (interface for the generator)

`name stage rt_format source source_sha256 consts record_size record_sha256 main_size main_sha256 end_offset ninstr registers uvst outputs varyings uniforms pack_codes schedule precedent unproven bytes own_encoder legalized_hint_words`.
`uvst` is 0 (a fragment program has none); `outputs` = number of `lstcol` (render targets written); `varyings` = `[{slot, location, component}]` (what the vertex side must deliver: the slot map is
the compiler's rank rule, question E22.7); `uniforms` = `[{u, bits}]` (`--consts uniform`: U<u>/4 must hold the f32 bits; the generator writes the ETAB constants record, Q24.6);
`registers` = highest register + 1 (Q24.4: nothing in a record shows it); `schedule` = `{adopted_from_capture, scenes, substituted_data_operands, generic_main_sha256, generic_equals_final}`;
`precedent` = per instruction of the final bytes `{index, text, length, tier, capture, detail}` plus the counts per tier (section 5); `unproven` = what a reader of the report must not take for proven;
`bytes` = the record tiled into ranges `{from, to, what, origin}`: u16 size = record writer; zeros = template layout; preamble program + nops = template from capture code/691bc61bec028d0a +0x40
(fragment programs without textures: `end` alone); main program = COMPILER OUTPUT (black-box bytes of `X.fs.s`); padding = record writer.

## 4. Capture-schedule adoption (`frag/snap.py`)

Our back end selects, allocates and hints with the compute rules; Apple's compiler chose another order, other registers and other hint words (#0x10 / #0x20 / #0x0 on sources, #0x20 / #0x0 on
destinations; meaning of the render forms unknown, E22.2) for the same instructions. fs_min, fs_min2, fs_front and fs_layer (uniform constants) come out of the back end as the captured TEXT; fs_vary
and fs_pos have the same instructions with another order / registers / hints. Byte equality needs Apple's choices, so: our listing and a captured program are turned into data-flow graphs (node =
instruction with its id, constants, register kinds, half kinds; edges = which instruction defined each half of each source; an order chain through pixwait / lstcol / pixrel / end); if they are
isomorphic ("equal after register renaming and scheduling": asserted as a test for all seven re-emits) the captured listing with our data operands (packflt codes, ldimm values) is used.
Everything else (swizzles, arithmetic, control flow) keeps the back end's listing. The black box refuses forms with flag / modifier words it has not seen (`op3664 R0, #0x20, R0, #0x10, #0x0`:
`0xdead0000 ?`, E22.1): such a line gets the nearest accepted word (`legalize`, listed in the json `legalized_hint_words`; hints only, they never change what a program computes).

## 5. Precedent tiers (`frag/tier.py`, `tests/data/render_precedent_db.json`)

Built from the black-box dis of the 65 captured fragment programs (`frag/data/render_capture.json`; two records of the 67 do not follow the layout: a 2 KB program with a long preamble, a record
with stale bytes). Key = (id, operand kinds, encoded length) + the value at every flags / modifier / semantic-immediate position (flags without token / wait bits, which are compared by name);
data operands (packflt codes, ldimm values) are free. Verdicts: `render capture (hardware replay)` (a capture whose scene's replay passed on hardware shows exactly the form: gen_t0, g12_rtri,
g12_depth, b3_front, b3_layered, g12_texnear, b2_discard, b2_dout), `render capture` (captured only), then the compute tiers of `asm/precedent.py` (`compute: exact precedent`, `compute: replay
precedent`), then `NO PRECEDENT (other length / other modifier / other immediate / no precedent)`. A capture shows that the instruction EXISTS in Apple's output; it proves no semantics.

## 6. Facts used, and how they were established

* The five packflt immediate codes (E21.2) and mode #4 = unorm8: s1-design.md F1/F2 and the captures; any other code is `Unsupported` in the interpreter and refused / ldimm'd by the compiler.
* 0x40 in the flags word: 54 of 65 captured programs have it on their first register-writing instruction; the 10 others are the programs with derivatives (dfdx dfdy fwidth quad), texture
  (lod array 3d cube astc) or tile functions; r2_t_wmask0 writes no register. The compiler can only produce programs of the first kind and sets it (E22.5: meaning unknown).
* `end` alignment: no compute nop rule (F3, E21.3); `branch` ends at 2 mod 4.
* Formats: only `rgba8_unorm` (pack mode #4 per half, `lstcol` mask #0xf0). The captured format scenes (r_fmt_*, r3_fmt_*: r8 `op10245` + `op13963`, r16f `op990` + `op13963 #0x11`, r32f `op13995`, srgb8 modes #0x10 / #0x11,
  rgb10a2 `op14568`) show other pack / store ids; they are NOT tabled (the format is a function of the program, F2): refused with the list of what exists.

## 7. Interpreter, checks, validator

* `interp/frag.py`: `FragMachine` runs up to 32 pixels as one simdgroup; ids in its own table `FOPS` (compute interpreter, SUBSET.md and the kernel oracle untouched); inputs per pixel: `px, py, iw
  (interpolated 1/w), coef[slot], backface`; outputs: the packed word `lstcol` stores, the four floats before the pack (`prepack`), the order of pixwait / lstcol / pixrel. Model of the perspective
  round trip: `itrcoords` = 1/w, `f32rcp` = correctly rounded reciprocal (E22.3), `f32interp` = coefficient of (varying / w), `f32mul` = product: exact for power-of-two w.
* `frag/glsl_eval.py` evaluates the SAME `.frag` text in plain Python (binary32, fma exact); `frag/check.py` compares per pixel: colour before the pack (8 ulp) and the packed rgba8 word (0 or 1 LSB)
  on a grid of 96 varying values x w in {1, .5, .25, 2} x positions x both face directions. All 14 test programs agree; `branch` and `loop` run with diverging lanes.
* `frag/validate.py`: the render rules (end, epilogue template and order, outputs count / mask, flag 0x40 on the first instruction, no uniform-destination forms (E21.1), no stack, registers) plus the
  existing checks on the final listing: `asm/lcheck.py` and `agx3c validate --waits` / `spill-validate` (incl. the reload gap rule k25).

## 8. Refusals (all tested in `tests/test_s1a_refusals.py`)

(s2a, section 10: the plain `fragment` path still refuses all of this; a `texture(...)` / `discard` source takes the template paths of 10.5 / 10.6, a vertex source `vertex` (VERTEX.md), `<` / `>` float compares and four targets compile, depth output still refuses.)

Vertex shaders, texture sampling, depth / stencil / sample-mask output, discard / demote: E21.1 (the black box loses the destination token of uniform-register writes). Flat, noperspective,
centroid / sample interpolation: captures exist, forms not tabled. More than one render target, other formats, buffer / push-constant reads (Q24.2), `gl_FragCoord.z / .w`, front-facing as data or
as a branch condition, an unwritten colour component, float compares (op10602 has no precedent: use `floatBitsToUint` compares, see `glsl/branch.frag`), a front-facing select in any other shape.

## 9. Unproven (in render), by design

Control flow in a fragment program (E21.6: no captured program branches); every ALU form of float10 / vary_half (compute precedent only); `ldimm` + register packs for constants outside the five codes;
the hint words the black box accepts for forms Apple never wrote with them; the meaning of `op3320 #1`, `op1028 #0x20`, `op12416 #0xc`, BACKFACE = 0 for a front face (single captures, consistent with
their Metal sources); the slot rank rule for more than one varying; register counts above the captured programs' (Q24.4); record sizes other than the captured one (S1b2: the generator).
E22 in the open-questions list lists the questions.

## 10. s2a: float compares, several targets, texture, discard, the precedent tiers (the s2 design, 2026-11-22)

Products: `python3 -m tools.agx3c.frag.s2products [--out ./scratch/agx3c-build/s2] [--only NAME ...]` -> every product's `X.fs.s`, `X.fs.rec.bin`, `X.fs.json` (vertex products: `.vs.*`, see VERTEX.md) and `products.json`
(status ok / refused with the cited question, byte-exactness against the capture, byte-source counts, precedent tiers, unproven). Tests: `tests/test_s2a_fcmp_mrt.py`, `test_s2a_template.py`, `test_s2a_vertex.py`.
The json of every product has, besides the fields of section 3: `byte_sources` (`blackbox_instructions`, `template_instructions`, `capture_verbatim_instructions`, bytes per source, record template bytes),
per-instruction `precedent.per_instruction[].byte_source` (`blackbox` / `template` / `capture-verbatim` / `template-patched`), `targets` (`[{target, format, lstcol_selector}]`), `textures`, `samplers`, `float_compare_codes`,
`verbatim` (capture item, scenes, offset in the capture's main program and in the record, length, text, bytes, reason), `base_capture`, `byte_exact_vs_capture` (`program_equal`, `record_equal`).

### 10.1 Byte sources (decision D2 of the lead; D3 is NOT used)

| label | meaning | where |
|---|---|---|
| `blackbox` | bytes from the black box assembler for a listing line the COMPILER produced | all compiler output |
| `template` | the TEXT of an instruction of a named capture, bytes from the black box (equal to the capture's: tested) | fetch of a vertex program, texture staging / sample / pixwait, discard coverage block (except the copy) |
| `capture-verbatim` | all bytes of ONE captured instruction, copied from the capture (same id, operands, token): the instructions that write a stage staging / uniform register with a token, which the black box cannot encode (E21.1) | `op612` of the vertex output block and of the coverage word, `op3280` of the texture staging |
| `template-patched` | a template line whose one immediate was changed (discard bit test) | `op17195` of discard_bit3 |
Nothing is synthesised: no token-field rule, no id outside the encoder table. The validators check that every verbatim byte string still equals the capture's and that the registers the verbatim block reads are the ones the
compiler allocated its values to (vertex: pinned; texture: the sample result is R0..R3).

### 10.2 Precedent tiers (`frag/tier.py`)

New top tier **"render hardware pass (own program)"**: the forms of the eight s1 own programs that passed pixel-exact on hardware (RESULTS s1, sets 355 .. 369, image fc3e4352): `tests/data/own_pass/*.fs.s` (the `.fs.s` of
`./scratch/agxgen/s1`, what ran) -> `tests/data/render_own_pass_db.json` (27 forms; `python3 -m tools.agx3c.frag.tier build`). Order: render hardware pass (own program) > render capture (hardware replay) > render capture > compute tiers.
The vertex programs get their own tier pair (`vertex capture (hardware replay)` / `vertex capture`, `tests/data/vertex_precedent_db.json` from the black-box dis of the 24 captured vertex programs of corpus 3, `frag/vcaptures.py`;
2 of the 26 vs_code items do not follow the record layout). float10 (set 365) now classifies 41 of 41 instructions in the top tier.

### 10.3 S2-1 float compares

`flt32(a, b)` in a fragment program becomes `op10605 d, #0, #cc, a, #m, b, #m, x, #m, y, #m` = `d = (a cc b) ? x : y` fused into the `bcsel` that selects with it: cc 3 on (a, b) when a was defined before b (the source said `a < b`),
cc 7 on (b, a) otherwise (`a > b`: glslang emits `flt(b, a)`; the mirrored form is the same compare), the codes of fmin / fmax that ran in set 365. A compare with another use (an `if`, a boolean) gets the same instruction with the
register constants 1 and 0 as arms, and the usual integer flag compare tests it (`fcmp_branch`: UNPROVEN as a combination, E21.6). `==`, `!=`, `<=`, `>=` are REFUSED (E23.4: no code known). Strictness at equality is unknown: the products must keep
a == b off the required pixels. The interpreter model of 10605 is the compute one (cc 3 `a < b`, cc 7 `a > b`, NaN as the NaN-ignoring min / max; the host check never feeds NaN).
**Finding:** a select with arms other than the compared registers (`mix(x, y, a < b)`) assembles to an 8 / 10-byte `op10605`; the hardware-proven form is the 6-byte min / max form only, so those instructions are listed
`NO PRECEDENT (other length)` (E24.1). Products: `fcmp_lt_select`, `fcmp_gt_select`, `fcmp_branch`; refused: `fcmp_le_refused`, `fcmp_eq_refused`. Float compares in COMPUTE programs stay refused.

### 10.4 S2-2 several render targets

`layout(location = k) out vec4` for k = 0..3, all four written, rgba8: one pack pair per target (store order 3, 2, 1, 0), the epilogue words of r_mrt4 (code/1bc338a786cde5ef: `pixwait #1 #0x200; pixwait #2 #0xc; lstcol T3 (selector #0xc);
pixwait #2 #0xc0; lstcol T2 (#8); pixrel #0xc0; pixwait #2 #0x30; lstcol T1 (#4); pixrel #0x30; lstcol T0 (#0); pixrel #0x20c; end`; selector = 4 x target, E23.5). json `outputs` = 4, `targets` = the map. Two or three targets: REFUSED
(no capture: E23.5 / E24.5). `fs_mrt` (c3 through `--consts uniform`, U0..U3 = 0.1 .. 0.4) re-emits the captured record byte for byte (`mrt4_ctl`); `mrt4_own` has a different function per target.
The interpreter stores per target (`FragMachine.words`, `tprepack`); `frag/check.py` compares every target against the GLSL evaluation. The monitor's pixel verdict judges target 0 only (Q27.4: the generator reorders the .exp).

### 10.5 S2-4 texture

The captured fs_tex (code/a5be49b55f4dc6b1, one program for 27 scenes: the format and sampler state are descriptors) is a template: `2550, 3664, 2559 #1, 2559 #2, op3280 U0 <- ..` / `op3280 U1 <- ..` (VERBATIM), `pixwait #1 #0x200`, `smp`
(text from the knowledge DB, the 22 captured bytes; `dis` cannot decode it in place, E21.5), then OUR code: R0..R3 = the sample (pinned), the first reader / writer of R0..R3 carries the wait bit of the sample's token (bit 24), then the
usual packs and `pixwait #2 #0xc; lstcol; pixrel #0x20c; end` (no pixwait #1 in the compiler's epilogue: `--sample-template` in the back end). Allowed: exactly `texture(sampler2D, uv)` where `uv` is the interpolated vec2 of one
varying location (slots 1, 2 are the template's); GLSL: `layout(binding = 0) uniform sampler2D tex;`. Refused: own coordinates (uv * 2, offsets: E23.1), a second varying (the template's R0 = 1/w is overwritten by the sample), lod / bias /
gradients / offsets / arrays / cube / 3-D / shadow. Formats with hardware precedent: rgba8_unorm (nearest gen_texnear, linear gen_texlin, repeat gen_c_b12) and BC1 (mirror + nearest, gen_c_b11): the code is the same for all of them.
Interpreter model: `op3280` into U, `smp` = `texfn(U0, U1)` (the descriptor is not modelled), tests use a test texel function. Products: `tex_ctl` (record byte-identical to the capture), `tex_bgra_half`, `tex_mix`; refused `tex_uv2_refused`,
`tex_vary_refused`.

### 10.6 S2-5 discard

Only `if ((((uint)gl_FragCoord.x ^ (uint)gl_FragCoord.y) & K) != 0u) discard;` with K a single bit (the captured fs_discard, code/5a951114944f4f8a): the coverage block (`rld`s, 16-bit ops, `op612 U0 <- R0` VERBATIM, `pixwait`s, `cmsk`, `pixrel`) is the
capture's text; for K != 4 the shift immediate of `op17195` is changed to log2 K (the design's r4 hypothesis, E24.6 / E23.6: marked `template-patched` and unproven); the colour is compiled (`--template-tail`) and the capture's schedule of the tail is adopted
(snap against the tail only). `discard_ctl` is the captured record byte for byte, `discard_bit3` has K = 8. Any other condition: REFUSED (E23.6). The interpreter does not run the coverage block (no semantics for those ids): the host check covers the colour part.
