# agx3c S0: toolchain and NIR test kernels

Stage S0 of the M5 shader-compiler bring-up (
D1, D2, D6). Everything here is engineering from documentation only; no Apple binary is read.

## What is installed (2026-11-20)

| what | where | version |
|---|---|---|
| Python venv | `./scratch/agx3c-venv` (29 MB) | python 3.13.5; meson 1.12.1, ninja 1.13.2, Mako 1.4.3 (+ MarkupSafe 3.0.4); also `packaging` 26.3 (Mesa's meson.build requires it or distutils) and PyYAML 6.0.3 (installed with meson/ninja/mako, not needed for the NIR-only build) |
| apt, P3 | system | glslang-tools 15.1.0+1.4.309.0-1, spirv-tools 2025.1~rc1-1 |
| apt, needed to configure Mesa | system | pkg-config 1.8.1-4 (pulls pkgconf, pkgconf-bin, libpkgconf3); bison 2:3.8.2 and flex 2.6.4-8.2 (pull m4, libfl-dev, libfl2). bison/flex are required by `-Dopengl=true` (see below), although the targets built here do not use them |
| already present, used | system | zlib1g-dev, libexpat1-dev (libdrm-dev is not needed: no driver is built) |
| Mesa build dir, P2 | `./scratch/agx3c-build/mesa` (121 MB) | Mesa 27.0.0-devel at commit `4b2e064a95b393f1df93a88fd81833b9ba067d2d` (read-only source `./scratch/mesa`) |
| our build products | `./scratch/agx3c-build/agx3c/` | `agx3c_dump`, objects, `dump/` (JSON) |

No shell profile was changed. Mesa's python generators write `__pycache__` next to their scripts
unless `PYTHONDONTWRITEBYTECODE=1`. The very first meson/ninja runs did not have it set and left six
git-ignored `.pyc` files in `./scratch/mesa` (`src/compiler/__pycache__/builtin_types*.pyc`,
`src/compiler/nir/__pycache__/{nir_algebraic,nir_intrinsics,nir_opcodes}*.pyc`,
`src/util/format/__pycache__/u_format_{pack,parse}*.pyc`, all dated 2026-11-20 22:33-22:34).
`git status` of the source tree stays clean; `build-mesa.sh` sets the variable from then on.

## Rebuild: one command

```
tools/agx3c/build-mesa.sh      # idempotent; 0.2 s when nothing changed
make -C tools/agx3c check      # build + differential check (200 seeds x 64 lanes, 12 kernels)
python3 -m pytest tools/agx3c/tests/test_s0_kernels.py
```

`build-mesa.sh` runs `meson setup` only if the build dir is missing or the stamp (commit + option string)
differs, then `ninja` on the library targets, then writes `agx3c_flags.mk` (the exact compiler flags of
`nir_builder.c`, made absolute) and `agx3c-build-info.txt` into the build dir. It only reads the source tree
(`git rev-parse`, `git status --porcelain` for a final warning).

## The Mesa configuration that works

```
meson setup ./scratch/agx3c-build/mesa ./scratch/mesa \
  -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dplatforms= -Dopengl=true \
  -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
  -Dllvm=disabled -Dxmlconfig=disabled -Dzstd=disabled -Dtools= -Dbuildtype=debug
ninja src/compiler/nir/libnir.a src/compiler/libcompiler.a src/util/libmesa_util.a \
  src/compiler/spirv/libvtn.a src/c11/impl/libmesa_util_c11.a src/util/blake3/libblake3.a \
  src/util/libmesa_util_simd.a src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a \
  src/compiler/spirv/spirv2nir
```

Build time (fresh build dir, 24 cores): configure + build 7 s wall (ninja 5 s, 388 steps, about 65 s CPU).
Size: 121 MB build dir, of which the 237 NIR objects are 64 MB. The `.a` files are *thin* archives
(they reference the objects in the build dir), so the build dir must stay where it is.

### Deviation from the design's option set, and why

The design's set (`-Dopengl=false -Dgallium-drivers=` ...) configures but yields an **empty libnir**
(240 byte stub, link errors on `nir_builder_instr_insert`). `src/compiler/nir/meson.build` builds the real
library only when `with_gfx_compute` is true (OpenGL, Vulkan, or CLC), and `-Dtools=nir` does not help
(the stub test happens first). The smallest working switch is `-Dopengl=true`, but OpenGL is dropped by
`meson.build` unless a gallium/dri build exists, hence **`-Dgallium-drivers=softpipe`** (needs no LLVM).
What extra is configured: the OpenGL/softpipe build graph. What extra is built: nothing, because only the
ninja targets above are built (no `libglsl`, no softpipe, no driver). Vulkan drivers, platforms, LLVM,
EGL/GLX/GBM, xmlconfig and zstd are off. bison/flex are demanded at configure time because OpenGL is on.

## Layout

```
build-mesa.sh  Makefile  docs/TOOLCHAIN.md
nir/agx3c_dump.c      CLI: list | nir | check | json | glsl; seeds, input generator, JSON writer
nir/agx3c_pipeline.c  agx3c_nir_options + the stage-1 NIR pipeline (validates after every pass)
nir/agx3c_lower_continue.c   our continue lowering (design 4.1 step 2)
nir/agx3c_eval.c      NIR evaluator (oracle B for all kernels) + constant-folding oracle (k01..k07)
nir/agx3c_spirv.c     optional GLSL -> SPIR-V -> NIR path
kernels/kNN_*.c       one nir_builder function + one C reference per kernel; registry.c
kernels/kb.h          builder helpers; agx3c_ref_float.h  ref_fadd/fmul/ffma (denormal-input flush)
kernels/g01_mul.comp  GLSL example
tests/test_s0_kernels.py
```

## Kernels and conventions

Slots: b0 `in` (72 words: 64 + 8 pad, k07 reads `in[i+1]`), b1 `out` (64 words; k04: 192, filled with
`0xdeadbeef`), b2 `in2` (64 words, k04 only). Grid 1 x (64,1,1); per-thread id is
`global_invocation_id.x`. k01..k12 follow design 7.4. Deviations:

* **k11**: the design body `if (n == 5) { s += 100; continue; }` never decrements n, so n == 5 loops
  forever. The arm is `s += 100; n--; continue;`.
* **k04**: three outputs at `out[j*64 + i]`, j = 0 ushr, 1 ishr, 2 ishl.
* **k06**: uses `f2i32_sat` (NIR's saturating opcode, NaN -> 0) because plain `f2i32` is undefined for
  out-of-range input in NIR (the evaluator marks it poison).
* **k09/k10/k11/k12**: merged values are NIR local variables (`nir_local_variable_create`);
  `nir_lower_vars_to_ssa` creates the phis. Needed because this NIR requires a continue construct
  for a `continue` jump, and moving code into one arm of an `if` is only safe before phis exist.
* All kernels are built with `fp_math_ctrl = nir_fp_exact | preserve sz/inf/nan`: no fusing or
  reassociation, because the C references are exact.

## The NIR pipeline (nir/agx3c_pipeline.c)

`agx3c_lower_continue` (ours) -> `nir_lower_continue_constructs` (drops the now empty construct) ->
`nir_lower_returns` -> `nir_lower_vars_to_ssa` -> `nir_opt_dce` -> `nir_lower_alu_to_scalar` ->
`nir_lower_load_const_to_scalar` -> `nir_lower_phis_to_scalar` -> `nir_lower_bool_to_int32` -> opt loop
(`opt_copy_prop, dce, dead_cf, cse, algebraic, constant_folding, opt_if(0), remove_phis`; no
peephole_select, no loop unroll) -> `nir_divergence_analysis`. `nir_validate_shader` runs after every
pass. Order differs from the design: continue before returns, because `nir_lower_returns` asserts that
no continue construct exists.

`agx3c_lower_continue`: `if (c) { A; continue; } R` becomes `if (c) { A } else { R }`, recursively; a trailing
continue is deleted. It runs on variable-form NIR so no phi needs repair. A continue nested in an
arm that also falls through, followed by code, would need R twice; that aborts (no duplication).
NIR's own `nir_lower_continue_constructs` is also able to remove `continue` (flag registers or code
moves) but it leaves registers and asserts the shape; ours is the one on the design's path.

Not in S0 (needs the back-end IR): `agx3_nir_lower_address`, `agx3_nir_lower_break`.

### NIR 27.0.0-devel vs the design's option names (checked in S0)

| design | at 4b2e064a |
|---|---|
| `fuse_ffma32` | `float_mul_add32 = nir_float_muladd_support_has_ffma \| ..._fuse` |
| `lower_uadd_carry`, `lower_usub_borrow` | do not exist any more |
| `lower_ldexp` | inverted: `has_ldexp` (default false = lowered) |
| `nir_builder_init_simple_shader(&b, ...)` | returns the builder by value; `b.exact` is `b.fp_math_ctrl` |
| `nir_copy_prop` | `nir_opt_copy_prop`; `nir_metadata_preserve` is `nir_progress` |
| `nir_loop` | `continue` needs `nir_loop_add_continue_construct` |
| all other names in design 4.1 step 1 | exist |

## Differential check (design D6 / 7.3)

`agx3c_dump check`: for each of 200 seeds, 64 lanes, inputs from a splitmix64 generator (50% uniform
words, 25% a special list: 0, +-1.., INT_MIN/MAX, 0x80000001, inf, NaN, denormals, 2^24 +-1,
25% powers of two +-1), compare word for word (bit exact, sentinel included) the C reference with:

* **eval(raw NIR)** and **eval(lowered NIR)**, all 12 kernels. NIR has no whole-shader evaluator in
  tree, so `nir/agx3c_eval.c` walks one invocation through the structured control flow (phis by
  predecessor, loops, break/continue/return, variables, the kernel intrinsics) and evaluates every ALU
  op with `nir_eval_const_opcode`. Lanes are independent (no divergence model). fadd/fmul/ffma sources
  get the same denormal-input flush as the C references, then run in execution mode 0.
* **fold(raw)** and **fold(lowered)**, k01..k07 only (straight-line), as in the design: clone per lane,
  replace ids and loads by constants, `nir_opt_constant_folding` to a fixpoint, read the stores back,
  with `FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO_FP32` set.

What it proves: the C references agree with NIR semantics (as implemented by `nir_eval_const_opcode`
and `nir_opt_constant_folding`) on these kernels, and the stage-1 pipeline (continue/return lowering,
vars to SSA, scalarisation, bool lowering, the optimisation loop) preserves the semantics on 12800 lane
runs per kernel. A deliberately wrong reference is caught (`AGX3C_MUTATE_REF=1`, in the pytest).

What it does not prove: nothing about hardware or the AGX3 back end; no divergence or lane-mask
behaviour; float edge cases are barely hit: all float kernels derive their floats from integer
conversions (k05 `i2f`, k06 `u2f`/`i2f`), so no denormal or NaN reaches add/mul/fma and the
flush model and E10 are untested here; ulp-tolerant compare (`fk = 1`) is not used (both sides are
software, so exact).

## JSON dump (for the interpreter comparison)

`make dump` writes `$(OUT)/dump/kNN.json` (200 seeds), `kNN.raw.nir`, `kNN.nir` (lowered). Per kernel:
`name, formula, fk, grid [1,1,1], local [64,1,1], lanes, nbuf, nin, nout, buffers [{slot, role, words,
fill}], seed_gen, lowered_nir` and `seeds [{seed, inp, xin {"2": ...} (k04 only), expw}]`, all words as
unsigned decimals. `inp`, `xin`, `expw` mirror the `gen_ktab_ext` entry fields. `expw` is the output
buffer after `ref_kNN` ran over a sentinel-filled buffer (masked-off lanes keep `0xdeadbeef`: k08, k12).
Not yet in it (S1): the `agx3_shader_info` fields (code_len, num_gprs, ...), which only exist once
there is compiled code.

## GLSL -> SPIR-V -> NIR (optional ): works

`make -C tools/agx3c glsl`: `glslangValidator -V --target-env vulkan1.1 kernels/g01_mul.comp` ->
`spirv_to_nir` (Vulkan environment, `ssbo_addr_format = 32bit_index_offset`) -> `nir_lower_explicit_io`
(ssbo) -> a 20-line pass that maps `vulkan_resource_index(binding)` to the constant buffer slot ->
`nir_lower_system_values` -> the stage-1 pipeline -> the same four oracles. g01 (`a*0x9e3779b1 +
0x811c9dc5`) passes all of them. The result is the same ssbo form as the builder kernels, except that
the id arrives as `load_global_invocation_id + load_base_global_invocation_id` (base is 0; the evaluator
and the folder know it, a back end should fold it). `spirv2nir` (a Mesa tool) is also built and works
standalone. About 40 minutes of effort; control-flow-heavy GLSL is untested.

## Notes for S1

* **Bools**: after `nir_lower_bool_to_int32` NIR's true is `0xffffffff` (`NIR_TRUE`), not 1, e.g.
  `ieq32` yields -1. The hardware compares give 0/1. isel must treat `b2i32` of such a value as
  `iand 1` (or negate), `inot` of a bool as xor with 1 (not xor -1), and may use any nonzero test for
  `bcsel` / `if` / `break_if`. No S0 kernel stores or inverts a bool, so nothing here depends on it.
* **Lowered shape**: after the pipeline the entry function has `load_global_invocation_id` as a vec3
  (not scalarised; use `.x`), `load_ssbo(slot const, byte offset)` / `store_ssbo(value, slot, offset)`
  with 32-bit scalars, scalar ALU, 32-bit bools, loops with header phis, and `if`/`break` as in
  k10/k11/k12. Printed text per kernel: `$(OUT)/dump/kNN.nir`.
* `nir_opt_if` and `nir_opt_algebraic` may restructure loops and fold compare-and-select; the
  lowered NIR of k11/k12 shows the result (e.g. k11's `continue` arm becomes an if/else merging
  into two loop-latch phis).
* Divergence info is computed (`div`/`con` in the printout) but unused.
* To add a kernel: a `kernels/kNN_*.c` with `build`, `ref` and an `agx3c_kernel` entry, one line in
  `registry.c`.


## meson (S7)

```
PATH=./scratch/agx3c-venv/bin:$PATH meson setup ./scratch/agx3c-scratch-s7/meson-build tools/agx3c -Dmesa_build=./scratch/agx3c-build/mesa -Dmesa_src=./scratch/mesa
ninja -C ./scratch/agx3c-scratch-s7/meson-build          # agx3c, agx3c_dump (about 4 s with 24 cores); nothing is written into the source trees
```
The standalone `meson.build` takes include paths and defines from `<mesa_build>/agx3c_flags.mk` (written by build-mesa.sh), links the thin archives listed there, and generates `agx3_ra_domains.h` with
`be/gen_ra_domains.py` (needs `tools/agx3c/enc` on PYTHONPATH: `-Drepo_root=` when the directory is not `<root>/tools/agx3c`). `tests/test_s7_meson.py` builds it and compares listings with the Makefile build.
For a Mesa tree: copy this directory to `src/asahi/agx3c`, use `meson.mesa.build` as its `meson.build` (dependencies `idep_nir`, `idep_vtn`, `idep_mesautil`, `dep_spirv_tools`), `subdir('agx3c')` in `src/asahi/meson.build`.
Both files list the source files explicitly; the test fails when a `.c` file is missing from either.
