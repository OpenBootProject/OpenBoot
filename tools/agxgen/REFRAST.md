# REFRAST: the reference rasteriser (M4 expected images)

`tools/agxgen/refrast/` computes the expected image of ONE render pass from the same declarative description (`scenes/*.json`) the builder turns into GPU commands. Purpose: scene
descriptions that COMBINE properties in ways no capture has (depth + blend + MSAA + two draws ...) cannot be byte-compared with a capture; their expected image comes from here and
real hardware is compared against it. It is therefore validated against the 271 captured scenes, whose real GPU output we have: **236 scenes are rendered and compared, every
exact-class pixel of every one of them equals the GPU's; 35 are refused with a named feature** (table at the end).

Python 3 standard library only (no numpy). Nothing in `tools/agxgen` outside `refrast/`, `tests/test_refrast_*.py` and this file was touched.

## Use

    python3 -m tools.agxgen.refrast compare r_tri r_ms4        # per scene: pixels equal / differ by class, max error, ASCII map of mismatches
    python3 -m tools.agxgen.refrast compare --all [--tsv]      # all 271; --tsv writes inventory/refrast-corpus.tsv
    python3 -m tools.agxgen.refrast compare r2_geo_10k --max-fragments 6000000 --max-vertices 400000   # the big procedural scenes (about a minute each)
    python3 -m tools.agxgen.refrast render <scene|file.json> --out DIR   # <name>.<target>.bin (raw bytes), .mask, and .rgba (AGXRGB01) for 4-byte colour targets

    from tools.agxgen import scenedesc
    from tools.agxgen.refrast import render, compose
    imgs = render(scenedesc.load('tools/agxgen/refrast/combos/combo_msaa4_depth.json'))   # {'color0': Image, 'depth': Image, 'stencil': Image, ...}
    img = imgs['color0']
    img.to_bytes()                  # memory bytes of the target's format, row major, no padding (= the capture's rt-color0.bin layout)
    img.mask_bytes()                # one byte per pixel: 0 exact, 1 edge, 2 approx, 3 undefined (do not compare)
    img.to_rgba8_file('x.rgba')     # the monitor's pixel-verdict file (AGXRGB01), 4-byte formats only;  img.to_mask_file('x.mask') writes the mask (AGXMSK01)
    compose(a, b, lambda x, y: x >= 32)   # pixels of b inside the region, a elsewhere, the seam marked EDGE

`render` raises `Unsupported(feature, detail)` (`.feature` is a stable key: `shader_missing`, `shader_source_changed`, `draw_kind`, `texture_format_compressed`, `size_cap`, `lossy_target`,
`layered_rendering`, ...). Work caps (pure Python): 8.5 M pixels, 60 000 vertices per draw, 600 000 fragments (covered + band pixels).

`pack.py` writes the AGXRGB01 file inline in `main()` (no function), so `Image.to_rgba8_file` re-implements the same layout: `b'AGXRGB01'` + `<6I {1, w, h, 0, 0x20, crc32(pixels)}` + the target's
bytes. A test compares header and body.

## Ground truth used for validation

The capture program's own CPU read-back of the target after the pass: `scenes3/<scene>/rt-color<i>.bin`, `rt-depth.bin`, `rt-stencil.bin` (and `rt-L<level>S<slice>.bin` for scenes that render
into a mip level, array slice, cube face or 3-D plane): the bytes of the target in its format, so **no framebuffer-compression decoding (fbc.py) is involved**; a multisample target with
a resolve is read back from the resolve texture. Multisample targets stored WITHOUT resolve (r3_ms4_store) have only the three logged per-sample probe pixels (`msrd px(x,y)=`), compared
as such (12 samples). `fbc.py`, `capture.py` and `scenecache.py` are not needed.

## Confidence classes (what an M4 verdict may demand)

| class | meaning | M4 rule |
|---|---|---|
| EXACT 0 | background, and pixels whose centre is more than one pixel from every primitive edge, whose depth / stencil decisions are clear-cut, whose colour does not go through arithmetic the public rules leave open | **must be equal**. 28.9 M exact-class pixels over the corpus, 0 differ |
| EDGE 1 | within one pixel of an edge (covered or not), line / point pixels, MSAA pixels with partial coverage, pixels whose depth test compared values within 1e-5 without being equal | report separately (count, ASCII map); do not fail the run on them |
| APPROX 2 | interior value that depends on hardware arithmetic: filtered texture samples, block-compressed texture decode, sloped-plane depth (1 ulp), float32 interpolation, the sRGB encoder near a rounding boundary, alpha-to-coverage dither, quad intrinsics, derivatives | must be within 2 codes (8 / 16-bit formats) or 1e-5 (floats, depth); the corpus max is 2 codes, 9e-10 .. 1.9e-9 for float32 / depth |
| undefined 3 | DontCare load never overwritten, DontCare store | do not compare |

