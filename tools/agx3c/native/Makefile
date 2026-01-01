# Native compile path: libagx3c.a (back end + Mesa NIR glue + typed emitter + ported encoder + drivers) and the command line tool agx3cc.
#   make -C tools/agx3c/native OUT=./scratch/agx3c-native-build/native lib        static library libagx3c.a (no DXIL front end)
#   make -C tools/agx3c/native OUT=...  agx3cc                                 agx3cc with the DXIL front end (dxil-spirv from DXIL_BUILD)
#   make -C tools/agx3c/native OUT=...  test                                   text -> bytes test (item 2)
# Needs: the Mesa build of build-mesa.sh (MESA_BUILD), for agx3cc the dxil-spirv build (DXIL_BUILD / DXIL_SRC), tools/agx3enc/data/agx3-image.bin + agx3-opprops.bin (extracted from the dylib: gen/make_image.py,
# not committed), the generated tools/agx3c/be/agx3_ra_domains.h (Makefile in tools/agx3c: build step, once).
HERE      := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
A3C       := $(abspath $(HERE)..)/
ENC       := $(abspath $(HERE)../../agx3enc)/
OUT       ?= ./scratch/agx3c-native-build/native
MESA_SRC  ?= ./scratch/mesa
MESA_BUILD?= ./scratch/agx3c-build/mesa
DXIL_SRC  ?= ./scratch/agxdxil-build/src-dxil-spirv
DXIL_BUILD?= ./scratch/agxdxil-build/build-dxil-spirv
RA_GEN    ?= ./scratch/agx3c-native-build/gen
include $(MESA_BUILD)/agx3c_flags.mk
CC ?= cc
OPT ?= -O2

