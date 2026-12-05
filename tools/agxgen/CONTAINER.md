# Replay container, expectation, sidecar, listing and set table (as verified)

Code: `container.py` (reader/writer/relocation/normalize), tests: `tests/test_container.py` (411 tests; the 130 sets in
`./scratch/agxcap-m5-2026-11-20/replay12` (28), `.../replay13` (40), `./scratch/agxcap-m5-2026-11-21/replay14` (62) round-trip byte for byte).
All paths below are relative to the worktree. Everything is little endian.

## 1. Container `<name>.rpl` (AGXRPL01)

Authoritative reader: `win/gpu/agxkmd/core/agx_render_replay.c` (`agx_rpl_open`, line 86); layout comment `agx_render_replay.h:1-20`. Writer: `tools/agxcap/gen_replay.py pack()` (line 261).

| offset | field |
|---|---|
| 0x00 | `"AGXRPL01"` |
| 0x08 | u32 version = 1 (the reader refuses anything else) |
| 0x0c | u32 flags (always 0 in the 130 files; not read by the C side) |
| 0x10 | u32 nseg (reader limit 4096; monitor limit `AGX_RPL_MAXSEG` = 40, `agx_render.h:421`) |
| 0x14 | u32 nrel (limit 65536) |
| 0x18 / 0x1c | u32 rec_off / rec_len (user block; 2512 = 0x9d0 bytes in every render set; limit 0x10000; `agx_rpl_knobs` needs >= 0x9d0) |
| 0x20 / 0x24 | u32 seg_off (0x40) / rel_off (0x40 + 32*nseg) |
| 0x28 | u32 total_len (must equal the file size) |
| 0x2c..0x3f | reserved, zero (modelled as `Container.reserved`) |

File order written by gen_replay (the reader does not require it, the writer reproduces it): header, nseg segment records, nrel relocation records, user block, zero pad to a
4 KiB boundary (`(rec_off + rec_len + 0xfff) & ~0xfff`), then the segment bodies in segment order, each followed by zero pad to a multiple of 16. A segment without body has
data_off = data_len = 0. No other bytes exist (no trailer). `Container.from_bytes(strict=True)` refuses files that are not in this layout (e.g. the output of
`agx_rpl_append`, which leaves dead bytes; merged triangle sets `tri*` are built at run time, not stored).

Segment record (32 bytes): `u64 gpu; u32 size; u32 data_off; u32 data_len; u32 data_start; u32 kind; u32 call`.
- gpu and size 4 KiB aligned, size != 0, kind <= 4 (`agx_rpl_open`). size = mapped bytes (what the monitor maps and zero-fills). `full` (unmapped allocation size) is NOT in the file:
  only in the .txt listing.
- data_off >= 0x40, data_off + data_len <= file; data_start + data_len <= size: the body sits at `data_start` inside the segment, the rest of the segment is zero.
- kind: 0 data, 1 zero fill, 2 render target (the monitor reads it back), 3 code heap (no ESL scan, whole allocation), 4 gap (zero page of an ESL target without a capture mapping).
- call: capture call number (sel9), informational; 0 for gap segments.
- Segments are sorted by gpu in the files. Distribution over the 130 sets: 1655 data, 980 zero, 145 RT, 261 heap, 22 gap; at most 32 segments.
- Pinned when rebased (`rpl_pinned`, c:173): gpu < 0x10000 (device VDM state table at VA 0) and the code heap segment at exactly 2^40. NOTE: gen_replay.py `plan()` pins only gpu < 0x10000
  and packs segments; the monitor (C) pins the 2^40 heap too and moves each class by ONE constant (`dst = gpu - lowest_unpinned_gpu_of_class + base`; (base - lowest) must be 16 KiB aligned;
  low class must stay < 4 GiB). `Container.plan/apply_relocation/rebase` follow the C code.

Relocation record (24 bytes): `u32 seg (0xffffffff = user block); u32 off; u32 kind; u32 pad (0); u64 target`.
- off is relative to the segment start (not to the body): the site lives at body offset `off - data_start`, must be inside the stored data and within its width (`agx_rpl_open`: `x.off < data_start` or
  beyond the body is refused; sites never lie in zero fill). User-block sites: off < rec_len.
