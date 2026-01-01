# ENCODER: the AGX3 instruction encoder and decoder (stage S3, table version 2)

Own encoder / decoder for the Apple M5 Pro GPU shader ISA ("AGX3"), built **only** from the reverse-engineering session's bit-layout table (`tools/agx3c/enc/data/`, **version 2**). No Apple code is read or run
by the encoder. (The black-box assembler of `tools/agx3c/asm/` is RUN, never read, to compare against: docs/BYTES.md.)
Files (all under `tools/agx3c/enc/`): `table.py` (typed model of the TSVs), `encode.py` (encoder, listing encoder), `decode.py` (decoder), `report.py` / `ktab_listing.py` (measurements over the
hardware kernel table), `design_forms.py` (the compiler's stage-1 forms, classified), `request.py` (the superseded E16 request list as data), `status.py` (the per-id table below), `randops.py` (test support).
Tests: `tools/agx3c/tests/test_enc_*.py` (and `test_asm_*.py` for the comparison with the black box).

## 1. Data and model (version 2)

`data/agx3-encodings.tsv` (84 ids, **988 variants**), `data/agx3-encodings.forms.tsv` (486 exact operand tuples with Apple's bytes), `data/agx3-encodings.verify.tsv` (per id random / corpus check) are
verbatim copies of the delivery (refreshed 2026-11-21; version 1 had 701 variants); `data/PROVENANCE.txt` has the source paths, mtimes and sha256;
`test_enc_table.py` fails when a copy differs from its header or, when the source directory exists, from the source.

Model of one variant: `bytes = BASE xor (xor over the sub-fields of every operand of the mask of every set value bit / feature bit) xor (the table entry of every categorical group / enumerated register)`,
little endian, 2..18 bytes. An operand's immediate is split over several sub-fields (`o1.flags.5_6`, `o1.flags.24_31`, ...) and categorical groups (`grp:<mask>`: the absolute value of the masked bits ->
xor mask; a value the variant does not list cannot be encoded by it). Registers: feature = half index h (R n = 2n, RnL = 2n, RnH = 2n+1) in the low bits, one selector bit per register kind after the first
(`full`, `half`, `multiK`). Uniforms `U<n>/<size>`: bits 0..9 = n, bit 10 = size 4, bit 11 = size 8 (when mapped). Enumerated registers (SR_*, FLAG*) are name -> mask tables.

**Selection by NEED (new in version 2; the version-1 rule "first variant whose domains hold the operands" is gone).** An id has FORMS (operand-kind pattern R / I / U per operand, e.g. `RIRIRI`) and each form
has length variants. The first variant of a form carries `oN.need` rows: what length every operand VALUE requires:
immediate `base=<hex>;sext=<W>;bits=<bit>:<len>,...;g=<mask>@<value>:<len>|...` (bits and group values that are not listed need the form's base length L0, `x` = Apple's emitter refuses; `sext=W`: a value whose
bits from W up are all set is read as its low W bits); numeric register `<len>:<kind>:<u ranges>` (u = h for half registers, h/2 for full ones and tuples); enumerated `<len>:<NAME>|...`; uniform
`<len>:<size>:<n ranges>`. The emitted length is the maximum over the operands; the variant of that length whose `keys=` list (need vectors, on its `#base` row) contains the operands' need vector is used,
else the nearest one. **Consequence for registers: the need rows are also the register DOMAIN.** A register that no need row lists is refused (the probing never saw it; for source fields only a few registers are listed).

## 2. API

```python
from tools.agx3c.enc import encode, decode, table
from tools.agx3c.enc.encode import encode, encode_listing, encode_listing_ex, Unencodable
r = encode(11079, ['R0', '#0x0', '#3', 'R1', '#0x10'])      # -> (bytes, confidence); also r.length, r.variant, r.source
data, conf = r
encode(id, operands, mode='exact-first'|'generic', length=None, strict=True, restrict=True)
encode_listing(text, mode=..., strict=True, require=None, restrict=True) -> bytes
encode_listing_ex(text, ...) -> (bytes, [Item(offset, op, operands, data, confidence, line)])
decode(bytes) -> [(id, operands, length)]          # decode.Decoder().decode_at(bytes, off, length) -> all candidates, best first
```

* Operands are strings as in the listings (`R5`, `R5L`, `R5H`, `R4_R5`, `U4/8`, `SR_TG_X`, `FLAG0`, `#0x10`, `#-4`) or ints (immediates). Immediates are taken as 64-bit two's complement.
* `mode='exact-first'` (default): when `(id, tuple)` is in the forms file, Apple's own bytes are returned (`exact`); otherwise the table. `mode='generic'`: table only.
* **`restrict=True` (default) is the zero-mismatch rule.** An id is `table-usable` only if `verify.tsv` shows `random_fail = 0` and `corpus_pass = corpus_total` (46 of 84 ids: 443 466 478 482 574 575 595 597 598
  599 602 603 606 706 3320 3680 10602 11079 11080 11082 11084 11756 11757 11758 12592 12634 12715 13237 13573 14404 14496 14980 14981 14982 15311 15312 16957 16959 16982 17026 17034 17058 17066 17074 17166 17880).
  For every other id the encoder answers **only exact forms-file tuples** (class `exact`) and otherwise raises `Unencodable("id not table-usable (verify.tsv: random_fail=..., corpus_pass=... of ...)")`.
  `restrict=False` (research, and the delivery's own numbers) answers every id from the table, class `unverified-combination` where the id has failures.
* `length=L` forces the byte length (the corpus holds non-canonical longer forms, e.g. an 8-byte ldimm of a small value; L below what the operands need is refused). Listing lines accept the same as an extension:
  `op12715.8 R2, #0x0, #0x3` (the black box cannot be given a length: asm/blackbox.py refuses it).
* Listing syntax = `interp/textasm.py`: `opNNNNN a, b, ...` lines, `Label:` lines, `; comment`, the assembler's friendly lines (`rld`, `lddev.14`, `stdev.10`, `ldimm`, `iadd32`, `imadd32`, `nop`, `end`, via
  `textasm.friendly`). An operand `@Label` becomes the **byte** displacement `target - start of this instruction` (signed; 478 / 482 and any other immediate); `textasm.load` itself resolves labels in
  instruction units for the interpreter. Lengths are iterated to a fixed point. `require='exact'|'single-operand-proven'` raises `Unencodable` for anything weaker.
* `decode`: bytes -> table. The bytes do **not** always determine the id (layout families: 13519 / 13555 / 13564 / 13573 / 13582 and 17297 / 17333 / 17342 / 17351 / 17360, 10914 / 10915, 10918 / 10919,
  14203 / 14209, 13231 / 13237, 11757 / 11758 differ only in operand values), nor the operands (aliases: dependent map columns, register kinds without selector bit, immediate bits no variant encodes, the compare
  codes 6 / a of 11169 and 5 / 0 / a of 12104 share bytes). Ranking: forms-file tuple (exact-first), canonical form, ids of the compiler's design table, id, variant, then alias operand tuples by how often their
  operand values occur in the forms file and in the 223 hardware kernels. A sign-extended immediate decodes negative only for the wide fields (48 / 62 bits: branch displacements). A source register outside the
  need rows decodes only where the variant maps every layout bit of the field.

### Refusals (`Unencodable`, with the reason; never a silent truncation)

* operand count wrong, id not in the table, operand of the wrong kind, **id not table-usable** (and the tuple not in the forms file);
* operand outside the need domains (a register no need row lists, a uniform of a size / number not listed, an immediate bit or group value that Apple's emitter refuses);
* immediate bits that the **selected** variant does not encode (neither mapped nor in a group: the emitter drops them silently, e.g. op11079 flag bit 0). Exception, proven by the corpus: bits that some
  corpus tuple of the same variant carries (the table reproduces that tuple byte-exactly) are known don't-care bits of the emitter (e.g. the `0x20000010` bits of the ctrl word of stdev); `strict=False` lets everything through;
* a register above R125 (hardware limit; the table accepts up to R143), or a register tuple that is not consecutive or reaches past R125.

## 3. Confidence classes

* `exact`: `(id, operand tuple)` is in the forms file (Apple's bytes), and the returned bytes are those (also when the table reproduces them).
* `single-operand-proven`: the id is **table-usable** (zero mismatches in `verify.tsv`); any operands inside the need domains. The class name is version 1's, kept because the back end's report tests
  (`tests/test_s1_encoder.py`, `test_s4_encoder.py`) check it; read it as "table-usable". (Constants: `encode.EXACT`, `encode.USABLE`, `encode.UNVERIFIED`.)
* `unverified-combination` (only with `restrict=False`): every other id from the table.

## 4. Findings the compiler must know

1. **Source-register domains are only the registers the probing saw.** The need rows of a full-register source list the corpus-observed set (op443 `Ra`: R0, R2; `Rb`: R0; op11082 `Ra` R1-R8, `Rb` R0-R3; op15312 `Ra`
   R0, R2 ...), because the MC register class of those operands lists only half registers. Destinations are fine (full R0-R143). Consequence: `iand R4, R5, R6` is **refused**; of the compiler's 496 instructions
   (27 hand-over listings) 226 are refused (docs/BYTES.md section 5, the open-questions list E17): 82 because a source register is outside the need rows of a table-usable id, 144 because the id is not table-usable.
   Version 2 has no extrapolation (the version-1 `extrapolate_registers` is gone: a register outside the need rows is simply refused).
2. **lddev 13555 / stdev 17333 / 11169 / 12297 / 12104 / 12290 are not table-usable**: the flag-interplay (shared extension fields between operands, aliased compare codes) is not modelled; they answer
   only their 486-tuple forms coverage. These are the ids the compiler uses in every kernel; E17 lists the tuples the black box encodes that would close this.
3. **The immediate of a stdev / lddev ctrl word carries bits no variant encodes** (`0x20000010` of `#0x20000812`): proven don't-care by 197 hardware-run stores; accepted only because the corpus carries them.
   The black box DOES emit different bytes for `#0x12` and `#0x20000812` (it selects another length), so a decoder that drops them (`#0x812`) cannot be re-assembled: decode re-adds the bits the corpus carries.
4. **Non-canonical corpus forms:** 59 instructions of the kernel table are 8-byte ldimm of values Apple's emitter (and the black box) would put in 2 bytes; reproduce them with `length=8`.
5. **Uniform numbers:** several variants map only 8 bits of n; the encoder refuses n that does not fit.
6. **Sign-extended immediates (478 / 482 displacement, 48 bits; 13564 / 13573 `#imm`, 62 bits):** negative values are sign-extended from the field width.
7. `sext=W` of the need rows is **only** the sign-extension rule: other bits at or above W are ordinary value bits (op15312 `#0x20` has `sext=5`).

## 5. Verification (numbers pinned in `test_enc_ktab.py`, `test_enc_decode.py`, `test_asm_ktab.py`)

(a) **Re-encode of every instruction of agx_ktab_data.h (223 kernels, 2459 instructions, 77 ids that the interpreter's decoder names).** Operand sources: the interpreter's exemplar text (noisy: `?` in 20 instructions,
flag errors in some), or the black box's `dis` of the real bytes (clean).

| mode (operands from the black box dis) | byte-exact | exact with the length given | refused | differ |
|---|---|---|---|---|
| **the delivery's own number** (version 2, Apple's decoder operands) | 2215 | +59 | - | 185 fail |
| generic, strict=False, no gate (my port of the table) | 2215 | +59 | 0 | 185 |
| generic, strict, no gate | 2215 | +59 | 14 | 171 |
| exact-first, no gate or gated (the forms file IS this corpus) | 2400 | +59 | 0 | 0 |
| **generic, strict, gated (table-usable ids only, no forms file)** | **1783** | +59 | 617 | **0** |

The port reproduces the delivery's 2215 / 59 / 185 exactly. Under the zero-mismatch rule no usable id encodes a corpus instruction wrongly; 617 instructions are refused (ids with failures: lddev 156, stdev 198, ffma 62, 11169 39,
11170 31, ...). With the interpreter's exemplar operands (`python3 -m tools.agx3c.enc.report`): generic no gate 2192 exact + 59 with length (179 differ, 29 refused: exemplar noise and the failing ids), exact-first 2363 + 59 (8 differ,
29 refused), **gated generic 1776 + 59 (618 refused, 6 differ = exemplar noise: the `mulk` flag word of 11082 / 11758 and the cc of 12634), gated exact-first 2361 + 59 (7 differ, 32 refused)**.

(b) **decode(encode(x)) == x:** all 486 forms tuples: in exact-first mode the forms tuple is among the decoder's candidates (486 of 486); table only: of the 449 tuples the table can encode at Apple's length 395 are reproduced
byte-exactly (54 are the table's own errors, 37 need more bytes than Apple emitted) and for all 395 the original operands are among the decoder's candidates. Randomised: 1128 random operand tuples inside the domains of the 46 usable ids
all decode back. Stream decode of the 223 kernels without lengths: instruction boundaries equal the interpreter's decoder in 223 of 223, ids in 219 (the 4 others: 14203 vs 14209).
Decoder cross-check against the interpreter's learned decoder: 2420 same, 20 `?` in the interpreter, 2 aliases, 9 + 8 differences that the bytes decide.

(d) **Whole kernels, `encode_listing(listing) == kernel bytes`:** interpreter exemplar text 161 of 223 (199 with `.L` length hints); our own decoder (exact-first) 173 (223 with hints); table only both ways, no gate: 154 of 223
(version 1: 212; the lddev / stdev layouts of version 2 are decoded by fewer variants), gated 0 of 223 (every kernel has a load or store, ids that are not table-usable).

(e) **Interpreter, text path vs bytes path** (`report.interp_two_paths`): both paths run on 182 kernels and give identical output words (167 also equal the hardware-checked expectation); the other 41 raise the same exception on both paths.

(f) Refusal tests: `test_enc_encode.py`. (g) Against the black box, instruction by instruction: docs/BYTES.md section 5.

## 6. The compiler's stage-1 forms (m5-design.md section 5 and 4.2), classified now

Registers A = R4 R5 R6 R7 (a second assignment R2 R3 R8 R9 is classified too: `test_design_forms_classification_is_pinned`).

| design row | id | operands (registers A = R4 R5 R6 R7) | default (gated: table-usable ids + forms tuples) | research mode (restrict=False) |
|---|---|---|---|---|
| load_const small | 12715 | `R4, #0x20, #0x7` | single-operand-proven (8 B) | single-operand-proven (8 B) |
| load_const 32 bit | 12715 | `R4, #0x20, #0x12345678` | single-operand-proven (8 B) | single-operand-proven (8 B) |
| load_const 0 | 574 | `R4, #0x0` | single-operand-proven (4 B) | single-operand-proven (4 B) |
| copy | 606 | `R4, #0x0, R5, #0x10` | refused: no variant accepts the operands: form 0 (RIRI): ope | refused: no variant accepts the operands: form 0 (RIRI): ope |
| iadd | 11082 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| iadd const | 11079 | `R4, #0x0, #0x3, R5, #0x10` | single-operand-proven (12 B) | single-operand-proven (12 B) |
| isub | 12592 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| imul | 11756 | `R4, #0x0, R5, #0x10, R6, #0x10, #0x0` | refused: no variant accepts the operands: form 0 (RIRIRII):  | refused: no variant accepts the operands: form 0 (RIRIRII):  |
| imad | 11757 | `R4, #0x0, R5, #0x10, R6, #0x10, R7, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRIRI): | refused: no variant accepts the operands: form 0 (RIRIRIRI): |
| iand | 443 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| ior | 14496 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| ixor | 17880 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| ishl | 15312 | `R4, #0x0, #0x0, R5, #0x10, R6, #0x10, #0x20` | refused: no variant accepts the operands: form 0 (RIIRIRII): | refused: no variant accepts the operands: form 0 (RIIRIRII): |
| ushr | 17166 | `R4, #0x0, #0x0, R5, #0x10, R6, #0x10, #0x20` | refused: no variant accepts the operands: form 0 (RIIRIRII): | refused: no variant accepts the operands: form 0 (RIIRIRII): |
| ishr | 16959 | `R4, #0x0, R5, #0x18, R6L, #0x10` | refused: no variant accepts the operands: form 0 (RIRIRI): o | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| imin/imax | 12300 | `R4, #0x0, #0xd, R5, #0x0, R6, #0x0, R5, #0x10, R6, #0x10` | refused: id not table-usable (verify.tsv: random_fail=25, co | refused: no form of the table has the operand-kind pattern R |
| icmp | 12297 | `R4, #0x0, #0xc, R5, #0x10, R6, #0x10, #0x1, #0x0` | refused: id not table-usable (verify.tsv: random_fail=24, co | refused: no variant accepts the operands: form 0 (RIIRIRIII) |
| fcmp | 10602 | `R4, #0x0, #0x1, R5, #0x10, R6, #0x10, #0x1, #0x0` | refused: no variant accepts the operands: form 0 (RIIRIRIII) | refused: no variant accepts the operands: form 0 (RIIRIRIII) |
| bcsel | 12290 | `R4, #0x0, #0xc, R7, #0x10, #0x0, R5, #0x10, R6, #0x10` | refused: id not table-usable (verify.tsv: random_fail=32, co | refused: no variant accepts the operands: form 0 (RIIRIIRIRI |
| fadd | 1020 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: id not table-usable (verify.tsv: random_fail=1, cor | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| fsub | 1020 | `R4, #0x0, R5, #0x10, R6, #0x12` | refused: id not table-usable (verify.tsv: random_fail=1, cor | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| fmul | 3312 | `R4, #0x0, R5, #0x10, R6, #0x10` | refused: id not table-usable (verify.tsv: random_fail=1, cor | refused: no variant accepts the operands: form 0 (RIRIRI): o |
| ffma | 2212 | `R4, #0x0, R5, #0x10, R6, #0x10, R7, #0x10` | refused: id not table-usable (verify.tsv: random_fail=31, co | unverified (6 B) |
| fmin/fmax | 10605 | `R4, #0x0, #0x3, R5, #0x10, R6, #0x10, R5, #0x10, R6, #0x10` | refused: id not table-usable (verify.tsv: random_fail=20, co | refused: no variant accepts the operands: form 0 (RIIRIRIRIR |
| frcp | 3680 | `R4, #0x0, R5, #0x10` | refused: no variant accepts the operands: form 0 (RIRI): ope | refused: no variant accepts the operands: form 0 (RIRI): ope |
| frsq | 3872 | `R4, #0x0, R5, #0x10` | refused: id not table-usable (verify.tsv: random_fail=2, cor | refused: no variant accepts the operands: form 0 (RIRI): ope |
| fexp2 | 1294 | `R4, #0x0, R5, #0x10` | refused: id not table-usable (verify.tsv: random_fail=42, co | refused: no variant accepts the operands: form 0 (RIRI): ope |
| flog2 | 2592 | `R4, #0x0, R5, #0x10` | refused: id not table-usable (verify.tsv: random_fail=45, co | refused: no variant accepts the operands: form 0 (RIRI): ope |
| i2f | 12104 | `R4, #0x0, #0x5, #0x0, R5, #0x10` | refused: id not table-usable (verify.tsv: random_fail=82, co | refused: no variant accepts the operands: form 0 (RIIIRI): o |
| f2i | 10225 | `R4, #0x0, #0x5, #0x1, R5, #0x10` | refused: id not table-usable (verify.tsv: random_fail=1, cor | refused: no variant accepts the operands: form 0 (RIIIRI): o |
| global_invocation_id | 14980 | `R4, #0x100000, SR_TP_IN_GRID_X, #0x0` | exact (4 B) | exact (4 B) |
| workgroup_id | 14980 | `R4, #0x100000, SR_TG_X, #0x0` | single-operand-proven (4 B) | single-operand-proven (4 B) |
| local_invocation_id (16 bit dest) | 14981 | `R4L, #0x100000, SR_LOCAL_X, #0x0` | single-operand-proven (4 B) | single-operand-proven (4 B) |
| lddev 32 bit, no wait | 13555 | `R4, #0x800000, #0x20000812, U2/8, #0x0, R5, #0x0, #0x0, #0x4` | refused: id not table-usable (verify.tsv: random_fail=11, co | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| lddev 32 bit, first consumer waits | 13555 | `R4, #0x1800000, #0x20000812, U2/8, #0x0, R5, #0x0, #0x0, #0x4` | refused: id not table-usable (verify.tsv: random_fail=11, co | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| lddev 32 bit, batch of two (first,last) | 13555 | `R4, #0x2001800000, #0x20000812, U2/8, #0x0, R5, #0x0, #0x0, #0x4` | refused: id not table-usable (verify.tsv: random_fail=11, co | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| lddev 32 bit with offset | 13555 | `R4, #0x800000, #0x20000812, U2/8, #0x0, R5, #0x0, #0x40, #0x4` | refused: id not table-usable (verify.tsv: random_fail=11, co | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| stdev 32 bit | 17333 | `R4, #0x80000010, #0x20000812, U2/8, #0x0, R5, #0x10, #0x0, #0x4` | refused: id not table-usable (verify.tsv: random_fail=9, cor | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| stdev 32 bit, no wait | 17333 | `R4, #0x10, #0x20000812, U2/8, #0x0, R5, #0x10, #0x0, #0x4` | refused: id not table-usable (verify.tsv: random_fail=9, cor | refused: no variant accepts the operands: form 0 (RIIUIRIII) |
| end | 706 | `#0x0` | exact (4 B) | exact (4 B) |
| nop | 14404 | `#0x0` | exact (2 B) | exact (2 B) |
| if/loop guard: flag compare | 11169 | `FLAG0, #0x0, #0xc, R7, #0x10, #0x0` | refused: id not table-usable (verify.tsv: random_fail=24, co | refused: no variant accepts the operands: form 0 (RIIRII): o |
| loop push | 602 | `#0x0, FLAGTRUE, #0x1` | exact (4 B) | exact (4 B) |
| if push | 603 | `#0x0, FLAG0, #0x1` | exact (4 B) | exact (4 B) |
| scope pop | 597 | `#0x22200000000, #0x1` | exact (4 B) | exact (4 B) |
| break | 598 | `#0x0, FLAG0, #0x1` | exact (4 B) | exact (4 B) |
| break out of nest | 599 | `#0x0, FLAG0, #0x2` | exact (4 B) | exact (4 B) |
| return-style remove lanes | 595 | `#0x22200000000, FLAGTRUE, #0x1` | exact (4 B) | exact (4 B) |
| back edge | 478 | `#0x0, #-22` | exact (10 B) | exact (10 B) |
| skip jump | 482 | `#0x0, #0x16` | exact (10 B) | exact (10 B) |
| barrier (S5) | 466 | `#0x0, #0x1114, #0x0` | exact (6 B) | exact (6 B) |
| spill store (S6) | 615 | `#0x2, #0x0, #0x80700000, R4, #0x10` | refused: id not table-usable (verify.tsv: random_fail=1, cor | refused: no variant accepts the operands: form 0 (IIIRI): op |
| spill reload (S6) | 14982 | `R4, #0x800000, #0x2, #0x0, #0x800000` | single-operand-proven (8 B) | single-operand-proven (8 B) |


Reading: **usable now (gated, any destination register, the shown shapes):** constants (12715, 574), `iadd const` 11079 (imm 0..255, source R0-R14), the special-register reads 14980 / 14981, every control-flow
instruction (602, 603, 597, 598, 599, 595, 478, 482 with labels), `end`, `nop`, the barrier 466, the spill reload 14982. **Not usable** until the analysis widens the need rows of the source registers (finding 1) and
repairs the failing ids (finding 2): every ALU op with register sources, the loads / stores 13555 / 17333, the flag compare 11169, the spill store 615. Half-register sources (`RnL` / `RnH`) of ids with broad half domains are
encodable today (e.g. `op443 R4, #0x0, R5L, #0x10, R6L, #0x10`), but the design forms use full registers.

## 7. Per-id status (generated by `python3 -m tools.agx3c.enc.status`)

Columns: variants (lengths of the table); forms = tuples in the forms file; corpus pass = delivery's check of the kernel corpus; random pass / fail = delivery's 200 random assignments (Apple refusals not counted);
kernel re-encode = instructions of the 223 kernels re-encoded exact-first / table-only, both gated (exact or exact-with-length over total, interpreter exemplar operands); encoder answers: `table-usable` = 0 random
failures and all corpus pass; `exact tuples only` = the id answers its forms tuples and nothing else. The last column is the table's register domains (what the need rows list).
"design" marks the 53 ids that m5-design.md names.

| id | name | design | variants (lengths) | forms | corpus pass (verify) | random pass / fail | kernel re-encode exact-first / table-only (gated) | encoder answers | source/dest register domains in the table |
|---|---|---|---|---|---|---|---|---|---|
| 443 |  | yes | 3 (4,10) | 2 | 1/1 | 132 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R2; o2.Ra half 288; o4.Rb full R0; o4.Rb half 288 |
| 466 |  | yes | 1 (6) | 1 | 23/23 | 200 / 0 | 23/23 / 23/23 | table-usable: any operands inside the need domains |  |
| 478 |  | yes | 1 (10) | 11 | 31/31 | 197 / 0 | 31/31 / 31/31 | table-usable: any operands inside the need domains |  |
| 482 |  | yes | 1 (10) | 8 | 9/9 | 195 / 0 | 9/9 / 9/9 | table-usable: any operands inside the need domains |  |
| 574 |  | yes | 2 (4,8) | 7 | 66/66 | 193 / 0 | 66/66 / 66/66 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144) |
| 575 |  |  | 2 (4,8) | 6 | 80/80 | 180 / 0 | 80/80 / 80/80 | table-usable: any operands inside the need domains | o0.Rd half 288 |
| 595 |  | yes | 2 (4,6) | 1 | 4/4 | 184 / 0 | 4/4 / 4/4 | table-usable: any operands inside the need domains |  |
| 597 |  | yes | 2 (4,8) | 5 | 105/105 | 186 / 0 | 105/105 / 105/105 | table-usable: any operands inside the need domains |  |
| 598 |  | yes | 2 (4,6) | 2 | 9/9 | 193 / 0 | 9/9 / 9/9 | table-usable: any operands inside the need domains |  |
| 599 |  | yes | 2 (4,6) | 2 | 23/23 | 194 / 0 | 23/23 / 23/23 | table-usable: any operands inside the need domains |  |
| 602 |  | yes | 2 (4,6) | 7 | 103/103 | 191 / 0 | 103/103 / 103/103 | table-usable: any operands inside the need domains |  |
| 603 |  | yes | 2 (4,6) | 1 | 3/3 | 191 / 0 | 3/3 / 3/3 | table-usable: any operands inside the need domains |  |
| 606 |  | yes | 2 (4,8) | 1 | 0/0 | 174 / 0 | - | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0; o2.Ra half 288 |
| 615 |  | yes | 2 (4,8) | 1 | 0/0 | 96 / 1 | - | exact tuples only (forms file) | o3.Ra full R3 |
| 706 | end | yes | 1 (4) | 1 | 228/228 | 199 / 0 | 223/223 / 223/223 | table-usable: any operands inside the need domains |  |
| 1020 |  | yes | 130 (4,6,8,12) | 9 | 8/8 | 162 / 1 | 8/8 / 0/8 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R2,R3,R5; o2.Ra half 288; o4.Rb full R1-R23 (7); o4.Rb half 288 |
| 1294 |  | yes | 1 (10) | 2 | 0/1 | 122 / 42 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 288 |
| 2212 |  | yes | 295 (6,8,10,12,16) | 11 | 0/62 | 102 / 31 | 62/62 / 0/62 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R2,R3,R5,R17; o2.Ra half 288; o4.Rb full R2,R6,R8,R10,R12; o4.Rb half 288; o6.Rc full R0-R143 (144) |
| 2592 |  | yes | 1 (10) | 2 | 0/1 | 116 / 45 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R6; o2.Ra half 288 |
| 3312 |  | yes | 103 (4,6,8,14) | 3 | 2/2 | 155 / 1 | 2/2 / 0/2 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R17; o2.Ra half 288; o4.Rb full R1,R2,R20; o4.Rb half 288 |
| 3320 |  |  | 3 (6,8,14) | 4 | 3/3 | 170 / 0 | 3/3 / 3/3 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R0,R4,R5,R6 |
| 3680 |  | yes | 1 (10) | 2 | 1/1 | 164 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R1; o2.Ra half 288 |
| 3872 |  | yes | 1 (10) | 2 | 1/1 | 163 / 2 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o2.Ra full R0,R6; o2.Ra half 288 |
| 5659 |  |  | 2 (6,10) | 9 | 0/9 | 34 / 142 | 9/9 / 0/9 | exact tuples only (forms file) | o3.Ra full R0,R7; o5.Rb full R0,R2; o5.Rb half 288 |
| 10225 |  | yes | 1 (10) | 3 | 2/2 | 59 / 1 | 2/2 / 0/2 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o4.Ra full R0,R1,R2; o4.Ra half 288 |
| 10602 |  | yes | 7 (10,14) | 1 | 0/0 | 157 / 0 | - | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R14; o5.Rb full R13; o5.Rb half 288 |
| 10605 |  | yes | 80 (6,8,10,14,16) | 3 | 0/2 | 23 / 20 | 2/2 / 0/2 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o3.Ra full R0,R4; o5.Rb full R2,R3; o5.Rb half 288; o7.Rc full R0,R4; o7.Rc half 0; o9.Rd full R2,R3 |
| 10914 |  |  | 3 (10,12,16) | 10 | 9/9 | 15 / 6 | 9/9 / 0/9 | exact tuples only (forms file) | o4.Ra full R1; o4.Ra half 288; o8.Rb full R0,R2; o8.Rb half 288 |
| 10915 |  |  | 3 (10,12,16) | 1 | 3/3 | 21 / 1 | 0/3 / 0/3 | exact tuples only (forms file) | o4.Ra full R1; o4.Ra half 288; o8.Rb half 288; o8.Rb multi2 R2 |
| 10918 |  |  | 3 (10,12,16) | 8 | 4/7 | 15 / 3 | 7/7 / 0/7 | exact tuples only (forms file) | o7.Ra full R0; o7.Ra half 288 |
| 10919 |  |  | 3 (10,12,16) | 3 | 3/5 | 15 / 9 | 0/5 / 0/5 | exact tuples only (forms file) | o7.Ra half 288; o7.Ra multi2 R2 |
| 11079 |  | yes | 1 (12) | 37 | 148/148 | 181 / 0 | 148/148 / 148/148 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R0-R14 (9) |
| 11080 |  |  | 1 (12) | 2 | 1/1 | 168 / 0 | 0/1 / 0/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra half 2 |
| 11082 | iadd32 | yes | 1 (12) | 12 | 32/32 | 165 / 0 | 28/30 / 28/30 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R1-R8 (8); o2.Ra half 288; o4.Rb full R0,R1,R2,R3; o4.Rb half 288 |
| 11084 |  |  | 1 (12) | 2 | 1/1 | 179 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra half 288 |
| 11169 |  | yes | 6 (6,10) | 18 | 38/39 | 166 / 24 | 39/39 / 0/39 | exact tuples only (forms file) | o3.Ra full R0,R1,R2,R3 |
| 11170 |  | yes | 5 (6,10) | 15 | 0/31 | 97 / 78 | 31/31 / 0/31 | exact tuples only (forms file) | o3.Ra full R0,R1,R3,R14; o5.Rb full R0,R2,R4,R5,R15; o5.Rb half 288 |
| 11172 |  |  | 2 (6,10) | 5 | 0/23 | 60 / 126 | 23/23 / 0/23 | exact tuples only (forms file) | o3.Ra half 4 |
| 11756 |  | yes | 2 (14) | 3 | 2/2 | 152 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R2,R3; o2.Ra half 288; o4.Rb full R0; o4.Rb half 288 |
| 11757 |  | yes | 2 (14) | 20 | 119/119 | 152 / 0 | 119/119 / 119/119 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R2,R8,R9; o2.Ra half 288; o4.Ra full R0-R8 (9); o4.Ra half 288; o4.Rb full R0-R8 (9); o4.Rb half 288; o6.Rc full R0-R143 (144) |
| 11758 | imadd32 |  | 1 (14) | 1 | 2/2 | 156 / 0 | 0/1 / 0/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R1; o2.Ra half 288; o4.Rb full R2; o4.Rb half 288; o6.Rc full R0-R143 (144); o6.Rc half 1 |
| 12104 |  | yes | 1 (10) | 5 | 1/4 | 15 / 82 | 4/4 / 0/4 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o4.Ra full R0,R1,R3; o4.Ra half 288 |
| 12290 |  | yes | 69 (8,10,14) | 4 | 1/4 | 8 / 32 | 4/4 / 0/4 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o3.Ra full R0,R1,R4,R6; o6.Rb full R0-R143 (144); o8.Rc full R2,R4; o8.Rc half 0 |
| 12297 |  | yes | 4 (10,14) | 8 | 5/8 | 138 / 24 | 6/8 / 0/8 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o3.Ra full R0; o5.Rb full R2,R3; o5.Rb half 288 |
| 12299 |  |  | 68 (8,10,14) | 2 | 0/1 | 20 / 22 | 0/1 / 0/1 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o3.Ra full R3; o5.Rb full R2,R10; o5.Rb half 288; o7.Rc full R2,R11; o7.Rc half 0 |
| 12300 |  | yes | 20 (8,10,14) | 1 | 0/0 | 2 / 25 | - | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o3.Ra full R2; o7.Rb full R0; o7.Rb half 0; o9.Rc full R2 |
| 12592 | isub32 | yes | 2 (12) | 6 | 9/9 | 163 / 0 | 9/9 / 9/9 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R1,R2,R5; o2.Ra half 288; o4.Rb full R0,R2,R4,R5; o4.Rb half 288 |
| 12634 |  |  | 3 (10,12,16) | 7 | 7/7 | 56 / 0 | 4/7 / 4/7 | table-usable: any operands inside the need domains | o6.Ra full R0 |
| 12667 |  |  | 6 (10,12,14,16,18) | 1 | 0/2 | 19 / 24 | 0/2 / 0/2 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o7.Ra multi10 R91,R93; o7.Ra multi11 R7; o7.Ra multi12 R3; o7.Ra multi2 R2; o7.Ra multi9 R97 |
| 12715 | ldimm | yes | 3 (2,8,10) | 76 | 249/249 | 184 / 0 | 244/244 / 244/244 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144) |
| 13231 |  |  | 6 (8,10,12,14,16) | 1 | 4/4 | 52 / 3 | - | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o4.Ra half 288 |
| 13234 |  |  | 6 (8,10,12,14,16) | 3 | 9/9 | 61 / 2 | 9/9 / 0/9 | exact tuples only (forms file) | o0.Rd full R0-R143 (144) |
| 13237 |  | yes | 5 (8,10,12,14,16) | 2 | 1/1 | 23 / 0 | 1/5 / 1/5 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o5.Ra half 288 |
| 13519 |  |  | 6 (8,10,12,14,16) | 3 | 4/4 | 9 / 11 | 4/4 / 0/4 | exact tuples only (forms file) | o0.Rd half 288; o5.Ra full R0,R1; o5.Ra half 288 |
| 13555 | lddev | yes | 5 (8,10,12,14,16) | 16 | 141/157 | 12 / 11 | 156/156 / 0/156 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o5.Ra full R0,R1,R3; o5.Ra half 288 |
| 13564 |  | yes | 6 (8,10,12,14,16) | 2 | 1/1 | 10 / 13 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd multi2 R0-R142 (143); o5.Ra full R1,R5; o5.Ra half 288 |
| 13573 |  |  | 6 (8,10,12,14,16) | 2 | 1/1 | 19 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd multi3 R0-R141 (142); o5.Ra full R1,R3; o5.Ra half 288 |
| 13582 |  |  | 6 (8,10,12,14,16) | 2 | 1/1 | 21 / 2 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd multi4 R0-R140 (141); o5.Ra full R1,R4; o5.Ra half 288 |
| 14203 |  |  | 6 (8,10,12,14,16) | 1 | 4/4 | 54 / 8 | - | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o4.Ra half 288 |
| 14206 |  |  | 6 (8,10,12,14,16) | 2 | 0/9 | 29 / 33 | 0/9 / 0/9 | exact tuples only (forms file) | o0.Rd full R0-R143 (144) |
| 14209 |  | yes | 6 (8,10,12,14,16) | 2 | 1/1 | 5 / 8 | 1/5 / 0/5 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o5.Ra half 288 |
| 14404 | nop | yes | 2 (2,4) | 1 | 159/159 | 200 / 0 | 158/158 / 158/158 | table-usable: any operands inside the need domains |  |
| 14496 |  | yes | 2 (4,10) | 2 | 1/1 | 161 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R2; o2.Ra half 288; o4.Rb full R0,R5; o4.Rb half 288 |
| 14980 | rld | yes | 2 (4,8) | 16 | 313/313 | 107 / 0 | 309/309 / 309/309 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144) |
| 14981 | rld | yes | 2 (4,8) | 29 | 104/104 | 133 / 0 | 104/104 / 104/104 | table-usable: any operands inside the need domains | o0.Rd half 288 |
| 14982 |  | yes | 2 (4,8) | 1 | 0/0 | 109 / 0 | - | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144) |
| 15311 |  | yes | 1 (14) | 2 | 1/1 | 175 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R2,R6 |
| 15312 |  | yes | 1 (14) | 2 | 2/2 | 161 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R0,R2; o5.Rb full R0,R2; o5.Rb half 288 |
| 16957 |  | yes | 1 (12) | 2 | 1/1 | 175 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R3,R16; o2.Ra half 288 |
| 16959 |  | yes | 1 (12) | 2 | 2/2 | 158 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R2; o2.Ra half 288; o4.Rb half 288 |
| 16982 |  |  | 1 (10) | 2 | 2/2 | 58 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17026 |  |  | 1 (10) | 2 | 3/3 | 57 / 0 | 3/3 / 3/3 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17034 |  |  | 1 (10) | 2 | 2/2 | 47 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17058 |  |  | 1 (10) | 2 | 2/2 | 66 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17066 |  |  | 1 (10) | 2 | 2/2 | 58 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17074 |  |  | 1 (10) | 2 | 2/2 | 63 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R0,R3; o2.Ra half 0 |
| 17166 |  | yes | 1 (14) | 2 | 2/2 | 162 / 0 | 2/2 / 2/2 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o3.Ra full R0,R2; o5.Rb full R2,R4; o5.Rb half 288 |
| 17297 |  |  | 6 (8,10,12,14,16) | 3 | 2/2 | 19 / 1 | 2/2 / 0/2 | exact tuples only (forms file) | o0.Rd half 288; o5.Ra full R1; o5.Ra half 288 |
| 17333 | stdev | yes | 7 (8,10,12,14,16) | 12 | 191/202 | 13 / 9 | 197/198 / 0/198 | exact tuples only (forms file) | o0.Rd full R0-R143 (144); o5.Ra full R0,R1,R4,R7; o5.Ra half 288 |
| 17339 | stdev |  | 7 (8,10,12,14,16) | 2 | 1/2 | 14 / 10 | 0/1 / 0/1 | exact tuples only (forms file) | o0.Rd full R0-R143 (144) |
| 17342 |  | yes | 6 (8,10,12,14,16) | 2 | 0/1 | 11 / 13 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd multi2 R0-R142 (143); o5.Ra full R1,R2; o5.Ra half 288 |
| 17351 |  |  | 7 (8,10,12,14,16) | 2 | 0/1 | 6 / 13 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd multi3 R0-R141 (142); o5.Ra full R1,R3; o5.Ra half 288 |
| 17360 |  | yes | 6 (8,10,12,14,16) | 2 | 0/1 | 7 / 20 | 1/1 / 0/1 | exact tuples only (forms file) | o0.Rd multi4 R0-R140 (141); o5.Ra full R1,R4; o5.Ra half 288 |
| 17880 |  | yes | 2 (4,10) | 2 | 1/1 | 168 / 0 | 1/1 / 1/1 | table-usable: any operands inside the need domains | o0.Rd full R0-R143 (144); o2.Ra full R1,R2; o2.Ra half 288; o4.Rb full R0; o4.Rb half 288 |


## 8. Request list for the analysis (superseded)

The 512-tuple list of request E16 (`data/re-request-forms.tsv`, regenerate with `python3 -m tools.agx3c.enc.request`; now 511 tuples under the new rule) is **superseded by E17** in the open-questions list: the real cases
(operands of the compiler's own kernels, black-box bytes) are in `inventory/enc-vs-blackbox.tsv`, summarised per id in E17. The structural requests stand: (1) widen the need rows of the full-register sources (R0..R125);
(2) repair 13555 / 17333 (flags and index registers, the 14-byte layouts), 11169 / 12297 / 12104 / 12290 (compare / convert codes with shared bytes); (3) which ids of the layout families are distinct and what tells them apart.

## 9. Reproduce

```
python3 -m pytest tools/agx3c/tests/test_enc_*.py          # all S3 tests (~30 s)
python3 -m tools.agx3c.enc.report                          # numbers of section 5 (interpreter exemplar operands)
python3 -m tools.agx3c.enc.design_forms                    # section 6
python3 -m tools.agx3c.enc.status                          # section 7
python3 -m tools.agx3c.enc.request                         # section 8 data
python3 -m tools.agx3c.asm compare --tsv out.tsv           # own encoder against the black box
```