BE_SRC  := $(filter-out %/agx3c_main.c %/agx3c_s4.c %/agx3c_extra.c %/agx3c_extra_cf.c %/agx3c_extra_s5.c %/agx3c_extra_s6.c,$(wildcard $(A3C)be/*.c))
NIR_SRC := $(addprefix $(A3C)nir/,agx3c_pipeline.c agx3c_lower_continue.c agx3c_lower_idiv.c agx3c_fix_bool_consts.c agx3c_lower_constarr.c agx3c_lower_typed_buf.c)
NAT_SRC := $(addprefix $(HERE),agx3c_compile.c agx3c_emit.c agx3c_post.c agx3c_init.c agx3c_mctab.c agx3c_tmpl.c agx3c_stamp.c agx3c_texenc.c)
ENC_GEN := $(wildcard $(ENC)src/port/agx3_port_[0-9]*.c) $(ENC)src/port/agx3_port_exptab.c $(ENC)src/port/agx3_port_rw.c
ENC_HW  := $(addprefix $(ENC)src/port/,agx3_port_rt.c agx3_ref.c agx3_plat.c agx3_state.c agx3_image.c)
ENC_IMG := $(OUT)/enc/agx3_image_data.c

INC := $(NIR_CFLAGS) -I$(MESA_SRC)/src/compiler/spirv -I$(MESA_BUILD)/src/compiler/spirv -I$(A3C)be -I$(A3C)kernels -I$(A3C)nir -I$(HERE) -I$(ENC)src/port -I$(RA_GEN)
CFLAGS_BE := $(INC) $(OPT) -g -ffp-contract=off -Wno-unused-parameter -DAGX3_NO_FILE_IO -DAGX3C_NATIVE_LIB
GENNO := -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-parameter -Wno-shift-count-overflow -Wno-shift-negative-value -Wno-parentheses -Wno-sign-compare -Wno-return-type -Wno-cast-function-type -Wno-deprecated-non-prototype -Wno-cast-function-type-mismatch -Wno-unknown-warning-option -Wno-unknown-pragmas -Wno-missing-field-initializers -Wno-unused-value -Wno-unused-function
CFLAGS_ENC := $(OPT) -g -std=c11 -D_GNU_SOURCE -fno-strict-aliasing -I$(ENC)src/port -DAGX3_NO_FILE_IO $(GENNO) -Wno-int-conversion -Wno-incompatible-pointer-types

BE_OBJ  := $(patsubst $(A3C)%.c,$(OUT)/obj/%.o,$(BE_SRC) $(NIR_SRC))
NAT_OBJ := $(patsubst $(HERE)%.c,$(OUT)/obj/native/%.o,$(NAT_SRC))
ENC_OBJ := $(patsubst $(ENC)src/port/%.c,$(OUT)/enc/%.o,$(ENC_GEN) $(ENC_HW)) $(OUT)/enc/agx3_image_data.o
LIB := $(OUT)/libagx3c.a

.PHONY: all lib agx3cc test clean
all: lib
lib: $(LIB)

$(OUT)/obj/%.o: $(A3C)%.c
	@mkdir -p $(dir $@)
	@echo CC $(notdir $<)
	@$(CC) $(CFLAGS_BE) -MMD -c $< -o $@
$(OUT)/obj/native/%.o: $(HERE)%.c
	@mkdir -p $(dir $@)
	@echo CC $(notdir $<)
	@$(CC) $(CFLAGS_BE) $(DEFS) -MMD -c $< -o $@
$(OUT)/obj/native/agx3c_compile.o: CFLAGS_BE += -I$(DXIL_SRC)
$(OUT)/enc/%.o: $(ENC)src/port/%.c
	@mkdir -p $(dir $@)
	@echo CC $(notdir $<)
	@$(CC) $(CFLAGS_ENC) -c $< -o $@
$(ENC_IMG): $(ENC)data/agx3-image.bin $(ENC)data/agx3-opprops.bin $(ENC)gen/image_to_c.py
	@mkdir -p $(dir $@)
	@cd $(ENC) && python3 gen/image_to_c.py $@
$(OUT)/enc/agx3_image_data.o: $(ENC_IMG)
	@echo CC agx3_image_data.c
	@$(CC) $(CFLAGS_ENC) -O1 -c $< -o $@

$(LIB): $(BE_OBJ) $(NAT_OBJ) $(ENC_OBJ)
	@rm -f $@
	@ar rcs $@ $^
	@echo AR $@

# ---- command line tool, Linux: with the DXIL front end
B := $(MESA_BUILD)/src
MESALIBS := $(B)/compiler/spirv/libvtn.a $(B)/compiler/nir/libnir.a $(B)/compiler/libcompiler.a $(B)/util/libmesa_util.a \
  $(B)/util/libmesa_util_clflush.a $(B)/util/libmesa_util_clflushopt.a $(B)/util/libmesa_util_simd.a $(B)/util/blake3/libblake3.a $(B)/c11/impl/libmesa_util_c11.a
DXLIBS := $(DXIL_BUILD)/libdxil-spirv-c-static.a $(DXIL_BUILD)/libdxil-converter.a $(DXIL_BUILD)/libspirv-module.a \
  $(DXIL_BUILD)/libdxil-utils.a $(DXIL_BUILD)/libdxil-debug.a $(DXIL_BUILD)/third_party/libglslang-spirv-builder.a $(DXIL_BUILD)/bc/libllvm-bc.a $(DXIL_BUILD)/third_party/libbc-decoder.a $(DXIL_BUILD)/third_party/libdxbc-spirv.a
$(OUT)/obj/native/agx3c_dxil.o: $(HERE)agx3c_dxil.c
	@mkdir -p $(dir $@)
	@echo CC agx3c_dxil.c
	@$(CC) $(CFLAGS_BE) -I$(DXIL_SRC) -MMD -c $< -o $@
$(OUT)/obj/native/agx3cc.o: $(HERE)agx3cc.c
	@mkdir -p $(dir $@)
	@echo CC agx3cc.c
	@$(CC) $(CFLAGS_BE) -DAGX3C_WITH_DXIL -I$(DXIL_SRC) -MMD -c $< -o $@
# the library with the front end: agx3c_compile.c recompiled with -DAGX3C_WITH_DXIL
$(OUT)/obj/native/agx3c_compile_dxil.o: $(HERE)agx3c_compile.c
	@echo CC agx3c_compile.c "(DXIL)"
	@$(CC) $(CFLAGS_BE) -DAGX3C_WITH_DXIL -I$(DXIL_SRC) -MMD -c $< -o $@
$(OUT)/libagx3c-dxil.a: $(filter-out %/agx3c_compile.o,$(BE_OBJ) $(NAT_OBJ) $(ENC_OBJ)) $(OUT)/obj/native/agx3c_compile_dxil.o $(OUT)/obj/native/agx3c_dxil.o
	@rm -f $@
	@ar rcs $@ $^
	@echo AR $@
agx3cc: $(OUT)/agx3cc
$(OUT)/agx3cc: $(OUT)/obj/native/agx3cc.o $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@echo LD $@
	@g++ -o $@ $(OUT)/obj/native/agx3cc.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp

clean:
	rm -rf $(OUT)
-include $(BE_OBJ:.o=.d) $(NAT_OBJ:.o=.d)

# thread test: N threads compile concurrently, results equal the single-threaded ones
$(OUT)/test_threads: $(HERE)tests/test_threads.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be $< -o $(OUT)/test_threads.o -c
	@g++ -o $@ $(OUT)/test_threads.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
$(OUT)/test_text_bytes: $(HERE)tests/test_text_bytes.c $(OUT)/libagx3c.a
	@$(CC) -O1 -g -I$(A3C)be -I$(HERE) -I$(ENC)src/port $< $(OUT)/obj/native/agx3c_emit.o $(OUT)/obj/native/agx3c_mctab.o $(OUT)/enc/*.o -o $@ -lm
test: $(OUT)/test_text_bytes $(OUT)/test_threads
$(OUT)/test_listing: $(HERE)tests/test_listing.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be $(NIR_CFLAGS) $< -o $(OUT)/test_listing.o -c
	@g++ -o $@ $(OUT)/test_listing.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
# peephole / allocator guards for pinned and ABI registers (CAPTURE-G-COMPILER 17.1)
$(OUT)/test_peep_pins: $(HERE)tests/test_peep_pins.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be -I$(RA_GEN) $< -o $(OUT)/test_peep_pins.o -c
	@g++ -o $@ $(OUT)/test_peep_pins.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
test_peep_pins: $(OUT)/test_peep_pins
	@$(OUT)/test_peep_pins
# P9HANG.md round 2: the sample staging / issue rules (wait pass, hoist)
$(OUT)/test_tex8: $(HERE)tests/test_tex8.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be -I$(RA_GEN) $< -o $(OUT)/test_tex8.o -c
	@g++ -o $@ $(OUT)/test_tex8.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
test_tex8: $(OUT)/test_tex8
	@$(OUT)/test_tex8
$(OUT)/test_loopstw: $(HERE)tests/test_loopstw.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be -I$(RA_GEN) $< -o $(OUT)/test_loopstw.o -c
	@g++ -o $@ $(OUT)/test_loopstw.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
test_loopstw: $(OUT)/test_loopstw
	@$(OUT)/test_loopstw
# HIRESFIX: the Apple rows of the single-result Load for state index >= 8 (LDIDXENC)
$(OUT)/test_ldidx: $(HERE)tests/test_ldidx.c $(OUT)/libagx3c-dxil.a $(MESALIBS)
	@$(CC) -O1 -g -I$(HERE) -I$(A3C)be -I$(RA_GEN) $< -o $(OUT)/test_ldidx.o -c
	@g++ -o $@ $(OUT)/test_ldidx.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
test_ldidx: $(OUT)/test_ldidx
	@cd $(A3C)../.. && $(OUT)/test_ldidx