Classification is conservative by design: the EDGE band is one full pixel although the snapping error is 1/512 pixel, which is what the hardware's unknown precision needs. A fragment-level
rule: a pixel is APPROX if the shader result (or the framebuffer result after blend) changes when the interpolated varyings are perturbed by a relative 4e-7 (a few float32 ulps), so a
constant colour is never APPROX and a ramp is APPROX only where a code boundary is near.

## Rules implemented

P = public API rule (verified on N corpus scenes that exercise it, all exact-class pixels equal); H = assumption or hardware observation with fewer data than the rule needs; OBS = a
hardware behaviour found by this validation (the rule in the code is what the data says; scenes named).

### Geometry (`raster.py`)

| rule | status | scenes |
|---|---|---|
| clip z in [0, w], near / far clipping when depth clip is on, w > 0 always; no x / y clipping (guard-band free), fragments only inside viewport ∩ scissor ∩ target | P | r3_depthclip, r_viewport, r2_t_vp*, 10 scissor scenes, 5 sub-rect viewports |
| viewport transform (reference 5.5), pixel centres +0.5, depth range znear / zfar | P | all 236; 2 with a depth range |
| fixed-point triangle setup, **8 sub-pixel bits** (1/256 px, ties to even), edge functions in integers | H precision | all triangle scenes. The hardware's precision is UNKNOWN to us. Edge-class pixels equal in 99.65 % (280 698 of 281 695), the rest are named below; with the 1 px band chosen no exact-class pixel was ever affected |
| top-left fill rule for sample / pixel centres exactly on an edge | P | 270 tie pixels in 2 scenes (r_idx16: 88 on the shared diagonal of a quad, 44 covered / 44 not; r3_geo_10k_256: 182, 48 covered / 134 not), all as the rule says |
| MSAA 1 / 2 / 4 / 8, D3D standard sample patterns (reference 5.11), per-sample coverage and depth, resolve | P | r_ms2, r3_ms2_sr, 14 x 4, r_ms8, r3_ms8_sr |
| perspective-correct interpolation, `flat` = first vertex, `noperspective`, `centroid`, `sample` (per-sample shading), `barycentric_coord`, `front_facing` | P | r_vary (91 fs_vary scenes), r2_f_interp_*, r2_f_bary, r2_f_front |
| winding: clockwise on screen (y down) = front when `front_face` is cw; cull front / back | P | r2_t_cull_* (10), r_cull, r2_f_front |
| strips (alternate triangles swapped), restart index for strips only, base vertex, base instance (`[[instance_id]]` includes the base), instancing, indirect arguments, indexed u16 / u32 | P | r_tstrip, r3_restart16 / 32, r_idx16 / 32, r3_basevertex, r3_baseinst, r_inst, r_indirect* |
| wireframe fill = the three edges as lines | H, pixel-exact | r_wire (510 edge-class pixels equal) |

### Lines and points (marked H: least certain; both pixel-exact on the corpus)

* **line**: a parallelogram one pixel wide measured along the MINOR axis (an x-major line is 1 pixel tall, a y-major line 1 pixel wide; NOT a rectangle perpendicular to the segment, which
  produces two pixels in every other row of a 2:1 line), vertical / horizontal end cuts at the end points, then the pixel whose diamond `|dx| + |dy| < 0.5` around its centre contains the
  END point is dropped (the start pixel is kept). All line pixels are EDGE class. r_lines, r_lstrip, r_wire: all pixels incl. interpolated colour equal (3 scenes, 1 329 line pixels).
  Not exercised: lines with fractional width, lines clipped by the viewport, the end rule for lines that end exactly on a pixel centre.
* **point**: a square of `point_size` pixels centred on the vertex (top-left rule), `point_coord` from the corners. r_points, r2_f_pointcoord pixel-exact (264 point pixels each).

