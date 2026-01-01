# agxgen blob store (blobstore.py)

Phase 1 of agxgen generates the render command stream but not the shader code or the small driver programs (ESL programs). Those are copied bytes taken
from a capture, named, with their address sites known so that they can be placed at other addresses. `blobstore.py` is that store. It interprets no
instruction: the only structure it uses is the documented relocation forms (esl / shdr / jmp / q64 / sh4 of `container.py`) to find and re-encode
address sites, and the framing words of two record heaps (below).

    python3 -m tools.agxgen.blobstore extract-all     # corpus 3 (271 scenes) -> ./scratch/agxgen/blobs/<sha256>.bin + tools/agxgen/blobs/{items,scenes/*}.json
    python3 -m tools.agxgen.blobstore stats           # the sharing table of this file, from the manifests only
    python3 -m tools.agxgen.blobstore show r2_t0      # items, pipelines, facts of one scene
    python3 -m tools.agxgen.blobstore census          # esl / shdr / jmp sites against the 130 hardware-proven containers

    extract(scene) -> Bundle        place(item, role_addr_map, params=None, targets=None) -> bytes        Store(payload_dir, manifest_dir)

Payloads (2.4 MB for corpus 3, 1.95 MB of it the device heaps) are outside git; the manifests (2.8 MB JSON) are in git. Corpus 3 has 271 render scenes
with one pass each; `r_dep_d24s8` and `r_rt` have no render pass.

## Items

An item is one contiguous byte range with provenance. Stored payloads are in a canonical address frame (every site encoded for `canonical_base(role) +
offset`, USC at 2^40, everything else in its own 256 MiB slot below 2^44), so two items that differ only in where their targets were are stored once.
`Item.name = <family>/<16 hex of sha256(family, payload, site identity, holes)>`.

| kind | what | families |
|---|---|---|
| `device` | constant per device / driver build | `prefix_usc` (USC heap records before the first compiled program), `prefix_etab`, `heap` (the 0x70000-style program heaps) |
| `pipeline` | belongs to one (vs, fs, formats, ...) pipeline | `esl` (vertex ESL block `vs_esl`, fragment ESL block `fs_esl`, mesh programs `ptr_esl`), `code` (USC records reached by their shdr / jmp / CF-binding word: `vs_code`, `fs_code`, `fs_cf`), `const` (ETAB records reached by their esl pairs: `vs_const`, `fs_const`) |
| `pass_program` | background / end-of-tile / fast-clear programs | `esl` (tags `background_args`, `partial_background`, `eot_a`, `eot_b`, `partial_eot_a`, `partial_eot_b`, `kernel` = the two driver kernel launches of a fast clear, `extra`), plus the `code` / `const` records they reach |
| `template` | fixed shape with holes | `va0` (the VDM state table at VA 0; holes = the varying-component word of each entry, values in `Bundle.params`), `ctable` (tables of the constants heap) |
| `scene` | per-scene content, not a program | `ctable` (CONST[0:0x800], inline buffer data), `args` (attachment descriptors of fast-clear passes), `codepool` |

Kind and tag belong to the bundle (a record reached by an eot program in one scene and by a fragment shader in another is one item with two uses); the
manifest lists every `kind/tag` an item was used as. Sites: `Site(offset, kind, role, target, item, item_off)`. Roles are canonical (`USC`, `ETAB`,
`CONST`, `VA0`, `HEAP_<sha8>`, `CODE_<sha8>`, `GAP<k>`, `RT<k>`, `ATT`, `DESC`, `FDATA`, `ESLV`, `ESLF`, `POOL_<scene role>` ...; a second allocation of one class gets
`_2`). A site into a device role keeps its target offset in the identity; a site into a per-pass pool or render target is a **parameter site** (identity:
offset, form, role): the generator chooses where those pools are, the capture's choice is in `site_targets` of the scene manifest. A site into a heap record is
identified by (record item, offset inside the record), so an eot program is the same item wherever the driver put its code record; `place` takes
`'@<item name>'` keys to move a record.

The capture's own frame is `Bundle.addr_map`; `place(item, bundle.addr_map, bundle.params[local])` reproduces the captured bytes exactly (tested for all 271 scenes);
shifted maps (each role by a distinct 64 KiB multiple, USC and VA 0 fixed) read back through `container.GET` (tested).

### Heap records

The USC heap (VA 2^40) and the table at 0x10000040000 (ETAB) are chains of records: u16 size at the record start, the next record at start + size, all zero
after the last (true for all 271 scenes; only 64-byte multiples occur). An item there is a whole record; no record holds a shdr / jmp pattern with a heap target, so
records are position independent, as long as they sit 0x40-aligned (the shdr constraint) and the heap stays at 2^40.

