# agx3c S0: NIR test kernels + differential check. Build products go to $(OUT), never into git.
#   make            build $(OUT)/agx3c_dump
#   make check      differential check, 200 seeds x 64 lanes, all 12 kernels
#   make nir        print raw and lowered NIR of all kernels
#   make dump       write kNN.json / kNN.nir under $(OUT)/dump
# Needs the Mesa build from ./build-mesa.sh (MESA_BUILD).
MESA_SRC   ?= ./scratch/mesa
MESA_BUILD ?= ./scratch/agx3c-build/mesa
OUT        ?= ./scratch/agx3c-build/agx3c
SEEDS      ?= 200
HERE       := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

ifeq ($(wildcard $(MESA_BUILD)/agx3c_flags.mk),)
$(error $(MESA_BUILD)/agx3c_flags.mk missing: run $(HERE)build-mesa.sh)
endif
include $(MESA_BUILD)/agx3c_flags.mk

CC     ?= cc
CFLAGS := $(NIR_CFLAGS) -O0 -g -ffp-contract=off -Wno-unused-parameter \
          -I$(HERE)kernels -I$(HERE)nir -I$(MESA_SRC)/src/compiler/nir -I$(MESA_SRC)/src/compiler/spirv -I$(MESA_SRC)/src/compiler/spirv

