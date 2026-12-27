# Host tests of the agxkmd core. One binary per group: build/test_<group> from
# test_<group>.c, the runner and SRC_<group>. A task that adds a group appends it
# to GROUPS and defines SRC_<group>.
D := ../../win/gpu/agxkmd/core

CC := clang
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -pthread -I$(D) -I. -Ishim -DAGX_CORE_DIR='"$(D)"' -DAGX_HOST_TEST

# every test_<group>.c is a group (a new round adds its file and its SRC_<group> line; no list to edit)
GROUPS := $(sort $(patsubst test_%.c,%,$(wildcard test_*.c)))
SRC_fake_os := fake_os.c
# avd (AVD-WDDM.md B1): the pure half of node 1 (win/gpu/agxkmd/avd/agx_avd.c); `make avdcore` runs the moved avdkmd core suite (win/gpu/agxkmd/avd/test, fake M3)
AVDC := $(D)/../avd/core
SRC_avd := $(D)/../avd/agx_avd.c $(D)/../avd/agx_avd_mirror.c $(D)/../avd/agx_avd_vmfind.c $(D)/agx_m2.c $(AVDC)/avd_dart.c $(AVDC)/avd_dec.c $(AVDC)/avd_core.c $(AVDC)/avd_power.c $(AVDC)/avd_fw.c $(AVDC)/avd_mbox.c $(AVDC)/avd_tunables.c $(AVDC)/avd_vp9.c $(AVDC)/avd_vp9_tables.c $(AVDC)/avd_av1.c
build/test_avd: CFLAGS += -DAVD_HOST=1
SRC_uat := $(D)/agx_uat.c fake_os.c fake_uat_walk.c
SRC_gpuva := $(D)/agx_gpuva.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c
SRC_ptxlat := $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c $(D)/agx_m2.c
SRC_m2 := $(D)/agx_m2.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c
SRC_mmmodel := $(D)/agx_mmmodel.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c $(D)/agx_m2.c
SRC_npslazy := $(D)/agx_m2.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c
SRC_segdesc := $(D)/agx_segdesc.c
SRC_rtkit := $(D)/agx_rtkit.c $(D)/agx_mm.c $(D)/agx_asc_mbox.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c
SRC_fwinit := $(D)/agx_fwinit.c $(D)/agx_uat.c $(D)/agx_rtkit.c $(D)/agx_asc_mbox.c $(D)/agx_mm.c fake_os.c
SRC_chan := $(D)/agx_chan.c $(D)/agx_mm.c $(D)/agx_irq.c $(D)/agx_rtkit.c $(D)/agx_asc_mbox.c $(D)/agx_uat.c $(D)/agx_fwinit.c $(D)/agx_fwring.c fake_os.c fake_uat_walk.c fake_fw.c
SRC_ktab := $(SRC_chan)
SRC_cs_umd := $(SRC_chan) $(D)/../../agxumd/agxumd_cs.c
# gpu: the service and wait loops of core/agx_gpu.c (S4 of the driver-night refactor)
SRC_gpu = $(SRC_bringup) $(D)/agx_gpu.c $(D)/agx_perfmon.c $(D)/agx_gpu_render.c $(D)/agx_kicklat.c $(D)/agx_render.c $(D)/agx_render_replay.c $(D)/agx_render_clear.c $(D)/agx_fbc.c $(D)/agx_fbc_rt.c
# light: the first-light sequence of a kernel driver (core/agx_gpu_light.c, S13a) over the scripted firmware
SRC_light = $(SRC_gpu) $(D)/agx_gpu_light.c $(D)/agx_gpu_job.c $(D)/agx_crash.c $(D)/agx_gpu_submit.c $(D)/../../agxumd/agx_submit_abi.c $(D)/agx_rndjob.c $(D)/agx_fbc_view.c $(D)/agx_m2.c $(D)/agx_attach.c $(D)/agx_attach_rctx.c
# irqg: the interrupt counters / storm guard (core/agx_irqg.c) and the compact resource-list records (core/agx_crs.c) of agxsys interrupt mode
SRC_irqg := $(D)/agx_irqg.c $(D)/agx_crs.c fake_os.c
# rndjob: the render job of agxsys from files (core/agx_rndjob.c): the pure checks and the verdict; the run over the scripted firmware is in test_light.c
SRC_rndjob = $(SRC_light)
# crash: the pure crash log parser (core/agx_crash.c, S12)
SRC_crash := $(D)/agx_crash.c
# job: the DVFS guard and the wake reset of core/agx_gpu_job.c (S10) over a bare device with scripted power / config blocks
SRC_job = $(SRC_gpu) $(D)/agx_gpu_job.c $(D)/agx_crash.c
SRC_gpufloor = $(SRC_job) $(D)/agx_knob.c
SRC_burstfloor = $(SRC_gpufloor)
SRC_render := $(SRC_chan) $(D)/agx_render.c $(D)/agx_render_replay.c $(D)/agx_render_clear.c $(D)/agx_fbc.c $(D)/agx_fbc_rt.c
build/test_ktab: CFLAGS += -Wno-unused-command-line-argument -Wl,--no-as-needed -lm
SRC_power := $(D)/agx_power.c $(D)/agx_fwinit.c fake_os.c
SRC_handoff := $(D)/agx_handoff.c fake_os.c
SRC_bringup := $(D)/agx_bringup.c $(D)/agx_mm.c $(D)/agx_probe.c $(D)/agx_power.c $(D)/agx_uat.c $(D)/agx_fwinit.c $(D)/agx_handoff.c $(D)/agx_logbuf.c $(D)/agx_chan.c $(D)/agx_irq.c $(D)/agx_rtkit.c $(D)/agx_asc_mbox.c $(D)/agx_submit.c $(D)/agx_fwring.c fake_os.c fake_uat_walk.c fake_fw.c
SRC_regs := $(D)/agx_asc_mbox.c fake_os.c
SRC_probe := $(D)/agx_probe.c fake_os.c
SRC_fb := $(D)/agx_fb.c
SRC_mm := $(D)/agx_mm.c $(D)/agx_uat.c fake_uat_walk.c fake_os.c
SRC_fwring := $(D)/agx_fwring.c $(D)/agx_fwinit.c $(D)/agx_irq.c fake_os.c
SRC_glue :=
SRC_dsm := $(D)/agx_dsm.c fake_os.c
SRC_submit := $(D)/agx_submit.c $(D)/agx_mm.c $(D)/agx_chan.c $(D)/agx_fwinit.c $(D)/agx_fwring.c $(D)/agx_irq.c $(D)/agx_rtkit.c $(D)/agx_asc_mbox.c $(D)/agx_uat.c fake_os.c
# meas: the measured a-pwr-1 words (meas_a_pwr_1.h) through the decoders and preconditions of the ladder (task A10-MEAS)
SRC_meas := $(SRC_bringup)
# ddi_stubs: text guards of the S1-H2-INIT4 dxgkrnl required-DDI fills in wddm/agx_wddm.c (no core objects)
SRC_ddi_stubs :=
# log_mirror: the bounded guest-RAM agx_log mirror (core/agx_logbuf.c) and its handoff+0x10 publication
SRC_log_mirror := $(D)/agx_logbuf.c $(D)/agx_handoff.c fake_os.c
SRC_pcr := $(D)/agx_pcr.c
# diag: the firmware-side hang diagnostics report (core/agx_gpudiag.c) over a scripted device (core/agx_gpu.c for the recovery words and the power gate)
SRC_diag = $(SRC_job) $(D)/agx_gpudiag.c $(D)/agx_gpudiag_job.c $(D)/agx_diag_fmt.c $(D)/agx_churn.c
SRC_poolrec := $(D)/agx_poolrec.c
# disp (DISPLAY.md stage 2A): timing, EDID (against openboot/src/edid.c, the GOP's), scan-out plan / copy / decode, scan line
SRC_disp := $(D)/agx_disp.c $(D)/agx_fbc.c ../../openboot/src/edid.c
SRC_regq :=
# dflip (DISPLAY.md 10, 068; 075): the flip service ABI, the flip-buffer ring (damage per buffer, scan hold), the pacing histograms and the vsync tick grid, latency, period, checkerboard
SRC_dflip := $(D)/agx_dflip.c $(D)/agx_fb.c
# dcur (DISPLAY.md 10.15, 076): the hardware pointer of the display-only path (shape forms, drawing, composite frames through the ring) and the vsync tick phase
SRC_dcur := $(D)/agx_dcur.c $(D)/agx_dflip.c $(D)/agx_fb.c
# fflip (DISPLAY.md 12, 084): the full-path flip machine (DisplayMode 3) against a fake EL2 flip service and a fake dxgkrnl flip queue
SRC_fflip := $(D)/agx_fflip.c $(D)/agx_dflip.c $(D)/agx_fb.c
# xdisp (W3 B2): the external displays of the full display path (connect / mode filter / SET_MODE rules / EDID / slot plan / VidPN path), pure
SRC_xdisp := $(D)/agx_xdisp.c $(D)/agx_dflip.c $(D)/agx_fb.c
# dmiss (DISPLAY.md 17, 119): the DisplayMode 2 miss counters (empty ticks, count slips, coalesced frames by reason, the gone cadence) and the source row band
SRC_dmiss := $(D)/agx_dmiss.c $(D)/agx_dflip.c $(D)/agx_fb.c
SRC_perfdata := $(D)/agx_perfdata.c
# secs6 (SECS6-DESIGN.md): the UMA pool guard, the P-SNAP lines / snapshot, RFaultAttr over a bare agx_gpu
SRC_secs6 = $(SRC_gpu)
# knob (FULLRESET.md Q5): the runtime knobs of IOCTL_AGXSYS_KNOB (names, ranges, the StartDevice forms)
SRC_knob := $(D)/agx_knob.c
# kicklat (PERF.md section 9): the LAT4 record decode / CQ search / split
SRC_kicklat := $(D)/agx_kicklat.c
# perfledger (NATIVE-PERF S0): the per-process KMD perf ledger (pure)
SRC_perfledger := $(D)/agx_perfledger.c
# perfmon (PERF.md section 10): the perf read-out decode, the job histogram, the thermal back-off step
SRC_perfmon := $(D)/agx_perfmon.c
SRC_smct := $(D)/agx_dsm.c $(D)/agx_smct.c $(D)/agx_perfdata.c fake_os.c
# ctxslots (contexts task): the slot windows, the pool's slot policy / limits, the descriptor block of the parked render slots (capture / adopt round trip: no allocation at adopt) and the text guards of the
# glue fixes (slot sharing per process, deferred release, log disarm at the unmap, crumb ring freed at Unload)
SRC_ctxslots = $(SRC_gpu) $(D)/agx_attach.c $(D)/agx_attach_rctx.c $(D)/agx_gpuva.c

