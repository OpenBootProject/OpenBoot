# SHADER-BACKEND section 8: the ported decoder (2026-11-23)

Status: **decodes 52 140 of 52 303 corpus rows (99.69 %) exactly as Apple's AGX3Disassembler under the oracle** (opcode, operand list including the kind-5 objects, instruction size) and **round-trips 52 081 of them byte for byte** through the ported encoder. gcc, clang and MSVC x64 give identical results; ARM64 builds and links. Not finished: 39 determination tests are still stubs (53 corpus rows stop in them), 45 rows stop in a report path the port does not reproduce, 65 rows differ in the kind-5 object, 10 ids have no exact row (list below).

## What was wrong (all found with the new differential tools, see below)

| # | cause | fix |
|---|---|---|
| 1 | the first-row fault at address 3 and the hang: `vendor function` has a 7th parameter (x6) that the caller never sets; the wiring passed garbage, the function stored through it | pass 0 (`agx3_dec_rt.c`) |
| 2 | vtable words at `0x26c2e2f20` (two methods) not in the image | `agx3_ref_init` writes the two port function pointers (`agx3_image_put`) |
| 3 | the boolean-expression evaluator `vendor function` calls vtable slot 0 with a second argument (x1 = tested bit / node index) the analysis tool dropped | generator patch (`port_gen.py`, name-specific) |
| 4 | 18 dispatch wrappers (`cmp w3,#0x4e ... mov x3,x4; b callee`): the real 5th argument (x4, the class structure) becomes the callee's 4th | `WRAP` set in `port_gen.py`: 5 parameters, tail calls pass `a_5` |
| 5 | local arrays at sp+N (`uStack0000000000000008`, `stack0x00000000`) were mapped to the stack-protector canary: every "value in table" determination test (653 reads) compared against garbage | one byte frame `sp_` per function |
| 6 | data symbols without a recovered type are `uint8_t`: `lhs = DAT_x` copied one byte (SmallVector headers, 16-byte constants) | width taken from the destination (`dat_widths`) |
| 7 | parameters the analysis tool typed 32-bit but only passes on (pointers!) were truncated at the call | `PARM32`: pass `a_N` |
| 8 | shared-prologue functions the analysis tool mangled (`vendor function` hand port, calls that set x3/x4 before a tail call: 916b1c, 2289183ac, 22891a17c, 2289146c0; the dedup merged two functions that differ only in x4) | `PASS_OVERRIDE`, hand port |
| 9 | `*pbVar - 1 < 2` printed without `U` (signed compare) made a record walk run past the end of its table: the 2000-row hang | patch |
| 10 | MCInst: the AGX subclass writes a byte at +0xa0, the inline storage of `SmallVector<MCOperand,8>` ends there; the port used 24 inline slots (kind of operand 8 was overwritten) | `mcinst` with 8 slots |
| 11 | MCContext of the disassembler: bump-allocator fields at +0xc0..+0x110 beyond the 0x100-byte stand-in (stack overwrite under -O2), no arena | 0x140-byte object + per-thread 16 KB arena (valid until the next decode) |
| 12 | `vendor function` (`mov x1,x8`), `vendor function` / `22892e2ac` / `22892ea1c` (hidden result pointer x8 not a parameter; `b.hi` call sites with one argument set; stack probe) were stubs "never run on the corpus": they run on every sampler (`smp`) / `uvst` instruction | ported from the static analysis, `SRET2` |
| 13 | `0 >> 0x3e & 1` (a folded pointer-authentication check): shift beyond the width of int, undefined; clang deletes the code after it (the whole decoder failed under clang) | replaced by `0` |
| 14 | calls to unprototyped functions with an `int` constant as 8th argument (stack): clang leaves garbage in the upper half | `(uint64_t)` casts in the hand-written wiring |

## Tools (tests/, gen/)