SRC := $(wildcard $(HERE)kernels/*.c) $(wildcard $(HERE)nir/*.c)
OBJ := $(patsubst $(HERE)%.c,$(OUT)/obj/%.o,$(SRC))
HDR := $(wildcard $(HERE)kernels/*.h) $(wildcard $(HERE)nir/*.h)

B := $(MESA_BUILD)/src
LIBS := $(B)/compiler/spirv/libvtn.a $(B)/compiler/nir/libnir.a $(B)/compiler/libcompiler.a $(B)/util/libmesa_util.a \
        $(B)/util/libmesa_util_clflush.a $(B)/util/libmesa_util_clflushopt.a \
        $(B)/util/libmesa_util_simd.a $(B)/util/blake3/libblake3.a \
        $(B)/c11/impl/libmesa_util_c11.a

BIN := $(OUT)/agx3c_dump

.PHONY: all check nir dump glsl clean
all: $(BIN)

$(OUT)/obj/%.o: $(HERE)%.c $(HDR)
	@mkdir -p $(dir $@)
	@echo CC $(notdir $<)
	@$(CC) $(CFLAGS) -MMD -c $< -o $@

$(BIN): $(OBJ) $(LIBS)
	@echo LD $@
	@$(CC) -o $@ $(OBJ) -Wl,--start-group $(LIBS) -Wl,--end-group -lSPIRV-Tools-opt -lSPIRV-Tools -lSPIRV-Tools-link -lstdc++ -lm -lz -pthread

check: $(BIN)
	$(BIN) check all --seeds $(SEEDS)

nir: $(BIN)
	$(BIN) nir all

dump: $(BIN)
	$(BIN) json all --out $(OUT)/dump --seeds $(SEEDS)

# optional: GLSL compute -> SPIR-V (glslangValidator) -> NIR (spirv_to_nir) -> differential check
$(OUT)/g01.spv: $(HERE)kernels/g01_mul.comp
	glslangValidator -V --target-env vulkan1.1 $< -o $@ >/dev/null

glsl: $(BIN) $(OUT)/g01.spv
	AGX3C_SPV=$(OUT)/g01.spv $(BIN) glsl --seeds $(SEEDS)

clean:
	rm -rf $(OUT)

-include $(OBJ:.o=.d)

# ---- S1: the AGX3 back end (be/), driver binary `agx3c`. Additive: the S0 targets above are unchanged.
#   make be          build $(OUT)/agx3c
#   make s1          compile k01..k07 to $(OUT)/s1/kNN.agx3s + kNN.json
#   make check-s1    pytest tests/test_s1_*.py (builds, dumps and runs the interpreter)
BE_SRC := $(wildcard $(HERE)be/*.c)
BE_OBJ := $(patsubst $(HERE)%.c,$(OUT)/obj/%.o,$(BE_SRC))
BE_DRV_OBJ := $(BE_OBJ) $(filter $(OUT)/obj/kernels/%,$(OBJ)) \
              $(OUT)/obj/nir/agx3c_pipeline.o $(OUT)/obj/nir/agx3c_lower_continue.o $(OUT)/obj/nir/agx3c_eval.o \
              $(OUT)/obj/nir/agx3c_lower_idiv.o $(OUT)/obj/nir/agx3c_fix_bool_consts.o $(OUT)/obj/nir/agx3c_spirv.o $(OUT)/obj/nir/agx3c_lower_constarr.o
AGX3C := $(OUT)/agx3c
S1_KERNELS := k01 k02 k03 k04 k05 k06 k07

$(BE_OBJ): CFLAGS += -I$(HERE)be -I$(OUT)/gen
# S4: source-register domains of the encoder table (read from enc/, which is not modified) for --ra-policy=corpus
REPO := $(abspath $(HERE)../..)
$(OUT)/gen/agx3_ra_domains.h $(OUT)/gen/ra_domains.json: $(HERE)be/gen_ra_domains.py $(wildcard $(HERE)enc/data/*.tsv) $(wildcard $(HERE)enc/*.py)
	@mkdir -p $(OUT)/gen
	@PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) python3 $(HERE)be/gen_ra_domains.py $(OUT)/gen/agx3_ra_domains.h $(OUT)/gen/ra_domains.json
$(OUT)/obj/be/agx3_ra.o: $(OUT)/gen/agx3_ra_domains.h

$(AGX3C): $(BE_DRV_OBJ) $(LIBS)
	@echo LD $@
	@$(CC) -o $@ $(BE_DRV_OBJ) -Wl,--start-group $(LIBS) -Wl,--end-group -lSPIRV-Tools-opt -lSPIRV-Tools -lSPIRV-Tools-link -lstdc++ -lm -lz -pthread

.PHONY: be s1 check-s1
be: $(AGX3C)

s1: $(AGX3C)
	@for k in $(S1_KERNELS); do $(AGX3C) compile $$k --out $(OUT)/s1 --seeds 4 || exit 1; done

check-s1: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s1_*.py

-include $(BE_OBJ:.o=.d)

# ---- S2: control flow in the back end (be/agx3_cf.c, structured walk in be/agx3_isel.c). Additive.
#   make s2          compile k08..k11 (hardware-precedent shapes) to $(OUT)/s2/kNN.agx3s + kNN.json
#   make s2-unproven k12 (loop in a loop: refused by default) with --unproven into $(OUT)/s2-unproven/ (interpreter experiment, flagged)
#   make check-s2    pytest tests/test_s2_*.py
S2_KERNELS := k08 k09 k10 k11

.PHONY: s2 s2-unproven check-s2
s2: $(AGX3C)
	@for k in $(S2_KERNELS); do $(AGX3C) compile $$k --out $(OUT)/s2 --seeds 4 || exit 1; done

s2-unproven: $(AGX3C)
	@$(AGX3C) compile k12 --unproven --out $(OUT)/s2-unproven --seeds 4

check-s2: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s2_*.py

# ---- S4: the register allocator (be/agx3_ra.c, tests/test_s4_*.py). Additive.
#   make s4          k01..k11 under compact / corpus / trivial -> $(OUT)/s4/<policy>/, stress kernels s01..s08 -> $(OUT)/s4/stress/
#   make check-s4    pytest tests/test_s4_*.py
#   make fuzz-s4     differential fuzz only (FROM=0 COUNT=300 SEEDS=8, report in $(OUT)/s4/fuzz/); the evaluator is the reference
#   make handover-s4 regenerate k1-ra / k2-ra under $(HANDOVER) (default ./scratch/agxgen); never writes k1 / k2
S4_KERNELS := $(S1_KERNELS) $(S2_KERNELS)
FROM ?= 0
COUNT ?= 300
SEEDS4 ?= 8
HANDOVER ?= ./scratch/agxgen

.PHONY: s4 check-s4 fuzz-s4 handover-s4
s4: $(AGX3C)
	@mkdir -p $(OUT)/s4/compact $(OUT)/s4/corpus $(OUT)/s4/trivial $(OUT)/s4/stress
	@for p in compact corpus trivial; do for k in $(S4_KERNELS); do $(AGX3C) compile $$k --ra-policy=$$p --out $(OUT)/s4/$$p --seeds 4 || exit 1; done; done
	@for k in s01 s02 s04 s05 s06 s07; do $(AGX3C) s4 $$k --out $(OUT)/s4/stress --seeds 4 || exit 1; done
	@for k in s03 s08; do $(AGX3C) s4 $$k --out $(OUT)/s4/stress; test $$? -eq 1 || exit 1; done

check-s4: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s4_*.py

fuzz-s4: $(AGX3C)
	@mkdir -p $(OUT)/s4/fuzz
	$(AGX3C) fuzz --from $(FROM) --count $(COUNT) --seeds $(SEEDS4) --out $(OUT)/s4/fuzz > $(OUT)/s4/fuzz/log.txt; echo "exit $$? (see $(OUT)/s4/fuzz/log.txt)"
	@grep -vc ": ok" $(OUT)/s4/fuzz/log.txt || true

handover-s4: $(AGX3C)
	@mkdir -p $(HANDOVER)/k1-ra $(HANDOVER)/k2-ra/unproven
	@for k in k01 k02 k03 k04 k05 k06 k07; do $(AGX3C) compile $$k --out $(HANDOVER)/k1-ra --seeds 4 || exit 1; done
	@for k in $(S2_KERNELS); do $(AGX3C) compile $$k --out $(HANDOVER)/k2-ra --seeds 4 || exit 1; done
	@$(AGX3C) compile k12 --unproven --out $(HANDOVER)/k2-ra/unproven --seeds 4

# ---- Bytes: black-box assembler pipeline (asm/, docs/BYTES.md). Additive.
#   make bytes KERNEL=k03 POLICY=trivial|compact|corpus   compile -> listing + json, bytes (bin / hex / bytes.json), interpreter check of the bytes, own-encoder comparison;
#                                                         products in $(BYTES_OUT)/<policy>/ (default ./scratch/agx3c-bb/pipeline)
#   make bytes-handover                                   X.bin / X.hex / X.bytes.json next to every hand-over listing under $(HANDOVER) (k1 k2 k1-ra k2-ra)
#   make check-bytes                                      pytest tests/test_asm_*.py (they skip when the black box is absent)
KERNEL ?= k01
POLICY ?= trivial
BYTES_OUT ?= ./scratch/agx3c-bb/pipeline

.PHONY: bytes bytes-handover check-bytes
bytes: $(AGX3C)
	@PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) python3 -m tools.agx3c.asm pipeline $(KERNEL) --policy $(POLICY) --out $(BYTES_OUT)/$(POLICY)

bytes-handover:
	@PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) AGX3C_HANDOVER=$(HANDOVER) python3 -m tools.agx3c.asm bytes

check-bytes:
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_asm_*.py

# ---- S5: memory / ABI breadth (buffers, sub-word and vector access, ids, shared memory, atomics, divide, booleans). Additive.
#   make s5            k13..k22 under the compact and trivial policies -> $(OUT)/s5/<policy>/ (k16 has no trivial allocation: 126 registers are not enough)
#   make check-s5      pytest tests/test_s5_*.py
#   make fuzz-s5       the fuzz5 corpus (FROM=0 COUNT=300 SEEDS=8 style variables as fuzz-s4; report in $(OUT)/s5/fuzz/)
#   make handover-s5   ./scratch/agxgen/k3/<policy>/: listing, json, bin, hex, bytes.json (black box) for k13..k22 under trivial and compact; k3/ README is written by hand
S5_KERNELS := k13 k14 k15 k16 k17 k18 k19 k20 k21 k22

.PHONY: s5 check-s5 fuzz-s5 handover-s5
s5: $(AGX3C)
	@for p in compact trivial; do mkdir -p $(OUT)/s5/$$p; for k in $(S5_KERNELS); do \
	  $(AGX3C) compile $$k --ra-policy=$$p --out $(OUT)/s5/$$p --seeds 4 || { [ $$p = trivial ] && [ $$k = k16 ] || exit 1; }; done; done

check-s5: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s5_*.py

fuzz-s5: $(AGX3C)
	@mkdir -p $(OUT)/s5/fuzz
	$(AGX3C) fuzz5 --from $(FROM) --count $(COUNT) --seeds $(SEEDS4) --out $(OUT)/s5/fuzz > $(OUT)/s5/fuzz/log.txt; echo "exit $$? (see $(OUT)/s5/fuzz/log.txt)"
	@grep -vc ": ok" $(OUT)/s5/fuzz/log.txt || true

handover-s5: $(AGX3C)
	@for p in trivial compact; do for k in $(S5_KERNELS); do \
	  $(MAKE) --no-print-directory bytes KERNEL=$$k POLICY=$$p BYTES_OUT=$(HANDOVER)/k3 > /dev/null || { [ $$p = trivial ] && [ $$k = k16 ] || exit 1; }; done; done

# ---- S6: spilling to the per-thread stack and kernel arguments by raw pointer-table slot (be/agx3_spill.c, tests/test_s6_*.py). Additive.
#   make s6            k23..k30 -> $(OUT)/s6/ (listing + json with frame / rawmask / raw)
#   make check-s6      pytest tests/test_s6_*.py
#   make fuzz-s6       the S4 and S5 fuzz corpora under --ra-limit=6 and =4 (FROM=0 COUNT=300 SEEDS4=8 as above; reports in $(OUT)/s6/<corpus>-l<limit>/)
#   make handover-s6   ./scratch/agxgen/k4/compact/: listing, json, bin, hex, bytes.json (black box) for k23..k28 (k29 / k30 are extra test kernels, also written); README by hand
S6_KERNELS := k23 k24 k25 k26 k27 k28 k29 k30

.PHONY: s6 check-s6 fuzz-s6 handover-s6
s6: $(AGX3C)
	@mkdir -p $(OUT)/s6
	@for k in $(S6_KERNELS); do $(AGX3C) compile $$k --out $(OUT)/s6 --seeds 4 || exit 1; done

check-s6: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s6_*.py

fuzz-s6: $(AGX3C)
	@for c in fuzz fuzz5; do for l in 6 4; do mkdir -p $(OUT)/s6/$$c-l$$l; \
	  $(AGX3C) $$c --from $(FROM) --count $(COUNT) --seeds $(SEEDS4) --ra-limit=$$l --out $(OUT)/s6/$$c-l$$l > $(OUT)/s6/$$c-l$$l/log.txt; \
	  echo "$$c --ra-limit=$$l: $$(grep -c ': ok' $(OUT)/s6/$$c-l$$l/log.txt) ok, $$(grep -vc ': ok' $(OUT)/s6/$$c-l$$l/log.txt) refused (see log.txt)"; done; done

handover-s6: $(AGX3C)
	@for k in $(S6_KERNELS); do $(MAKE) --no-print-directory bytes KERNEL=$$k POLICY=compact BYTES_OUT=$(HANDOVER)/k4 > /dev/null || exit 1; done

# ---- S7: random programs, peepholes, GLSL front end, meson, k5. Additive.
#   make check-s7     pytest tests/test_s7_*.py (300-program fuzz; `AGX3C_SLOW=1` adds the 10^4 run)
#   make fuzz-s7      python3 fuzz7.py COUNT=10000 JOBS=16 FLAGS="--peephole=all" -> $(OUT)/s7/fuzz.json
#   make handover-s7  ./scratch/agxgen/k5/ (asm/k5.py: listings, json, black-box bytes, README)
COUNT7 ?= 10000
JOBS ?= 16
FLAGS ?=

.PHONY: check-s7 fuzz-s7 handover-s7
check-s7: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_s7_*.py

fuzz-s7: $(AGX3C)
	@mkdir -p $(OUT)/s7
	PYTHONDONTWRITEBYTECODE=1 python3 $(HERE)fuzz7.py --count $(COUNT7) --jobs $(JOBS) --out $(OUT)/s7/fuzz "--flags=$(FLAGS)" --report $(OUT)/s7/fuzz.json

handover-s7: $(AGX3C)
	PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) python3 -m tools.agx3c.asm.k5

# ---- Fix pass 1: precedent database, strict compiler default, independent checker, fuzz8. Additive.
#   make check-fix1    pytest tests/test_fix1_*.py
#   make precedent-db  rebuild tests/data/precedent_db.json from the black box dis of the PASS / RETRY_PASS kernel-table kernels (asm/precedent.py)
#   make handover-k6   ./scratch/agxgen/k6/ under the strict default: listing, json, black-box bytes, X.precedent.tsv, README (asm/k6.py); never writes k1..k5
#   make fuzz-s8       the fuzz8 corpus (floats, pair / quad memory, atomics, nest-2 memory, spilling) with the unlowered-NIR reference (FROM=0 COUNT=300 SEEDS=8 as above)
.PHONY: check-fix1 precedent-db handover-k6 fuzz-s8
check-fix1: $(AGX3C) $(BIN)
	PYTHONDONTWRITEBYTECODE=1 python3 -m pytest -q $(HERE)tests/test_fix1_*.py

precedent-db:
	@PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) python3 -m tools.agx3c.asm.precedent build

handover-k6: $(AGX3C)
	PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=$(REPO) python3 -m tools.agx3c.asm.k6

fuzz-s8: $(AGX3C)
	@mkdir -p $(OUT)/s8/fuzz
	$(AGX3C) fuzz8 --from $(FROM) --count $(COUNT) --seeds $(SEEDS4) --out $(OUT)/s8/fuzz > $(OUT)/s8/fuzz/log.txt; echo "exit $$? (see $(OUT)/s8/fuzz/log.txt)"
	@grep -vc ": ok" $(OUT)/s8/fuzz/log.txt || true