## What is the same on every scene (device)

| region | identical | note |
|---|---|---|
| USC heap `[0, 0x26c0)` (7 records: the driver kernels and cluster helper, 9920 bytes) | 270 of 271 scenes, byte for byte | `r3_rt_frag` has another record set from 0x640 (7626 bytes differ); it is a second `prefix_usc` item (1600 bytes: everything before the first record the pass reaches) |
| USC heap beyond `0x26c0` | no | the scene's compiled programs: vertex, fragment, CF tables and the background / end-of-tile / clear libraries, in the order the driver compiled them; on average 18.2 records per scene, 3.8 of them reached by the pass |
| ETAB `[0, 0x140)` | 270 of 271 | the same scene is the exception; the rest are ESL constant records per program (reached ones are `const` items) |
| program heaps (0x10000090000 and its neighbours, 0x70000 bytes, `HEAP_<sha8>`) | one 458752-byte item in 228 scenes; 5 more items (16, 2, 2, 2, 1 scenes; 0x3c000 and 0x70000 heaps) | the background programs of most scenes (`shdr` targets +0x140...) live here; the address varies from scene to scene (0x80000 .. 0x8190000), the content does not |
| VA 0 table | 7 shapes (206, 44, 10, 8, 1, 1, 1 scenes) | 0x40-byte units: entries `{0x80..}, {0x10100000, w1 ..}`, a trailer unit with the remaining size; the shape follows the entry count, w1 is the pipeline's varying counts (Q6) = a hole |
| CONST `0x10000018000` | `[0x800, 0x1900)` constant in 250 of 251 scenes; the sample-position / dither tables from `0x2d00` in several variants (`ctable`, 47 distinct) | `[0, 0x800)` is inline buffer data of the scene (31 distinct, `scene`); in 20 scenes the table is a pool allocation, the canonical role is by VA |
| Z58 `0x10000058000` | zero everywhere except one page of one scene; never reached | not stored |

## What depends on what

Corpus-3 counts, from `stats` (snapshot `tests/data/blobstore_stats.txt`). Scene attributes come from `scenes/<scene>.json`; a **key** is an attribute tuple that predicts
the item; conflicts = scenes whose item differs from the majority item of their key class.

| item | distinct | key | conflicts |
|---|---|---|---|
| `background_args` (233 scenes) | 12 | samples + per-target (format, load, store, resolve) + prefill | 3 (of 233) |
| `partial_background` (219) | 11 | the same | 5 (219) |
| `eot_a` (271) | 17 | the same | 4 (271) |
| `eot_b` (41) | 5 | per-target (format, load, store, resolve) | 2 (41) |
| `partial_eot_a` (22) | 5 | samples + per-target tuple | 0 |
| `partial_eot_b` (230) | 19 | samples + per-target tuple + prefill | 6 (230) |
| fast-clear `kernel` launch programs (38 scenes, 2 each) | 10 | per-target tuple + depth/stencil (format, load, store) | 0 |
| `extra` (51) | 11 | per-target tuple + draws | 5 |

The program does not depend on the target size (size only removes 2-3 residual conflicts), nor on the vertex work; it does depend on the sample count and on the formats and
load / store / resolve actions of the attachments. `prefill` (the scene ran an earlier pass that touched the target) empirically selects the shorter fast-clear flavour of the end-of-tile
program (192 instead of 368 bytes) of the r2_clr_* family; the scene description does not say why. Residual conflicts of the (samples, per-target tuple, prefill) key:
`eot_a` r3_rt_3d2, r3_rt_frag, r3_tess_gpu_factors, r2_t_depthonly; `background_args` r3_rt_frag, r3_rt_slice1, r3_tess_gpu_factors; `partial_eot_b` the same three plus
r2_clrdraw_D_S, r2_clr_L_S, r2_t_depthonly (code compiled into a pool allocation, or a pass history the description does not carry). Pass programs are `esl` blocks of 96..512
bytes (the ESL pool) whose code is a record of the USC heap or of a program heap; in r2_t0 the eot code is one 24512-byte USC record.

Pipelines: 228 pipeline instances (one per used pipeline of a scene, attributed by order of the draws), 100 distinct keys (vs source, fs source, formats, blend, write mask,
depth / stencil format, samples, alpha to coverage, kind, vertex layout):

