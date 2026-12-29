# Host tests of the agxumd portable core. One binary per group, build/test_<group> from test_<group>.c,
# the runner and SRC_<group>. `make -C tests/agxumd_host test`
U := ../../win/gpu/agxumd
CC ?= cc
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
K := ../../win/gpu/agxkmd/core
G := ../../shared/agx
F := ../agx_fakes
CFLAGS := -pthread -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(SAN) -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F)

# every test_<group>.c is a group (a new round adds its file, nothing else to edit here); the two files below need the compiler library (rtc_lib / bridge_v2 targets)
NOT_GROUPS := bridge_v2 shcache_lib
GROUPS := $(filter-out $(NOT_GROUPS),$(sort $(patsubst test_%.c,%,$(wildcard test_*.c))))
# Groups that compare against captured vendor data. The captured bytes are not part of the public tree (contributors capture their own);
# a group whose data files are absent is left out, so `make test` stays green.
need_gengap := data/gengap_l_d32_ls_ub.h data/g4a_ub.h
need_packs := data/packs_cap.h
need_capimpl3 := data/capimpl3_cap.h
need_capimpl4 := data/capimpl3_cap.h
need_capimpl5 := data/capimpl3_cap.h
CAP_SKIPPED := $(foreach g,gengap packs capimpl3 capimpl4 capimpl5,$(if $(filter-out $(wildcard $(need_$(g))),$(need_$(g))),$(g)))
GROUPS := $(filter-out $(CAP_SKIPPED),$(GROUPS))
ifneq ($(CAP_SKIPPED),)
$(info agxumd_host: SKIPPED groups that need captured data, which the public tree does not ship: $(CAP_SKIPPED) (see data/README-rtc.txt))
endif
CORE := $(U)/agxumd_cmd.c $(G)/agx_submit_abi.c $(U)/agxumd_gg.c
SRC_cmd := $(CORE)
SRC_abi := $(CORE)
SRC_s1w1 := $(CORE)
SRC_shader := $(U)/agxumd_shader.c
SRC_kmt := $(CORE) $(U)/agxumd_kmt_fake.c
SRC_kwait :=
SRC_logbuf :=
SRC_skip := $(U)/agxumd_skip.c
# gen: the template instantiator + the core replay code linked UNCHANGED (agxumd_core_stub.c satisfies the one symbol it references and the UMD never calls)
SRC_gen := $(CORE) $(U)/agxumd_kmt_fake.c $(U)/agxumd_gen.c $(G)/agx_render_replay.c $(U)/agxumd_core_stub.c

# front: the portable DDI layer (agxumd_front.c) over the generator and the kmt fake
SRC_front := $(SRC_gen) $(U)/agxumd_cdisp.c $(U)/agxumd_cfront.c $(U)/agxumd_cs.c $(U)/agxumd_rtc.c $(U)/agxumd_dcache.c $(U)/agxumd_pipe.c $(U)/agxumd_bind.c $(U)/agxumd_front.c $(U)/agxumd_d3d11.c $(U)/agxumd_scene.c $(U)/agxumd_shader.c $(U)/agxumd_dxbc.c $(U)/agxumd_gen1.c $(U)/agxumd_progpack.c $(U)/agxumd_props.c $(U)/agxumd_video.c $(U)/agxumd_fmt.c $(U)/agxumd_layout.c $(U)/agxumd_skip.c $(U)/agxumd_msaa.c $(U)/agxumd_fmt_hw.c $(U)/agxumd_texdesc.c $(U)/agxumd_smpdesc.c $(G)/agx_fbc.c

