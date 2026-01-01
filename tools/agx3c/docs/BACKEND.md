# agx3c S1 + S2 + S4 + S6: the AGX3 back end (straight-line kernels, structured control flow, register allocator, spilling and kernel arguments)

Stages S1 and S2 of (D3 lowering, D4 selection table, D5 allocation / last use / waits,
D6 output contract). S2 (control flow) is documented in the section "S2: control flow", S4 (the register allocator) in "S4: register allocation" at the end; where the S1 text below says "one register per value" it describes the S1 allocation, which is now `--ra-policy=trivial`. Input: the lowered NIR of S0 (`nir/agx3c_pipeline.c`), output: a `.agx3s` listing in the syntax of
`interp/textasm.py` plus a `.json`. Nothing here has run on hardware. Engineering from documentation only; no Apple binary or
encoder is read, run or imported.

```
make -C tools/agx3c be          # builds $(OUT)/agx3c (OUT=./scratch/agx3c-build/agx3c)
make -C tools/agx3c s1          # k01..k07 -> $(OUT)/s1/kNN.agx3s + kNN.json
make -C tools/agx3c check-s1    # pytest tests/test_s1_*.py
make -C tools/agx3c s2          # k08..k11 -> $(OUT)/s2/kNN.agx3s + kNN.json   (s2-unproven: k12 with --unproven)
make -C tools/agx3c check-s2    # pytest tests/test_s2_*.py
agx3c compile k03 --out DIR [--seeds N] [--print]     agx3c extra x01..x05 | unsupported | list
agx3c extra-cf x06..x14 | unsupported-cf | list      (S2 extras and the refusal kernels; refusal kernels also take --unproven)
switches (any command): --unproven (emit control-flow shapes without hardware precedent: interpreter experiments only, flagged in the listing),
                        --test-bad-drop / --test-skip-validate (test hooks of the S2 negative tests)
agx3c passes|validate|ra FILE                         (unit-test modes: a listing in, the passes / validators out)
```

## Structure (`be/`)