.SECONDEXPANSION:
.PHONY: all test clean
all: $(addprefix build/test_,$(GROUPS))

test: all
	@set -e; for g in $(GROUPS); do build/test_$$g; done
	@bash ./check_avd_start_path.sh
	@bash ./check_dflip_abi.sh
	@bash ./check_wext_gated.sh
	@bash ./check_displayext_default.sh
	@bash ./check_no_dcp.sh
	@bash ./check_no_dcp_selftest.sh
	@bash ./check_no_fw_payload.sh
	@bash ./check_no_fw_payload_selftest.sh
	@bash ./check_dod_present.sh
	@bash ./check_readme_ids.sh
	@bash ./check_readme_ids_selftest.sh
	@bash ./check_l4_note.sh
	@bash ./check_build_script.sh
	@bash ./check_init_probe_gated.sh
	@bash ./check_init_probe_gated_selftest.sh
	@bash ./check_hwrun_cmd.sh
	@bash ./check_hwrun_cmd2.sh
	@bash ./check_hwrun_cmd3.sh
	@bash ./check_hwrun_cmd4.sh
	@bash ./check_init3_target.sh
	@bash ./check_init4_ddi.sh
	@bash ./check_hwrun_cmd6.sh
	@bash ./check_hwrun_m2.sh
	@bash ./check_hwrun_c.sh
	@bash ./check_agxsys_no_dxgk.sh
	@bash ./check_init6_caps.sh
	@bash ./check_init6_display_guard.sh
	@bash ./check_diag_wired.sh
	@bash ./check_zerofill_cmo.sh
	@bash ./check_nps1_readers.sh
	@bash ./check_scancap_png.sh
	@bash ./check_psnap_py.sh
	@echo "agxkmd_host: ALL PASS"

