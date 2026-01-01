# INTERP-GAPS: what the reference leaves undefined, and what the interpreter therefore does not (or only partly) do

Section numbers are those of (R) and `agx3-render-and-firmware-reference.md` (RF). "GAP" in `interp/ops.py` / `machine.py`
marks every place where an inference was needed. Hardware kernel names are rows of the DB (`gpudb.py runs`, `kernel`). Numbers below are from this commit's test run
(`python3 -m pytest tools/agx3c/tests`): 178 hardware-passed kernels of the table, 159 reproduced, 19 skipped (all listed in section 2).

## 1. The reference has no bit layout (R 0, 3, 7)

The ISA reference names instructions by MC opcode id and gives operand shapes but not how an instruction is laid out in bytes (not even its length: `op602` is 4 or 6 bytes
depending on a flag word; the same id has several lengths). The decoder is therefore *learned* (`tools/agx3c/gen_forms.py`, `interp/decoder.py`):

* a decision tree over the first 22 bytes names (opcode id, length, operand-kind signature, variant) of the instruction at an offset; it is trained on the 27,796 distinct instructions
  of the DB table `insns` (Apple's own disassembly of the captured shaders, a project-internal prior step; nothing of Apple's code is run here) plus the kernel table;
* per form, every operand atom is fitted to instruction bits (bit-linear where the data allows, a lookup table otherwise; the 478/482 displacement is a signed 15-bit field fitted on both
  opcodes together because the corpus has no forward `b` and no backward `bn`);
* **exemplars**: the exact bytes of every instruction of the kernel table decode to the operands of the generator text they were assembled from (`tools/agx3asm/gen_ktab*.py`, aligned with the
  bytes by a length search; the `#0x10` / `#0x20` source modifiers are recomputed with the rule of `lint_lastuse.fix_lines`, because the generators write every read `#0x10`).

Consequences, none of them hidden: (a) all 223 table kernels decode (`test_decoder.py`), but for the table kernels the operands come from the generator text, not from independent bit
extraction; (b) a *new* instruction with operand values never seen in the corpus decodes with that operand as `('?', 0)` and the interpreter raises `Unsupported` if it needs it;
(c) 55 of 298 learned forms still have an operand that is a lookup table or unfitted (`gen_forms.py` prints the count): they decode only values seen in training; (d) an earlier version of
the learner, measured on held-out rows of the DB (10 %), decoded 89 % of them exactly, left 6 % unexplained and 0.3 % wrong; the final learner was not re-measured on held-out rows;
(e) the `text` front-end (`interp/textasm.py`: `opNNNNN` lines) does not depend on any of this and is the intended path for compiler output.
A bit-level specification (or Apple-independent encoder tables for the whole subset) would remove all of (a)-(d).

## 2. Instructions the interpreter does not run (and the hardware-passed kernels each blocks)

`Unsupported(op)` is raised; `docs/CENSUS.md` has the same census over the 58 hardware-passed replayed Apple kernels (`agx_replay2_data.h`; they are counted, not run: they need captured memory
pages and the ESL state block).

