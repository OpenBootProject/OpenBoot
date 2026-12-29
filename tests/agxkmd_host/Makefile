# Host tests of the agxkmd core. One binary per group: build/test_<group> from
# test_<group>.c, the runner and SRC_<group>. A task that adds a group appends it
# to GROUPS and defines SRC_<group>.
D := ../../win/gpu/agxkmd/core
# the part of the core that the firmware compiles too
G := ../../shared/agx
# the scripted firmware, the page table walker and the runner, shared with tests/agx_el2_host
F := ../agx_fakes

CC := clang
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -pthread -I$(D) -I$(G) -I$(F) -I. -Ishim -DAGX_CORE_DIR='"$(D)"' -DAGX_SHARED_DIR='"$(G)"' -DAGX_HOST_TEST

# every test_<group>.c is a group (a new round adds its file and its SRC_<group> line; no list to edit)
GROUPS := $(sort $(patsubst test_%.c,%,$(wildcard test_*.c)))
SRC_fake_os := $(F)/fake_os.c
# avd (AVD-WDDM.md B1): the pure half of node 1 (win/gpu/agxkmd/avd/agx_avd.c); `make avdcore` runs the moved avdkmd core suite (win/gpu/agxkmd/avd/test, fake M3)
AVDC := $(D)/../avd/core
# attach: the persistent descriptor of `agxfw detach` / `agxfw attach` (core/agx_attach.c): seal, check, checksum, version / layout refusal, the timestamp read-back.
SRC_attach = $(D)/agx_attach.c $(G)/agx_mm.c $(G)/agx_probe.c $(G)/agx_power.c $(G)/agx_uat.c $(G)/agx_fwinit.c $(G)/agx_handoff.c $(G)/agx_logbuf.c $(G)/agx_chan.c $(G)/agx_irq.c $(G)/agx_rtkit.c $(G)/agx_asc_mbox.c $(G)/agx_submit.c $(G)/agx_fwring.c $(G)/agx_render.c $(G)/agx_render_replay.c $(G)/agx_render_clear.c $(G)/agx_fbc.c $(G)/agx_fbc_view.c $(G)/agx_fbc_rt.c $(F)/fake_os.c $(F)/fake_uat_walk.c $(F)/fake_fw.c
SRC_avd := $(D)/../avd/agx_avd.c $(D)/../avd/agx_avd_mirror.c $(D)/../avd/agx_avd_vmfind.c $(D)/agx_m2.c $(AVDC)/avd_dart.c $(AVDC)/avd_dec.c $(AVDC)/avd_core.c $(AVDC)/avd_power.c $(AVDC)/avd_fw.c $(AVDC)/avd_mbox.c $(AVDC)/avd_tunables.c $(AVDC)/avd_vp9.c $(AVDC)/avd_vp9_tables.c $(AVDC)/avd_av1.c
build/test_avd: CFLAGS += -DAVD_HOST=1
SRC_uat := $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
SRC_gpuva := $(D)/agx_gpuva.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
SRC_ptxlat := $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c $(D)/agx_m2.c
SRC_m2 := $(D)/agx_m2.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
SRC_mmmodel := $(D)/agx_mmmodel.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c $(D)/agx_m2.c
SRC_npslazy := $(D)/agx_m2.c $(D)/agx_ptxlat.c $(D)/agx_gpuva.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
SRC_segdesc := $(D)/agx_segdesc.c
SRC_rtkit := $(G)/agx_rtkit.c $(G)/agx_mm.c $(G)/agx_asc_mbox.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
SRC_fwinit := $(G)/agx_fwinit.c $(G)/agx_uat.c $(G)/agx_rtkit.c $(G)/agx_asc_mbox.c $(G)/agx_mm.c $(F)/fake_os.c
SRC_chan := $(G)/agx_chan.c $(G)/agx_mm.c $(G)/agx_irq.c $(G)/agx_rtkit.c $(G)/agx_asc_mbox.c $(G)/agx_uat.c $(G)/agx_fwinit.c $(G)/agx_fwring.c $(F)/fake_os.c $(F)/fake_uat_walk.c $(F)/fake_fw.c
SRC_ktab := $(SRC_chan)
SRC_cs_umd := $(SRC_chan) $(D)/../../agxumd/agxumd_cs.c
# gpu: the service and wait loops of core/agx_gpu.c (S4 of the driver-night refactor)
SRC_gpu = $(SRC_bringup) $(G)/agx_gpu.c $(G)/agx_perfmon.c $(G)/agx_gpu_render.c $(G)/agx_kicklat.c $(G)/agx_render.c $(G)/agx_render_replay.c $(G)/agx_render_clear.c $(G)/agx_fbc.c $(G)/agx_fbc_rt.c
# light: the first-light sequence of a kernel driver (core/agx_gpu_light.c, S13a) over the scripted firmware
SRC_light = $(SRC_gpu) $(D)/agx_gpu_light.c $(G)/agx_gpu_job.c $(G)/agx_crash.c $(G)/agx_gpu_submit.c $(G)/agx_submit_abi.c $(D)/agx_rndjob.c $(G)/agx_fbc_view.c $(D)/agx_m2.c $(D)/agx_attach.c $(D)/agx_attach_rctx.c
# irqg: the interrupt counters / storm guard (core/agx_irqg.c) and the compact resource-list records (core/agx_crs.c) of agxsys interrupt mode
SRC_irqg := $(D)/agx_irqg.c $(D)/agx_crs.c $(F)/fake_os.c
# rndjob: the render job of agxsys from files (core/agx_rndjob.c): the pure checks and the verdict; the run over the scripted firmware is in test_light.c
SRC_rndjob = $(SRC_light)
# crash: the pure crash log parser (core/agx_crash.c, S12)
SRC_crash := $(G)/agx_crash.c
# job: the DVFS guard and the wake reset of core/agx_gpu_job.c (S10) over a bare device with scripted power / config blocks
SRC_job = $(SRC_gpu) $(G)/agx_gpu_job.c $(G)/agx_crash.c
SRC_gpufloor = $(SRC_job) $(D)/agx_knob.c
SRC_burstfloor = $(SRC_gpufloor)
SRC_render := $(SRC_chan) $(G)/agx_render.c $(G)/agx_render_replay.c $(G)/agx_render_clear.c $(G)/agx_fbc.c $(G)/agx_fbc_rt.c
build/test_ktab: CFLAGS += -Wno-unused-command-line-argument -Wl,--no-as-needed -lm
SRC_power := $(G)/agx_power.c $(G)/agx_fwinit.c $(F)/fake_os.c
SRC_handoff := $(G)/agx_handoff.c $(F)/fake_os.c
SRC_bringup := $(G)/agx_bringup.c $(G)/agx_mm.c $(G)/agx_probe.c $(G)/agx_power.c $(G)/agx_uat.c $(G)/agx_fwinit.c $(G)/agx_handoff.c $(G)/agx_logbuf.c $(G)/agx_chan.c $(G)/agx_irq.c $(G)/agx_rtkit.c $(G)/agx_asc_mbox.c $(G)/agx_submit.c $(G)/agx_fwring.c $(F)/fake_os.c $(F)/fake_uat_walk.c $(F)/fake_fw.c
SRC_regs := $(G)/agx_asc_mbox.c $(F)/fake_os.c
SRC_probe := $(G)/agx_probe.c $(F)/fake_os.c
SRC_fb := $(D)/agx_fb.c
SRC_mm := $(G)/agx_mm.c $(G)/agx_uat.c $(F)/fake_uat_walk.c $(F)/fake_os.c
SRC_fwring := $(G)/agx_fwring.c $(G)/agx_fwinit.c $(G)/agx_irq.c $(F)/fake_os.c
SRC_glue :=
SRC_dsm := $(D)/agx_dsm.c $(F)/fake_os.c
SRC_submit := $(G)/agx_submit.c $(G)/agx_mm.c $(G)/agx_chan.c $(G)/agx_fwinit.c $(G)/agx_fwring.c $(G)/agx_irq.c $(G)/agx_rtkit.c $(G)/agx_asc_mbox.c $(G)/agx_uat.c $(F)/fake_os.c
# meas: the measured a-pwr-1 words (meas_a_pwr_1.h) through the decoders and preconditions of the ladder (task A10-MEAS)
SRC_meas := $(SRC_bringup)
# ddi_stubs: text guards of the S1-H2-INIT4 dxgkrnl required-DDI fills in wddm/agx_wddm.c (no core objects)
SRC_ddi_stubs :=
# log_mirror: the bounded guest-RAM agx_log mirror (core/agx_logbuf.c) and its handoff+0x10 publication
SRC_log_mirror := $(G)/agx_logbuf.c $(G)/agx_handoff.c $(F)/fake_os.c
SRC_pcr := $(D)/agx_pcr.c
# diag: the firmware-side hang diagnostics report (core/agx_gpudiag.c) over a scripted device (core/agx_gpu.c for the recovery words and the power gate)
SRC_diag = $(SRC_job) $(D)/agx_gpudiag.c $(D)/agx_gpudiag_job.c $(G)/agx_diag_fmt.c $(D)/agx_churn.c
SRC_poolrec := $(D)/agx_poolrec.c
# disp (DISPLAY.md stage 2A): timing, EDID (against openboot/src/edid.c, the GOP's), scan-out plan / copy / decode, scan line
SRC_disp := $(D)/agx_disp.c $(G)/agx_fbc.c ../../openboot/src/edid.c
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
SRC_kicklat := $(G)/agx_kicklat.c
# perfledger (NATIVE-PERF S0): the per-process KMD perf ledger (pure)
SRC_perfledger := $(D)/agx_perfledger.c
# perfmon (PERF.md section 10): the perf read-out decode, the job histogram, the thermal back-off step
SRC_perfmon := $(G)/agx_perfmon.c
SRC_smct := $(D)/agx_dsm.c $(D)/agx_smct.c $(D)/agx_perfdata.c $(F)/fake_os.c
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