- target = the captured VA the site decoded to. The monitor finds the destination by `seg_of(target)`: the FIRST segment with `gpu <= target < gpu + size` (mapped size). Target in no segment: counted, site left.
- Application (`agx_rpl_apply`, c:233): all-zero site (u32: word 0 while target's low half != 0) stays zero (a cleared pointer); then the kind-specific rule below. Refusals count as `bad`
  (the whole load fails): the site does not decode to `target`, or the new VA violates the kind's constraint.

Relocation kinds (get/put in `container.py`; width = bytes of the site):

| kind | width | get(bytes, off) -> VA | put | constraint on the new VA | defined in |
|---|---|---|---|---|---|
| 0 q64 | 8 | u64 | `u64 = u64 - target + new` (surrounding bits / bias kept) | none | c:275 (apply), gen_replay `rebase` |
| 1 esl | 16 | two LoadImmediate32 halves `{op,b1,b2,b3,data le32}`: half bits 6:0 = b1&0x7f, 10:7 = data[4:1], 12:11 = data[11:10], 24:13 = data[27:16], 31:25 = b3>>1; VA = lo half \| hi half (at +8) << 32 | b1 = 0x80\|v[6:0], b3 = v[31:25]<<1 (low bit 0), data rebuilt, op and b2 kept | none | `agx_render_replay.c:21-40` |
| 2 u32 | 4 | u32 | `u32 = u32 - target + new` | result < 2^32 | c:312 |
| 3 sh4 | 8 | `(u64 & (2^40-1)) << 4` | bits 39:0 = new >> 4, bits 63:40 kept | new 16-aligned, new < 2^44 | c:283 |
| 4 vdm6 | 8 (command at off-8; the site is its +8) | `2^40 + ((u32@+4 & 0x0fffffff) << 6)`; byte 0 of the word at +0 is a flag byte, kept | bits 27:0 of u32@+4 = (new - 2^40) >> 6, bits 31:28 kept | new 64-aligned, 2^40 <= new < 2^40 + 2^34 | c:47, 291; gen_replay.py 296 |
| 5 shdr | 10 | `(b0 & 0xc0) \| b1 << 8 \| u32@+6 << 16` | b0 = (b0 & 0x3f)\|(new & 0xc0), b1 = new>>8, u32@+6 = new>>16 | new 64-aligned, new < 2^48 | c:53, 297; gen_replay 121 |
| 6 jmp | 10 | address bit b (1..47) is instruction bit `JMP_POS[b-1]` | same map | new even, < 2^48 | c:64-83, 303; gen_replay 97 |

Which words get which kind is decided by the producer (gen_replay `scan_sites`, line 51: by value in the captured pages); the container only records them. The monitor does not search.
Counts over the 130 sets: q64 3505, u32 1729, sh4 1483, esl 1381, shdr 816, vdm6 139, jmp 32. Self-test (test_container_roundtrip_crc_sites): for every site of every set `get` returns the recorded target,
`put(get())` leaves the bytes unchanged, the target lies in a segment, and a monitor-style rebase (`rebase(0x2000000, 0x10040000000)`) decodes every site to its new target.

`normalize()`: segments sorted by captured VA, non-pinned segments re-placed back to back (64 KiB steps) from fixed bases (low class 0x1000000, other 0x10020000000), all sites relocated with the C rules; the
result is a tuple (version, flags, user block, [(gpu, size, kind, data_start, body)], sorted [(seg, off, kind, target)]) that ignores data_off, call numbers, reserved bytes, full/why. Two containers
that differ only by placement compare equal (tested for all 130 sets: `c.rebase(...).normalize() == c.normalize()`).

## 2. Sidecar `<name>.crc`

`"%08x\n" % (zlib.crc32(<name>.rpl bytes) & 0xffffffff)`: 9 bytes (mkset12-14 `open(..).write('%08x\n' ...)`; `tools/agx3asm/agxreplay-stage.sh` recomputes it when staging). The monitor
(`agx_fwboot.c:2950`) requires 8..16 bytes, parses the first 8 hex digits (`agx_rplf_parse_crc`, upper or lower case) and compares with the CRC-32 of the loaded .rpl (`agx_rplf_check`: "crc" first,
then `agx_rpl_open`). `container.crc_text()`, `parse_crc()`.

## 3. Expectation `<name>.exp` (AGXEXP02)

Reader: `openboot/src/agx_rplfile.c agx_exp2_open`, format comment `agx_rplfile.h` (Gate 12 sets block). Writer: `tools/agxtri/mkset14.py pack_exp` (line 170) = `mkset12.py pack_exp` (line 91) for flags 0.
- Header (0x40): `"AGXEXP02"`, u32 version 2 @8, u32 n @0xc (1..8), u32 total_len @0x10 (= file size), u32 crc32(bytes 0x40..end) @0x14, rest zero. File limit `AGX_EXP_MAX` = 0x50000.
- n descriptors of 0x80 from 0x40: u64 gpu @0 (captured VA; the monitor finds the segment by VA, the range must lie in one segment), u32 len @8, u32 post_off @0xc, u32 w @0x10, h @0x14,
  fmt (MTLPixelFormat) @0x18, samples @0x1c, nrun @0x20 (0..4), flags @0x24, runs @0x28 `{off, len, byte}` x 4 (12 bytes each; unused slots zero), name[16] @0x58 (NUL padded, <= 15 chars), u32 pre_off @0x68,
  0x6c..0x7f zero.
- flags bit 0 (`F_PREIMG`): the pre-pass image is a full copy of len bytes at pre_off (nrun = 0), else the pre-pass bytes are zero except the runs and pre_off = 0. bit 1 (`F_EXTRA`): extra verdict
  buffer (occlusion visibility; w = h = fmt = 0).
- Bodies: after the descriptors, every post-pass image (macOS d001 bytes), each start 16-aligned (zero pad before it), then the full pre-pass images (16-aligned). No trailing pad. `Expected.from_bytes/to_bytes/read/write`
  (`Target` = one descriptor with its post / pre bytes). Byte-exact for all 130.
- AGXEXP01 (the three `tri*` sets) is not modelled.

## 4. Listing `<name>.txt`

Text for humans, never read by the monitor. Written by the mkset script: provenance lines (`set <name> from <scene> (tools/agxtri/mkset14.py), dumps: ...`, one `compared ...` line per target, notes, one empty
line), then `gen_replay.listing()` (line 380): `replay container of <scene> (macOS 27.3 capture)`, `<n> segments, <m> relocation sites, user block <k> bytes`, the segment table
(columns gpu, mapped, full, data_start, data_len, kind, call, why; hex without 0x), the site table (`seg offset kind target -> segN+off`), and the list of ESL pairs that point at no segment (computed from
the bodies). `Container.listing(scene, header)` reproduces all 130 texts byte for byte given the provenance header and the per-segment `full` / `why` (`parse_listing` extracts them from an existing .txt;
a new generator supplies them). Test: every site's target lies in the segment the listing names.

## 5. Where the set id lives

NOT in any of the files and not in the file name. Only in the monitor's C table and in INDEX.txt text:
- `openboot/src/agx_rplfile.c`: ids 1..5 = `names[]` (single containers: r2_clrsz_64x64, r_clear, r2_t0_heap, r_tri, r2_t0), 6..8 = `sets3[]` (tri, tri2, trifs: merged pieces), 9.. = the rows `S1("<name>")` of the
  packed string `sets1[]` in order (g12_* 9..36, b2_* 37..76, b3_* 77..138); `id = 5 + 3 + 1 + index`. `agx_rplf_set(id)` returns NULL beyond `agx_rplf_set_count()` (= 138 today), so
  `agxfw render 11 200` is refused ("id is not a container"): ids 200+ do NOT exist in the monitor. The name is the .rpl, .crc and .exp base name (`/agxreplay/<name>.rpl|.crc|.exp`).
- `agx_fbc_cmd.c set_names[]` only covers ids 6..8 (the `fbc` image path), not needed for container sets.
- `tests/agx_el2_host/test_fwboot.c` walks the table (line ~1934) and checks names; `mkset14.py main()` aborts if the `b3_*` rows differ from its SETS list.
- INDEX.txt (`id <n> <name> (...)`) is written by mkset12-14 from the same table; `tests` checks that every INDEX id equals the table id.
`container.parse_set_table(src)`, `set_table_row(name)`, `append_set_row(src, name)` (returns the new source text; tested on the real file).

## 6. Handover of a new set to the hardware run

Files (for set name N, all three together, same base name, characters [A-Za-z0-9_] since the name is spliced into a C string and a FAT path):
1. `N.rpl` (<= `AGX_RPLF_MAX` = 1 MiB = 0x100000, <= 40 segments), 2. `N.crc` (section 2), 3. `N.exp` (<= 0x50000 bytes). `N.txt` is documentation only.
Staging: `tools/agx3asm/agxreplay-stage.sh OUTDIR N` copies `N.rpl`/`N.exp` from a hard-coded list of directories (replay14, replay13, replay12, replay, replay/tri, 2026-11-19/replay: the new directory must
be added to that list, or the three files be copied by hand to `OUTDIR/agxreplay/`), recomputes `.crc`; then the file-carrier tool (`send --verify OUTDIR`) puts `/agxreplay/N.*` on the carrier stick
(volume PIXEL). Run: `agxfw render 11 <id>`, then `render 9` / `render 12` as for the existing sets.
A monitor change IS needed for a new set: add `S1("N")` to `sets1[]` in `openboot/src/agx_rplfile.c` (before `#undef S1`; the previous last row loses its `;`, the new last row gets it), rebuild the monitor
image, id = the next free number (139 for the first). `append_set_row()` does that edit. No other table, and no build variable: `AGX_REPLAY_C=<file>` (Makefile line ~1130) links ONE
container into the image as the default for `render 9/10` (no .exp, no id, no stick); its file is `Container.c_array()` (= `gen_replay.py --c-out`, tested identical to the existing `*_replay_data.c`
files). Without a monitor rebuild a new set can only be run by overwriting the files of an existing set name on the stick (same base name): ids and names stay those of the table.