| part | instances | distinct items | conflicts against the key |
|---|---|---|---|
| `vs_esl` | 226 | 32 | 14 |
| `fs_esl` | 223 | 77 | 7 |
| `vs_code` | 223 | 25 | 1 |
| `fs_code` | 223 | 67 | 0 |
| `cf_table` (FS record word 2, USC offset) | 155 | 9 | 0 |
| `vs_const` | 215 | 96 keys -> 12 items | 0 |
| `fs_const` | 16 | 14 | 0 |

Code and CF tables are functions of the pipeline key. The vertex ESL block also depends on the draw's bindings (the same pipeline gives different blocks for
`r_inst`, `r_indirect`, `r2_clrdraw_*` against `r2_t0`, tessellation variants ...: a vertex-buffer binding, offsets and counts are in the block), the fragment ESL
block on the binding / blend state beyond the key in 7 cases. Pipeline scalars the stream and records need are in the scene manifest (`pipelines[i]`): the vertex launch words
(flag word, output word, tail word), the FS record words with `cf_binding_count` / `has_cf_bindings` (word 1 bits 22:16 / 8) and the CF table offset (word 2), taken raw from the walked stream.
Q7: a launch with flag-byte bit 6 and tail word 0x24 is a driver kernel (`kernel`), not a pipeline vertex launch.

## What remains per scene, and why

* `scene/ctable` CONST[0:0x800]: the scene's inline vertex bytes / constants (its buffers), 31 distinct.
* `scene/args` (48 blocks in 17 fast-clear scenes, 28 distinct): attachment descriptors (q64 and sh4 sites into the descriptor pool and the render target) that `desc` finds as ESL
  targets because it does not recognise the descriptor pool of a fast clear; they are descriptor objects, not programs, and hold the render target address and format.
* `scene/codepool` (`r3_rt_frag`, `r3_tess_gpu_factors`, one 24576-byte item shared by both): compiled code that macOS placed in a pool-flagged allocation, reached by the eot shdr.
* `r3_rt_frag` ray-tracing pools (L6 111380 bytes, D17 1474 bytes: user block +0x6a0 / +0x680) and its USC prefix variant: not stored as items (decode lists them as unknown bytes).
* The VA 0 table holes (one word per entry) are per pipeline.
* Pool layout (where ATT, DESC, the ESL pools sit): parameter sites, the generator's choice.

## Not reached, not stored

Per scene the USC heap holds about 14 further records and ETAB about 12 (of 15) that no pointer of the pass names (programs compiled for other variants); the constants heap holds
unreferenced table runs. Heap records could be reached from inside other heap code only by an instruction sequence the container does not list: no shdr / jmp pattern
with a USC target exists in any of the 206 distinct USC heaps, and the census over 130 containers (below) found no site the heap needed that is missing.
Unreferenced ESL blocks (the D2 block of 12 r2_clr_* scenes that no launch names) are not items. Four pool notes remain in `unclassified`: the 3-byte visibility pool D6
of r_occl, r3_occl_bool, r3_occl_count, and the 0x1ba6-byte D6 of r3_tess_gpu_factors (reached by D1+0).

## Census against the hardware-proven containers

`python3 -m tools.agxgen.blobstore census`: for each of the 130 sets in replay12 / 13 / 14 (source scene = first line of its .txt, corpus 1, 2 or 3), every esl / shdr / jmp site
the container lists inside an item's byte range must be in the item's site list with the same kind and target, and vice versa (item sites whose target lies in a container
segment). Result: 130 sets, 2757 items compared (8 items lie in allocations the container does not map), 0 differences.

## Tests

`tests/test_blobstore.py`: place at the capture's addresses == captured bytes, shifted placement read back by `container.GET`, no dangling target, census per set, store round trip and
deduplication, the stats snapshot (`AGXGEN_UPDATE_SNAPSHOT=1` rewrites it), manifest consistency, device prefixes.

## What a program carries: PipelineState and PassProgramProps (fix pass 1)

Fields of the typed pass that the builder does not derive from the description are PROPERTIES OF A COMPILED PROGRAM (static analysis, Q5, Q10).  `Built.carried` lists them one by one
(program item, object.field, value, source); `Built.carried_counts()` / `field_classes()` count them and the scoreboard prints, per scene, typed leaves by rule / by layout / carried with
a program / context.