build/test_%: test_%.c $(F)/agx_test_main.c $$(SRC_$$*)
	$(compile_and_depend)

# a private build of one group for a check_*.sh: the gate runs the checks next to the groups, so a check must not rely on (or race with) build/test_<g>
build/chk/test_%: test_%.c $(F)/agx_test_main.c $$(SRC_$$*)
	@mkdir -p build/chk
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# build and run one group
test_%: build/test_%
	build/test_$*

clean:
	rm -rf build

-include $(wildcard build/*.d)

# fbc_corpus: the C framebuffer-compression decoder against agxfb.py over the capture corpus (dumps stay outside the repo; tools/agxcap/fbc_export.py writes CORPUS)
build/fbc_corpus: fbc_corpus.c $(G)/agx_fbc.c $(G)/agx_fbc_view.c
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $^
.PHONY: fbc_corpus
fbc_corpus: build/fbc_corpus
	build/fbc_corpus $(CORPUS)
SRC_scancap := $(D)/agx_scancap.c $(D)/agx_disp.c $(G)/agx_fbc.c
# fbc: the framebuffer-compression decoder / encoder (core/agx_fbc.c)
SRC_fbc := $(G)/agx_fbc.c $(G)/agx_fbc_view.c $(G)/agx_fbc_rt.c
# fbcv: the expected-image file, pixel verdict, ASCII classes (core/agx_fbc_view.c) and the uncompressed-target helpers (core/agx_fbc_rt.c)
SRC_fbcv := $(SRC_fbc)
# fbj: the pixel verdict of one render target (core/agx_fbc_judge.c, moved from openboot/src/agx_fbc_cmd.c; the monitor's `render 12` lines behind a caller prefix)
SRC_fbj := $(SRC_fbc) $(G)/agx_fbc_judge.c $(F)/fake_os.c

# secfix1 (SECFIX1.md, 2026-11-28): the small security fixes of SECREV (F4 fail-closed TLBI, F5 partial unmaps, F6 admin-only replay files, F7 reserved KSM window, F9 escapes, F11)
SRC_secfix1 := $(D)/agx_sdcheck.c $(G)/agx_kicklat.c $(D)/agx_gpuva.c $(D)/agx_ptxlat.c $(D)/agx_m2.c $(G)/agx_uat.c $(F)/fake_os.c $(F)/fake_uat_walk.c
# avdcore: the avdkmd core suite moved with the core (win/gpu/agxkmd/avd/test: fake MMIO, fake M3 walking the DART, H.264 / VP9 / AV1 jobs generated by the Python tools)
.PHONY: avdcore
avdcore:
	$(MAKE) -C ../../win/gpu/agxkmd/avd/test check