SRC_depthrb := $(SRC_front)
SRC_gen1 := $(SRC_front) bridge_emit.c parity.c scene_drive.c rpl2bridge.c $(U)/agxumd_scene_json.c
SRC_vsfix := $(filter-out $(U)/agxumd_gen1.c,$(SRC_gen1))
SRC_ibva := $(SRC_vsfix)
SRC_pvas :=
SRC_pipe := $(SRC_gen1)
SRC_alpha2draw := $(SRC_gen1)
SRC_linrt := $(SRC_gen1)
SRC_loadsrgb := $(SRC_gen1)
SRC_rtsize := $(SRC_front) $(K)/agx_m2.c
SRC_fmt := $(SRC_front)
SRC_layout := $(SRC_front)
SRC_fmt_hw := $(SRC_front)
SRC_red := $(SRC_front)
SRC_texdesc := $(SRC_front)
SRC_rtview := $(SRC_front)
SRC_smpdesc := $(U)/agxumd_smpdesc.c
SRC_tile := $(U)/agxumd_layout.c $(U)/agxumd_fmt.c
SRC_gg := $(U)/agxumd_gg.c
SRC_psinarr := $(U)/agxumd_dxbc.c
SRC_devlane :=
SRC_prerast := $(U)/agxumd_prerast.c
SRC_gg3z := $(SRC_gen1)
SRC_gengap := $(SRC_gen1)
SRC_huddepth := $(SRC_gen1)
SRC_packs := $(SRC_gen1)
SRC_capimpl3 := $(SRC_gen1)
SRC_g7implb2 := $(SRC_gen1)
SRC_capimpl4 := $(SRC_gen1)
SRC_capimpl5 := $(SRC_gen1)
SRC_gg3b := $(SRC_gen1)
SRC_gg4u := $(SRC_gen1)
SRC_cfix := $(SRC_front) $(U)/agxumd_prerast.c $(U)/agxumd_shader.c
SRC_geo4 := $(SRC_gen1)
SRC_zonly := $(SRC_front) bridge_emit.c
SRC_props := $(U)/agxumd_props.c
SRC_m2 := $(SRC_front) $(U)/agxumd_m2.c $(U)/agxumd_m2_pack_stub.c $(K)/agx_m2.c
SRC_rtc := $(SRC_front) $(U)/agxumd_m2.c $(U)/agxumd_m2_pack_stub.c
SRC_dcache := $(SRC_rtc)
SRC_progpack := $(U)/agxumd_progpack.c $(U)/agxumd_props.c $(G)/agx_render_replay.c $(U)/agxumd_core_stub.c
SRC_pack :=
SRC_scene := $(SRC_front)
SRC_cdisp := $(SRC_front)
SRC_ledger := $(SRC_front)   # NATIVE-PERF S0: the UMD perf ledger and its LAT3 coupling
SRC_d3d11 := $(SRC_front)
SRC_video := $(SRC_front)
SRC_ddi2 := $(SRC_front)
SRC_d3d11native := $(SRC_front) $(U)/agxumd_d3d11dev.c
# the D3D11 UMD portable half, all four task files linked for real (res: T1, ctx: T2, state: T3, dxgi: T4); no stand-ins
SRC_d11 := $(SRC_front) $(U)/agxumd_d3d11dev.c $(U)/agxumd_d11res.c $(U)/agxumd_d11ctx.c $(U)/agxumd_d11state.c $(U)/agxumd_prerast.c $(U)/agxumd_d11dxgi.c
SRC_d3d11res := $(SRC_d11)
SRC_msaa := $(SRC_d11) bridge_emit.c
SRC_fmtaudit := $(SRC_d11)
SRC_copyfmt := $(SRC_d11)
SRC_yuy2fmt := $(SRC_d11)
SRC_d3d11hazard := $(SRC_d11)
SRC_d3d11state := $(SRC_d11)
SRC_depthsrv := $(SRC_d11)
SRC_zval := $(SRC_d11) bridge_emit.c
SRC_d3d11dwm := $(SRC_d11)
SRC_d3d11dxgi := $(SRC_d11)
SRC_d3d11defstate := $(SRC_d11)
SRC_dwmset := $(SRC_rtc)
# vdec (AVD-WDDM.md B2): the H.264 fp port + the DXVA decode layer, against h264_fp.py through tools/avd/dxva_pack.py (`make vdecdata`)
SRC_vdec := $(U)/agxumd_avd_h264.c $(U)/agxumd_vdec.c
# avd_hevc: the HEVC fp translator against hevc_fp.py through tools/avd/hevc_dxva.py (`make hevcdata`)
SRC_avd_hevc := $(U)/agxumd_avd_hevc.c
# vdec11 (AVDDDI): the D3D11 decoder core (agxumd_vdec11.c) on the fake kmt + the decoder NV12 array of agxumd_d11res.c; both data sets of vdec / avd_hevc
SRC_vdec11 := $(SRC_d11) $(U)/agxumd_avd_h264.c $(U)/agxumd_vdec.c $(U)/agxumd_avd_hevc.c $(U)/agxumd_vdec11.c