PipelineState (one per pipeline launch k, stored with the blob items `pipelineK.vs_esl` / `pipelineK.fs_esl`, read from `bundle.pipelines[k]`):
* fragment record (`PppFs`, program `pipelineK.fs_esl`): `unk_w1_0`, `unk_w1_9`, `unk_w1_23`, `unk_3`, `unk_4`, `unk_shader_28`, `unk_6`; the addresses (`shader`, `cf_bindings`) are layout.
  `cf_binding_count` and `has_cf_bindings` are NOT carried any more: rule `cf_bindings` (rules.cf_binding_count): sum of ceil(components / 4) over smooth / flat / noperspective + 1 when any component is
  smooth, + 2 for `[[barycentric_coord]]`, + 1 for `[[point_coord]]` (P for 199 of 201 pipelines, the last two terms H, one scene each); has = count > 0 (P).
* vertex launch (`VdmVertexShader`, program `pipelineK.vs_esl`): `unk_1`, `unk_flags_0`, `loads_via_buffer_6`, `unk_flags_7`, `flag_24`, `unk_flags_25`, `unk_shader_28`, `outputs_count1`,
  `outputs_count2`, `unk_outputs_16`, `driver_kernel_tag`, `unk_6`.  `outputs_count1` (the number of vertex outputs) also drives the varying counts, `PppOs.vertex_outputs` and the tile
  background flag: deriving it needs the vertex function's output interface from the description (not done: the shader source is a string, there is no interface parser; see fix1-report).
PassProgramProps (one per pass program group, `progprops.GROUPS`, voters in blobs/props.json):
* `uma3d` (`pipeline0.fs_esl`, `pass_program.eot_a`): `uma3d_min_pool`, `uma3d_ideal_pool`, `uma3d_word2`, `uma3d_self_reserve`
* `uma_ta` (`pipeline0.vs_esl`, `pass_program.kernel`, `kernel1`): `ta_uma_min_pool`, `ta_uma_ideal_pool`, `ta_uma_word2`, `ta_uma_self_reserve`
* `f838` (`pipeline0.fs_esl`, `pass_program.eot_a`): `pipeline_class_838`
* `bgword` (`pass_program.background_args`): `background_program_word`; `pbgword` (`pass_program.partial_background`): `partial_background_word`
The scoreboard's independence run withholds the scene's own votes (`Props.without(scene)`): a scene whose property key only it voted for is `self`.


## Per-item donors (M3f, compose.py)

The builders no longer take every item from ONE donor scene.  `compose.compose(store, description, exclude, policy, generated, join)` assembles the bundle from items keyed by what they depend on (census: tests/test_compose.py):

| items | key | donor |
|---|---|---|
| a pipeline launch: vertex / fragment ESL blocks, code, constants and CF records, the vertex-launch words, the fragment-record words | `blobstore.instance_keys` (pipeline: vertex / fragment source, vertex layout, colour formats + blend + write mask, samples, a2c, depth / stencil format; earlier render pass (+ colour load actions then); indirect / instanced / indexed draw shape; later launch) | any scene with a launch of that key (209 launches, 2 conflicts) |
| pass programs, program heap, attachment args | `blobstore.pass_program_key` | the context donor (a member of the key class) |
| scene block, constants driver tables, VA-0 table shape | no smaller key predicts them (stale driver bytes, Q19 G): the whole `scene_key`, else the key without draw count and per-draw kind / primitive (`loose=True`); the donor must have the launch count of the description | the CONTEXT donor |

Not in any key: draw count, primitive type, vertex / index counts, raster, depth and stencil state (a scene with another draw count or primitive no longer needs its own donor: r_lines, r_lstrip, r_tstrip, r_cull, r2_t_2draw, r3_basevertex, r3_restart16 / 32, r_idx16 / 32, r2_geo_4m, r2_geo8_4m, r_tiler_big now build from another scene).  The context donor's own items serve every part whose key it satisfies; a launch whose instance key it lacks is JOINED from another scene (`build(..., join={launch: scene})` forces it), and then every USC / ETAB record of the pass is re-placed by the allocator `compose.allocate` (rule `usc_chain`): `blobs/chains.json` holds the size of every record of every capture's heap chain (reached or not; `python3 -m tools.agxgen.blobstore chains`), the allocator reproduces all 271 captured chains from the sizes alone, the driver's unreached VARIANT records stay in the chain as gap tokens (carried from the context donor, Q19 A), the swapped group's records take the slot of the old group's, and every pointer into the heaps (ESL sites, the fragment record's CF pointer) is re-resolved to the new offsets.  ESL blocks with a site into a gap page or the constants heap (the instanced / indirect / geo family) are not joinable (refused, named).  Layout: the pipeline heap pool takes the size of the donor's heap item (0x3c000 for every multisampled scene, 0x70000 otherwise).