* `tests/diff_dec_stages.py` + `build-port/dump_dec_stages`: stage differential oracle vs port (field array of `vendor function`, class structure of the inverse expander, opcode of `vendor function`, and with a flag the result of every one of the 3212 determination tests per row). Result on the corpus: **52 250 of 52 303 rows equal through stage 3**; the 53 others stop in the stubbed tests.
* `tests/diff_calls.py` + a build with `-DAGX_TRACE_CALLS` (`AGX_TR` at the entry of every decoder function, `AGX_CALLTRACE=1`): the oracle with a code hook at every ported function address against the port; prints the first call whose register arguments differ (found items 3, 4, 8, 12). `--memfn` compares the memory behind stack arguments at one function.
* `tests/test_dec.c`: oracle rows -> port decode -> compare -> re-encode with the ported encoder. `tests/make_cases.py --random N --seed S`: random and mutated rows (trimmed to the oracle's size).
* `gen/image_ranges_dec.py` (read trace of the oracle over the decoder), `gen/check_coverage_dec.py` (fresh-seed check, `--emit`), `gen/make_image.py` merges the traces (gap 4 KB). The embedded image grew from 3.45 MB to 10.4 MB. The check over four fresh seeds of 20 000 to 40 000 rows converges (24, 1448, 480, 236 uncovered bytes, the last ones outside the image); on a 100 000-row fresh sweep the embedded image and the full dylib differ in 11 to 13 rows.
* `tests/summarize_dec.py` writes `results/dec_*_per_family.tsv`, `results/dec_per_id.tsv`.
* `tests/agx3dis.c`: the CLI (below).

## Numbers

Corpus (capture + kernels, 52 303 rows, embedded image): OK 52 081; RT-DIFF 59 (decode equal, re-encoding differs: all id 12715 `ldimm`, a 8-byte form whose shortest encoding the encoder picks); DIFF 65 (all contain a kind-5 operand: the inner object of the uniform-register expression differs in two words); NODEC 98 (53 stubbed determination tests, 45 `report_fatal_error` "Unhandled NumWords interleave" in `vendor function`, ids 15677 / 16445 `smp`). 513 ids occur; **10 have no exact row**: 10914 10918 10962 (atomicdev), 11840 (imgwblk), 12113 (intersect_ray), 12634 12635 (atomictg), 12667, 15677 16445 (smp). A list of "41 ids that never decoded with the fitted decoder" is not in the repository, the per-id table `results/dec_per_id.tsv` is the replacement.

Fresh-seed sweeps (random bytes and one-bit / one-byte mutations of corpus rows, seeds 20261123 and 77, 100 000 rows each; oracle-decodable 125 195 of 200 000): decode equal 120 477 (96.2 %), of which byte-exact round trip 77 459 (the others are non-canonical encodings: ignored bits), DIFF 431, port refuses 946, **port decodes where the oracle refuses 3 341** (not analysed: the oracle's status 0 includes cases the port accepts as SoftFail). Numbers per family in `results/dec_sweep_per_family.tsv`.

Builds: gcc 14 and clang 19 (`Makefile.port`, strict flags, generated decoder files with a `-Wno-` list incl. `-Wno-sometimes-uninitialized`: fatal-error paths), MSVC x64 (`msvc-build-port.cmd amd64`, /W4 /WX, generated decoder files without the pointer/integer `/we` set): corpus 52 140 / 52 303 and a 30 000-row random sweep with status columns identical to gcc; ARM64: builds and links (not run). Runtime: 52 303 rows in 0.1 s.

## agx3dis

`agx3dis [-i DYLIB] [-b] [-a ADDR] HEXSTRING | FILE | -`: one line per instruction `offset TAB bytes TAB opcode TAB operands`, operands as in the oracle rows (`kind:value,...`; kind 1 register, 2 immediate, 5 uniform-register expression as `5:<outer 0x28 bytes>:<inner 0x28 bytes>`); an undecodable position prints `offset TAB ?? TAB bytes` and the scan continues two bytes later. Build: `make -f Makefile.port` (`build-port/agx3dis`), `msvc-build-port.cmd` (`agx3dis_<arch>.exe`).

## What remains

1. The 39 stubbed determination tests (`agx3_dec_unported.c`): machine code builds tables on the stack from immediates and uses NEON compares (`umaxv.4h`, `cmeq.4h/4s`, `dup`, `xtn`, `bic`, `umov`, `fmov`): about 35 instruction forms over ~400 instructions each. A small ARM64-to-C lifter for these functions (stack as a byte array, flags as locals) or hand ports of the immediates; ids 10914, 10918, 10962, 11840, 12113, 12634, 12635, 12667 and 53 corpus rows depend on it.
2. `vendor function` "Unhandled NumWords interleave" for 45 `smp` rows: the vector `22892dbb8` walks has a wrong `+4` field in an element that `vendor function` / `22892ea1c` build (use `tests/diff_calls.py --mem`).
3. The 65 kind-5 object differences (inner object words +0x10 / +0x20) and the 3 341 rows where the port decodes and the oracle refuses.
4. The analysis tool's typing hazards remain possible in functions the corpus does not reach (random sweeps find them: 431 DIFF rows).