SRC_bridge_tri := $(SRC_front) bridge_emit.c
SRC_parity := $(SRC_front) bridge_emit.c parity.c scene_drive.c rpl2bridge.c $(U)/agxumd_scene_json.c
SRC_bridge_dxil := $(SRC_front) bridge_emit.c

# rpl2bridge: an existing replay set -> bridge container (rpl2bridge.[ch]); the tool links the core's replay loader / relocator unchanged and the UMD's ABI builder / validator
SRC_rpl2bridge := $(G)/agx_submit_abi.c $(G)/agx_render_replay.c $(U)/agxumd_core_stub.c rpl2bridge.c

# `make -C tests/agxumd_host bridge2 BRIDGE2_DIR=<dir>`: the containers ub_tri1 (growth: gen_geo100k, the twin of set 78) and ub_tri2 (partial renders / policy growth: set 343, rb_geo_1m_256),
# with their sidecars (.crc, .exp). Outputs stay outside the repository.
BRIDGE2_DIR ?= ./scratch/agxkmd-night-build/bridge2
SET_RB ?= ./scratch/agxgen/rb
SET_M3A ?= ./scratch/agxgen/m3a
.PHONY: bridge2
bridge2: build/rpl2bridge
	mkdir -p $(BRIDGE2_DIR)
	build/rpl2bridge $(SET_M3A)/gen_geo100k.rpl $(BRIDGE2_DIR) ub_tri1
	build/rpl2bridge $(SET_RB)/rb_geo_1m_256.rpl $(BRIDGE2_DIR) ub_tri2
	@ls -l $(BRIDGE2_DIR)

build/rpl2bridge: r2b_main.c rpl2bridge.c rpl2bridge.h $(SRC_rpl2bridge) $(G)/agx_submit_abi.h $(G)/agx_user_block.h $(G)/agx_user_seen.h | build
	$(CC) $(CFLAGS) -o $@ r2b_main.c $(SRC_rpl2bridge)

# `make bridge BRIDGE_DIR=<dir>`: run the host triangle and write the bridge container, its .crc sidecar and the expected-pixel files there
# (ub_tri0.rpl .crc .exp .rgba .mask; default build/bridge, which is ignored by git)
BRIDGE_DIR ?= build/bridge
.PHONY: bridge
bridge: build/test_bridge_tri shcache
	mkdir -p $(BRIDGE_DIR)
	AGXUMD_BRIDGE_OUT=$(BRIDGE_DIR) build/test_bridge_tri bridge_triangle_host_to_container
	@ls -l $(BRIDGE_DIR)

# `make bridge_v1 BRIDGE_DIR=<dir>`: the containers ub_tri4 (s3_two_tris_own), ub_tri5 (s3_idx16_own), ub_tri6 (s3_depth_a_own), ub_tri7 (s3_tex_own) = ids 504..507 of the monitor's table, built from the
# front capture through generator v1 (agx_front_execute with the program packs of ./scratch/agxgen/s3/packs) after the parity gate passed for each, with .crc and the set's .exp .rgba .mask.
# Needs python3, the agxgen worktree (AGXGEN_DIR) and the batch directory (AGXUMD_BATCH_DIR); absent = the test SKIPs visibly and nothing is written.
.PHONY: bridge_v1
bridge_v1: build/test_gen1
	mkdir -p $(BRIDGE_DIR)
	AGXUMD_BRIDGE_V1_OUT=$(BRIDGE_DIR) build/test_gen1 bridge_v1_writes_the_containers_of_the_four_rungs
	@ls -l $(BRIDGE_DIR)

# `make bridge_dxil BRIDGE_DIR=<dir>`: the same scene with REAL DXIL containers (dxc output) as the shader bytes of CreateVertexShader / CreatePixelShader -> ub_tri3 (id 503).
# The tools live in ./scratch/agxdxil-build (tools/agxdxil/fetch_build.sh, dxil2rec.py); absent tools = no cache = the tests SKIP visibly.  ub_tri3.rpl is compared with ub_tri0.rpl.
AGXDXIL_DIR ?= ./scratch/agxdxil-build/out
.PHONY: dxilcache bridge_dxil
dxilcache: | build
	@if [ -r $(AGXDXIL_DIR)/tri_vs.dxil ] && [ -r $(AGXDXIL_DIR)/tri_ps.dxil ] && [ -r $(AGXDXIL_DIR)/rec/tri_vs.vs.rec.bin ] && [ -r $(AGXDXIL_DIR)/rec/tri_ps.fs.rec.bin ]; then \
	  python3 -I ../../tools/agxdxil/dxil_cache.py build/shcache_tri3.bin --out-dir $(AGXDXIL_DIR); \
	else rm -f build/shcache_tri3.bin; echo "dxilcache: $(AGXDXIL_DIR)/{tri_vs.dxil,tri_ps.dxil,rec/*} not readable: no DXIL cache, the bridge_dxil tests will SKIP (python3 -I ../../tools/agxdxil/dxil2rec.py)"; fi
