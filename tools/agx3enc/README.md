# agx3enc

C11 encoder and decoder of the AGX3 (Apple M5 Pro GPU) shader instruction set. Libc only (`string.h`, `stdio.h` in the text helpers), no allocation, no bitfields, no GNU
extensions, no 128-bit integers: it builds clean with clang, gcc (`-Wall -Wextra -Werror`) and MSVC (`/W4 /WX`, `msvc-build.cmd`: x64 built and run, ARM64 built only). The decoder is reentrant (no mutable globals). It is meant to live in a Windows
user-mode DLL later; it replaces the black-box assembler of `tools/agx3c/asm/` on the compiler's path.

## API (include/agx3enc.h)

* `agx3_insn` = id + operands (`agx3_operand`: immediate / register Rn, RnL, RnH, tuple / uniform Un/size / enumerated register SR_*, FLAG*) + optional forced length.
* `agx3_encode(&insn, out, flags)` canonical encoding: length and layout variant are chosen from the operands (the reference emitter's rule). `agx3_encode_variant` raw encoding of a given variant.
* `agx3_decode(buf, avail, length, &insn)` the inverse (length 0 = search). `agx3_parse` / `agx3_format` read and write the listing syntax `op11079 R0, #0x0, #3, R1, #0x10`.
* `agx3enc_forms.h` (generated): one typed struct per instruction form (`agx3_f11079_0` ...) with a converter to `agx3_insn`.

## Where the layout data comes from

`gen/gen_data.py` turns the bit-layout TSV (probing of the reference emitter, `tools/agx3c/enc/data/` + the extension made by `gen/probe_driver.py`) into `build/agx3enc_data.c`:
plain tables (fixed opcode bits, base bits, per-operand bit maps, categorical value tables, "need" rows that give the length an operand value requires). The generator reads
no instruction bytes of any corpus; the library contains no captured instruction. for what is and is not proven.

## Tests

    python3 tests/export_corpus.py          # corpora -> ./scratch/agx3enc-corpus (not committed)
    make test                               # round trip over all corpora; compiler-output comparison

## 2026-11-23 second pass

`LAYOUT.md` describes how the reference emitter really works (class function -> format -> field array -> constraint-driven packer; addresses in the binary) and lists what was extracted into `data/`. `make heldout` (layout from half of the capture shaders, measured on the other half and on the hardware kernels), `make sweep` + `gen/sweep.py` (random operand sweep per family against the oracle) are the two tests whose numbers are in SHADER-BACKEND.md section 4. The generated data is still the fit (29.6 MB); replacing it by the tables of the real packer is the open work.
