# BYTES: from the compiler's listing to bytes (black-box assembler, own encoder, pipeline)

The back end emits text listings (`opNNNNN` syntax, `docs/BACKEND.md`). Bytes for hardware now come from the assembler of the hardware run, **run as a black box** (listing in, bytes out, bytes back
through its `dis`); our own table-driven encoder (`docs/ENCODER.md`) is compared with it on every kernel. Code: `tools/agx3c/asm/` (`blackbox.py` wrapper + cache, `kernelbytes.py` bytes and alignment,
`verify.py` checks of the bytes, `ktabcheck.py` the black box against the 223 hardware kernels, `compare.py` own encoder against the black box, `pipeline.py`, `__main__.py` CLI). Tests: `tests/test_asm_*.py`.
Nothing in this chapter has run on hardware.

Rules kept: the tool is only RUN (`<uv python> agx3mcasm.py asm FILE`, `... dis HEX`); its source and everything it loads were not opened; nothing in `OpenBoot-gpu-trunk` is changed; results and the
cache live under `./scratch/agx3c-bb/`.

## 1. Files and commands

```
python3 -m tools.agx3c.asm asm FILE          # listing (labels @Lk allowed) -> hex
python3 -m tools.agx3c.asm dis HEX           # hex -> listing text (tool's own, notes as comments)
python3 -m tools.agx3c.asm kernel k03        # a hand-over kernel (k03, k1-ra/k03, k2/probes/e4_break_in_if): hex, layout, alignment
python3 -m tools.agx3c.asm bytes             # X.bin / X.hex / X.bytes.json next to every listing of k1 k2 k1-ra k2-ra (27 listings)
python3 -m tools.agx3c.asm verify | ktab [--tsv F] | compare [--tsv F]
make -C tools/agx3c bytes KERNEL=k03 POLICY=trivial|compact|corpus      # the pipeline (section 6)
make -C tools/agx3c bytes-handover | check-bytes
```
Next to each `X.agx3s` of the hand-over directories (`./scratch/agxgen/k1`, `k2` incl. `unproven/` and `probes/`, `k1-ra`, `k2-ra`) there are now `X.bin` (raw bytes), `X.hex`, and `X.bytes.json`
(`source` = "black box agx3mcasm.py asm", the tool's path / mtime / size, sha256 of the listing and of the bytes, per instruction offset / length / id / text / hex, the alignment record, date 2026-11-21).
Existing files there (listings, json, README text) are untouched; the READMEs got an appended section.

## 2. What the tool accepts (found by running it) and the translations

Accepted as they stand: `opNNNNN a, b, ...` lines, whole-line and trailing `;` comments, blank lines, `R5 R5L R5H R4_R5`, `U2/8`, `SR_*`, `FLAG0`, `FLAGTRUE`, `#0x..` and `#-38` immediates. All 27 hand-over listings
assemble with only the label translation below.
Not accepted (output of the tool, see section 7): label lines `L0:`, `@L0` operands, directives (`.align 4`). Our length extension `opNNNNN.8` cannot be given to it.

| our syntax | wrapper (`blackbox.normalize` / `assemble_ex`) |
|---|---|
| `Lk:` line | dropped; the label is the index of the next instruction (a label at the end = the end) |
| `@Lk` operand (op478 / op482 / any) | replaced by `#<signed byte displacement>` = offset(label) - offset(START of this instruction). The tool takes any immediate for op478 (always 10 bytes). Instruction offsets come from `dis` of a first assembly with placeholder `#0`; iterated until stable (one extra assembly) |
| comments, blank lines | passed through (accepted) |
| `opNNNNN.L` | refused (`BlackBoxError`) |
| the alignment nop | not in the listing: inserted by `kernelbytes.align` (section 3) |

Cache: `./scratch/agx3c-bb/cache/<kind>-<sha256 of the text given to the tool>.json` (`asm`, `dis`, and `listing` for the whole-listing layout); each entry records the tool's path, mtime and size, and an entry
whose tool stamp differs is ignored. A normal `pytest` run therefore starts the emulator only for new text. Every test that needs the tool skips with the reason when the tool or its python is absent.

## 3. Alignment of `end` (derived, not assumed)

Listing headers say "the end instruction may need a 2-byte nop in front of it (4-byte alignment) once bytes exist". ISA reference 3.1: "every program ends with `end` on a 4-byte boundary (a 2-byte nop is inserted
if needed)". Measured on the 223 hardware kernels of `win/gpu/agxkmd/core/agx_ktab_data.h` with OUR decoder (`tests/test_asm_align.py`): every instruction length is even; in **223 of 223** the `end` (4 bytes) starts at
a multiple of 4; **158** have one 2-byte `nop` (id 14404, `06 00`) directly in front of `end`, and exactly in those the code before the nop ends at 2 mod 4; **65** have none and the code before `end` ends at 0 mod 4;
no kernel has a nop anywhere else.
**Rule: insert one `op14404 #0x0` directly before the final `end` iff `end` would start at an offset == 2 (mod 4).** Applied to the 27 listings: 14 get the nop, 13 do not (k1/k01, k03; k1-ra/k01, k03, k05, k07;
k2/k08, k10, k11, probes/e6_depth4_if; k2-ra/k08, k10, k11). The nop is added to the bytes, not to the listing; `X.bytes.json` marks it (`inserted: true`, `alignment.nop_inserted`).