bridge_dxil: build/test_bridge_dxil dxilcache
	mkdir -p $(BRIDGE_DIR)
	AGXUMD_BRIDGE_OUT=$(BRIDGE_DIR) AGXDXIL_DIR=$(AGXDXIL_DIR) build/test_bridge_dxil bridge_dxil_both_real_dxil_host_to_container
	@ls -l $(BRIDGE_DIR)
	@if [ -r $(BRIDGE_DIR)/ub_tri0.rpl ] && [ -r $(BRIDGE_DIR)/ub_tri3.rpl ]; then cmp $(BRIDGE_DIR)/ub_tri0.rpl $(BRIDGE_DIR)/ub_tri3.rpl && echo "ub_tri3.rpl is byte-identical to ub_tri0.rpl"; fi

.SECONDEXPANSION:
# the speed gate of the CPU tiler: -O2, no sanitizer, asserts a 2048x2048 RGBA8 store / load under 50 ms
.PHONY: tile_perf
tile_perf: | build
	$(CC) -pthread -std=gnu11 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow -DAGX_TILE_PERF -I$(U) -I. -o build/test_tile_perf test_tile.c agx_test_main.c $(SRC_tile)
	build/test_tile_perf tile_2048x2048_rgba8_speed
.PHONY: all test clean
all: $(addprefix build/test_,$(GROUPS))

# the shader cache of the first-triangle pair: filled offline from our compiler's records; absent data = no cache = the tests that need it SKIP
SHC_SRC ?= ./scratch/agx3c-build/s2
.PHONY: shcache
shcache: | build
	@if [ -r $(SHC_SRC)/pair_vs.vs.rec.bin ] && [ -r $(SHC_SRC)/pair_fs.fs.rec.bin ]; then \
	  python3 -I tools/agxumd_shcache.py build build/shcache_tri.bin --vs data/bridge_tri.vs.hlsl=$(SHC_SRC)/pair_vs.vs.rec.bin --ps data/bridge_tri.ps.hlsl=$(SHC_SRC)/pair_fs.fs.rec.bin; \
	else rm -f build/shcache_tri.bin; echo "shcache: $(SHC_SRC)/pair_vs.vs.rec.bin / pair_fs.fs.rec.bin not readable: no cache built, the tests that need it will SKIP"; fi

# the recorded DXVA buffers + h264_fp.py fps of the B2 oracle (dxva_pack.py checks h264_fp against the A4-002 hardware jobs when A4_DIR is readable)
A4_DIR ?= ./scratch/h-artifacts/m2/avd-a4-002
VDEC_DIR ?= build/vdec
.PHONY: vdecdata
vdecdata: | build
	@mkdir -p $(VDEC_DIR)
	@a4() { if [ -r $(A4_DIR)/$$1/f000/fp.bin ]; then echo --a4job $(A4_DIR)/$$1; fi; }; \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA2_SVA_B.264 $(VDEC_DIR)/caba2 $$(a4 job-p17) && \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA3_SVA_B.264 $(VDEC_DIR)/caba3 $$(a4 job-b33) && \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA1_Sony_D.jsv $(VDEC_DIR)/caba1d && \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA1_SVA_B.264 $(VDEC_DIR)/caba1 && \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA2_Sony_E.jsv $(VDEC_DIR)/caba2e && \
	 python3 -I tools/avd/dxva_pack.py data/avd/CABA3_Sony_C.jsv $(VDEC_DIR)/caba3c && \
	 for s in mods cavlc slices; do python3 -I tools/avd/dxva_pack.py - $(VDEC_DIR)/$$s --synth $$s || exit 1; done

