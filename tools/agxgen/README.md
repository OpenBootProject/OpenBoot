# agxgen

Python (standard library + pytest) tool for the Apple M5 GPU render command structures: it decodes a captured render pass into typed objects
and encodes them back byte for byte. The structures are declared once, in XML field descriptions (`agx3_*.xml`); `genpack.py` generates the
Python codecs and the C99 headers from them. No hardware, no binaries. Run everything from the repo root as `python3 -m tools.agxgen <cmd>`.

## Layout

| file | role |
|---|---|
| `agx3_cmd.xml` `agx3_user.xml` `agx3_desc.xml` | field descriptions: VDM stream and PPP records / submit header, user block, trailer / descriptor objects |
| `genpack.py`, `packrt.py`, `gen/` | generator (language in GENPACK.md), the one runtime every generated module imports, generated `agx3_*pack.{py,h}` and `agx3_packrt.h` |
| `capture.py` | the only reader of the capture directory format; `Scene.symbolize` is the one symbolisation policy of every decoder |
| `walk.py` `stream.py` `ppp.py` `userblock.py` `desc.py` | stream delimiting, typed VDM stream and PPP records, submit command, descriptor objects and ESL blobs |
| `decode.py` | one pass as one model: `decode_pass`, `encode_pass`, `diff_pass` |
| `coverage.py` `unknowns.py` `inventory.py` | byte coverage, values of unknown fields, block histograms over the corpora |
| `scenecache.py` | the one corpus selector and scene cache |
| `classtables.py` | per-program-class value tables of the words a generator does not compute (static analysis / Q9), with status, evidence and `KNOWN_EXCEPTIONS` |
| `varying.py` `shifted.py` `sitecompare.py` | fields that vary over the corpus (and the constants that became XML defaults); shifted-address round trip; relocation sites of the hardware-proven containers against agxgen's |
| `container.py` | AGXRPL01 replay container (CONTAINER.md) |
| `build.py` `rules.py` `layout.py` `formats.py` `progprops.py` | M2 builder: scene description + blob store + documented rules -> `decode.Pass` (`build_pass`); the rule table with status and evidence; the role vocabulary and pool model; render-target formats; program-property table (`blobs/props.json`) |
| `pack.py` `fbc.py` `bytecov.py` `cmpset.py` `m2report.py` | the built pass as a replay set (`python3 -m tools.agxgen build <scene.json> --out DIR --name gen_x`); framebuffer codec; byte coverage against a capture; comparison with a proven container; report tables |
| `scenedesc.py` `mkscenes.py` `scenes/` `schema/` | scene descriptions of the corpus-3 scenes (SCENES.md) |
| `compose.py` `sets_m3f.py` | M3f: per-item donor lookup (instance keys per pipeline launch, context donor, USC / ETAB chain allocator with gap tokens, pipeline join with re-resolved sites; BLOBS.md); the `_r2` rebuild of the counterpart sets (`python3 -m tools.agxgen.sets_m3f --out DIR`) |
| `scoreboard.py` `gensets.py` | M3: GENERATED / DIFF / UNSUPPORTED / ERROR of every corpus-3 scene (`python3 -m tools.agxgen.scoreboard --out inventory/m3-scoreboard.tsv`; the GENERATED set is snapshotted in `tests/data/m3_generated.txt` and may only grow); generated counterparts of the hardware-proven sets with comparison, `sets.patch` and hand-over table (`python3 -m tools.agxgen.gensets --out DIR`) |
| `m5a.py` `setindex.py` | M5a: sets that follow from the answers Q16..Q20 (`python3 -m tools.agxgen.m5a --out ./scratch/agxgen/m5a`: `gen_sz_256x256_tl64_r2`, handover.md); `setindex` keeps the ids of the earlier index (`--pin`, default `./scratch/agxgen/all/index.tsv`), appends new sets after the highest id and moves a superseded one to superseded.tsv; rule changes: `scissor_region_clip` (P, hardware fact), `tile_bg_program_flag` (P, hardware fact, no longer a lookup), `program_heap_size` (H by census), M4.md section 10 |
| `m5b.py` `m5b_sets.py` `drift.py` | M5b: eight m4 sets whose files on disk were not what the code builds, rebuilt as `_r2` (`python3 -m tools.agxgen.m5b --out ./scratch/agxgen/m5b`); `drift.py` rebuilds every current set of the index and compares it with its files (`python3 -m tools.agxgen.drift`; tests/test_drift.py runs it in the suite) |
| `rb.py` `rbreport.py` `rbgen.py` | rb stream: replay sets of the macOS render-speed benchmark captures (scenes5) for `agxfw render 19`: capture-derived `rb_<scene>` through the shared mkset14 / exp3 (AGXEXP03) pipeline, offline checks, limits, handover.md (`python3 -m tools.agxgen.rb build|check|handover --out ./scratch/agxgen/rb`); the generator on the 12 scenes (`python3 -m tools.agxgen.rbgen --scratch DIR --out ./scratch/agxgen/rb`) |
| `bscene.py` `blobpack.py` `s3.py` | S0 of the driver-night plan (DESIGN-3.md): the build scene interchange format `agxgen-buildscene/1` (loader, dumper, builder; below), the program pack writer / reader / placer (BLOBPACK.md), the s3 batch of own-shader sets (`python3 -m tools.agxgen.s3 build --out ./scratch/agxgen/s3`: two draws, indexed u16, depth LESS in both orders, textured quad; `handover.md`, `<set>.scene.json`, `packs/`) |
| `tests/` | pytest; scene tests skip when `./scratch/src` is absent |