### Per-fragment operations (`pipeline.py`)

| rule | status | scenes |
|---|---|---|
| depth test with compare functions, write, D32F / D16 quantisation (unorm round to nearest) | P | less 20 scenes, equal, greater, always; D16: r_dep_d16, r3_d16_only. `never`, `less_equal`, `greater_equal`, `not_equal` are not exercised by any capture |
| depth clamp (`depth_clip == clamp`): clamp the INTERPOLATED depth to [znear, zfar] | P / OBS | r3_depthclamp (clamping the vertices first was wrong, 1152 pixels) |
| fragment depth output (`[[depth(any)]]`), discard | P | r_depth_out, r_discard |
| stencil: compare, all 8 ops, both faces, read / write masks, ref; order stencil-fail / depth-fail / pass | P | 12 scenes: increment clamp / wrap, decrement wrap, replace, invert, zero(not captured), keep; two-sided: r_st_twosided, r3_st_twosided_store; S8-only, D32S8 |
| depth bias (D3D formula: constant * r + slope * max(abs(dz/dx), abs(dz/dy)), r = 2^(exp(max z) - 23) for float, 2^-16 for D16, clamp) | H | r2_t_bias_const, _const_half, _slope, _slope_clamp, r_depth_bias: **all within 1 ulp** (5.96e-8 at 0.5) of the GPU depth, so the formula is probably right; the D16 constant and the sign convention are not exercised |
| blend: all 5 ops, all 19 factors, dual source, blend colour, in float32 arithmetic, source clamped for unorm / snorm | P | r_bl_* (12 scenes): add, alpha, premul, mult, max, min, revsub, const, dual (`src1_color`), mask, f16, off |
| write mask (logical rgba order, also bgra8) | P | r2_t_wmask0, r_bl_mask, r_fmt_bgra8 |
| MRT (4 targets, 8-bit and half) | P | r_mrt4, r_mrt4_f16 |
| sample mask output, sample_id shading, centroid | P / OBS | r2_f_smask, r3_ms4_smask, r3_ms4_sample, r_ms4_sample, r2_f_interp_centroid |
| framebuffer fetch (`[[color(0)]]` input), quad intrinsics (`quad_sum`, `quad_max`, `quad_broadcast`), derivatives (forward difference of the interpolated value, helper lanes extrapolate) | P / H | r2_f_fbfetch, r2_f_quad (1152 pixels), r2_f_dfdx, r2_f_dfdy, r2_f_fwidth |
| `half` arithmetic: every operation rounded to float16, `a * b + c` fused (fast-math) | OBS | r2_f_half (the separately rounded version differs by 1 on 53 pixels, the fused one on none) |

### Targets and formats (`pixfmt.py`)

Load / store actions: clear, load (prefill value or undefined), dontcare -> undefined mask; store dontcare -> undefined; resolve / store_and_resolve; depth / stencil as separate images
(`depth`, `stencil`; `depth32_float_stencil8` is both). Formats: rgba8, rgba8 sRGB, bgra8, r8, rg8, r16 / rg16 / rgba16 unorm, rgba8 snorm, r16f, rg16f, rgba16f, r32f, rgba32f, r32 / rgba8
uint, rgba32 sint, rgb10a2, rg11b10f, depth32f, depth16, stencil8: each has a clear scene or a draw scene (49 clear-only scenes, all equal). Float -> unorm: clamp, round to nearest even (P; ties are common: 0.5 is 127.5).

## Hardware observations (OBS) found by the validation

Each is in the code with the scene names; none was assumed beforehand.

