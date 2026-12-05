# agx3c

Compiler stream (M5) of the agxgen work. This directory holds, side by side:

* **interp/** and the files around it: a **host interpreter of the hardware-proven subset of the AGX3 shader ISA** (stream I, this file). It is the test oracle for a compiler back end: compile a small
  kernel, run it here, compare with the expected result. Engineering from the project's ISA reference and the hardware-checked kernel table, not reverse engineering.
* `Makefile`, `build-mesa.sh`, `nir/`, `kernels/`, `docs/TOOLCHAIN.md`, `tests/test_s0_kernels.py`: the S0 NIR toolchain work of another stream (not described here).

## What exists

| path | role |
|---|---|
| `interp/machine.py` | one compute dispatch: grid of threadgroups x threads, simdgroups of 32 lanes with one pc and an execution-mask stack, per-lane R0..R125, uniform file, device memory, threadgroup memory, barrier, special registers, last-use semantics, strict mode, trace hook |
| `interp/ops.py` | the semantics of every supported instruction (`docs/SUBSET.md`), `Unsupported` / `Undefined` where the reference is silent |
| `interp/decoder.py` | bytes -> `Insn` for the subset; it loads `interp/forms_data.json` (learned instruction forms, not part of the public tree: the decoder and the tests that need it are unavailable) (the reference has no bit layout: `docs/INTERP-GAPS.md` section 1) |
| `interp/textasm.py` | text -> `Insn` (`opNNNNN` lines of the reference, the assembler's friendly lines, labels): the path for compiler output |
| `interp/lastuse.py`, `interp/layout.py` | last-use liveness / static lint, operand roles of the subset |
| `interp/ktab.py`, `interp/runner.py` | loader of the kernel table `win/gpu/agxkmd/core/agx_ktab_data.h` (name, code, input, expected output, dispatch config) and the buffer layout of `agx_ktab_data_fill` / `agx_ktab_check` |
| `interp/__main__.py` | the CLI |
| `gen_forms.py`, `gen_docs.py`, `census.py`, `subset.py` | regenerate the learned forms, `docs/SUBSET.md`, `docs/CENSUS.md`; the table of instruction ids |
| `tests/` | pytest: unit tests per family, the worked byte examples of the reference, the oracle test over the hardware-passed kernels, strict-mode negatives, `data/` = read-only DB snapshots |
| `docs/SUBSET.md`, `docs/INTERP-GAPS.md`, `docs/CENSUS.md` | supported instructions; undefined / partial behaviour and blocked kernels; unsupported instructions by blocked kernels |

## Run

    python3 -m pytest tools/agx3c/tests --ignore=tools/agx3c/tests/test_s0_kernels.py      # ~10 s; the S0 test needs the Mesa build
    python3 -m tools.agx3c.interp list                                  # the 223 kernels of the table
    python3 -m tools.agx3c.interp run cf_loop_dw --strict               # outputs next to the hardware-checked expectation; strict: report reads after a last-use read
    python3 -m tools.agx3c.interp run cf_if_alu --trace --words 0       # one line per executed instruction: pc, simdgroup, insn, mask before -> after, mask stack, register writes
    python3 -m tools.agx3c.interp text prog.s --grid 64 --local 64 --in 1,2,3 --words 8 --strict --trace     # run a text program

Library use (what a compiler test does):

    from tools.agx3c.interp import textasm, runner, ktab
    prog = textasm.load(open('out.s').read())            # or decoder.decode(bytes)
    k = ktab.Kernel(0, 'mine', 0, 0, b'', in_words, expected_words, ktab.Cfg(grid=(64,1,1), local=(64,1,1), nin=64, nout=64))
    m, out = runner.run_kernel(k, strict=True, prog=prog)     # m.violations: reads after a last-use read; Hang / MemFault / Unsupported / Undefined are exceptions

A text program uses buffer slot 0 as `u0:u1` (input), slot 1 as `u2:u3` (output, pre-filled with 0xdeadbeef); `rld r1, sr23` is the thread position, `stdev.10 [u2 + r1], r0` the store. Jump
labels (`@L`) resolve to instruction-index displacements.

## Modelling choices

* **State block**: not executed. The kernel table gives grid, local size, threadgroup bytes, buffers and the pointer table directly; the interpreter puts the pointer table into the uniform file as the
  ESL state block does (`op612 U<2k>/4 <- R`), so kernels read `U0/8` = buffer 0, `U2/8` = buffer 1, ... The threadgroup-base slot after the last pointer is 0.
* **Scheduling**: deterministic. A simdgroup runs until `end` or a barrier; the simdgroups of a threadgroup run in index order and are released together by the barrier; threadgroups run in linear
  order; atomics execute lane by lane in ascending lane order. Nothing is concurrent.
* **Execution mask**: exactly R 1.2 / 6 (push with a flag, pop by nest number, break, early return, jump if any / no lane), with the inferences listed in `docs/INTERP-GAPS.md` section 3.
* **Last use**: a source read with modifier bit 4 (`#0x10`) zeroes the register (per lane, per half) after the instruction unless the same instruction writes it. Always on (hardware behaviour).
  `--strict` / `strict=True` additionally records every read of a dropped register (`machine.violations`); `lastuse.lint` is the static version over the control-flow graph.
* **Floats**: exact rational arithmetic, round to nearest even, denormal inputs flushed for add / mul / fma, no f64.
* **Undefined behaviour**: never guessed. `Unsupported(op)` = instruction (form) not defined enough; `Undefined` = the program did something the reference does not define; `Hang` = instruction budget
  (200,000 per simdgroup) or an unreleasable barrier; `MemFault` = access outside the mapped memory.

## Results (this commit)

178 kernels of the project's kernel table passed on hardware (DB `run_kernels`); the interpreter reproduces 159 of them exactly (float kernels within 1 ulp as `agx_ktab_check`); 19 are skipped
because of an instruction the reference does not define (`docs/INTERP-GAPS.md` section 2); no mismatch. The seven kernels that failed on hardware because of the last-use rule (`isel`, `perf_chk_fma8`,
`perf_chk_fma8_d0`, `cf_loop_var`, `cf_loop_nest599`, `cf_loopif_m0`, `cf_apple_m20`) are flagged by strict mode and the static lint from their generator text and reproduce the hardware's wrong
output / hang / fault (`tests/test_lastuse_and_negative.py`).

## Fragment stage (s1a)

A fragment-shader stage of the compiler: GLSL fragment source -> NIR -> back end -> listing -> black-box bytes -> code record of a render program (u16 size, 64-byte preamble block at +0x40, main
program at +0x80, padded to 0x40). Interface for the generator (`python3 -m tools.agx3c.frag fragment SRC.glsl --rt-format rgba8_unorm -o DIR` writes `X.fs.s`, `X.fs.rec.bin`, `X.fs.json`,
`X.fs.generic.s` and `X.fs.own.rec.bin` when a twin exists; products of the first batch in `./scratch/agx3c-build/s1/`): `docs/FRAGMENT.md`. Files: `frag/` (driver, snap, tier, validate, record, glsl evaluator, check),
`interp/frag.py` (fragment interpreter model), `be/agx3c_frag.c` (`agx3c fragment`), `be/agx3_frag.c` (code and format tables), `be/agx3_isel.c` section "s1a", tests `tests/test_s1a_*.py`,
`tests/data/render_precedent_db.json` (precedent tier "render capture"). Vertex shaders, texture, depth output and discard are refused with E21.1.

## Vertex, texture, discard, float compares, several targets (s2a)

`python3 -m tools.agx3c.frag fragment|vertex SRC -o DIR [--name X]` (a fragment source with `texture(...)` / `discard` takes the template paths automatically; a vertex source needs no format) writes
`X.fs.s|X.vs.s` (every instruction marked `template` / `CAPTURE-VERBATIM` / compiler), `.rec.bin`, `.json` (byte source per instruction, outputs / targets, varyings, textures / samplers, verbatim list with capture
item, offset and reason, precedent tiers per instruction incl. the new top tier "render hardware pass (own program)", unproven). Products for the generator: `python3 -m tools.agx3c.frag.s2products` -> `./scratch/agx3c-build/s2/`
(`products.json`). Docs: `docs/FRAGMENT.md` section 10, `docs/VERTEX.md`. Files: `frag/vertex.py` (vertex driver), `frag/tmpl.py` (texture, discard), `frag/vcaptures.py` (captured vertex programs),
`frag/s2products.py`, `interp/vert.py`, `be/agx3_isel.c` sections "s2a", tests `tests/test_s2a_*.py`.

## Public build

The public tree carries the compiler sources but not everything the full build needs. What works and what does not (checked on a clean checkout):

| part | public state |
|---|---|
| `interp/` host interpreter, text programs (`python3 -m tools.agx3c.interp text prog.s ...`), `textasm`, the op tests in `tests/` | works; the test suite runs them (`python3 -m pytest tools/agx3c`: the tests that need absent inputs are skipped, the rest pass) |
| `interp list` / `run` over the kernel table, the binary decoder | not available: they need `win/gpu/agxkmd/core/agx_ktab_data.h` and `interp/forms_data.json`, which are not published |
| Mesa-based NIR toolchain (`build-mesa.sh`, `Makefile` S0 targets, `nir/`, `kernels/`) | sources are complete; it needs a Mesa checkout and its own build (`build-mesa.sh`); not exercised by the repository checks |
| `agx3c` back end (`be/`, `meson.build`, the S1 targets) | does not configure: the register-domain header is generated from the encoding tables in `enc/data/*.tsv`, which are not published |
| native compiler `native/` (`libagx3c.a`, `agx3cc`) | does not build: it links the Apple-derived encoder port (`tools/agx3enc/src/port`), the captured instruction templates (`native/agx3c_tmpl.c`) and the texture-instruction maps (`native/agx3c_texenc.c`), none of which is published |
| `capg/`, `frag/`, `coverage/` tests that read oracle listings, captures or an external DXC | skipped in the public tree |

Nothing in the repository checks (hygiene, host builds and host tests, documentation gates) depends on the agx3c compiler build.