## Commands

    python3 -m tools.agxgen --help                       # decode-stream, decode-submit, decode-desc, coverage, unknowns, inventory,
    python3 -m tools.agxgen diff r2_t0 r2_t_2tri                    #   genpack, container info, diff (one line per differing field; pass_id is ignored by default,
                                                                    #   --no-default-ignore compares it)
    python3 -m tools.agxgen.varying                                 # inventory/varying-fields.tsv;  python3 -m tools.agxgen.sitecompare  # inventory/container-sites.tsv

## Builder (M2)

`build.build(desc, store)` builds the user-mode side of one pass for the plain triangle class (one colour attachment, one non-indexed draw: r2_t0, r_tri, r2_t_vp) and returns a `Built`
(`.pass_` = the same typed `Pass` as `decode_pass(scene, canonical=True)`, `.regions` heap records and tables, `.layout`, per-field provenance `field_counts()`). Inputs are the description, the
blob store (programs by key, never by scene), `blobs/props.json` (user-block words that travel with the programs; `python3 -m tools.agxgen.progprops extract`), `rules.py` and an explicit,
counted `overrides` dict. `python3 -m tools.agxgen rules` prints the rule table. `decode_pass(scene, canonical=True)` renames the capture's pools (L0.., D0..) to the layout vocabulary
(STREAM, STATE, CTXSW, ATTACH, ESL_F ...) so a built and a decoded pass compare with `diff_pass(a, b, normalize_blobs=True)`.

## Builder (M3)

The M2 builder grew family by family (one `rule:<id>` per addition in `rules.RULES`, status P / H and evidence): raster state (cull, viewport, scissor with the tile-aligned region-clip-only case, write mask, wire fill,
depth clamp, any target size of a 4-byte format), draws (several draws, several pipeline launches, instancing, primitive types, indexed u16 / u32 with restart, base vertex, vertex buffers at offsets, one 4-byte inline
constant), depth32f and depth32f_stencil8 attachments (depth function / write / bias, stencil faces, two-sided, stencil store), blend / discard pass types, blend constant, varyings with interpolation qualifier,
barycentric, constants-heap regimes (buffer data inline at +0 for the run_render programs, in the +0x2d00 record from +0x4d00 for run_render2 / run_r3_geom).  What it does not build it refuses:
`NotSupported(reason, features)` lists every unsupported feature of the description (stable keys), which the scoreboard ranks.  earlier-pass setups, Load / DontCare actions, depth-only and S8 / D16 passes, textures and samplers, tessellation, mesh, ray tracing, indirect and visibility are refused.  A scene whose only difference
to its capture is the USC-heap offset of the pass-program code records (a donor convention) is GENERATED with the placement flag (M3b: compared as item + offset).

## Builder (M3b)

`buildclear.py` builds the passes without draws whose clear runs as TA kernels (reference 5.8): the stream of eight PPP records and two kernel launches (`t32` and a per-bytes-per-pixel multiple), `D0Clear`,
the two D1 sets, user block / trailer of the class, programs by key from the store; twelve colour formats (one row each, `buildclear.CLEAR_FORMATS`), sizes 31x31 .. 3840x2160.  `build.build` dispatches to it for a
description with no draw.  Other changes: draw passes of the other colour formats (tile format word, attachment tail block, PBE state without sRGB, integer clear colour), render-target sizes from the framebuffer
codec geometry (`formats.rt_layout` = `fbc.Layout`), a target under 16 KiB is a sub-range of the constants pool at +0x5000 (rule `subrange_target`).