1. **Clear colours are converted from float32**: `0.9` clears to `0xe5` (229.49999), not `0xe6` (r2_clr_L_S: prefill 0.9 / 0.3 read back as e5 / 4d).
2. **A float32 value stored into a half render target by a draw is rounded toward zero** (r_fmt_rgba16f, r16f, rg16f, r_bl_f16, r_mrt4_f16: one half-ulp lower than round-to-nearest on 1 152 pixels of r_fmt_rgba16f alone); **a clear value is rounded to nearest** (r_bl_f16: clear 0.6 reads back 0x38cd, not 0x38cc). Same for rg11b10f draws (truncation, r3_fmt_rg11b10f).
3. **MSAA resolve averages the integer codes and rounds ties up** (sums 250, 210, 170 of four 8-bit samples resolve to 63, 53, 43: r2_f_interp_sample, ...); not round-to-even.
4. **Blending is float32 arithmetic**: reverse-subtract `0.6f - 0.1f` is 127.500005 -> 128; in double it is 127.4999 -> 127 (r_bl_revsub).
5. **Lines**: see above (minor-axis parallelogram, end pixel diamond rule), **centroid** interpolation of a partially covered pixel uses the position of the lowest-numbered covered sample (4x only; mean of the covered samples gave 96 wrong edge pixels).
6. **Alpha to coverage** (ns = 4, r3_a2c, 2970 interior pixels, all equal): covered samples `k = floor(alpha * 4 + 1 - t(x, y))` with the 2x2 ordered dither `t = 1/8` (even, even), `3/8` (odd, odd), `5/8` (odd x, even y), `7/8` (even x, odd y); one sample (r3_a2c_1x): covered iff `alpha >= 0.5`, no dither. On pixels where the triangle covers only some samples the result is NOT simply geometry AND a2c-mask: observed (covered samples m, a2c count k -> samples written), mostly: (3, k) -> k - 1, (2, 3) -> 3, (2, 4) -> 4, (1, 4) -> 2 (115 of 630 edge pixels of r3_a2c differ from the model).
7. **sRGB encoder**: not exactly the standard curve; 3 of 117 thresholds are 5e-5 off (1 code on 70 pixels of r_fmt_srgb8). Pixels within 0.03 code of a boundary are APPROX.
8. **Block-compressed textures**: BC1 / BC3 4-colour palette entries use the 6-bit weights 21 / 64 and 43 / 64 (`(c0 (64 - w) + c1 w + 32) >> 6`, red 255 + blue 255 -> (171, 0, 84), not (170, 0, 85)); BC4 / BC5 / BC3-alpha: the 8-value mode uses 0, 9, 18, 27, 37, 46, 55, 64, the 6-value mode 13, 26, 38, 51 (all 6-bit weights) with `(x + 32) >> 6`; 208 of 210 palette entries seen agree, the two misses are exact halves ((135, 151) sel 3 and 4) that the GPU rounds down while it rounds the other ties up. Decode is therefore APPROX class (max error 1).
9. **Float32 interpolation** differs from double by 1-2 ulps on r_fmt_r32f / rgba32f (about 50 pixels each) and **depth of a sloped plane** by 1 ulp (5.96e-8) on r2_t_depth0, r2_t_bias_*, r3_depthclip / clamp: both are APPROX class.
10. `barycentric_coord` is in the vertex order of the primitive (not the orientation-normalised order the rasteriser uses internally).

## Edge-pixel statistics

Over the 236 compared scenes: exact class 28 933 741 pixels, 0 differ. Edge class 281 695, 280 698 equal (99.65 %). The 997 edge-class mismatches: r3_a2c 115 (item 6); the depth images of r2_t_depth0 / bias_const / bias_const_half / bias_slope_clamp (69 each) and
bias_slope (49), 1 ulp on the sloped plane (item 9); r3_depthclip 26, r3_depthclamp 4; r_fmt_r32f 51, r_fmt_rgba32f 152 (float32 ulps); r_fmt_srgb8 56; r_texf_srgb 118; the linear-filter texture
scenes r_tex_aniso 44, border 37, linear 20, lod 28, mirror 8, repeat 8 (1 code); r3_tex_bc5 5. No mismatch of a plain triangle, strip, index, instance, MSAA or blend edge: at the one-pixel-class level the 8-bit fixed-point
rules agree with the hardware wherever it is testable (the procedural scenes, measured with the work caps lifted: r2_geo_1k, r2_geo_10k, r3_geo_10k_256 all pixels equal,
1.1 M edge pixels in r2_geo_10k; r2_geo8_1k 3.8 M exact + 371 k edge pixels equal, 333 / 338 approx pixels equal, 5 differ by 1 code (8-input average)).

What this does NOT show: the hardware's sub-pixel precision (no tie in any scene tells 8 from 6 or 10 bits except through the top-left tie counts above, which are consistent with >= 8), the
behaviour of very large coordinates, tiny triangles below one sample, or pixel-centre ties in MSAA.

## Validation table (summary; full table `inventory/refrast-corpus.tsv`)

| status | scenes |
|---|---|
| OK (every exact-class pixel equal) | 236 |
| exact-class mismatch | 0 |
| unsupported, named | 35 |