| instruction | table kernels blocked | why nothing is implemented |
|---|---|---|
| op14206 threadgroup store at an immediate address (`R,#,#ctrl,#,#,#,#`) | 9 (g3_tg_add, g3_tg_add_m5, g3_tg_and, g3_tg_cmpx, g3_tg_or, g3_tg_umax, g3_tg_umin, g3_tg_xor, g6_tg_cmpx_c) | id is not in R at all (an M4 form); its address operands (`#0,#0,#0,#1`) are undocumented. The same kernels also contain op13234 (`ldtg`, 7 operands: R says only "tg load variants", 9 kernels), op12634 (`atomictg`, no layout for the immediate-address form, 7), op12667 (not in R, 2), op17339 (not in R, 1), op12299 (isel with a 16-bit/imm operand, R: "texture size clamp", 1) |
| op10919 device compare-exchange without return (`#,#,U8,#,#,#,#,Rx2,#`) | 4 (g3_atom_cmpx, g6_cmpx_dw, g6_cmpx_sr, g6_cmpx_w) | id not in R (R documents 10963 with return); the ctrl low bits 3 are not in the documented operation list |
| op10915 per-lane compare-exchange (`#,#,U8,#,R,#,#,#,Rx2,#`) | 3 (g3_atoml_cmpx, g6_atoml_cmpx_w, g6_atoml_cmpx_sr) | same |
| op3320 f32setexp (`R,#,#,R,#`) | 1 (g3_ld96) | R: "scale by power of two"; the meaning of the immediate (#0x40) is not given |
| op14980 `rld` of SR_CLUSTER | 1 (g7_clu_1) | R 1.5 / #1217: the value depends on placement (0, 1, 0x10, 0x11) |
| op14981 `rld` of SR_TG_DISP_X_SIZE | 1 (g5_sr_tgdisp_x) | R 1.5 says threadgroups_per_grid, but the hardware kernel read 64 for a grid of one 64-thread group (expected value 64 passed): reference and hardware disagree, nothing is guessed |

Not in the table kernels but in the reference tables and therefore decoded only (no semantics): op612 copy-to-uniform, op10962 / 10963 / 12635 atomics with return / compare-exchange, calls
(`bl` 469, `cndret` 600, `incStk` 12063, `srsave` / `srrestore`), the whole simd shuffle / quad / matrix / texture / fragment / ray-tracing families, 64-bit and half arithmetic (R 7.2, 7.3), packs and
conversions other than 12104 / 10225 (R 7.6). The priority order for extending the interpreter, by hardware-passed Apple kernels blocked, is `docs/CENSUS.md` (op11726, op442, op12387, op12300, op1028,
op10246 ... lead).

## 3. Behaviour implemented from partial information (each is a line to be confirmed or refuted)

Execution mask (R 1.2, 6):
* `pop #n` of a nest number that is not on the stack does nothing. R: "pop scope n"; the hardware-passed `cf_ret` and `cf_br_f_lt` end with `pop #2; pop #1` on paths where those scopes are already
  left, so a strict "top of stack must be n" model fails them. A pop of a scope below the top also pops the scopes above it.
* `op595 #…, flag, #n` ("remove the lanes of the scope for good"): modelled as: retire the lanes that the latest push of nest number n kept (AND the flag), then leave scope n (the other lanes
  come back). This is the only model found that reproduces both `cf_ret` (three guarded returns, the following compares must see the other lanes) and `cf_br_f_lt` (a `595` after the scope was
  popped by the fall-through path); R does not say whether it pops.
* `break` (`599` / `598`) removes lanes from the loop scope and from the saved masks of the scopes inside it; a break out of a nest number that is not on the stack stops the run (`Undefined`).
* Flag registers are one bit per lane; a compare writes only the active lanes' bits and keeps the others. R only says compares are evaluated for the active lanes.
* `b` (478) tests the current execution mask (lanes of the innermost scope), not the set of lanes that are alive in outer scopes.

Special registers (R 1.5):
* SR_PVSIMD = number of active lanes below this lane, SR_TVSIMD = number of active lanes. R says "active-lane / valid-lane masks"; the hardware kernels `g5_d40`, `g5_sr_tvsimd` (TVSIMD = 32,
  and 8 in the 8-lane tail simdgroup) and the election idiom `PVSIMD == 0` fix both for the cases tested; under divergence they are inferred. SR_CLUSTER and SR_TG_DISP_* are not provided (section 2).
* SR_TG_*_SIZE = threads per group of the dispatch (no partial last group handling beyond the lane mask).

Arithmetic (R 7.2 - 7.6, RF 11.4):
* Denormal INPUTS of add / mul / fma are flushed (RF 11.4); denormal RESULTS are not flushed (undocumented). min/max/moves keep denormals.
* rcp / rsqrt / exp2 / log2 return the correctly rounded result (the hardware is 1 ulp: `exp2` 1 ulp high, the oracle compares float kernels within 1 ulp like `agx_ktab_check`); denormal input gives
  +-inf for rcp / rsqrt / log2 (#34). NaN results are the canonical 0x7fc00000 (payloads are not modelled).
* fsel selector 3 = min, 7 = max are defined as the NaN-ignoring min / max they are used for; other predicates (R: fcc 0 eq, 1 lt, 2 gt, 5 ge, 6 le) are as documented, anything else is `Unsupported`.
* Integer condition codes: only 9 ltu, a gtu, c eq, d lts, e gts (R 7.4); 8, b, f (documented only as "eq-like" / "boolean select") raise `Unsupported`.
* `imadd32` 11758 (16-bit addend): addends >= 0x8000 raise `Undefined` (sign / zero extension undocumented). `op11084` only the signed flavour (`#0x18`).
* 11079 shift fields > 4 raise `Unsupported` (R: the encoder refuses 5).

Registers (R 1.3, 2):
* R126 / R127: writes are discarded; an ALU read raises `Undefined`; a store whose data register is >= R126 stores nothing (R: "stores nothing and does not fault"). Names >= 128 are not decoded.
* The last-use drop applies to the lanes that executed the instruction; a half read drops that half only. Reads of Rx2 / Rx4 operands drop every register of the tuple.
* A kept read (#0x20 / #0x00) has no effect (R 2, #1254).

Memory (R 4, 4.1, 4.2):
* Device access outside the mapped area faults (`MemFault`); the area is 128 KiB (out region 16 KiB of sentinel words, in buffer, optional extra buffers at the table's slot offsets), no page model.
* Loads complete immediately: the "first consumer of a load must wait (flag bit 31)" hazard (R 1.4) is NOT modelled, so a program that omits the wait bit runs correctly here and wrongly on
  hardware. Neither mode checks it.
* Atomics: 32-bit only; lanes execute in ascending lane order; operation = ctrl & 0xf (R 4.2 list); a uniform-address atomic (`10918`) requires the address immediates to be 0.
* Threadgroup memory is `cfg.tgmem` bytes per group; the threadgroup base is the low 16 bits of the uniform window (`U/2`), 0 in every kernel.
* The scheduling model is deterministic: simdgroups of a group run in index order to the barrier / end, groups in linear order. Barrier with a finished simdgroup in the group raises `Hang`.

State block (R 3.2 - 3.4): not executed. The kernel table gives buffers and grid directly; the interpreter loads the pointer table into the uniform file the way the state block does (qword k -> u2k:u2k+1,
the threadgroup-base slot after the last pointer = 0). specLM (threadgroup size), LDSHDR and the per-cluster helper call are not interpreted; specTPR (the frame size) is the kernel's declared `frame` (S6, section 6 below); calls (R 5) are not implemented.

## 4. What this means for using the interpreter as a compiler oracle

Safe: straight-line integer / float / logic / shift code, compares and selects with the documented condition codes, structured control flow of the shapes in R 6 (if / else / nested / loops with
breaks / early return), device loads and stores of 8..128 bits, device atomics without return, simd reductions, threadgroup memory with barriers, 1-3 D dispatches with several groups.
Not safe / not available: the families of section 2, anything that depends on load latency, denormal results, SR_PVSIMD under divergence, 64-bit atomics (none exist), and instructions or operand
values outside the learned forms when programs are given as bytes (give text instead).

## 6. S6: the per-thread stack and raw pointer-table slots (what is modelled, what is inferred)

Modelled (interp/ops.py `st_stack` / `ld_stack`, interp/machine.py, interp/runner.py, interp/ktab.py):
* `op615 #slot, #0, #flags, Rsrc, #mod` stores, `op14982 Rd, #flags, #slot, #0, #mod` reloads one 32-bit word of the lane's own stack (`Machine.frame` words per thread; slot = `#2w` is the word index
  times two; an odd slot is `Undefined`). Only active lanes store / load. The flags words (`0x80700000`, `0x800000`) are scoreboard words: the interpreter has no asynchrony, a reload is complete at once, so a
  program with a missing wait is NOT caught by the interpreter (the wait validator is the check).
* The frame is the kernel's declared one (`cfg.frame` = specTPR A = B): an access to a word >= the frame is a `MemFault`, and with no frame declared every access faults (the hardware fails without the declared
  frame: #1252, #1322). The frame size is not checked against a pool.
* Strict mode adds three findings (class `StackViolation`, appended to `Machine.violations` like last-use findings): a reload of a word this lane never wrote (the hardware value is unknown), any access to word 0
  (ANSWER E8: unknown), and any access to words 4..7 when the program reads u0..u3 (E8: the state block saves u0..u3 there; static scan of the uniform operands). Not strict: none of them is reported.
* Pointer table: a raw slot (`cfg.rawmask` bit k, `cfg.raw[k]`) is loaded verbatim: U(2k) = low word, U(2k+1) = high word (ktabx `agx_ktab_slot_qword`; kernel 224 reproduces its expected words, 223 too:
  tests/test_s6_interp.py). The extra input slots are loaded whole (they were cut at 64 words), the `init` words reach the out region (they already did in `runner.setup`; the S5 note was about
  `asm/verify.make_kernel`, which is outside the interpreter and still lacks frame / rawmask / raw / init / long slots: `make bytes` shows text_equals_expected = 0 for the S6 kernels because of it).
* A uniform operand as a SOURCE of op11082 / op11756 already worked (`rs` reads `U/4`); op606 with a uniform source is `rd = U`.

Not modelled / inferred (each a line to confirm):
* The compute-into-slot form (an ALU destination `U<n>/4` that is a stack word, ISA reference 5): not implemented (decoded as a uniform destination: `Unsupported`).
* Calls (`incStk`, `bl`), the base frame words 0..3 as the state block leaves them, the stack pool and its size, per-thread frame limits: not modelled.
* `op14982` outside the stack form (the driver-word read of the preamble, other operand shapes): `Unsupported`.
* The decoder (bytes path, interp/decoder.py) does not learn op14982: a program decoded from bytes by it stops with `Unsupported(14982)`; the black box's `dis` text and `enc/decode.py` read it, and the S6 bytes
  tests run the text, `dis` and own-decoder programs.
* Hardware-passed spill kernels: the kernel table has none (`tests/test_s6_interp.py::test_no_table_kernel_has_stack_ops`); c2_spill_* and rp2x_spill_own are replays of whole captures. The only reproduction against
  hardware-derived expectations is ktabx 223 / 224, whose expected words are the ktabx report's (not run on hardware). No previously blocked table kernel became runnable: the oracle test's blocked list is unchanged.