Layout policy.  Where the driver puts the vertex data of a pass (inline at CONST+0 for the corpus-1 programs, in the record at CONST+0x2d00 from +0x4d00 for the others) is not predicted by any property of
the description over corpus 3 (buffer count, size, name, content, creation order, shaders all fail; the programs differ, the API calls do not).  It is therefore a named input of the builder:
`build(..., policy='inline' | 'region')`, default `'region'`; the policy is part of the donor key.  The test harness chooses it per scene (`blobstore.harness_policy`: 'inline' for scenes whose capture program
is `run_render`) and the scoreboard counts it in its own column (`layout_policy`), apart from overrides.  `build.py` never reads the provenance.

Placement.  The scoreboard compares pointers into the USC heap as (item, offset inside the item): a scene whose only difference to the capture is the heap offset of a pass-program code record counts as
GENERATED with the column `placement_differs_from_macos` set (13 scenes).

## Builder (M3d)

Leftovers flipped by a rule each (all H, one scene or one pair; `python3 -m tools.agxgen rules`): `depth_output` (`[[depth(any)]]` in the fragment function: pass type PunchThrough, conservative depth 0, one flat varying, D5 word = pointer to the 0x90-byte `DepthOutBlock` at D1+0xbb0), `viewport_array` (two viewports / scissors:
`PppViewportArray2`, scissor entries k + 1, `[[viewport_array_index]]` output not a varying), nil vertex-buffer slot 1 of r3_vbuf_multi (no pointer, the slot-2 pointer lives in the vertex ESL record of the pipeline's donor), `lossy_target` (half data plane, target at +0x800 of the driver pool, texture-state byte 0x30), `msaa_depth` / `depth_dontcare`
(the 4x depth plane is a private surface RT_MS0, the colour surface RT_MS1), `layered_target` (four-slice array target), `msaa_ta_clear` (TA clear of a 4x target with resolve: two entries, four launches).  Passes that follow an earlier render pass are NOT built; the finding is in `m3d-report.md`
section 2: the later pass writes its objects from offset 0 over the pools of the earlier pass (stale bytes survive), the two kernel argument sets are packed (`CompactSetA` 0xa0 bytes, `CompactSetB` 0x60 bytes, or a `StoreSet1` / `AttachSet1`), and `desc.compact_objects` decodes them (an extent that still holds bytes of the earlier pass stays untyped).

## Builder (M3e)

`prefill.py` builds a pass that follows an earlier render pass (the static analysis / Q16: the earlier pass is a separate, finished command buffer; its pools are recycled, the later pass is packed from offset 0 of the same pools and writes only what it sets):
the earlier pass is BUILT from the setup step of the description (`earlier_pass_description`: same target, Clear / Store, the step's clear value; no draws), the later pass by the builder of its class
(`PrefillClearBuilder`: TA clear kernels; `PrefillBgBuilder`: the no-draw background path, `buildbg.py`; `PrefillDrawBuilder`: draws), and `overlay` writes the later pass over the earlier pass's pool image: bytes the later pass did not write
stay (typed objects / blobs where an object of the earlier pass survived whole and the decoder would type it, raw `stale` regions with their address sites otherwise; fields of the later pass's own D0 / attachment objects that no rule sets keep the earlier bytes).
`buildbg.py` is the draw-class pass without draws (stream of three PPP records, the draw-class sets, D0Draw, background / end-of-tile programs by key): the 1x1 clear is its plain member.  The render target before the pass is what the earlier pass left in it
(`Built.pre_images`: a cleared lossless target = the codec's solid records of the clear colour; `pack.make_expected` writes it as the pre-pass image, flag 1).  Rules: `earlier_pass_overlay`, `prefill_compact_sets`, `prefill_eot_args`, `bg_words`, `nodraw_pass`, `va0_slots`, `ta_clear_float32`
(all H, one scene per action tuple; the open-questions list Q18).  GENERATED: r2_clr_{C_S,C_D,D_S,D_D,L_S,L_D}, r2_clrdraw_{D_S,L_S}, r2_f_fbfetch, r2_clrsz_1x1.  r2_clrdraw_C_S is a DIFF (the D0-header copy of a B program lies at another offset, tests/test_prefill.py);
the depth / stencil-only scenes and the render-target-view scenes are refused with a feature key each.  Details: m3e-report.md in the SDD directory.

## Builder (M3f)

Per-item donors (`compose.py`, BLOBS.md "Per-item donors"): a pipeline launch's items are keyed by the pipeline / earlier-pass / draw-shape key, the scene context by the scene key without draw count and per-draw kind; a launch the context donor lacks is joined from another scene and the heap records are re-placed by the allocator (rule `usc_chain`, gap tokens for the driver's variant records, carried: Q19 A).  Leftovers: r2_clrdraw_C_S (the D0-copy offset follows the B program variant: 8 of 8 scenes) and r3_ms4_store (the unattached 1x texture is `spare_resolve` of the description) are GENERATED; the occlusion-query scenes are refused with their exact reason (Q19 B).  Rules that are one-scene values or tables are marked LOOKUP in the rule table (`rules.LOOKUPS`) and counted by the scoreboard (`fields_by_lookup`).  The pipeline heap pool has the size of the donor's heap item.  Details: m3f-report.md in the SDD directory.

## Build scene format (agxgen-buildscene/1)

`bscene.py`.  A build scene is a PURE description of one render pass of the class the user-mode driver generator makes; it is the interchange with the C generator in the Windows user-mode driver: the same JSON is
produced by C and by the dumper, both are built into a replay container and the outputs are compared byte for byte.  It names no GPU address, no captured scene, no blob; it is versioned (`format` + `version`),
closed (an unknown key or enum value, or a combination the builder does not support, is an error, never ignored) and uses only JSON values (numbers, strings, booleans, null, arrays, objects).  No Python object
is implied: floats are JSON numbers (float32 data is written as the exact double of each float32), hex is lower-case digits.

    python3 -m tools.agxgen build-scene <scene.json> <out.rpl> [--shaders DIR] [--pack FILE]     # set (replay container) from a description; --pack: through a program pack
    python3 -m tools.agxgen dump-scene  <set.json> <out.scene.json>                              # description of a set (its agxgen-scene/1 sidecar); refuses what the format cannot carry

| key | value |
|---|---|
| `format`, `version` | `"agxgen-buildscene"`, `1` |
| `name`, `why` | set name (also the container's name); free text or null |
| `target` | `{width, height, color: [{format, load: "clear", store: "store", clear: [r,g,b,a]}], depth: null or {format: "depth32_float", load: "clear", store: "store", clear: f}}`; 1 colour target of any `scenedesc.FORMATS` name or 4 rgba8 colour targets (the builder knows no other counts), 1 sample; `format` is a name of `scenedesc.FORMATS` |
| `pipeline` | `{vs, fs, depth_states: [{compare, write}], cull, front_face, fill, depth_clip, blend: "off", write_mask: "rgba"}`; `vs` / `fs` are SHADER KEYS; `compare` one of never, less, equal, less_equal, greater, not_equal, greater_equal, always; a depth test needs `target.depth`.  `depth_states` numbers the depth-stencil state OBJECTS of the pass: a draw naming another number than the draw before is a state change in the stream even when the contents are equal (the capture of the depth scene does exactly that: two equal objects) |
| `viewport` | `{x, y, w, h, znear, zfar}` |
| `scissor` | null or `{x, y, w, h}` (integers; null = not set) |
| `vertex_buffer` | `{slot: 0, data: [segment, ...]}`: 48-byte records (`float4 pos, float4 col, float2 uv, float2 pad`) |
| `index_buffer` | null or `{type: "u16" or "u32", data: [segment, ...]}` |
| segment | exactly one of `{"f32": [numbers]}`, `{"u32": [ints]}`, `{"u16": [ints]}`, `{"u8": [ints]}`, `{"hex": "digits"}` (little endian, concatenated in order) |
| `texture` | null or `{slot: 0, format: "rgba8_unorm", width, height, mip_levels, contents: "texel8_pattern"}`; `texel8_pattern` is the rule of `bscene.TEX_RULE` (r = 0x10 x + 1, g = 0x10 y + 2, b = 0x40 + 0x30 level + (x xor y), a = 0xff per texel and mip level, rows tightly packed) |
| `sampler` | null (iff no texture) or `{slot: 0, min_filter, mag_filter, mip_filter, address_s, address_t, address_r, max_anisotropy, lod_min_clamp, lod_max_clamp, compare, border_color, normalized_coordinates}` |
| `draws[]` | `{kind: "draw", primitive: "triangles", depth_state, first, count, instances, base_instance}` or `{kind: "indexed", primitive: "triangles", depth_state, index_offset (bytes), count, base_vertex, instances, base_instance, primitive_restart}`; `depth_state` indexes `pipeline.depth_states`; all draws use the one pipeline |

Fixed per scene class (not in the file; the class constants of the builder): creation order buffers, targets, pipelines, queue; blend off; render-target texture storage shared, lossless, usage render_target + shader_read
(depth: render_target); stencil none; one raster state object; Metal shader prelude text (`bscene.PRELUDE`).  A shader KEY resolves through the shader table `shaders.json` next to the scene (`bscene.ShaderTable`):
stage, the function text of the description, the GLSL text the reference rasteriser evaluates, the code record, the donor scene.  The C generator does not read the table: it needs the key (to find the program pack)
and the program hashes in the pack key.  The format carries no stencil, blend, MSAA, two or three targets, indirect, instancing beyond a count, or several pipelines: `from_desc` raises for a description that has them.

Tests: `tests/test_bscene.py` (validation; every corpus-3 scene of the class dumps and rebuilds into the same agxgen-scene/1 dict; the s3 sets: build(dump(set)) == set byte for byte).  Program packs: BLOBPACK.md.

## Tests

    cd tools/agxgen && python3 -m pytest tests -q        # about 8 minutes, corpus 3 only (the corpus-wide tests share one decode of all 271 passes); add --all-corpora for corpora 1 and 2 (about 10 minutes)

## Regenerate the codecs

After editing an XML file: `python3 -m tools.agxgen genpack --all` (writes `gen/`; the tests fail while `gen/` is stale).
`genpack <xml> --check` validates one file only.

## Field status in bits

`python3 -m tools.agxgen genpack <xml> --stats`: bits per struct (and the sum of the rows, a nested struct is counted again in its parents) by status:
P proven, H inference, U unknown (`unk_*`), zero (`zero_*`: zero in every captured object). `status` is mandatory on every field (no default); P needs a source, named in
`evidence="..."` (render_state row, reference statement, ANSWER block, fact number or a one-change scene pair; `tests/test_genpack.py` fails for a P field without evidence). Before the
| `agx3_desc.xml` | 14945 | 3020 | 14658 | 21777 | 54400 |

| file | P | H | U | zero | total |
|---|---|---|---|---|---|
| `agx3_cmd.xml` (stream, PPP records) | 2467 | 503 | 2406 | 1120 | 6496 |
| `agx3_user.xml` (all structs) | 1822 | 2175 | 1330 | 16753 | 22080 |
| `agx3_user.xml` `UserBlock` alone (2512 bytes) | 1534 | 2039 | 1178 | 15345 | 20096 |
| `agx3_desc.xml` | 14945 | 3020 | 14658 | 21777 | 54400 |

## Corpora

Capture corpora live under `./scratch/agxcap-m5-*` (ids 1, 2, 3; corpus 3 re-captures 1 and 2 and is the default). One selector, `scenecache.py`:

| switch | selects |
|---|---|
| (none) | corpus 3 |
| `AGXGEN_ALL_CORPORA=1` or `pytest --all-corpora` | 1, 2, 3 |
| `AGXGEN_CORPORA=2,3` | the listed ids, in that order; beats `AGXGEN_ALL_CORPORA` |

The same selection holds for the tests, `coverage.py --corpus` and (when set) `unknowns.py`; `inventory.py` and `unknowns.py` default to all three.

More: GENPACK.md (XML language, generated API), CONTAINER.md (replay containers), SCENES.md (scene descriptions).

## Fix pass 1 (2026-11-21): the checks see

* `reach.py`: reachability closure over every pointer of a built image, a capture or a replay container (typed address fields incl. the 32-bit words of the per-draw record, header and trailer,
  relocation forms inside opaque items, ESL targets, USC records by their size word); extents per allocation kind are documented there.  `bytecov` calls a captured device byte `unreached` only
  outside every range the capture's own pointers reach; `scoreboard` reports a missing reached byte in any role, a dangling pointer and a moved code record as a problem; `indep` re-runs every
  check with the scene's own items and its program-property votes withheld.
* `build.finish_regions`: generated content clips donor items, no two placed pieces of one pool may overlap (`OverlapError`); `Built.placed` is keyed by local name.
* `layout.SmallHeap`: one allocator rule for the constants pool after the driver records (cursor 0x4d00 + bound buffers, tag-plane blocks 0x1000-aligned); `layout.next_va`: pool VA rule of hardware fact.
* Scene description field `creation_order` (from the Metal sources): the layout regime derives from it, nothing reads the capture program.
* `gensets` refuses sets with dangling pointers, reports NOT COMPARED instead of zeros, aligns segments, lists unmatched segments and gates relocation sites by named classes; `audit.py` runs the same
  on the sets already on disk (`inventory/sets-audit.tsv`).
