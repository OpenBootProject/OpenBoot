# agx3cov: batch coverage driver.  Needs the agx3cc build of tools/agx3c/native (same OUT).
#   make -C tools/agx3c/native OUT=$(OUT) RA_GEN=<gen> agx3cc ; make -C tools/agx3c/coverage OUT=$(OUT)
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
NAT  := $(abspath $(HERE)../native)/
OUT  ?= ./scratch/agx-cov-build/native
MESA_BUILD ?= ./scratch/agx3c-build/mesa
DXIL_BUILD ?= ./scratch/agxdxil-build/build-dxil-spirv
UMD  := $(abspath $(HERE)../../../win/gpu/agxumd)/
include $(MESA_BUILD)/agx3c_flags.mk
B := $(MESA_BUILD)/src
MESALIBS := $(B)/compiler/spirv/libvtn.a $(B)/compiler/nir/libnir.a $(B)/compiler/libcompiler.a $(B)/util/libmesa_util.a \
  $(B)/util/libmesa_util_clflush.a $(B)/util/libmesa_util_clflushopt.a $(B)/util/libmesa_util_simd.a $(B)/util/blake3/libblake3.a $(B)/c11/impl/libmesa_util_c11.a
DXLIBS := $(DXIL_BUILD)/libdxil-spirv-c-static.a $(DXIL_BUILD)/libdxil-converter.a $(DXIL_BUILD)/libspirv-module.a \
  $(DXIL_BUILD)/libdxil-utils.a $(DXIL_BUILD)/libdxil-debug.a $(DXIL_BUILD)/third_party/libglslang-spirv-builder.a $(DXIL_BUILD)/bc/libllvm-bc.a $(DXIL_BUILD)/third_party/libbc-decoder.a $(DXIL_BUILD)/third_party/libdxbc-spirv.a
$(OUT)/agx3cov: $(HERE)agx3cov.c $(UMD)agxumd_rtc.c $(UMD)agxumd_dcache.c $(OUT)/libagx3c-dxil.a
	@$(CC) -O1 -g -DAGXUMD_WITH_AGX3C -I$(NAT) -I$(NAT)../be -I$(UMD) -c $(HERE)agx3cov.c -o $(OUT)/agx3cov.o
	@$(CC) -O1 -g -DAGXUMD_WITH_AGX3C -I$(NAT) -I$(NAT)../be -I$(UMD) -DAGXUMD_RTC_COVLIST -c $(UMD)agxumd_rtc.c -o $(OUT)/agxumd_rtc.o
	@$(CC) -O1 -g -I$(UMD) -c $(UMD)agxumd_dcache.c -o $(OUT)/agxumd_dcache.o
	@g++ -o $@ $(OUT)/agx3cov.o $(OUT)/agxumd_rtc.o $(OUT)/agxumd_dcache.o -Wl,--start-group $(OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp

# byte test of the encodings the coverage pass added (needs the library objects of the native build)
ENC := $(abspath $(HERE)../../agx3enc)/
$(OUT)/test_cov_bytes: $(HERE)tests/test_cov_bytes.c $(OUT)/libagx3c-dxil.a
	@$(CC) -O1 -g -I$(NAT) -I$(NAT)../be -I$(ENC)src/port $< $(OUT)/obj/native/agx3c_emit.o $(OUT)/obj/native/agx3c_mctab.o $(OUT)/obj/native/agx3c_texenc.o $(OUT)/enc/*.o -o $@ -lm
test: $(OUT)/test_cov_bytes $(OUT)/agx3cov
	@$(OUT)/test_cov_bytes $(HERE)tests/cov_rows.tsv