# -MMD with several inputs in one command keeps only the last input's headers in the .d file,
# so the headers come from a separate -MM pass whose rules all name the binary.
define compile_and_depend
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
	@$(CC) $(CFLAGS) -MM -MP -MT $@ $(filter %.c,$^) > $@.d
endef

build/test_%: test_%.c agx_test_main.c $$(SRC_$$*)
	$(compile_and_depend)

# a private build of one group for a check_*.sh: the gate runs the checks next to the groups, so a check must not rely on (or race with) build/test_<g>
build/chk/test_%: test_%.c agx_test_main.c $$(SRC_$$*)
	@mkdir -p build/chk
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# build and run one group
test_%: build/test_%
	build/test_$*

clean:
	rm -rf build

-include $(wildcard build/*.d)

# fbc_corpus: the C framebuffer-compression decoder against agxfb.py over the capture corpus (dumps stay outside the repo; tools/agxcap/fbc_export.py writes CORPUS)
build/fbc_corpus: fbc_corpus.c $(D)/agx_fbc.c $(D)/agx_fbc_view.c
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $^
.PHONY: fbc_corpus
fbc_corpus: build/fbc_corpus
	build/fbc_corpus $(CORPUS)
SRC_scancap := $(D)/agx_scancap.c $(D)/agx_disp.c $(D)/agx_fbc.c
# fbc: the framebuffer-compression decoder / encoder (core/agx_fbc.c)
SRC_fbc := $(D)/agx_fbc.c $(D)/agx_fbc_view.c $(D)/agx_fbc_rt.c
# fbcv: the expected-image file, pixel verdict, ASCII classes (core/agx_fbc_view.c) and the uncompressed-target helpers (core/agx_fbc_rt.c)
SRC_fbcv := $(SRC_fbc)
# fbj: the pixel verdict of one render target (core/agx_fbc_judge.c, moved from openboot/src/agx_fbc_cmd.c; the monitor's `render 12` lines behind a caller prefix)
SRC_fbj := $(SRC_fbc) $(D)/agx_fbc_judge.c fake_os.c

# secfix1 (SECFIX1.md, 2026-11-28): the small security fixes of SECREV (F4 fail-closed TLBI, F5 partial unmaps, F6 admin-only replay files, F7 reserved KSM window, F9 escapes, F11)
SRC_secfix1 := $(D)/agx_sdcheck.c $(D)/agx_kicklat.c $(D)/agx_gpuva.c $(D)/agx_ptxlat.c $(D)/agx_m2.c $(D)/agx_uat.c fake_os.c fake_uat_walk.c
# avdcore: the avdkmd core suite moved with the core (win/gpu/agxkmd/avd/test: fake MMIO, fake M3 walking the DART, H.264 / VP9 / AV1 jobs generated by the Python tools)
.PHONY: avdcore
avdcore:
	$(MAKE) -C ../../win/gpu/agxkmd/avd/test check