Unsupported: tessellation (r_tess, r_tess_wire, r3_tess_* 4: no tessellator model), mesh shading (r_mesh, r3_mesh_object), tile shading (r2_tile_fn), ray tracing (r3_rt_frag), layered rendering
(r2_f_layered: no capture exists), lossy framebuffer compression (r3_fbc_lossy: the stored bytes are not the rendered pixels), unknown vertex data (r3_vbuf_multi: the description marks the
colour buffer nil), compressed textures that are not decoded (ETC2 / EAC / ASTC / BC6H / BC7: r_tex_astc, r3_tex_astc_8x8, r3_tex_astc_hdr, r3_tex_bc6h, r3_tex_bc7, r3_tex_eac_r11,
r3_tex_eac_rg11, r3_tex_eac_rgba8, r3_tex_etc2_rgb8), and work-cap refusals (r2_geo_* 100k..4m, r2_geo8_*, r3_geo_100k / 1m, r_tiler_big, r2_geo_partial 4096 x 4096; r2_geo_10k and
r2_geo8_1k were run with the caps lifted (`--max-fragments`, see above); r2_geo8_10k was not run to the end; r2_geo_1k fits the default).

Shader registry: 50 of the 63 distinct (function, source) pairs of the descriptions are implemented, covering 438 scene-shader uses; the 13 missing are mesh / object / tessellation / ray tracing /
tile / layered functions. A function is looked up by name AND the SHA-1 of its MSL text: a changed source is refused (`shader_source_changed`), an unknown name is refused (`shader_missing`).
Every transcription was validated against the capture it belongs to; the errors found that way: `fs_mrt` colour 1 (`in.col.gbra` was typed as `gbar`), fused half arithmetic.

## Limits