## 4. Verification of the black-box bytes (independent of the tool's own word)

(a) **Roundtrip**: `dis(asm(listing))` gives back the same ids and operands for **27 of 27** listings (0 mismatches; label operands compare as the displacement that was given). `B.roundtrip`.

(b) **The bytes in our interpreter.** Per kernel and seed (4 seeds each; the three probes carry one input), three programs from the same bytes are run and compared with the listing's text path and with the json's expected words:
* the black box's own `dis` reading as an interpreter program (byte offsets, jumps in bytes): **27 of 27 kernels, every seed, equal to the text path and to the expected words** (incl. loops, nested ifs, the unproven k12, the probes). The interpreter accepts everything the tool reads.
* OUR decoders: `enc/decode.py` (table, aliases ranked by corpus frequency) voting with the interpreter's learned decoder per instruction (boundaries from the tool's layout): equal to the text path on **6 of 27**
  (k01, k02, k03 in k1 and k1-ra). The rest hit what OUR table cannot read or tell apart. Instruction by instruction (496 instructions, our reading re-assembled through the tool): 411 read as the tool reads them,
  77 read differently (source registers outside the need rows decode to the wrong register; compare / convert code aliases `#0x5`/`#0xa`/`#0x0` of 12104; flag-word aliases of 12297 / 11169; layout siblings 11757 / 11758),
  8 not decodable. The interpreter's own stream decoder: 10 of 27. These are the same gaps as E17, in the decoder; not black-box errors (the bytes run correctly through the tool's reading).
