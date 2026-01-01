# Program pack ("blobpack"), format version 1

The offline file the C generator reads instead of the blob store.  One pack = every opaque item the builder copies from the blob store for ONE scene class (a pipeline of compiled programs + the pass key),
already composed by the donor rules of `compose.py`: the generator never selects donors, it looks a pack up by key and places its items.  Writer and reference reader: `blobpack.py`
(`python3 -m tools.agxgen blobpack show|check|build|write`); the reference placement is `blobpack.place`.  The test `tests/test_blobpack.py` builds every s3 set THROUGH its pack (`build.build(bundle=...)`:
no blob store, no donor lookup) and checks the result against the blob-store build byte for byte, and checks `place` against the bytes the builder puts into the pools.

Packs contain captured bytes (program heaps, driver tables): they are written under `./scratch/agxgen/s3/packs/` and never committed.

## Conventions

All integers little endian.  `u32`, `u64`.  Every offset is a byte offset from the START OF THE FILE unless it says "string offset" (offset into the string table, section 1).  A string is UTF-8, NUL terminated;
string offset `0` is the empty string, `0xFFFFFFFF` means "none".  Sections and the payload items start 16-byte aligned; padding is zero.

## Header (0x50 bytes)

| offset | size | field |
|---|---|---|
| 0x00 | 8 | magic `AGXBPACK` |
| 0x08 | 4 | version = 1 |
| 0x0c | 4 | header size = 0x50 |
| 0x10 | 4 | file size |
| 0x14 | 4 | CRC-32 (zlib / IEEE) of the file bytes `[0x18, file size)` |
| 0x18 | 4 | number of sections (8) |
| 0x1c | 4 | offset of the section table |
| 0x20 | 4 | offset of the key text |
| 0x24 | 4 | length of the key text in bytes |
| 0x28 | 4 | `inline_end`: size of the donor's inline buffer data in the constants pool (the donor's bound buffers, each rounded up to 0x100; rule `const_inline`); the scene block of the constants pool is the item at CONST offset `0x500 + inline_end`, and the driver tables of the donor are placed shifted by `(inline bytes of the new scene) - inline_end` |
| 0x2c | 4 | string offset of the donor name (copied into the container's text header "from donor items of X"; no effect on any command byte) |
| 0x30 | 0x20 | zero |

The key text (UTF-8, no NUL) is canonical JSON (sorted keys, separators `,` `:`) of: `format = "agxgen-blobpack-key"`, `version = 1`, `donor` (captured scene whose manifest the items come from), `inline_end`,
`vs_record` / `fs_record` (first 16 hex digits of the SHA-256 of the vertex / fragment code record: the program identity), `targets` (colour format / load / store), `samples`, `depth` (format / load / store or null),
`texture` (bool), `indexed` (bool), `launches`.  The file name is not part of the format.

## Section table (at the offset in the header, 8 entries of 16 bytes)

`u32 id, u32 offset, u32 size (bytes), u32 count`.  Ids: 1 strings, 2 items, 3 sites, 4 holes, 5 payload, 6 roles, 7 pipelines, 8 properties.  The count of the payload section is the item count.

### 1 strings

The raw string table (first byte 0).  The first string after it is the donor name.

### 2 items (count x 64 bytes, in builder order)

| offset | size | field |
|---|---|---|
| 0x00 | 4 | string offset: local name (`pipeline0.vs_esl`, `pass_program.eot_a`, `template.va0`, ... : unique in the pack, the names the program-property keys and the pipeline table use) |
| 0x04 | 4 | string offset: store name (`family/<16 hex>`: content identity of the item incl. sites and holes; the target of record references, see sites) |
| 0x08 | 4 | string offset: family: `heap` (program heap), `prefix_usc` (USC records before the first program), `prefix_etab`, `code` (USC code record), `const` (ETAB record), `esl` (ESL block), `va0` (VA-0 table template), `ctable` (constants-pool block) |
| 0x0c | 4 | string offset: kind (`device`, `pipeline`, `pass_program`, `scene`, `template`) |
| 0x10 | 4 | string offset: tag (what the item is used as: `vs_esl`, `fs_esl`, `eot_a`, `background_args`, `partial_eot_b`, `fs_code`, `vs_code`, `fs_cf`, `vs_const`, `const_data`, `const_table`, `va0_table`, ...) |
| 0x14 | 4 | string offset: role (canonical role of the allocation the item lives in: `USC`, `ETAB`, `CONST`, `VA0`, `HEAP_<sha8>`, `ESLV` / `ESLF` (vertex / fragment ESL pool), ...) |
| 0x18 | 4 | string offset: why (informational) |
| 0x1c | 4 | offset of the item inside its role's allocation (the donor's / capture's offset; the builder re-places the item, see below) |
| 0x20 | 4 | length in bytes |
| 0x24 | 4 | payload offset: from the start of the payload section |
| 0x28 | 4 | index of the first site in the site table |
| 0x2c | 4 | number of sites |
| 0x30 | 4 | index of the first hole in the hole table |
| 0x34 | 4 | number of holes |
| 0x38 | 4 | CRC-32 of the payload |
| 0x3c | 4 | zero |

### 3 sites (count x 32 bytes)

A relocation site: a place inside an item where an address is encoded.  The payload holds every site encoded for the CANONICAL address frame (USC at 2^40, VA 0 at 0, every other role in its own 256 MiB slot
below 2^44); the placement re-encodes it for the real layout.

| offset | size | field |
|---|---|---|
| 0x00 | 4 | offset of the site inside the item |
| 0x04 | 4 | form: 0 `q64` (64-bit little-endian word with the address in it), 1 `esl` (two LoadImmediate32 halves, 16 bytes), 2 `sh4` (`(u64 & (2^40-1)) << 4` field, 8 bytes, target 16-aligned), 3 `shdr` (shader-load word, 10 bytes, target 64-aligned), 4 `jmp` (jump instruction, 10 bytes, target even); the exact bit layouts are the rows of CONTAINER.md "Relocation kinds" (put = replace the address field, keep every other bit of the site: a q64 site keeps its high bits / bias) (`container.PUT[form](buf, offset, va)`) |
| 0x08 | 4 | string offset: role of the target |
| 0x0c | 4 | flags: bit 0 target present; bit 1 PARAMETER site (the layout chooses where the target pool is; the target offset is the capture's offset inside that role, which the builder keeps); bit 2 record reference |
| 0x10 | 4 | target: offset inside the target role (valid when bit 0 is set). Fixed site (bit 1 clear): target = role base + this |
| 0x14 | 4 | string offset: store name of the referenced record item (bit 2) else none |
| 0x18 | 4 | offset inside the referenced record (bit 2) |
| 0x1c | 4 | zero |

Target VA of a site: bit 2 set: VA of the (placed) record item named by the reference + the offset inside it (records are the heap records of USC / ETAB / constants pool; their placement is the
builder's chain / layout rule); else bit 1 set: base VA of the role + target; else (fixed): base VA of the role + target.  A site with a role starting `GAP` targets the page after a pool no allocation maps; the
builder resolves it relative to the pool below it (`bun.roles`, section 6); packs of the s3 classes have none.

### 4 holes (count x 16 bytes)

Ranges of an item whose payload bytes are NOT to be copied: the builder writes them.  `u32 offset, u32 length, u32 string offset: kind, u32 zero`.  Kinds: `va0.varying_word` (the varying-component word of each
entry of the VA-0 table template: Q6, the builder computes it from the pass), `va0.entry_record` (the whole typed VA-0 table entry the builder writes over the template), `sampler_record` (8 bytes at +0x40 of the
scene block of a texture pass: the sampler record, rule `sampler_record`), `unknown` (reserved).  The payload holds zero (or the donor's value) there; `blobpack.place` leaves it as it is.

### 5 payload

The item payloads, each 16-byte aligned, canonical frame, holes as in the donor.

### 6 roles (count x 24 bytes)

`u32 string offset: role, u32 zero, u64 gpu (the donor's base VA of the role), u64 size`.  Used for the `GAP` rule only.

### 7 pipelines (count x 96 bytes: 24 u32)

One per pipeline launch.  Words: `[0]` index; `[1]` flags (bit 0: has a fragment record, bit 1: the fragment record has CF bindings); vertex launch `[2]` block offset, `[3]` flag word, `[4]` word 2, `[5]` outputs word,
`[6]` tail word (the words of the VDM vertex-shader launch record, taken from the compiled pipeline; the builder copies them into the stream); fragment record (valid when flag bit 0) `[7]` block offset,
`[8..14]` the seven words of the PPP fragment-shader record, `[15]` CF binding count, `[16]` low word of the CF-table address (an offset in the USC heap); `[17..22]` string offsets of the local item names of the
pipeline's `vs_esl`, `fs_esl`, `vs_code`, `fs_code`, `cf_table`, `vs_const` (none when absent); `[23]` zero.

### 8 properties (count x 24 bytes)

Program-property words (the user-block words that travel with the programs, `blobs/props.json`): `u32 string offset: group, u32 string offset: key (item names joined by `|`), u32 string offset: field name,
u32 zero, u64 value`.  Groups `uma3d`, `uma_ta`, `f838`, `bgword`, `pbgword`; fields are the user-block field names of `progprops.GROUPS`.

## What the builder does with a pack

1. Items are the pack's items; nothing else is read.  The builder skips donor blocks it generates itself (buffer data of the donor) and keeps the rest; the pack holds exactly the items the builder used.
2. The role of an item selects its pool; ESL blocks are bump-allocated in the ESL pools (0x80 alignment, fixed order), heap records / tables keep the donor's offset (constants-pool records shifted by the inline
   difference), program heaps and the VA-0 template at their pool.
3. Every site is re-encoded for the final address of its target (`place`), holes are filled by rule, the stream / descriptors / user block are generated by the rules of `build.py` / `rules.py`.

`blobpack.place(pack, item, role_va, record_va, param_targets=None)`: `role_va` {canonical role: base VA}, `record_va` {store name: VA of that record}; returns the item's bytes with all sites re-encoded.