* Pure Python, small images: the caps above; no compute, indirect command buffers, visibility (occlusion) results, programmable blending, tessellation, mesh, ray tracing.
* Shaders are hand-transcribed, not compiled: a new MSL function needs a new Python function (and its hash) in `shaders.py`.
* Texture sampling: nearest, linear, mip, anisotropy (approximate: the hardware's lod and weight arithmetic is unknown), address modes incl. border / mirror, 2D / array / cube / 3D (nearest only), generators
  `texel8_pattern`, `hash_bytes`, `half_ramp`, `float_ramp`, `bc1_blocks`, `bc3_blocks`, `r3_ctex_blocks` (BC4 / BC5). The generator rules are re-implemented in `texture.py` (the builder's
  materialiser did not exist yet).
* Depth bias and the alpha-to-coverage / centroid rules rest on one pattern each (H).
* Per-sample depth / stencil of multisample targets stored without resolve are not comparable (no read-back exists); MSAA depth is therefore only exercised through the colour result.
* Not exercised by any capture, so only public-rule status: depth compare `never` / `less_equal` / `greater_equal` / `not_equal`, stencil `zero` as an op, 2x / 8x with depth, blend `subtract`, `min` / `max` with
  factors ignored, snorm blending, integer-format blending (none: integer targets do not blend).

## How M4 should use the mask in a hardware verdict

1. Render the combination description with `render`; take every target the description stores (`undefined` pixels are skipped: `mask == 3`).
2. Run the replay, read the target back in the target's format (same layout as `Image.to_bytes()`).
3. **Verdict**: PASS only if every EXACT pixel is equal (byte for byte) and every APPROX pixel is within the tolerance above. Report EDGE pixels separately: count of equal / different, the ASCII map
   (`corpus.ascii_diff`), and the max error; a handful of EDGE differences along primitive edges is expected and says something about the hardware's rules, not about the run. A large EDGE
   mismatch (more than about 2 % of the edge pixels of a plain scene) deserves a look; so does any EXACT mismatch (the rasteriser or the description is wrong: both have been wrong in this
   project, see the observations).
4. For a pass on the monitor's pixel verdict (`agxfw render 17`): `Image.to_rgba8_file` (4-byte formats); the mask goes alongside as `.mask` for the host side compare.
5. Combination descriptions that add shaders must register them in `refrast/shaders.py` first; the registry refuses anything else.

## Combination scenes (`refrast/combos/`, generated by `combos/make_combos.py`, no capture exists)

| file | combines | hand-checked in `tests/test_refrast_combos.py` |
|---|---|---|
| combo_depth_blend_2draw | depth test less + alpha blend + two overlapping triangles in two draws | (12,54) (30,40) (50,45) colour and depth |
| combo_scissor_cull_viewport | viewport sub-rect + scissor + back cull with ccw front | (32,32) red, culled blue, scissor and viewport exclusion |
| combo_stencil_mask_then_draw | stencil replace pass without colour write, then a stencil-equal draw, D32S8 | cyan inside the mask, background outside, stencil values |
| combo_msaa4_depth | MSAA 4x + depth + resolve | A in front of B, B alone, an edge pixel mixing red and blue |
| combo_mrt_writemask | two colour targets with write masks `rb` and `a` | 229,102,26,204 / 51,102,153,128 |
| combo_bias_equal | depth bias + depth equal in a second and third draw | green where equal passes, depth 0.51392 (H) |

## M4: the combination sets use this rasteriser (m4/, M4.md)

`m4/make.py` writes 43 further combination descriptions (`m4/combos/`; 16 tier A, 14 tier B, 13 tier C = not buildable) and `m4/run.py` renders each buildable one (30) with `render` for the hardware sets (`gen_c_*`, `./scratch/agxgen/m4`). What was learned about the rasteriser:

* **No change was needed.** All 43 descriptions render (0.0 .. 0.3 s each) with the shaders already registered (vs_main / fs_vary, vs_inst, fs_mrt, fs_tex, fs_depthout, fs_const ...), and the hand-checked pixels of `tests/test_m4_combos.py` (viewport mapping, remapped depth, D16 rounding, stencil masks, blend arithmetic, culled triangles in a draw with several triangles, strips with flipping winding, first index / base vertex, vs_inst, texel8 and BC1 lookups) agree with it at once. Not-yet-captured rules now exercised by a description (public-rule status P, no hardware data yet): depth compare never / less_equal / greater_equal / not_equal, stencil read / write masks and a non-zero reference with `replace` / `increment_wrap`, explicit scissor together with a sub-rect viewport (fragments only inside both), cull on strips and inside multi-triangle draws, MSAA under a scissor, MSAA 4x with depth, fragment depth output with greater / greater_equal.
* **Choices the verdict forces on a description** (no rasteriser change, but write them in a new description): stay away from half-code ties of blend results (a blend alpha 0.5 of a 255 channel over an even code is exactly .5 and class EXACT: float32 resolves it one way, another operation order the other) and of 16-bit depth codes (a depth that remaps to k + 0.5 flips between neighbouring codes on a sloped or float-rounded plane); do not use a clear colour whose sRGB encoding is near a code boundary (clear pixels are class EXACT although the sRGB encoder is only approximately known: b10 keeps the captured clear).
* **Limits seen**: a multisample depth surface stored without resolve has an image (`resolved=False`, box-filter, information only) but no read-back to compare; the monitor's RGBA8 view (`run.rgba_view`) of an f16 / f32 / rgb10a2 / depth target loses precision, so those sets carry exact `.bin` files for a host-side compare next to the `.rgba`.

### Classification of the six descriptions above

| file | tier | why |
|---|---|---|
| combo_scissor_cull_viewport | A | builds from the r_bl_off key class (`m4/missing.py classify_six`) |
| combo_depth_blend_2draw | C (= c01) | no pipeline with depth32f AND blend |
| combo_stencil_mask_then_draw | C (= c09) | colour write mask none on a d32s8 pass |
| combo_msaa4_depth | C (= c03) | no pass programs for 4x + depth32f clear / dontcare; no pipeline with this key |
| combo_mrt_writemask | C (= c04) | two targets (builder rule: four equal targets only) and per-target write masks |
| combo_bias_equal | C (= c08) | three draws (the captured bias pass has two); `a02_bias_swapped_draws` is its buildable relative |

## s2 additions (2026-11-22)

* `FragCtx.edge`: a registered fragment function may set `c.edge = True`; the pixel becomes EDGE class (not required). s2b sets it when a float compare of the GLSL source had inputs closer than 2^-12 (relative to max(1, |a|, |b|)).
* `glslmini` features (`Program(src, features=...)`): `discard`, `texture` (texture(sampler, coord) through refrast's `c.sample`), `uniform`, `vertex` (gl_Position, gl_VertexIndex); bit operators on integers; `mix(x, y, bool)` as select; several outputs by `layout(location = k)`.