* So the bytes are checked against the interpreter, but the decoding by our own table is NOT yet good enough to be the independent decoder of compiler output (it will be once the need rows cover the compiler's registers).

(c) **The black box against bytes that ran on hardware** (223 kernels, 2459 instructions, `asm/ktabcheck.py`, `tests/test_asm_ktab.py`; rows: `inventory/enc-ktab-listings-from-dis.tsv`):
* dis of the REAL bytes, each line assembled again: **2400 of 2459 byte-exact** (173 of 223 kernels exact whole); the other 59 are all id 12715 (ldimm of a small value stored in 8 bytes in the corpus; the tool emits the canonical 2 bytes).
* the interpreter's exemplar text: **2371 of 2459** (161 kernels); 21 instructions refused (`?` operands). The exemplar text is noisier: where it differs and the dis is exact: 14206 (9), 10919 (5), 12634 (3), 10915 (3), 11082 (2),
  12667 (2) and one each of 11758, 17339, 12299, 17333, 11080. The tool's dis names a layout sibling in 8 instructions (14209 / 13237 where the interpreter says the sibling id); both assemble to the real bytes.
  `inventory/enc-ktab-listings-from-dis.tsv` is the corrected exemplar set (one row per instruction: the tool's dis line, exact flags, notes).
So the black box reproduces every hardware-run instruction except the 59 non-canonical long ldimm forms, which is the evidence that its bytes for compiler output are what the hardware assembler would produce.

## 5. Own encoder against the black box

Classes per instruction (`compare.py`): `same`; `own-refuses` (the table or the gate does not cover it); `DIFFERENT` (own encoder gave other bytes with confidence exact / table-usable = a table error).
Operands: the 27 listings (496 instructions) and the 223 kernels (2459 instructions, operands = the tool's dis of the real bytes, table only: the forms file is the corpus itself).
Result (`inventory/enc-vs-blackbox.tsv`, summarised per id in the open-questions list E17):
* compiler listings: **270 same, 226 own-refuses, 0 DIFFERENT** (144 refusals: id not table-usable [17333 35, 13555 31, 11169 27, 12297 26, 12104 6, 12290 6, 3312 4, 10225 3, 1020 2, 2212 2, 10605 2]; 82: a source register outside
  the need rows of a usable id [11079 R8..R25, 443 R1 R3 R4 R5 R6 R11, 11082 R4..R14, 17166 R1, 17880, 11757, 11756, 15312, 14496, 16959]);
* hardware kernels (table only): **1842 same, 617 own-refuses, 0 DIFFERENT**; with the gate off the table differs from the black box in 171 instructions, all in ids that `verify.tsv` lists with failures (2212, 11170, 11172, 13555, 17333, 5659, ...): the reason for the gate.
The black-box bytes of every `own-refuses` row are the tuples that would close the table (E17 supersedes E16's 512-tuple list).

## 6. The pipeline

`make -C tools/agx3c bytes KERNEL=k03 POLICY=trivial|compact|corpus` (needs the Mesa build and `make be`; `OUT`, `BYTES_OUT` default `./scratch/agx3c-build/agx3c`, `./scratch/agx3c-bb/pipeline`):
1. `agx3c compile KERNEL --ra-policy=POLICY --out $(BYTES_OUT)/POLICY --seeds 4` -> `kNN.agx3s` + `kNN.json`;
2. black box -> `kNN.bin`, `kNN.hex`, `kNN.bytes.json` (with the alignment nop);
3. checks: roundtrip, the interpreter on the tool's reading and on our decoders against the text path and the json words;
4. comparison row: own encoder against the black box per instruction -> `kNN.pipeline.json` (also printed).
`python3 -m tools.agx3c.asm pipeline KERNEL --listing FILE --out DIR` does steps 2-4 for an existing listing (a kernel from another policy, a probe). `tests/test_asm_pipeline.py` runs k03 trivial / compact and k08 corpus.
(Note: `make be` regenerates `agx3_ra_domains.h` from `enc/data` when those change; with table version 2 the `corpus` policy's source-register domains come from the version-2 need rows.)

## 7. What a kernel-table entry for the monitor needs, and what is still missing

m5-design.md D6 7.2: one dict per kernel in the shape of `gen_ktab_ext.ext()`: `name='a3c_kNN'`, `opcode=0`, `what`, `conf='agx3c S<n>'`, `text=<listing lines>`, `cfg=dict(grid, local, tgmem, w0=0, nbuf, tgslot=0, nin, nout,
init=[], xin={k: words}, slot_off={})`, `inp=<nin words>`, `expw=<nout words>`, `fk`. Where each comes from: `kNN.json` has `cfg` (all those keys), `inp`/`expw` per seed (`seeds[]`; one entry per seed), `fk`, `groups`/`local`; `kNN.agx3s` is `text`;
`kNN.bin` is the code array the table would otherwise assemble from `text` (main only, layout `ktab`; at most 400 bytes: the largest hand-over kernel is 292 bytes) and `kNN.bytes.json` carries the per-instruction layout for `lint_lastuse` over the
bytes and for the "equal bytes" acceptance test of D6. Nothing needs the container layout `apple` (preamble, 64-byte main) unless E14 says the preamble is required.
Still missing on the driver side (the open-questions list): **R1** a stack-frame (specTPR) field in `agx_ktab_cfg` (no spilling kernel can run through the kernel table without it); **R2** a pointer-table slot that carries a raw value, so
kernel arguments / push constants can reach uniform registers. The hardware run must also assemble the same listing itself and compare bytes with ours (the black box here is that assembler), and run `lint_lastuse` treating any `fix_lines` change as a compiler bug.

## 8. Odd behaviour of the tool (command and output only)

* `... agx3mcasm.py asm L.s` with the line `L0:` -> exit 1, `McAsmError: unknown mnemonic 'L0:' (use opNNNNN or the old tool)` (a Python traceback on stderr).
* line `op478 #0x0, @L1` -> `McAsmError: unknown register '@L1'`; line `.align 4` -> `McAsmError: unknown mnemonic '.align' (use opNNNNN or the old tool)`.
* `op478 #0x0, #-38` -> `de6ff91e1f00ffc7ff7f` (10 bytes for any displacement tried: -100, 0, 4, 0xffffffda); `dis` prints it as `op478 #0x0, #0xffffffffffffffda`.
* `dis 0e00` -> `   0  <undecodable 0e00>` (exit 0).
* `dis` of `ldimm` shows `; ldimm (H)` notes, of `iadd32` `; iadd32 r9, r3, r8`: notes after `;`, ignored by the wrapper.
* a run takes 0.7 s to 1.4 s (the emulator starts every time); it is deterministic for the 27 listings and the 2459 + 2459 single lines (cache).


## S6 note: stack and argument listings through the black box

`make handover-s6` (`./scratch/agxgen/k4/compact/`) runs k23..k30 through the pipeline. The black box accepted every form: `op615 #slot, #0x0, #0x80700000, R, #mod`, `op14982 Rd, #0x800000, #slot, #0x0, #0x800000`
, `op606 Rd, #0x0, U<n>/4, #0x0`, and `op11082` / `op11756` with two uniform window sources (each read back by its `dis` to the same text: `roundtrip_mismatches` 0). Nothing was refused.
What did not work, and is outside this stage's write set (`asm/`, `enc/`, the learned decoder in `interp/` was not extended):
* `asm/verify.make_kernel` does not pass `cfg.frame` / `rawmask` / `raw` (nor the full-length extra slots) to the interpreter: the "text equals expected" figure of `kNN.pipeline.json` is 0 for the stack kernels
  (a fault: no frame declared) and wrong for the argument kernels (raw slots read as buffers); `tests/test_s6_bytes.py` runs text, `dis` and (where exact) our decoders with the S6 fields.
* Our own decoders read the bytes of the new forms wrongly in places: `op11082` / `op11756` with a uniform source operand decode as the register of the same number (k28); registers above R31 alias and about 20 words of k26
  are undecodable by both (the S5 finding, now visible in the dense spill kernels). The black box's `dis` is exact.
* The own encoder (`enc/`) refuses the stack forms like most operands of compiler output (`own-refuses` rows in `kNN.pipeline.json`).

## 9. Twin bytes from the own encoder (`asm/twin.py`)

Maintainer decision 2026-11-21: long forms from our own encoder may go to hardware, each kernel run in both encodings in one boot (black box = control, ours = test). `python3 -m tools.agx3c.asm twin DIR [--dry-run] [--only SUBSTR]` writes `X.own.bin` / `X.own.hex` / `X.own.bytes.json` next to the black-box files (never changes them) for every kernel under DIR in which the own encoder (table version 2, ids with zero mismatches in verify.tsv only, table only) can emit at least one long form (an instruction whose black-box length has no kernel-table precedent, encoded at a length that has it and read back by the black box `dis` as an exact entry of the database), and runs four proofs on the final bytes (the black box `dis` of the twin equals the listing incl. jump targets as instruction indices; every own-encoded instruction is an exact database entry; the interpreter on the black box's reading of the twin gives the expected words, and on our own decoders' reading where they read the control correctly; each own-encoded instruction's `dis` text re-assembled gives the control's bytes). Layout, jump displacements (assembled by the black box with immediates for the twin's layout) and the nop in front of `end` are recomputed over the final lengths. `asm/twin.py readme_section` writes the README section; `tests/test_twin.py` recomputes the proofs from the files.
Result on k6: 36 of 52 twins written (817 long forms, nearly all op12715 2 -> 8 bytes), 16 without a long form; own decoders misread the control in 20 of the 36 (the `bytes` path then cannot decide). E18: wherever our tools decode bytes for checks the black box `dis` is the decoder of record (proofs 1-4); the descriptor constants / opcode-encoded element count were NOT added to `enc/decode.py` because ids 13555 13231 14203 17333 13519 13564 13582 17342 17351 17360 are not zero-mismatch in verify.tsv.