| file | content |
|---|---|
| `agx3_ir.h` | IR: `agx3_instr` = MC id + operand list in the shape of the listing; operand roles from a per-id pattern string (letters of `interp/layout.py`: `d` dest + flags, `s` source + modifier, `S` store data (last-use bit in the flags word), `B` uniform window, `r` special register, `#` immediate); blocks with successor edges; virtual registers; `agx3_shader_info` |
| `agx3_table.c` | the instruction table: only the ids of design D4 that are marked HW, with pattern and the base flags word as the hardware-passed kernels write it |
| `agx3_isel.c` | NIR -> IR (below) and `agx3_compile_shader` (the pass pipeline) |
| `agx3_ra.c` | S4: the register allocator (liveness, interference, phi-copy coalescing, greedy assignment with two policies, register classes) and its validator `agx3_validate_ra`; the S1 allocation (one register per value) is kept as `agx3_ra_trivial` (`--ra-policy=trivial`) |
| `agx3_live.c/.h` | S4: shared bit sets, operand read / write lists and block liveness (moved out of `agx3_lastuse.c`) |
| `gen_ra_domains.py` | S4: generates `$(OUT)/gen/agx3_ra_domains.h` from `enc/` (the encoder table's source-register domains) for `--ra-policy=corpus` |
| `agx3c_s4.c` | S4: stress kernels s01..s08 and the differential fuzz generator, `agx3c s4 NAME`, `agx3c fuzz --from A --count N` |
| `agx3_lastuse.c` | backward liveness over the CFG (fixed point), the last-use modifier pass, the validator (forward "dropped" dataflow, back edges included) |
| `agx3_waits.c` | the token pass and its checker |
| `agx3_cf.c` | S2: derives blocks and edges from the linear stream (`agx3_cf_build`), the structure / flag / precedent validator (`agx3_validate_cf`), loop detection |
| `agx3c_extra_cf.c` | S2: extra kernels x06..x14 and the refusal kernels u_* (`unsupported-cf`) |
| `agx3_print.c` | printer; reader of the same syntax (virtual register = register number) with two test-only directives `block` / `succ N` |
| `agx3c_main.c` | driver, JSON writer (copy of the S0 input generator; a test compares the seeds with the S0 dump), unit-test modes |
| `agx3c_extra.c` | extra test kernels x01..x05 (paths k01..k07 do not reach) and the NIR the back end must refuse (u_*) |

Pass order in `agx3_compile_shader`: isel (structured walk, one linear stream) -> `agx3_cf_build` -> `agx3_validate_cf` -> RA (S4; trivial in S1/S2) -> last-use
(loop-aware) -> waits (across blocks) -> `agx3_validate_ra` -> `agx3_validate_lastuse` -> `agx3_validate_waits` -> info.
Any failure returns an error string; nothing is guessed.

### Instruction selection (NIR value descriptors)

Every NIR scalar has a descriptor: a virtual register, a constant (an immediate until a consumer needs a register: then `ldimm`
right before that consumer, `op574` for 0), or a special-register read. Address patterns, `imul` -> `imad` fusion and `fneg`
folding are decided in an analysis pass (use counts) so that folded defs emit no instruction.
Bools produced by the hardware compare are 0/1 (NIR's lowered true is 0xffffffff): a value descriptor carries a `bool` flag;
`b2i32` and `ineg` of a bool are aliases, `inot` of a bool is `xor 1`, and/or/xor need two bools, `bcsel` tests "!= 0"; every other
use of a bool (store data, arithmetic, selecting a bool) is `unsupported: boolean ...`.

## The selection table as implemented

`kernel` = a hardware-passed kernel of the kernel table (`interp/ktab.py`) that has this instruction in this operand-kind shape
(checked by `tests/test_s1_shapes.py`, which asserts that all 23 emitted shapes occur). Flag words: see "Waits" below.

| NIR | emitted | operand shape (listing) | hardware kernel with the shape |
|---|---|---|---|
| load_const | `op574` for 0, else `op12715` | `Rd, #0, #imm32` / `Rd, #0` | iadd_plain, addk / cf_loop_apple |
| load_global_invocation_id.xyz | `op14980` | `Rd, #tok<<20, SR_TP_IN_GRID_X/Y/Z, #0` | copy; g5_sr_tid_y, g5_sr_tid_z |
| load_workgroup_id.xyz | `op14980` SR_TG_X/Y/Z | same | g5_sr_tg_x |
| load_ssbo (32-bit scalar) | `op13555` | `Rd, #flags, #0x20000812, U(2k)/8, #0, Ridx, #idxmod, #byteoff, #4` | copy, g3_ld_imm (byte offsets 0x1c, 0x7c, 0xfc), g3_buf8 (U4..U14) |
| store_ssbo | `op17333` | `Rdata, #flags, #0x20000812, U(2k)/8, #0, Ridx, #idxmod, #0, #4` | copy, addk |
| iadd | `op11082` | `Rd, #f, Ra, #m, Rb, #m` | iadd_plain |
| iadd with a constant 0..255 | `op11079` | `Rd, #f, #imm8, Ra, #m` | g5_sr_tid_x, cf_if_st (`addi`) |
| iadd(imul(a,b), c), imul single use | `op11757` | `Rd, #f, Ra, #m, Rb, #m, Rc, #m` = a*b+c | imad |
| isub, ineg | `op12592` (ineg: 0 - x with `op574`) | `Rd, #f, Ra, #m, Rb, #m` | isub_ab, isub_ba |
| imul | `op11756` | `Rd, #f, Ra, #m, Rb, #m, #0` | imul |
| iand / ior / ixor | `op443` / `op14496` / `op17880` | `Rd, #f, Ra, #m, Rb, #m` | and / or / xor |
| inot | `op17880` with `ldimm 0xffffffff` | | xor |
| ishl, ushr | `op15312`, `op17166` | `Rd, #0x1000000+w, #0, Ra, #m, Rb, #m, #0x20` | shl, lshr |
| ishr | `op16959` | `Rd, #0x1000000+w, Ra, #m(0x8), RbL, #m` | ashr |
| (shift amount) | `iand amt, 31` with `ldimm 31`; a constant amount is `ldimm (c & 31)` | | NIR masks the amount, the hardware saturates at >= 32 (shl_33, lshr_33, ashr_33) |
| ieq/ine/ilt/ige/ult/uge | `op12297` cc c, c, d, d, 9, 9 | `Rd, #0x20+w, #cc, Ra, #m, Rb, #m, #1, #0` (ne, ige, uge: immediates swapped `#0, #1`) | icmp_eq, icmp_lt, icmp_p9 |
| b32csel(c, x, y) | `op12290` | `Rd, #f, #0xc, Rc, #m, #0, Ry, #m, Rx, #m` = (c == 0) ? y : x | isel, cf_isel_tid |
| fadd | `op1020` | `Rd, #f, Ra, #m, Rb, #m` | fadd |
| fadd(a, fneg b) / fadd(fneg a, b) | `op1020`, negate bit `0x2` in the src2 modifier (the fneg is not emitted when every use folds; the src0 form swaps) | | fsub |
| fneg, fabs | `op17880` with 0x80000000 / `op443` with 0x7fffffff | | xor, and |
| fmul, ffma | `op3312`, `op2212` | `Rd, #f, Ra, #m, Rb, #m [, Rc, #m]` | fmul, fma |
| fmin, fmax | `op10605` cc 3 / 7 | `Rd, #f, #cc, Ra, #m, Rb, #m, Ra, #m, Rb, #m` (a value read twice by one instruction gets #0x10 on both) | fmin, fmax |
| i2f32, u2f32 | `op12104` mode 5 / 4 | `Rd, #0x20+w, #mode, #0, Ra, #m` | i2f, u2f |
| f2i32, f2i32_sat, f2u32, f2u32_sat | `op10225` mode 5 / 4 | `Rd, #0x20+w, #mode, #1, Ra, #m` | f2i (mode 5 only: mode 4 is the design table's #1111, not a table kernel) |
| end | `op706 #w` | | every kernel (no `nop`: see "Open points") |

Address operands (`load_ssbo(slot, off)`, `agx3_nir_lower_address` of design 4.1 step 5 is done inside isel):
`off = x << 2` or `x * 4` (+ constant multiple of 4, chained `iadd`) gives index register `x` and byte offset `c`. Loads take
`c` in 0..0xfc, stores only `c = 0` (every hardware-passed store has offset 0); a larger offset is added to the index in elements
(`op11079 idx' = idx + c/4`, or `ldimm` + `op11082` above 255; ISA reference 4: `in[256+idx]`). A constant address uses an `op574`
zero register as index. Any other offset: `ushr off, 2` (needs `align_mul >= 4`).
The pattern nodes (`ishl`, `iadd`) that only feed addresses emit nothing.

### Waits, tokens, last use (what the passes do, with the kernels they copy)

* Token model (reverse engineered from the kernel table, `agx3_waits.c`): a producer writes a token number t in bits 20..23 of its flags
  word, a consumer waits with bit 23+t. rld gets t = 1..7 (rotating, skipping pending ones), lddev t = 8 (0x800000, wait 0x80000000).
  The first reader of a pending token waits and retires every producer of that token; the last load of a waited batch gets bit 37.
  `end` waits for everything pending. This reproduces `copy` (rld 0x100000, lddev 0x2001800000, store 0x80000010), `g3_ld_imm` /
  `g3_buf8` (first load 0x1800000, last 0x2000800000, one wait 0x80000000) and `g5_sr_tid_x` (rld token 2, consumer waits 0x2000000).
* Last use: `#0x10` on every read of a value that is dead afterwards (all reads of it in one instruction), also when the instruction
  redefines it; else `#0x20` if the next reader is within 3 instructions, `#0x00` otherwise; memory index operands never get `#0x20`;
  a store's data register carries its bit in the flags word. A back edge (S2) is handled by the same dataflow.
* Validators: `agx3_validate_lastuse` (no read after a drop on any CFG path, a value read twice by one instruction is dropped on all
  reads or none, registers <= R125), `agx3_validate_waits` (every read of a pending token's register carries the wait bit, end flushes,
  bit 37 present). Both run on every compile and on any listing via `agx3c validate FILE --waits`. The Python lint
  (`interp/lastuse.py`) is run on every emitted listing by the tests as the independent check.

## Conservative choices where the answers say U (the open-questions list E2..E15)

| question | choice | kernel it copies |
|---|---|---|
| E2 index modifier of lddev / stdev | the standard rule: `#0x00` for a kept index read, `#0x10` for the last read; never `#0x20` on an index | copy (load index #0, store index #0x10) |
| E3 tid as an ALU value (#1115) | an ALU consumer never reads the shared index rld: it gets its own `rld` with a fresh token right before it (constants are materialised first so the rld is adjacent to its consumer); the consumer waits on that token and drops it with #0x10. Not `#0x20`: the E3 hypothesis "SR consumers use 0x20" is contradicted by the hardware-passed g5_sr_tid_x / cf_isel_tid, which read the fresh rld with #0x10. A tid used as store data: fresh rld + `op11079 #0` + store | g5_sr_tid_x, cf_isel_tid |
| E3 shared index rld | one rld at the start of the kernel per component used as a memory index, consumed first by the first load (its flags carry the rld wait) | copy |
| E3 waits before stores / `end` | the same rule as everywhere (a store waits when its data or index is pending), `end` flushes | copy |
| E7 SR numbers | listings use names (`SR_TP_IN_GRID_X/Y/Z`, `SR_TG_X/Y/Z`), numbers are the encoder's; `SR_LOCAL_*`, sizes, lin id are not used (`unsupported: intrinsic load_local_invocation_id`): no hardware-passed shape in the table | |
| E11 immediate widths | `op11079` immediates 0..255 only, `op12297` immediates 0/1 only, ldimm for everything else | |
| E12 shift amount | amount masked with `& 31` first, so a full-register amount (15312, 17166) and the low-half read (16959, `RbL`) agree | shl, lshr, ashr |
| E13 pairs / quads | none used (scalar 32-bit only) | |
| E15 destination hint | `#0x20` is written exactly where every hardware-passed kernel writes it (12297, 12104, 10225), `#0x0` elsewhere; no other hint bits | icmp_*, i2f, f2i |
| shifts' flags word | the shift kernels carry `#0x1000000` (a wait bit of token 1) although nothing needs it; copied verbatim (harmless wait) | shl, lshr, ashr |
| store offsets | only offset 0 (see above) | |
| register numbering | S1: one register per value in definition order from R0. S4: the allocator (below); nothing known depends on the numbers except the encoder's source domains (policy `corpus`) | |
| `nop` before `end` | not emitted: whether `end` must sit on a 4-byte boundary is a byte-layout fact (the kernel-table generator inserts the 2-byte nop itself); the listing header says so | gen_ktab.py |

Open points (a documented gap, not guessed): the swapped immediates `#0, #1` of `op12297` for ne / ige / uge (design table; the values 1,0 are
the only ones in hardware kernels, the shape is the same), `op10225` mode 4 (f2u32), `op12297` / `op12104` source modifier `#0x10` on the last read
(the hardware kernels write `#0x20` there, see the census printed by `test_s1_shapes.py -s`), bool results of compares whose
use is anything but bcsel / logic / `b2i32`.

## Unsupported constructs (compile error `unsupported: ...`, tested)

Control-flow shapes without hardware precedent (list and blocking questions in the S2 section), float compares (`op10602` is RP only in the table), imin/imax/umin/umax (RP), `frcp`/`frsq`/`fexp2`/`flog2`
(HW rows, not needed by k01..k07 and no kernel exercises them: left out rather than untested), `ffloor`/`fceil`/`ftrunc`/`fround_even` (RP),
`i2b32` (does not exist after S0's lowering), anything not 32-bit, vector loads / stores, indirect buffer index, `align_mul < 4` for a
non-pattern address, local / num-workgroups ids, barriers and shared memory, atomics, every other intrinsic, more than 126 values
(register pressure: clean error, no spilling before S6).

## Tests (`tests/test_s1_*.py`)

`test_s1_kernels` (k01..k07: interpreter == C reference, 200 seeds x 64 lanes, bit exact, strict last use; lint; independent
"final read carries #0x10" check; validators; JSON == S0 dump seeds; k08..k12 refuse cleanly), `test_s1_unit` (liveness and last use incl.
40 random programs against a Python model, validator negatives incl. the loop rule through `block` / `succ`, token pass incl. batches / rotation /
exhaustion, trivial RA limit, parse errors), `test_s1_shapes` (shape census against the hardware kernels), `test_s1_extra` (x01..x05 against
Python references, the `u_*` refusals), `test_s1_encoder` (optional: confidence classes from `tools/agx3c/enc`).
The interpreter does not model load latency or wait bits (docs/INTERP-GAPS.md): the waits are checked by `test_s1_unit` and by their shape.

## S2: control flow

Input: lowered NIR with `if` / `loop` nodes (continue and early return are already lowered by S0: `agx3c_lower_continue`, `nir_lower_returns`; loop headers have phis).
Output: the same listing syntax plus `Lk:` label lines, `op602 / 597 / 599 / 478 / 11169`. Everything below was run on the interpreter only.

### Lowering as implemented (`agx3_isel.c`, `agx3_cf.c`)

The isel walks the NIR cf tree and emits ONE linear stream; `agx3_cf_build` then derives the blocks and edges from the stream alone, so the passes, the validators and the
listing agree. `n` = number of flagged scopes open + 1 (nest numbers are the structural depth).

```
if (c) {T}                 op11169 FLAG0 = (c >u 0) ; op602 #0, FLAG0, #n ; T ; <arm phi copies> ; op597 #n
else {E}                   op11169 FLAG0 = (c == 0) ; op602 #0, FLAG0, #n ; E ; <arm phi copies> ; op597 #n     (flag recomputed, FLAG0 never live across code)
loop { ... }               <header phi copies from the preheader> ; op602 #0, FLAGTRUE, #n ; Lk: ; body ; <latch phi copies> ; op478 #0, @Lk ; op597 #n
if (c) {break} else {R}    [pure ALU of the break arm] ; op11169 FLAG0 = (c >u 0) ; op599 #0, FLAG0, #n ; R inline at loop level   (mirror: (c == 0) when the else arm breaks)
if inside a loop / deeper than 3 / else at nest >= 2 (pure arms)   if-conversion: both arms run in every lane, each merge phi is an isel (op12290) on the condition
```

* Where the design says `op603` for the then arm and `op598` for the break, the code uses `op602` / `op599` with the flag compare chosen for the polarity: op603 has hardware
  precedent only at nest 1, op602 at nests 1..3; op599 and op598 are both proven at nests 1 and 2. Same semantics, fewer unproven (id, nest) pairs.
* Phi copies are `op11079 Rd, #0, #0, Rs, #m` (iadd 0): the only move with hardware precedent (op606 is RP only, E9). A set of copies is a parallel copy: a copy whose destination is
  read by another pending copy waits, **a cycle (a swap) is broken with one scratch register** (no swap instruction is known; E9): `tmp = a; a = b; b = tmp`. x06 swaps two phis per trip.
* The break arm's pure ALU (for a value used after the loop, e.g. x14) is emitted before the compare in every lane: only the lanes that leave use it, and a lane that leaves recomputed it in
  the iteration in which it left. A break arm with memory access, a second break with a value (loop exit phi) and a break in a nested if are refused (E4).
* The header phis' registers keep the value of the iteration in which a lane left, which is what code after the loop reads (the lane executes no latch copy once it has left).
* Not emitted at all: op603, op598, op482, op595 (a skip jump / a return), FLAG1.

### Control-flow graph (`agx3_cf_build`)

Blocks split before and after every pop, after every other control-flow id, at labels. Edges are a superset of what the lane masks do, so no mask model is needed by the passes:
push of an if scope -> next and the block after the matching pop (no lane active); push of a loop scope -> next; break -> next and the loop's pop; op478 -> its label and next;
sibling scopes (the else arm after the then arm) are plain fall-through, so a value read by the else arm is live through the then arm (this also makes the Python lint, which ignores masks,
agree with the back end). `agx3c validate / passes FILE` build the same graph from a listing (a control-flow listing without `block` / `succ` directives).

### Last use, waits, validators

* Last use: liveness over this CFG with back edges. **A value live at a loop header (live-in of the header) never gets `#0x10` inside that loop** (hardware fact)
  unless the reading instruction redefines it; the drop is only an optimisation, so "never" is safe. After the loop exit the drops come back (k10: the store after the loop).
  Loop-carried phi registers are written by copies, so they are loop-live and pinned (no accumulator form `R2 = R2 + x` is needed; coalescing the copy would restore it: S4).
* `agx3_validate_lastuse`: the read-after-drop dataflow on any CFG path (back edges included), and the loop rule stated on its own (an error message names the header-live register).
* `agx3_validate_cf`: pops close the innermost scope with the right nest number and operand 0 = `0x22200000000`; nest = depth; the flag compare is the instruction **right before** its push / break,
  writes FLAG0 and is read once (so no flag is live across another flag write); a loop push is followed by its label, has exactly one back edge targeting it, the back edge is directly followed by the
  pop, at least one break; breaks name the loop's nest and sit at loop level; and the precedent limits below.
* Waits across blocks: the token state runs through the blocks in layout order. With `--precedent=off` a push takes the pending tokens 1 and 8 into its wait field. CORRECTION (fix pass 1, review F1):
  the old text said "hardware: op602 with `0x1000000`, `0x80000000`"; no kernel of the kernel table has `op602 #0x80000000` (the only push with a wait word is `op602 #0x1000000` in cf_loop_apple_w1; replays
  are not visible to the database). By default (`--precedent=strict`) a push takes only token 1; a pending token 8 is waited on by a proven carrier `op11079 Rx, #0x80000000, #0, Rx` in front of the push.
  Any other token at a push, and ANY pending token at 603 / 597 / 598 / 599 / 478 / 482 / 595, is an error (no hardware kernel has a wait bit there): a result must be consumed inside the scope
  that produced it. `agx3_validate_waits` checks the same on a listing (since fix pass 1 tuple-aware: a quad load is keyed by every register); the independent checker is `python3 -m tools.agx3c.asm.lcheck FILE`.

### Hardware-precedent table (rebuilt independently in `tests/test_s2_shapes.py -s` from the decoded hardware-passed kernels)

| construct (nest) | hardware-passed kernels (examples) |
|---|---|
| `11169` + `op602 FLAG0` + `op597`, nests 1, 2, 3 | cf_if_st, cf_if_alu (1); cf_nest2 (2); cf_nest3 (3) |
| nesting if#2 in if#1, if#3 in if#2 | cf_nest2, cf_nest3 |
| two ifs in a row at nest 1 (the then / else pair) | cf_ifelse (602 then 603), g3_tg_add_m5 (602, 602), rp2c_f32_math2 |
| loop `op602 FLAGTRUE #1` ... `op478` ... `op597`, breaks `op599` (with `11169`) | cf_loop_fixed, cf_loop_brk, cf_loop_brk2; `op598`: cf_loop_dw, cf_loop_brk3 |
| loop at nest 2 directly inside if#1 | cf_loop_if, cf_loopif_ld, cf_apple_m20, rp2t_loop_guard |
| break at nest 2 | cf_loop_if2, cf_nest599_m0, cf_loopfix_g |

Our constructs -> kernels (printed by the shape test): k08 if#1 (cf_if_st, cf_if_alu); k09 two siblings if#1 (cf_ifelse, g3_tg_add_m5); k10 / k11 loop#1 + break `op599` + back edge (cf_loop_fixed, cf_loop_brk,
cf_loop_dw); x08 if#1 / if#2 nesting (cf_nest2); x10 if#1..#3 (cf_nest3); x11 loop#2 in if#1 and the sibling pair (cf_loop_if, cf_apple_m20); x06 x09 x12 x13 x14 loops at nest 1.
Not in the table (hence refused by default): any if scope inside a loop scope, a loop inside a loop, a loop inside if#2, nest > 3, an else (second push of one `if`) at nest >= 2, op482 / op595 /
mid-body continue, a break inside an if scope, a loop exit value.

### Refusals (each is `unsupported: ...` with the blocking question; `--unproven` lifts the first five rows; the last three are refused even then, because no lowering is defined without the answer)

| shape | message starts | question that blocks it |
|---|---|---|
| a loop inside a loop (k12, u_nested_loop, u_nested_loop_div) | `loop nested in a loop` | E6: nest-number rules (loop `#3` inside loop `#2`: no kernel) |
| a loop inside an if of nest >= 2 (u_loop_in_if2) | `loop inside an if of nest >= 2` | E6 |
| ifs nested deeper than 3 with side effects (u_depth4; pure arms are if-converted) | `if nested deeper than 3` | E6: maximum depth |
| an else arm at nest >= 2 with side effects (u_else_nest2; pure arms are if-converted) | `else arm at nest 2 with side effects` | E6 |
| an if with memory access in an arm inside a loop (u_loop_store_in_if; pure arms are if-converted) | `if with memory access in an arm inside a loop` | E6 (a push inside a loop scope) and E4 (the breaks it would need) |
| a leftover continue / loop continue construct / header phi with a continue source | `continue / return jump ...`, `loop with a continue construct` | E5 |
| a break inside an if that is not a plain break arm (u_break_in_if) | `break / continue / return inside an if` | E4: does a break in a nested if scope keep the lanes off after its pop? |
| a loop exit phi / a break arm with side effects (u_exit_phi) | `phi at the exit of a loop` | E4 (the copy would need a masked scope inside the loop) |

Also refused with a clean error (S1 rules, unchanged): booleans in phis (`boolean phi` / `boolean loop phi`), phis of other than 32 bits, more than 126 values.
Compiled with `--unproven`, the first five refusals produce listings that run on the interpreter and match their Python references (`tests/test_s2_refusals.py`): this checks the lowering, not the
hardware. The `*_unproven` directory of the hand-over and the probes (`./scratch/agxgen/k2/probes`) are the questions to ask the hardware.

### Tests (`tests/test_s2_*.py`)

`test_s2_kernels` (k08..k11: compile, interpreter == C reference on 200 seeds x 64 lanes with strict last use, lint, validators, json == S0 dump, lane divergence measured on the mask trace, an if taken by all /
no / some lanes with crafted inputs, k12 refused and its `--unproven` variant), `test_s2_shapes` (precedent table, mapping printed with -s), `test_s2_validators` (loop rule on hand listings, the mutated
option `--test-bad-drop`: rejected by the validator and **Hang** in the interpreter when emitted through `--test-skip-validate`; structure, flag discipline, nest limits, tokens across blocks),
`test_s2_extra` (x06..x14 against Python references: swap cycle, stores in both arms, early returns, loop bound from a buffer with a load and the thread id in the body, nested ifs, loop in if, two
breaks, if-conversion, a break-arm value; trips 0 / 1 / many in one simdgroup), `test_s2_refusals`, `test_s2_handover` (the k2 hand-over directory).

### What the interpreter lacks (for S2)

Nest-number semantics are inferred from `cf_ret` and `cf_br_f_lt` (`INTERP-GAPS.md` gap 2): the model for a break inside a nested scope (hypothesis A of probe e4), for a loop inside a loop and for scopes deeper than 3
is whatever the code does; no hardware-passed kernel confirms it, which is why those shapes are refused. A pop of a nest number that is not on the stack silently does nothing; a back edge whose mask is empty
is not distinguished from "never entered". It does not model wait bits or load latency (the token pass is checked by its own validator), and it has no op482 / op595 forms beyond `cf_ret`.


## S4: register allocation

Stage S4 of m5-design.md (D5, D7). Replaces the one-register-per-value allocation of S1 / S2. Nothing here has run on hardware: the evidence is the interpreter (strict last use), the
S0 NIR evaluator (fuzz), the validators and the conventions of the hardware-passed kernels listed below.

```
make -C tools/agx3c s4          # k01..k11 under the three policies -> $(OUT)/s4/<policy>/, the stress kernels -> $(OUT)/s4/stress/
make -C tools/agx3c check-s4    # pytest tests/test_s4_*.py
make -C tools/agx3c fuzz-s4     # FROM=0 COUNT=2000 SEEDS=8: the differential fuzz alone, report only
agx3c compile k03 --ra-policy=compact|corpus|trivial [--ra-no-coalesce]      (any command; compact is the default)
agx3c ra FILE | ra-validate FILE | s4 s01..s08 | fuzz --from A --count N [--out DIR] [--seeds M]
test hooks: --test-bad-ra (a deliberate misallocation), --ra-limit=N (usable registers)
```

### Algorithm (`be/agx3_ra.c`; structure modelled on Mesa's `agx_register_allocate.c` / `agx_liveness.c`, MIT notice in the file header; encodings and "kill" semantics are NOT carried over)

The back-end IR is not SSA: a value is a virtual register, a phi is a virtual register that several copies write (`op11079 d, #0, #0, s`). Liveness (`agx3_live.c`) is the backward bit-set dataflow over the block graph of
`agx3_cf.c`, back edges included; the graph is a superset of what the lane masks do (see S2), which makes it sound without a mask model.

1. **Interference.** A definition interferes with every value live after the instruction (also a dead definition: it clobbers); the destination of a copy does not interfere with its source (the classic exemption that lets
   the two share a register). A device load's destination additionally interferes with its own sources: in the 236 decoded hardware kernels the only loads whose destination overlaps a source carry `#0x00` on that
   read, never `#0x10`, so the allocator never creates a load that overwrites its index register.
2. **Phi-web coalescing.** Aggressive Chaitin-style: union-find over the values, `d = s` merges the webs of d and s when no interference edge joins them (the edges of the merged web are the union, so a later merge sees them).
   The copies whose two sides ended in one web disappear. Consequences: a loop-carried value lives in ONE register across the back edge (`R2 = R2 + 1`, the accumulator form), the arm copies of an if / else phi
   disappear when the arm's value does not interfere with the phi, and a swap cycle keeps its three moves through one scratch register (a cycle's webs interfere). Not merged: values defined by a token producer (device
   load, rld): the copy that reads them is where the wait of the token pass sits (a pending token at a pop or a non-1/8 token at a push is an error), so those copies stay; they become `R2 = R2` carrying the wait bits.
   The merge never crosses register classes.
3. **Then liveness and interference are rebuilt** on the rewritten stream (no exemption) and **registers are assigned greedily in order of first appearance**: the first free start (compact), or the free start with the best score
   (corpus). For interval-like programs this order is optimal (the chain of 300 values with at most 8 live uses 9 registers; 123 simultaneously live values use exactly R0..R125). If the assignment runs out of
   registers it is retried without coalescing, and (corpus) with the compact policy; if everything fails (S6: with spilling on, the driver `agx3_ra` then spills and tries again; the message below is the S4 one, `--no-spill`): `out of registers (spilling is stage S6): N 32-bit registers are live at once (block B, instruction K), only 126 are
   usable (R0..R125)`, never wrong code.
4. **Result:** `f->reg[v]`, every operand's `reg`, `num_gprs` = highest register + 1, `ra_pressure` (registers live at once), `ra_copies_removed`.

**The CFG edge for if / else (S4 change in `agx3_cf_build`).** The skip edge of the then scope used to go to the block after its pop, whose own skip edge then bypassed the else arm too, so a value that BOTH arms define (a phi)
looked live from the kernel entry. When the next scope is the else of the same `if` (same nest, flag compare on the same condition register with the complementary code `0xa` / `0xc`) the then-skip edge now goes straight to the
else arm: the lanes that skip the then arm are exactly the else lanes. The allocation validator's "read before defined" check relies on this.

### Register classes (prepared, not produced yet)

`enum agx3_rclass`: `RC_R32` (2 halves, align 2: every value the selection produces), `RC_H16` (1 half), `RC_PAIR` (4 halves, even-aligned register), `RC_QUAD` (8 halves, even-aligned register). The file is 252 halves (R0..R125);
interference is by overlap of half ranges; a class is attached to a virtual register through `f->vclass` (a test directive `class N pair|quad|half` exists in the listing reader). The alignment is the one every hardware-proven
kernel uses (E13: the real need is unknown, so the proven alignment is kept). Tuples are never merged with other classes by coalescing. Nothing in S1/S2 selection asks for them; stage S5 (and 16-bit work) will.

### Policies

* `compact` (default): lowest free register, reuse aggressively.
* `corpus`: among the free registers the one with the best score, where a score is +1 for every read of the value by an instruction operand whose register domain in the encoder table (union over the length variants of the
  `full` source-register domain of `Ra` / `Rb` / `Rc`, `$(OUT)/gen/agx3_ra_domains.h`, generated from `enc/` by `be/gen_ra_domains.py`; destinations are unconstrained in the table) contains the register, -1 otherwise; ties go
  to the lowest register. It still assigns in order of first appearance, so it can need more registers than compact (k05 / k06 18, trivial 11 / 9): that is the price, 126 are available.
* `trivial`: the S1 / S2 allocation, kept as the baseline of the tests and so that `./scratch/agxgen/k1` and `k2` stay reproducible.

Measured by `tests/test_s4_encoder.py` (k01..k11, instruction classes of the byte encoder; the table's source domains are narrow, ENCODER.md section 4):

| policy | exact | single-operand-proven | unverified-combination | REFUSED | total |
|---|---|---|---|---|---|
| trivial | 41 | 31 | 29 | 56 | 157 |
| compact | 50 | 31 | 32 | 37 | 150 |
| corpus | 46 | 43 | 35 | 26 | 150 |

Allocation alone moves 30 of the 56 refusals into the encodable set (corpus), and raises exact + single-operand-proven from 72 to 89 of 150. What is left under `corpus`: register domain misses where two operands of
one instruction need registers the table does not offer together, wait-bit immediates in flag words (`#0x80000000`, `#0x2000000`, `#0x80000020`, ENCODER.md request list), `@Lk` jump operands and the
`op602` wait field. Those need a wider table or encoder changes, not a better allocation.

### Last use on top of the allocation (`agx3_lastuse.c`)

The pass was already per VALUE (virtual register); with reuse nothing else is needed: `#0x10` goes on the final read of each value on every path (liveness per value, the register is irrelevant). Conventions taken from the
hardware-passed kernels (surveyed with `interp/lastuse.reads_writes` over the 236 decoded kernels of the table and the passed replays):

* **A read of the register the same instruction rewrites carries `#0x10`** (`R4 = R4 op x`): 1000+ instructions, ids 1020 (75: fadd, fsub), 2212 (152: fma, cf_br_f_lt, perf_*), 11082 (297: cf_loop_*, cf_apple_m20), 11079 (110), 17880 (110), 14496 (86),
  11757 (139: g5_*), 3312 (29), 12290 (23), 17166 / 17165 (32 + 32), 12592, 10605 ... The two exceptions are 12104 (i2f, u2f) and 10225 (f2i) in their table kernels, which carry `#0x20`; the S1 table copies those shapes.
  "Redefining" is decided by the REGISTER (S4): the instruction writes the register of the read, whether the destination is the same value (a coalesced accumulator) or another value that took the register over.
* **The accumulator form inside a loop** (`R2 = R2 + 1` with `#0x10`, the register live around the back edge): 37 of the passed kernels have it (cf_loop_fixed, cf_loop_brk, cf_loop_brk3, cf_loop_dw, cf_loop_apple, cf_loop_apple2,
  cf_loop_if, cf_apple_m20, perf_apple_shape, rp2t_while ...). The loop rule is unchanged: a value live at a loop header never gets `#0x10` inside the loop unless the reading instruction rewrites that register.
* **A device load never overwrites a register it reads** (above). In the corpus, loads with an overlapping destination carry `#0x00`.
* **A store's data register may be re-used immediately** (`cf_ret`: store, then a write to the stored register within two instructions). Store data / index are read at issue as far as the drop bit says (the register reads 0 afterwards).
* R126 / R127 are never allocated (they read nothing; the allocation validator rejects them).

### Validators (all run on every compile; `--test-skip-validate` only for the negative tests)

* `agx3_validate_ra` (`ra-validate FILE`; hand-made allocations are written `v7@R3` = value 7 in R3): every register < R126; one register per value (a phi web with its copies and every read use the same register); class
  alignment and range; **no two simultaneously live values overlap** (recomputed from the IR: a definition against everything live after it, two destinations of one instruction); no value live at the kernel entry (a read before a definition on some path).
* `agx3_validate_lastuse`: the read-after-drop dataflow is now **per physical register** (a write clears the drop, so a different value may take over a dropped register), plus the loop rule stated on its own and the read-twice consistency.
* `agx3_validate_waits`, `agx3_validate_cf`: unchanged.

### Results (all from `tests/test_s4_*.py`; the table is printed by `pytest -s tests/test_s4_alloc.py`)

Registers / instructions, trivial -> compact: k01 2->2, k02 4->3, k03 11->5, k04 16->4, k05 11->4, k06 9->4, k07 9->5 (instructions unchanged); k08 5->3, k09 13->4 (22->20 instr), k10 11->5 (20->18), k11 18->7 (27->24); x01 27->6, x02 45->9,
x03 18->5, x04 19->4, x05 33->6, x06 20->7 (33->31), x07 12->4, x08 18->4, x09 15->6 (24->22), x10 21->4, x11 18->7 (34->32), x12 18->6 (30->28), x13 25->8 (34->32), x14 9->6 (17->16). Sum over the 27 kernels: 407 -> 128 registers.
Stress: s01 (300-value chain) 1017 instructions in 9 registers; s02 120 live in 123 registers; s03 130 live: clean error; boundary s07 123 live use exactly R0..R125, s08 124 live fail; s04 (6-phi loop with swap and rotation) 10 registers (trivial 39).
Fuzz: 300 programs x 8 input sets x 64 lanes (programs 0..299, 198 with a loop, 222 with a flagged if, 1562 phi copies coalesced), 0 mismatches under compact, corpus and no-coalesce; a second range (10000..10119) also clean; a one-off run of programs 1000..2999 (8 input sets each, compact policy): 1990 compiled and matched, 0 mismatches, 10 programs never reached the back end because an assertion inside Mesa's NIR passes of the S0 pipeline aborts on them (a nested copy of an enclosing condition folds to a 1-bit constant that the bool lowering rejects: seeds 1044, 1170, 1324, 1384, 1860, 2406, 2450, 2508, 2645, 2937; the driver forks per program and reports them as `S0 pipeline abort`).

### What S6 (spilling) plugs into

* The failure point is `agx3_ra` (`attempt()` returning false with `pr.blk / pr.idx` = where the pressure peak is); a spiller would run before the assignment: pick values (furthest next use, loop-aware: never spill a value across a
  loop in which it is used), insert `stack_store` / `stack_load` (ISA reference 5; E8 stack words, ids 615 / 14982 of the request list) at the def / before the uses, shrinking the live ranges, then re-run liveness and `attempt()`.
* The infrastructure it needs exists: `agx3_live.c` (liveness over the CFG), the per-vreg class table (a reload of a 32-bit value is an `RC_R32` vreg), interference as bit rows, `ra_pressure`, `--ra-limit=N` to provoke the case
  on small kernels. The token pass must learn stack loads (a producer with its own token) and the allocator's "never merge token producers" rule covers them.
* Open for S6 from the RE questions: the stack ids' operand shapes and flag words (E8), whether a reload may overwrite its own address register, and the frame size / `frame_words` contract (D6).

### Tests (`tests/test_s4_*.py`)

`test_s4_alloc` (k01..k11 under compact and corpus against the C references, 200 seeds x 64 lanes strict; x01..x14 against their Python references, 200 input sets; the before / after table; the hardware conventions; the loop-carried
register; policy switches; the register limit), `test_s4_stress` (s01..s08, validator negatives on hand-made allocations: two live values in one register, a phi web in two registers, R126 / R127 / R200, a value read before it is defined,
pair / quad misalignment and overlap, a drop of a loop-live value, a drop followed by a read through a shared register, the deliberate misallocation hook), `test_s4_fuzz` (300 programs under three variants, the pinned corpus digest, determinism, a
far seed range, two teeth tests: the validator refuses the deliberate misallocation, and with the validator off the interpreter finds the miscompilation in >= 70 of 100 programs), `test_s4_encoder` (the histogram above), `test_s4_handover`
(`./scratch/agxgen/k1-ra`, `k2-ra`, and that `k1`, `k2` are still the trivial-allocation output).


## S5: memory / ABI breadth

Stage S5 of m5-design.md (D4 rows "S5", D7). Widens the back end beyond k01..k12: up to eight buffers, 8 / 16-bit and vector accesses, special registers (2-D / 3-D ids, local ids, sizes), threadgroup memory
and the barrier, per-lane atomics, integer divide, booleans. Evidence rule as before: an instruction id and operand shape is used only if a kernel of the kernel table that PASSED on hardware
(`tests/data/hw_verdicts.json`, rebuilt from `gpudb.py kernel NAME`) or a passed replay has it; everything else is refused with `unsupported: ... (question or status)`. **Nothing here has run on hardware.**

```
make -C tools/agx3c s5            # k13..k22 under compact and trivial -> $(OUT)/s5/<policy>/   (k16: no trivial allocation)
make -C tools/agx3c check-s5      # pytest tests/test_s5_*.py
make -C tools/agx3c fuzz-s5       # the fuzz5 corpus: FROM=0 COUNT=300 SEEDS4=8
make -C tools/agx3c handover-s5   # ./scratch/agxgen/k3/<policy>/: listing, json, bin, hex, bytes.json (black box), pipeline.json
agx3c compile k13 ... k22 [--ra-policy=..]   agx3c unsupported-s5   agx3c fuzz5 --from A --count N [--out DIR]
agx3c_dump check|json k13 ...     (the S0 harness: kernels now carry their own dispatch, tgmem, buffers, init words; k15 has no NIR oracle)
```

### Kernel harness changes (S0 behaviour kept)

`kernels/agx3c_kernels.h`: a kernel may set (all zero = the S0 defaults) `grid` / `local` (threads), `tgmem`, `in_words`, `xin_words`, `init` / `ninit` (the out buffer starts from them), `ref_all`
(whole-dispatch reference for barrier kernels), `flags` (`AGX3C_K_NO_EVAL`, `AGX3C_K_GRID_UNPROVEN`), `notes`. `agx3c_io` gives a reference every buffer (`x[slot]`) and the thread
(`gid`, `lid`, `wg`, `grid`, `local`). `kernels/agx3c_io.c` holds the input generator (unchanged splitmix64 + special values: seeds of k01..k12 are bit-identical, a test compares them with the S0
dump; extra slots 3..7 are generated after slot 2) and the reference runner. `nir/agx3c_eval.c` evaluates sub-word and vector accesses, atomics, local / workgroup ids and sizes, per thread of a multi-dimensional
dispatch (barriers and shared memory are an error: a lane runs on its own). The json of a kernel with the S0 geometry and at most three buffers is byte-identical to before (the hand-over files k1, k2, k1-ra, k2-ra
stay current); other kernels add `grid_shape_hardware_proven`, `grid_shape_note`, `notes`, `init`, `slot_off` of slots 3..7 (the g3_buf8 offsets) and `info.tgmem_bytes` / `info.uses_barrier`.

### Selection rows added (listing form; kernel = hardware-passed kernel that shows the shape)

| NIR | emitted | kernel |
|---|---|---|
| load_ssbo 32-bit scalar, slots 0..7 | unchanged (`op13555`, `U(2k)/8`) | g3_buf4, g3_buf8 |
| load_ssbo 8 / 16-bit | `op574 Rd, #0` then `op13519 RdL, #flags, #0x20000810 / 811, U(2k)/8, #0, Ridx, #m, #0, #1 / #2`; the index counts BYTES / half-words | g3_ld8_lo, g3_ld16_lo (they preload the register with ldimm; the load writes the low half only) |
| u2u32 of a sub-word load | alias (the register is already zero-extended); of any other 8 / 16-bit value `op443` with 0xff / 0xffff | g3_ld8_lo |
| i2i32 of 16 bits | `op11084 Rd, #f, RsL, #0x8, #0` | g3_i16_sx |
| i2i32 of 8 bits | `op15311 Rt, #f, #0, Rs, #m, #24, #0x20` then `op16957 Rd, #0x20, Rt, #0x8, #24` | g3_i8_sx |
| store_ssbo 8 / 16-bit | `op17297 RsL, #f, #0x20000810 / 811, U(2k)/8, #0, Ridx, #m, #0, #1 / #2` (the data is the low half of the value's register; u2u8 / u2u16 / i2i8 / i2i16 are aliases) | g3_st8, g3_st16 |
| vec2 load / store | `op13564 Rx2` / `op17342 Rx2`, ctrl `0x20000832`, size 8, the index counts 8-byte elements | g3_ld64 |
| vec4 load / store | `op13582 Rx4` / `op17360 Rx4`, ctrl `0x200008f2`, size 16, index counts 16-byte elements (**id 13582 of the passed kernel; the design table says 13588**) | g3_ld128 |
| vec3 | split into three scalar accesses (no vec3 form in any hardware kernel; the `op13573` triple of g3_ld96 is not used) | |
| a component of a vector load | `op11079 Rd, #0, #0, Rq.k, #m` (a move out of the tuple, at the point of use) | g3_ld128 (`op11079 R11 <- R4`) |
| a vector store of other values | pseudo `QBUILD` (below), then the store | g3_ld128 (the quad R8..R11 is assembled from results) |
| load_global_invocation_id / workgroup_id | `op14980` (unchanged; y and z work, S1 only had x in the kernels) | g5_sr_tid_y/z, g5_sr_tg_x/y/z, g5_d2d_16, g5_d3d_loc |
| load_local_invocation_id.xyz / load_workgroup_size.xyz / load_local_invocation_index | `op14981 RdL, #tok, SR_LOCAL_X.. / SR_TG_X_SIZE.. / SR_LIN_ID, #0` then `op575 RdH, #0x20` (16-bit read, high half zeroed), token like rld | g5_sr_local_x/y/z, g5_sr_tgsz_x/y/z, g5_sr_lin_id, g5_d3d_loc |
| load_shared / store_shared (32-bit scalar) | `op13231` / `op14203 .., #0x20000812, #0, RidxL, #m, #0, #4` (fix pass 1; `--precedent=off`: the old `op13237` / `op14209 .., #0, #0, RidxL` spelling): static base 0, the index is the low HALF of a register (element index = byte offset >> 2) | g3_tg_rev_i, _i2k, _i32k (the black box `dis` names these kernels' instructions op13231 / op14203, 14 bytes; the only passed kernel with ids op13237 / op14209 is g3_tg_rev_u, which has a UNIFORM base U4/2) |
| barrier (workgroup scope, shared memory) | `op466 #0, #0x1114, #0` | g3_tg_rev_*, g3_tg_add (two barriers) |
| ssbo_atomic add / umin / imin / umax / imax / and / or / xor, no result | `op10914 #w, #0x20040200 | code, U(2k)/8, #0, Ridx, #m, #0, #4, Rval, #m`; codes add 0, umin 4, smin 5, umax 6, smax 7, and 8, or 9, xor a | g3_atoml_add .. g3_atoml_xor |
| udiv / umod / idiv / irem / imod | 32-step restoring division in NIR (`nir/agx3c_lower_idiv.c`): shifts, compare, isel, isub, ior | none for the sequence; every instruction it uses has kernels |
| b32csel selecting booleans | `op12290` as for integers; the constant arms ~0 / 0 become 1 / 0 (hardware booleans are 0 / 1) | isel, cf_isel_tid |
| a boolean stored to memory | `op12592 Rd, #f, Rz, #m, Rb, #m` = 0 - b (NIR's true is ~0) | isub_ab |

Ids new in the table of the back end (`agx3_table.c`): 575, 11084, 13237, 13519, 13564, 13582, 14209, 14981, 15311, 16957, 17297, 17342, 17360, 466, 10914 (and the pseudo `QBUILD`). `tests/test_s5_shapes.py` asserts that every
(id, operand-kind signature) emitted for k13..k22 occurs in a PASSED hardware kernel, and that the control words, size operands and low flag bits written for these ids were written by a passed kernel for that id.

### Decisions

* **Addresses.** The index register counts elements of the access size (ISA reference 4): `off = leaf << log2(size) + imm`. Pattern nodes (`ishl x, k`, `imul x, size`, `iadd const`) are folded into the access as before; an offset that
  matches no pattern is shifted (`op17166`) and needs `align_mul >= size` (else `unsupported: memory access with an alignment below its N-byte element`); byte accesses use the offset register itself. Immediate byte offsets: only 32-bit scalar loads, 0..0xfc
  (g3_ld_imm); every other offset (stores, vectors, sub-word, shared, atomics) is added to the index in elements (`op11079` +imm8 or `ldimm` + `op11082`), so no non-zero immediate is emitted where no hardware kernel has one.
  A constant address above the immediate limit goes through a constant index register (k13: `in[64]` at byte 0x100).
* **Sub-word loads write the low half only** (g3_ld16_lo). To never read a stale upper half (the strict interpreter flags a read of a half dropped by an earlier last-use read, which turned up in 78 of the first 300 fuzz5 programs) the destination is zeroed
  first (`op574`), so the load gives the zero-extended value in the whole register: the u8 / u16 extension costs no instruction, the signed ones read the register as the kernels do.
* **Register tuples.** Vector loads define a pair / quad virtual register (`vclass` RC_PAIR / RC_QUAD from S4, even-aligned as in every hardware kernel). `agx3_op.off` addresses a component (`R(reg + off)`), `ntup` prints `R4_R5_R6_R7`.
  A store of a tuple that is exactly the components 0..n-1 of one load is stored as the load left it (no copy). Otherwise the pseudo instruction `QBUILD tuple, s0 .. sn-1` defines the tuple; the allocator treats the tuple as interfering with
  its sources (the moves run in order), `agx3_lower_pseudo` (after allocation, before last use) turns it into n `op11079` moves. Components are extracted at the point of use (no cache: a cache would be wrong across flagged scopes).
* **Special registers.** One shared rld per component that is used as a memory index (entry of the kernel, as in `copy`), a fresh read right before every ALU consumer (the E3 rule of S1: g5_sr_tid_x shape). 16-bit registers are
  `op14981` + `op575`; their tokens rotate with the 32-bit ones. Workgroup sizes come from the registers (g5_sr_tgsz_*), not from folding. `load_num_workgroups` is refused (question below).
* **Kernel arguments.** By buffer: constant-address loads from a slot (k13: slot 3). (S5 text; since S6 `load_push_constant` with a constant offset is compiled, see "S6" at the end: arguments by raw pointer-table slot. UBOs / kernel inputs are still refused.)
* **Shared memory.** Size = `nir->info.shared_size` goes to `info.tgmem_bytes` and the json `cfg.tgmem` / `info.tgmem_bytes` (the specLM word of the state block). 32-bit scalar accesses only, workgroup barrier only, at the top level
  (a barrier inside an if / loop is refused). A barrier is not a control-flow instruction for the token pass; tokens stay pending across it as across any ALU instruction.
* **Atomics** have no result (`op10914`). The per-lane form is proven only for lane-distinct addresses, so the address leaf must be `global_invocation_id.x` of a one-dimensional dispatch (the driver tells the back end the dispatch: `agx3_opts.grid`);
  an atomic whose address several lanes may share (a counter, a histogram) is refused: no kernel makes lanes collide, and Apple reduces a uniform address over the simdgroup first (g3_atom_*: possible later with `op17026` ... but its first-lane scope has no kernel with other work in it).
* **Divide.** Documents section 8 only say Apple expands integer divides into library sequences through frcp; the float expansion is inexact by 1 ulp and rcp has never passed on hardware (fact table: kernels rcp / rsqrt / exp2 / log2 all FAIL). So `nir/agx3c_lower_idiv.c` lowers
  to the exact restoring division (about 550 instructions each; a udiv and a umod of the same operands, or the three signed ops, share one sequence). **Zero divisor and INT_MIN / -1 give 0** (NIR's constant folder, so folded and executed
  divisions agree; the API itself promises nothing: Metal and Vulkan call it undefined). imod follows NIR (sign of the divisor). Divisions of two constants are folded, unsigned divisions by a power-of-two constant become shifts in nir_opt_algebraic.
  Because the sequence is pure ALU it also works inside loops and nested ifs (if-converted). k16 with five operations and four sequences is 2674 instructions, 78 registers (no trivial allocation).
* **Float compares, floor / ceil / trunc / round, integer min / max** stay refused with their status: float compares `op10602` / `op5659`: no kernel-table PASS (the cf_fcmp0..7 kernels failed, `gpudb op 10602`: hw_proven 0, RP only through a replay);
  `op3808 / 3824 / 3840 / 3792`: hw_proven 0, no kernel; `op12300`: hw_proven 0, no kernel. (`fmin / fmax` through `op10605` cc 3 / 7 remain the proven forms.)
* **Booleans.** bcsel of booleans and of a boolean with a constant boolean arm, and storing a boolean, are supported; boolean phis and a float compare feeding a select stay refused.

### Refusals added (`agx3c unsupported-s5`, `tests/test_s5_refusals.py`)

| construct | message contains | blocked by |
|---|---|---|
| load_kernel_input / load_ubo | `the open-questions list R2` | R2 answered for raw slots (S6 handles `load_push_constant`); these two are not modelled. S5 text: all three were refused as unanswered |
| load_num_workgroups | `SR_TG_DISP_*_SIZE` | the reference says groups per grid, the hardware kernel g5_sr_tgdisp_x read 64 for one 64-thread group: what do the registers hold? |
| atomic with a result | `ssbo atomic with a result` | no kernel (op10962) |
| exchange, fp add, compare-exchange | `exchange and compare-exchange`, `compare-exchange` | operation code / operand pair of op10915 / op10919 / op10963 not defined by the documents |
| atomic address shared by lanes | `address may be shared by several lanes` | no colliding per-lane kernel |
| barrier inside control flow; device-memory barrier; execution-scope-free memory barrier | `barrier inside control flow`, `0x109a` | no kernel |
| vec2 / vec4 shared access, sub-word shared access | `load_shared of 2 x 32 bits` | no kernel (all g3_tg_* are 32-bit scalar) |
| arithmetic on 8 / 16-bit values, vectors of sub-word values, phis of sub-word values | `ALU iadd with 1 components of 8 bits`, `device access of 2 components of 16 bits`, `phi of 1 x 8 bits` | convert to 32 bits first |
| float compare, floor / ceil / trunc / rint, imin / imax / umin / umax | `nir op flt32 (... status RP ...)` | status RP: no kernel-table PASS |
| partial write mask, vector access with too small an alignment, slot 8 | `partial write mask`, `alignment below its 16-byte element`, `buffer slot 8` | |

### The ten aborting fuzz programs of the S4 one-off run (1044, 1170, 1324, 1384, 1860, 2406, 2450, 2508, 2645, 2937)

Reproduced with `agx3c fuzz --from 1044 --count 1` before the fix: the abort is **nir_validate after `nir_opt_if` in the `opt_loop` of `nir/agx3c_pipeline.c`**: `src_bit_size == nir_alu_type_get_type_size(src_type)` (nir_validate.c:265) on
`b32csel %101 (true), %9, %5` where `%101` is a 1-bit `load_const (true)`. `nir_opt_if` (`evaluate_condition_use`, `propagate_condition_eval` in nir_opt_if.c) rewrites a use of an enclosing `if` condition inside the if by `nir_imm_bool()`, a 1-bit constant,
even though after `nir_lower_bool_to_int32` the condition is a 32-bit boolean. The generator's NIR is valid (the assertion fires only after the pass); our pass order (opt loop after the bool lowering) meets a pass that supports only 1-bit conditions. Fix on our side:
`nir/agx3c_fix_bool_consts.c` runs after `nir_opt_if` and rewrites every 1-bit constant source of an ALU instruction or phi that needs a 32-bit boolean (true = ~0, false = 0). The switch `AGX3C_NO_BOOLFIX=1` turns it off to show the abort (tested).
Range 1000..2999 of the S4 generator: 2000 of 2000 compile, evaluate and match on the interpreter (8 input sets each, strict), 0 aborts. The ten are part of the new corpus (below).

### Fuzz corpus `fuzz5`

`agx3c fuzz5` (mode 1 of be/agx3c_s4.c; the S4 corpus `fuzz` and its digest are untouched): the S4 constructs plus reads of 2..8 buffers, u8 / i8 / u16 / i16 reads with extensions, u8 / u16 stores, global y / local x, y / group x, y of a 16 x 4 dispatch
in 8 x 4 groups (every access goes to the linear index y*16 + x), and up to two divisions per program. Reference: the S0 NIR evaluator on the lowered NIR. Programs 0..299 plus the ten above are pinned
(`tests/data/s5_fuzz_corpus.sha256`). Results in `tests/test_s5_fuzz.py` (printed with -s).

### What the interpreter lacks for these constructs

* `interp/runner.setup` loads exactly 64 words into every extra input slot; `asm/verify.make_kernel` passes neither `init` / `ninit` nor longer slots: `tests/test_s5_common.py` carries its own setup, and the black-box pipeline's
  "bytes run to the expected words" check (`text_equals_expected`) therefore fails for k14 (in2 has 128 words) and k21 (init words) although `dis_equals_text` holds. Needs: both functions taking `init` and slots of any length (report to the maintainer of interp/ and asm/).
* The immediate-address threadgroup forms (op14206, op13234, op12667), atomics with a result (op10962 / 10963), threadgroup atomics (op12634 / 12635) and the compare-exchange ids (op10915 / op10919) are not implemented (all refused by the compiler anyway).
* The interpreter does not model load latency or wait bits (known): the tokens of the new producers (16-bit rld, ldtg, the sub-word loads) are checked by the token validator and by `tests/test_s5_units.py`, not by execution.
* Barriers are modelled across simdgroups (k15 fails without them: teeth test), shared memory is one array per group; nothing is known about the real ordering of a threadgroup store against a later load without a barrier.
* `SR_TG_DISP_*` are not provided (known gap 2).


## S6: spilling to the per-thread stack and kernel arguments by raw pointer-table slot

Stage S6 of m5-design.md (D7, section 6.4). Code: `be/agx3_spill.c` (choice, rewrite, slot assignment, validator), the driver loop `agx3_ra` in the same file around the S4 allocator `agx3_ra_once` (`be/agx3_ra.c`),
`be/agx3_isel.c` (arguments: `load_push_constant`, `fix_args`), `be/agx3_waits.c` (the reload as a token-8 producer), `be/agx3_table.c` (op615, op14982, op606). Tests: `tests/test_s6_*.py`
(`make check-s6`), kernels `kernels/k23..k30`, interpreter model `interp/ops.py` / `interp/machine.py`. Nothing here has run on hardware: the evidence is the interpreter, the validators and the two ktabx kernels'
shapes; the driver a development stream (c40d3ca9) that delivers `cfg.frame` / `rawmask` / `raw[]` has not run on hardware either.

### What the hardware evidence is (and is not)

| fact | source |
|---|---|
| store `op615 #slot, #0, #0x80700000, Rsrc, #0x10` and reload `op14982 Rd, #0x800000, #slot, #0, #0x800000`, slot = `#2w`, round trip through a declared frame of 4 words, consumer `stdev` waits `0x81000010` (= reload token 8, 0x80000000, plus the rld's token 1) | ktabx kernel 223 `kx_spill_frame4` = `rp2x_spill_own` (proven on hardware as `rp2x_spill_own`: ISA reference 5, #1252; the kernel-table entry 223 itself has NOT run) |
| the frame must be declared (specTPR A = B = frame words), without it the round trip fails | #1252, #1322 |
| frame = roundup4(1 + slots) words, the stack starts at word 1 | ktabx report (Apple: roundup4(1 + slots)); ISA reference 5 |
| words 4..7 are the state block's save of u0..u3 (`op615 #8/#a/#c/#e`), word 0 unknown | ANSWER E8 |
| raw pointer-table slot k >= 2: u(2k) = low word, u(2k+1) = high word | ANSWER R2, ktabx kernel 224 `kx_raw_args` (not yet run) |
| `op606 Rd, #0, U<n>/4, #0` (uniform -> register move) | Apple's own code in the captures (gpudb, 119 instructions of 63 scenes); NO kernel-table kernel and neither ktabx kernel has it |
| uniform registers as SOURCE operands of `op11082` / `op11756` | ktabx kernel 224 only (marked "shape not hardware-proven") |

### Spilling

`agx3_ra` (the driver) runs the S4 allocator; when it reports "out of registers" the values to spill are chosen on the pre-allocation IR, the IR is rewritten, and the allocator runs again, until it succeeds or nothing
can be spilled. `--no-spill` restores the S4 behaviour (the clean "out of registers" error).

**Choice** (`pick_spills`). The point of highest register pressure is found with the allocator's own rules (a definition conflicts with everything live after it; a device load's or QBUILD's destination also with its own
sources; pressure counted in 16-bit halves). The candidates are the values live there that the instruction at that point neither reads nor defines. Score = distance to the next use in layout order (a value read earlier
inside a loop that contains the point wraps around the back edge) divided by 1 + the sum, over all its definitions and reads, of 8^loop depth: "far away and cold" wins, so a value that is not touched inside a loop is
spilled before one that is. As many values as the point is over the limit are taken at once, the next round recomputes. Never spilled: tuples (pair / quad classes), half-register values, any value with a half-register
definition or read, reload targets, values already spilled. A value defined by a token producer (device load, rld) is chosen only when nothing else is left ("never a value whose producer holds a pending token": its stack
store would have to wait for the load at once; the fallback only exists so that a kernel of loaded values still compiles). If the pressure fits but the colouring did not (alignment, phi copies), the target limit is lowered
by one and the choice repeated. An instruction whose own operands and results exceed the limit (an `imad` has 3 sources and a destination) cannot be helped: "out of registers even with spilling: N 32-bit registers are
needed at block B instruction I (the instruction's own operands ...)" (`--ra-limit=4` refuses some fuzz programs this way, tested).

**Rewrite** (`apply_spills`). For a spilled value v (a vreg; it may have many definitions, which is how a loop-carried phi web is spilled "as a whole web"): after EVERY instruction that defines v one store
`op615 #slot, #0, #0x80700000, v, #mod`; before every instruction that reads v one reload `op14982 t, #0x800000, #slot, #0, #0x800000` into a fresh register t that replaces v in that instruction (one reload per
reading instruction, also when it reads v twice). So the stack word is the live copy from the first store on, v itself is read only by its stores, and a reload target lives from its reload to the one instruction that reads
it. The flags words are copied from kernel 223 (store `0x80700000` + wait bits 24..30 that the wait pass ORs in; reload `0x800000` twice). Spilled values and reload targets are never coalesced (`VF_SPILLED`, `VF_RELOAD`); the
phi copies around a spilled web stay in the code (the copy writes v, the store follows it).

**Token model for the stack ops.** The reload is a token-8 producer like `lddev` (consumers wait with `0x80000000`), exactly the wait of kernel 223. The proven reload carries NO bit 37 ("last of a waited batch", which the
`lddev` kernels write), so a reload never gets it; in a batch that mixes reloads and `lddev`s the bit goes to the last `lddev` (none if there is none): whether the hardware needs it for a mixed batch is UNKNOWN (open
question S6-1). The store reads its source like any consumer: a pending token of the source gets its wait bit in the store's flags word (kernel 223's store flags already contain `0x80000000`; `0x01000000` etc. are ORed in).
The store's own scoreboard field (token 7 in `0x80700000`) is never waited for: kernel 223 does not wait for it either. A reload is placed directly before the instruction that reads it (never across a control-flow
instruction, so the wait pass's "token pending at a pop / jump / break" error cannot occur), the cmp/push adjacency of the cf validator is untouched (stores follow only definitions of values, compares define flags).

**Slots** (`assign_slots`, after the allocation succeeded). Spilled values (webs) that are live in the stack at the same time get different words: web liveness is "from a store to a reload that can still be reached without
another store of the same web", two webs conflict when a store of one happens while the other has a reload ahead; the rest shares words (greedy colouring in order of first appearance). Numbering starts at word 1 (word 0
is unknown, E8); words 4..7 are skipped when the kernel reads u0..u3 (any uniform operand below u4 = every kernel with a buffer 0 or 1 = every kernel so far). `frame_words = roundup4(highest word + 1)`; the json says it
in `info.frame_words` and `cfg.frame` (the field of `struct agx3_ktab_cfg`), `s6` has the counts (spilled values, stores, reloads, stack words used, ra limit).

**Validators** (`agx3_validate_spill`, run on every compile; `agx3c spill-validate FILE` on a listing with a `frame N` line and `; web N` comments on the stack ops): every slot is even and inside the frame, word 0 is
not used, words 4..7 are not used while u0..u3 are read, the frame equals roundup4(highest word + 1), a forward dataflow says that every reload reads a word that EVERY path wrote and that the word holds the web the reload names
(a different web in the word = "slot reused while its value was still live"), and a value that has a store is read from a register by nothing but its stores. The interpreter agrees: out of frame = `MemFault`, no
frame declared = `MemFault`, odd slot = `Undefined`, strict mode flags a read of a never-written word, word 0, and words 4..7 with u0..u3 in use; a live-slot reuse miscomputes (no fault, tests/test_s6_negative.py).

Numbers (from the tests, `-s`): k16 under `--ra-limit` 64 / 32 / 16 / 8 / 6 / 4: 16 / 48 / 64 / 138 / 237 / 334 spilled values, frames 24 / 56 / 72 / 80 / 80 / 84 words, all correct; k23 (limit 3):
1 spilled value, 1 store, 1 reload, frame 4; k24 (130 live values): 8 spilled values, frame 16 (words 1, 2, 3, 8 ..); the S4 stress kernels s03 (130 live) and s08 (127) compile now.

### Kernel arguments by raw slot (the argument ABI)

`load_push_constant` of 32-bit words at constant byte offsets 4 * j (j < 12) becomes the uniform U(2 * first + j) where `first` = max(2, highest buffer slot + 1) is the first raw pointer-table slot: two 32-bit
arguments per raw slot, low word first (u(2k) = low, u(2k+1) = high of the raw 64-bit value), at most 6 raw slots (slots 2..7, ktabx limit nbuf <= 8). The compiler decides the layout; the json has `cfg.rawmask`
(bits of the raw slots), `cfg.nbuf` (buffers + raw slots), and per seed `args` (the words) and `raw` = {slot: lo | hi << 32} (the kernel-table entry's `raw[]`). The numbering is patched after the instruction
selection (`fix_args`: the marker `off = 1` on a uniform operand means "argument word j").
* **Register-only form (default).** Each use of an argument gets a fresh `op606 Rd, #0x0, U<n>/4, #0x0` right before its consumer (like the fresh rld of the E3 rule; short ranges), and the arithmetic is the proven
  register form. `op606` with a uniform source is Apple's own preamble code in the captures but occurs in no kernel-table kernel, so kernels using arguments are marked in their json "shape not hardware-proven"
  (`shape_hardware_proven: false`, `shape_note`).
* **Uniform-source form (`--args-uniform-src`, or the registry flag of k28).** `op11082 Rd, #0, U, #0, U, #0` / `op11756 Rd, #0, U, #0, U, #0, #0` when BOTH sources are arguments: exactly the shape of ktabx kernel 224;
  never another id, never a mixed register / uniform operand pair (no hardware shape). Marked "shape not hardware-proven: a uniform register as a SOURCE operand ..." in the json.
* Refused cleanly (`agx3c unsupported-s6`): a 13th argument word, a 16-bit argument (question R2b: sub-word arguments), buffers + raw slots beyond 8, a non-constant offset, `load_kernel_input` / `load_ubo`.

### Open questions raised by S6

* S6-1: does a mixed token-8 batch of reloads and `lddev`s need bit 37 on a reload? (the proven round trip is a batch of one reload without it)
* S6-2: is the store's flags word `0x80700000` a fixed word or does the `0x70` (token 7) matter when an `rld` with token 7 is pending? (the compiler leaves token 7 to the rld rotation and never waits for the store's)
* S6-3: does a 64-thread group with a frame of F words per thread fit the pool at the sizes spill kernels reach (k26: 56 words x 64 threads x ...)? (ktabx: "a frame x threads in flight above the pool is not checked")
* S6-4: the raw slots and `op606` from a uniform have never run in a kernel-table kernel (ktabx 224 is the first test of the raw slots; no kernel has the move).

## S7: random programs, peepholes, GLSL front end, meson (stage S7 of m5-design.md)

Code: `be/agx3_peep.c` (peepholes), `be/agx3c_s4.c` (`fuzz7`, `glsl`), `fuzz7.py` (differential driver), `glsl.py` + `kernels/glsl/*.comp`, `nir/agx3c_spirv.c`, `meson.build`, `asm/e18.py` / `asm/k5.py`. Tests: `tests/test_s7_*.py`.
Nothing here has run on hardware.

### Differential fuzz (`agx3c fuzz7`, `python3 tools/agx3c/fuzz7.py --from 0 --count N --jobs J [--flags="--peephole=all"]`)
Random NIR programs (the fuzz5 generator: straight-line code, if / else, one loop, sub-word memory, 2-D ids, divisions) plus, in mode 2: kernel arguments by raw slot (`load_push_constant`, up to 8 words,
fewer when the buffers leave fewer raw slots), a per-program register limit from {none, 12, 9, 7, 6, 5, 4} (so most programs spill), a bigger budget. Each program is compiled and run on the STRICT interpreter
(last-use bits, stack frame, raw slots) on 8 input sets x all lanes against the NIR evaluator's words (the lowered NIR the back end consumes). Reasons for refusals are folded and counted. 300 programs by default
(`tests/test_s7_fuzz.py`), 10^4 with `-m slow` (or `AGX3C_SLOW=1`); the numbers of the last full run are in the S7 report.

### Peepholes (`--peephole=LIST`, `--peephole-unproven=LIST`; everything is OFF by default, so the S1..S6 listings are unchanged)
| switch | what | precedent |
|---|---|---|
| `cmp` | `op12297` + `op11169` with one use -> one flag compare: `op11169 FLAG0 = (a cc imm)` (cc 9 / a / c / e, imm <= 0xff) or `op11170 FLAG0 = (a cc b)` (cc c / d / e); negated forms through `ne 0 = >u 0`, `>=u k = >u k-1`, `<=u k = <u k+1`, `>=s k = >s k-1`; a test `x != 0` whose readers only test zero reads x | op11169 cc 9 a c e (cf_nest*, cf_if_*), op11170 cc c d e (cf_cmp_*, cf_loop_*): the test checks id, operand kinds and the condition code against the PASS kernels |
| `imm` | `ldimm` + `op15312` -> `op15311`; `ldimm` + `op16959` -> `op16957` (amount < 32) | g3_i8_sx (same shapes; the amount 24 is the only value seen) |
| `cse` | an instruction equal to an earlier one of the same control-flow-free span is dropped (sources and results with one definition) | no new shape |
| `skip` | `op482 #0x0, @L` after the push of a nest 1 if scope, label in front of its pop (arms of >= 4 instructions; one MORE instruction per scope, so not in `all`) | cf_jnone_fwd (PASS) |
| unproven `imm` | `op17166` + `ldimm` -> `op17165`; `op12592` + `ldimm` <= 255 -> `op12591` | NONE in a hardware-passed kernel |
| unproven `mod` | fneg / fabs feeding fadd / fmul / ffma sources -> source modifier #0x2 / #0x4 | NONE (only fadd source 2 `|0x2` = kernel fsub, which the selection already does) |
`all` = cmp, imm, cse. NOT implemented: op595 early return (inside scope n `op595 #0x22200000000, FLAGTRUE, #n`, then `op482` to the end; replaces `nir_lower_returns`; no kernel of k01..k11 returns early, k12 is refused for its nested loops), and
fneg / fabs folds beyond the unproven switch. Instruction counts k01..k11: see the S7 report table; `tests/test_s7_peep.py` pins them.

### GLSL compute front end (`agx3c glsl FILE.spv`, `python3 tools/agx3c/glsl.py kernels/glsl/NAME.comp`)
`glslangValidator -V --target-env vulkan1.1` -> `spirv_to_nir` (ssbo = binding = slot, `layout(push_constant)` -> `load_push_constant`, the dispatch base folded to 0) -> the stage-1 pipeline -> back end;
the reference is the NIR evaluator. The header comment `// agx3c: grid X,Y,Z local X,Y,Z nout N [in N] [xin N] [args N]` of a shader gives the dispatch and buffer sizes. A shader is compiled and equal to the evaluator,
or refused with a one-line `unsupported: ...`; `tests/test_s7_glsl.py` pins 14 compiled shaders (mirrors of k02 k03 k04 k05 k07 k08 k09 k10 k11, push-constant arguments, a 2-D dispatch, register compares) and 12 refusals
(imin, ior of bool and int, fsin, nested loops, 64-bit, shared / local arrays, atomics with result, bit_count, fsqrt, device barrier).

### meson
`meson.build` builds `agx3c` and `agx3c_dump` out of tree against a prebuilt Mesa build dir (`-Dmesa_build=`, `-Dmesa_src=`; flags are read from its `agx3c_flags.mk`); `meson.mesa.build` is the in-tree variant
(rename to meson.build in `src/asahi/agx3c`; untested: only the standalone one was built). See docs/TOOLCHAIN.md.


## Precedent (fix pass 1: `--precedent=strict`, the default; `--precedent=off` = the behaviour of stages S1..S7)

The independent review (m5-review.md F1) showed that "every emitted shape has hardware precedent" compared only the id and the operand kinds. Now ONE database decides (`asm/precedent.py`, data
`tests/data/precedent_db.json`, rebuilt by `python3 -m tools.agx3c.asm.precedent build`): the kernel-table kernels with a PASS / RETRY_PASS verdict, disassembled by the black box `dis`; key = id, operand kinds,
encoded length, modifier / last-use value per operand position, wait / token bits, semantic immediates. Every kernel gets `X.precedent.tsv`; `asm/k6.py` writes the READMEs from it.
Where the compiler can choose, strict prefers the exact-precedent form:

| choice | strict (default) | `--precedent=off` | basis |
|---|---|---|---|
| result immediates of `op12297` | `#1, #0` always (`!=`, `>=`, `>=u` = the positive compare, negated at the use: condition code a <-> c of the flag compare, the arms of `op12290` swapped, or `op17880 .. xor 1` when a value is needed) | `#0, #1` for `!=` / `>=` / `>=u` | every passed kernel has `#1, #0` (icmp_*, p8..pf) |
| index of a device load (`op13555` / `13519` / `13564` / `13582`) | never dropped (`#0x0`) | dropped at its last use | 109 passed kernels, always `#0x0`; threadgroup loads (`op13231`) keep the drop: g3_tg_rev_i |
| threadgroup access | `op13231` / `op14203` (static base, 8 operands) | `op13237` / `op14209 .., #0, #0, RidxL` | the black box dis of g3_tg_rev_i |
| push with a pending token 8 | carrier `op11079` before the push, push `#0x0` | push `#0x80000000` | no passed kernel has `op602 #0x80000000` |
| `op15311` / `op16957` with an amount other than 24 | only with `--peephole-unproven=imm` | with `--peephole=imm` | passed kernels have the amount 24 only (g3_i8_sx) |

Encoded length: the black box picks the length from the operand VALUES (shortest form that fits: `op12715 R, #0, #3` is 2 bytes, `#0x103` 8 bytes; a flags bit such as `#0x40` or `#0x20` forces 8, a wait / bit-37 flags word forces
14 for op13231 / op14203). A listing cannot ask for a longer form of the same operands: the opNNNNN.L syntax is refused ("unknown mnemonic"), `.long`-style directives do not exist, and the hardware's 8-byte
`ldimm #0x1` (`2c81020000000000`, kernel table) re-assembles from its own text as the 2-byte form. So there is no `--encoding=proven`: the short forms of op12715 (2 bytes; hardware 8), op443 / op14496 / op17880 (4; hw 10),
op12297 (10; hw 14) are listed as `other length` in every precedent file. (Found by running the tool only; its source was not read.)

Checkers: `asm/lcheck.py` (independent, final listing, physical registers, tuple-aware): wait-read, wait-overwrite, token-dup, token-never, bit37, pending-cf, read-dropped, kept-overwritten,
jump-scope, cc, slot / frame. All 10 review listings are rejected except b08 (it is the shape of the compiler's own k23: a question for the hardware run). It is stricter than the table kernels (60 of 178
passed kernels violate a rule: hardware passes without waits the compiler writes), so it checks the compiler's discipline, not a hardware necessity. `agx3c validate FILE --waits` no longer
rejects k3/compact/k14 (quad tuples keyed by their first register) or k4/compact/k25 (the stand-alone loop rule used the liveness of the NUMBERS as names; on a final listing the dataflow is exact).

### `--precedent=replay` and the replay tier (twin / k7 pass)

`--precedent=replay` = strict, relaxed exactly where the analysis results (E19, the open-questions list) name hardware-passed replay kernels: **E19.1** a push whose condition is `FLAG0` takes the token-8 wait into its own wait field (`op602 #0x80000000, FLAG0, #n`, 6 bytes: rp2t_loop_guard2, rp2r_rt_isect), no `op11079` carrier; the loop push (`FLAGTRUE`) is not in the answer and keeps the carrier; **E19.4** the index register of a device load may carry the last-use drop (`#0x10`, 366 of 701 passed lddev). Kept as in strict: result immediates `#1, #0` of op12297 (E19.3: the swapped pair is U), the threadgroup form op13231 / op14203 (E19.8: the uniform base U4/2 is Apple's, but nothing in the back end knows which uniform holds the threadgroup base, so it is not produced; question E20 E), op15311 / op16957 amount 24. The default stays `strict` (k6 is reproducible); k7 (`python3 -m tools.agx3c.asm.k7`) is the k6 set under `replay`. Tests: `tests/test_k7_replay.py` (the 29 compact kernels, fuzz7 and fuzz8 200 programs each, strict interpreter, last-use lint, token model).
Replay tier of the database (`asm/precedent.py`, `tests/data/replay_precedent.json`): a form is promoted from `other length` / `other modifier` / `no precedent` to `replay precedent by analysis result (E19.x, kernel, offset)` only when the answer states exactly it (id, operand shape, length; a modifier statement carries the instruction text); `classify(ins, replay=True)`; tier 1 is unchanged. Promoted: op12715 2 B, op443 / op14496 / op17880 4 B, op12297 10 B, op12290 8 / 10 B, op13564 8 B, op13555 10 B, op17333 14 B, op13237 8 B, op14209 8 / 10 B (E19.2), op602 6 B with the token-8 wait and FLAG0 (E19.1), the last-use `#0x10` on the device-load index (E19.4). Not promoted: op615 (E19.6: no length stated), op13582 8 B, op13519 10 B, op14203 / op13231 8 B (the answer says they have not passed), instance counts without a shape (E18b).

## Stack store -> reload distance (k25 fix, 2026-11-21)

Hardware (k6, 2026-11-21): `compact/k25` failed 116 of 128 words. Its spiller output had a reload (op14982) ONE instruction after the store (op615) of the same stack word; the device returned the word's previous
content (never written: 0). Proven: distance 5 passes (k23); distances 2..4 have no hardware evidence and are treated as unsafe until the ladder in `./scratch/agx3c-build/k25dbg/ladder` answers. Report: `k25-debug-report.md`.

Rule (named constant `AGX3_ST_LD_GAP_DEFAULT = 4`, option `--stack-gap=N`, so 2 can be tried later): a stack reload at most `ST_LD_GAP` instructions after a store of the same word is never emitted.
* `apply_spills` (be/agx3_spill.c): a reader of a spilled value that comes within the gap of the value's own store in the same block reads the REGISTER (the store reads its register at issue, ANSWER E19.6); no reload.
  The forwarded store carries `#0x0` on its source (the last-use pass would give `#0x20`, no hardware precedent; `#0x10` would drop a register that is read again). `#0x0` on op615 has no precedent either (the kernel table has no op615): reported,
  not hidden (`X.precedent.tsv`, k8 README column "forwarded stores").
* `pad_reloads`: a reload that a store of its web in a PREDECESSOR block would reach within the gap (loop exit right behind the store at the end of the body, back edge, join) gets dead `ldimm 0` pads in front of it, written into the
  reload's own target register (no extra pressure). Distances count executed instructions with labels and QBUILD at 0 and phi copies at 0 (the allocator may still coalesce them away): a distance never rests on an instruction that can vanish.
* `agx3_validate_spill` rejects any reload within the gap (same block or a predecessor tail) and accepts the register read of a spilled value right behind its own store. `--test-no-forward` (test hook) switches the forwarding off: the validator then refuses k25.
* Interpreter: strict mode reports a reload `Machine.stack_gap` (4) or fewer executed instructions after a store of the same word (`StackViolation`; also across block boundaries); `Machine.stack_lag` (default 0) is the device model
  (a reload that close returns the previous content; lag 1..4 reproduces k6 k25 seed 0 exactly); `Machine.stack_min` = smallest distance seen. `interp/stackgap.py` = the static (listing order) distance.
* Effect: of the 29 compact kernels only k25 (7 lines) and k26 (distance 3 pairs forwarded) change; every other k listing is byte-identical. Under tiny register files (`--ra-limit 4 / 6`) a few more fuzz programs end in "out of registers" (a forwarded
  value stays in its register).
