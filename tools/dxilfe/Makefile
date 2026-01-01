# Host (Linux) build of the dxilfe prototype from source trees.  Needs:
#   DXIL_SRC   dxil-spirv source tree (MIT)       default ./scratch/agxdxil-build/src-dxil-spirv  (34f0ff84)
#   DXIL_BUILD its CMake build (libdxil-spirv-c-static.a, libdxil-converter.a, libspirv-module.a, ...)
#   MESA_BUILD  out-of-tree Mesa build from tools/agx3c/build-mesa.sh  (Mesa 4b2e064a, libnir/libvtn)
DXIL_SRC   ?= ./scratch/agxdxil-build/src-dxil-spirv
DXIL_BUILD ?= ./scratch/agxdxil-build/build-dxil-spirv
MESA_SRC   ?= ./scratch/mesa
MESA_BUILD ?= ./scratch/agx3c-build/mesa
OUT        ?= ./scratch/dxil-fe-wt/build
include $(MESA_BUILD)/agx3c_flags.mk
B := $(MESA_BUILD)/src
MESALIBS := $(B)/compiler/spirv/libvtn.a $(B)/compiler/nir/libnir.a $(B)/compiler/libcompiler.a $(B)/util/libmesa_util.a \
  $(B)/util/libmesa_util_clflush.a $(B)/util/libmesa_util_clflushopt.a $(B)/util/libmesa_util_simd.a \
  $(B)/util/blake3/libblake3.a $(B)/c11/impl/libmesa_util_c11.a
DXLIBS := $(DXIL_BUILD)/libdxil-spirv-c-static.a $(DXIL_BUILD)/libdxil-converter.a $(DXIL_BUILD)/libspirv-module.a \
  $(DXIL_BUILD)/libdxil-utils.a $(DXIL_BUILD)/libdxil-debug.a $(DXIL_BUILD)/third_party/libglslang-spirv-builder.a $(DXIL_BUILD)/bc/libllvm-bc.a $(DXIL_BUILD)/third_party/libbc-decoder.a $(DXIL_BUILD)/third_party/libdxbc-spirv.a
$(OUT)/dxilfe: dxilfe.c
	@mkdir -p $(OUT)
	@$(CC) $(NIR_CFLAGS) -I$(DXIL_SRC) -I$(MESA_SRC)/src/compiler/spirv -I$(MESA_BUILD)/src/compiler/spirv -c dxilfe.c -o $(OUT)/dxilfe.o
	g++ $(OUT)/dxilfe.o -o $@ -Wl,--start-group $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp

# dxilfe-be: the same chain plus the agx3c back end (tools/agx3c/be of a development stream, built objects in AGX3C_OBJ)
AGX3C_SRC ?= ~/the generator tree/tools/agx3c
AGX3C_OBJ ?= ./scratch/agx3c-build/agx3c/obj
$(OUT)/dxilfe-be: dxilfe.c
	@mkdir -p $(OUT)
	@$(CC) $(NIR_CFLAGS) -DDXILFE_BACKEND -I$(AGX3C_SRC)/be -I$(AGX3C_SRC)/kernels -I$(DXIL_SRC) -I$(MESA_SRC)/src/compiler/spirv -I$(MESA_BUILD)/src/compiler/spirv -c dxilfe.c -o $(OUT)/dxilfe-be.o
	g++ $(OUT)/dxilfe-be.o $(filter-out %/agx3c_main.o %/agx3c_s4.o,$(wildcard $(AGX3C_OBJ)/be/*.o)) $(AGX3C_OBJ)/nir/agx3c_pipeline.o $(AGX3C_OBJ)/nir/agx3c_lower_idiv.o $(AGX3C_OBJ)/nir/agx3c_fix_bool_consts.o $(AGX3C_OBJ)/nir/agx3c_lower_continue.o -o $@ -Wl,--start-group $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