# the DXVA HEVC buffers + hevc_fp.py fps / patch lists of the HEVC oracle. The streams are data/hevc/*.hevc (made by tools/avd/hevc_mkstreams*.py, which need PyAV);
# the emitter itself needs only python3
HEVC_PY ?= $(firstword $(wildcard ./scratch/avd-venv/bin/python) python3)
HEVC_DIR ?= build/hevc
.PHONY: hevcdata
hevcdata: | build
	@mkdir -p $(HEVC_DIR)
	@for s in data/hevc/*.hevc; do $(HEVC_PY) -I tools/avd/hevc_dxva.py $$s $(HEVC_DIR)/$$(basename $$s .hevc).frames > /dev/null || echo "hevcdata: $$s failed: test_avd_hevc will fail or SKIP"; done; ls $(HEVC_DIR)/*.frames | wc -l

test: all shcache dxilcache vdecdata hevcdata
	@set -e; for g in $(GROUPS); do build/test_$$g; done
	@bash ./check_perf5_switches.sh
	@bash ./check_portable_core.sh
	@bash ./check_ddi_tables.sh
	@bash ./check_build_script.sh
	@bash ./check_user_block_table.sh
	@bash ./check_user_block_seen.sh
	@bash ./check_gen_headers.sh
	@bash ./check_s3_scene_data.sh
	@bash ./check_inf_variant.sh
	@bash ./check_agx3c_headers.sh
	@bash ./check_gg_bits.sh
	@bash ./check_ps_cbv_compile.sh
	@bash ./check_fcanon_compile.sh
	@bash ./check_avd_abi_copy.sh

# Every source is compiled ONCE to build/obj/<name>.o (same flags for every group) and each group links its objects; header changes are tracked by -MMD depfiles.
# The old way compiled all sources of a group again in one cc call (64 groups, 1076 s of compiler time in sum; GATEFAST.md).
OBJ = build/obj/$(subst /,_,$(subst ../,,$(1:.c=.o)))
ALLSRC := agx_test_main.c $(sort $(foreach g,$(GROUPS),test_$(g).c $(SRC_$(g))))
build/test_%: build/obj/test_%.o build/obj/agx_test_main.o $$(foreach s,$$(SRC_$$*),$$(call OBJ,$$(s)))
	$(CC) $(CFLAGS) -o $@ $^
define OBJRULE
$(call OBJ,$(1)): $(1) | build/obj
	$$(CC) $$(CFLAGS) -MMD -MP -c -o $$@ $(1)
endef
$(foreach s,$(ALLSRC),$(eval $(call OBJRULE,$(s))))
-include $(wildcard build/obj/*.d)

build/obj:
	mkdir -p build/obj

build:
	mkdir -p build

clean:
	rm -rf build

# `make -C tests/agxumd_host rtc_lib`: the rtc group WITH the compiler library (libagx3c-dxil.a of the compiler repository built by tools/agx3c/native/Makefile, plus the Mesa NIR and dxil-spirv
# libraries it needs).  AGX3C_OUT = its OUT directory, MESA_BUILD / DXIL_BUILD as in that Makefile.  Not part of `make test`: the library is a build input outside this repository.
AGX3C_OUT ?= ./scratch/agxumd-m2c-build/agx3c
MESA_BUILD ?= ./scratch/agx3c-build/mesa
DXIL_BUILD ?= ./scratch/agxdxil-build/build-dxil-spirv
MB := $(MESA_BUILD)/src
MESALIBS := $(MB)/compiler/spirv/libvtn.a $(MB)/compiler/nir/libnir.a $(MB)/compiler/libcompiler.a $(MB)/util/libmesa_util.a $(MB)/util/libmesa_util_clflush.a $(MB)/util/libmesa_util_clflushopt.a \
  $(MB)/util/libmesa_util_simd.a $(MB)/util/blake3/libblake3.a $(MB)/c11/impl/libmesa_util_c11.a
DXLIBS := $(DXIL_BUILD)/libdxil-spirv-c-static.a $(DXIL_BUILD)/libdxil-converter.a $(DXIL_BUILD)/libspirv-module.a $(DXIL_BUILD)/libdxil-utils.a $(DXIL_BUILD)/libdxil-debug.a \
  $(DXIL_BUILD)/third_party/libglslang-spirv-builder.a $(DXIL_BUILD)/bc/libllvm-bc.a $(DXIL_BUILD)/third_party/libbc-decoder.a $(DXIL_BUILD)/third_party/libdxbc-spirv.a
RTC_SAN ?=      # no ASan: the encoder maps its table image at fixed addresses (0x2_2xxx_xxxx) that ASan keeps for its shadow memory
.PHONY: rtc_lib
rtc_lib: | build
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c test_rtc.c -o build/test_rtc_lib.o
	for f in $(SRC_rtc) agx_test_main.c; do $(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c $$f -o build/rtclib_$$(basename $$f .c).o || exit 1; done
	g++ $(RTC_SAN) -o build/test_rtc_lib build/test_rtc_lib.o build/rtclib_*.o -Wl,--start-group $(AGX3C_OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
	build/test_rtc_lib

# `make -C tests/agxumd_host shcache_lib AGX3C_OUT=<dir of libagx3c-dxil.a>`: SHADERCACHE (test_shcache_lib.c): disk-cache hits byte-identical to fresh compiles over the shader corpus, cold / warm times
.PHONY: shcache_lib
shcache_lib: | build
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c test_shcache_lib.c -o build/test_shcache_lib.o
	for f in $(SRC_rtc) agx_test_main.c; do $(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c $$f -o build/rtclib_$$(basename $$f .c).o || exit 1; done
	g++ $(RTC_SAN) -o build/test_shcache_lib build/test_shcache_lib.o build/rtclib_*.o -Wl,--start-group $(AGX3C_OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
	build/test_shcache_lib

# `make -C tests/agxumd_host dwmset_lib AGX3C_OUT=<dir of libagx3c-dxil.a>`: test_dwmset.c (DWM's real shader set in one list) with the compiler library; without it `make test` runs it and it SKIPs
.PHONY: dwmset_lib
dwmset_lib: | build
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c test_dwmset.c -o build/test_dwmset_lib.o
	for f in $(SRC_rtc) agx_test_main.c; do $(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c $$f -o build/rtclib_$$(basename $$f .c).o || exit 1; done
	g++ $(RTC_SAN) -o build/test_dwmset_lib build/test_dwmset_lib.o build/rtclib_*.o -Wl,--start-group $(AGX3C_OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
	build/test_dwmset_lib

# `make -C tests/agxumd_host bridge_v2 AGX3C_OUT=<dir of libagx3c-dxil.a> BRIDGE_V2_DIR=<dir>`: the bridge containers ub_v2_0 .. ub_v2_3 of generator v2 (test_bridge_v2.c, REAL compiler, see its header):
# .rpl + .crc in BRIDGE_V2_DIR; tools/bridge_v2_exp.py writes the expected-pixel files next to them.  Not part of `make test`: the compiler library is a build input outside this repository.
BRIDGE_V2_DIR ?= build/bridge-v2
SRC_bridge_v2 := $(SRC_rtc) bridge_emit.c
.PHONY: bridge_v2
bridge_v2: | build
	mkdir -p $(BRIDGE_V2_DIR)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c test_bridge_v2.c -o build/test_bridge_v2.o
	for f in $(SRC_bridge_v2) agx_test_main.c; do $(CC) -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wshadow $(RTC_SAN) -DAGXUMD_WITH_AGX3C -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -c $$f -o build/b2lib_$$(basename $$f .c).o || exit 1; done
	g++ $(RTC_SAN) -o build/test_bridge_v2 build/test_bridge_v2.o build/b2lib_*.o -Wl,--start-group $(AGX3C_OUT)/libagx3c-dxil.a $(DXLIBS) $(MESALIBS) $(DXIL_BUILD)/third_party/SPIRV-Tools/source/libSPIRV-Tools.a -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
	AGXUMD_BRIDGE_V2_OUT=$(BRIDGE_V2_DIR) build/test_bridge_v2
	@ls -l $(BRIDGE_V2_DIR)

# `make -C tests/agxumd_host gg1_shapes`: regenerates build/gg1_shapes.tsv from the CURRENT code (the checked-in data/gg1_shapes.tsv came from r176; with GG1_NEW the rows of memory-only shapes are skipped, so `diff` against it must be empty)
.PHONY: gg1_shapes
gg1_shapes: | build
	$(CC) -pthread -std=gnu11 -O1 -w -DGG1_NEW -I$(U) -I$(U)/third_party/agx3c -I$(U)/gen -I$(K) -I$(G) -I. -I$(F) -o build/gg1_shapes_gen tools/gg1_shapes_gen.c $(SRC_d11)
	build/gg1_shapes_gen > build/gg1_shapes.tsv
