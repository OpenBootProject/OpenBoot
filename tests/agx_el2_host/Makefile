# Host tests of the OpenBoot AGX EL2 pieces (pure code in openboot/src/agx_*.c). One binary per group,
# same shape as tests/agxkmd_host/Makefile. GROUPS lists every group.
# irqfwd: the AGX AIC->vGIC forwarder rows (openboot/src/agx_irqfwd.c), the same shape as usbpt_irq.
# reserve: the iBoot gfx-* DRAM reservation planner (openboot/src/agx_reserve.c).
# agxpwr: the debug-core step of AGX_PWRPROBE=1 (openboot/src/dbg/dbg_agxpwr.c) with dbg_util.c built as for tests/dbg_host (DBG_HOST),
# and the driver's probe table (win/gpu/agxkmd/core/agx_probe.c) that its rows are compared with.
# agxpwr_meas: the same step against a replay of the words hardware run a-pwr-1 measured (tests/agxkmd_host/meas_a_pwr_1.h, task A10-MEAS).
# agxmap: the S1-B gpu allow list (openboot/src/el2_agx_map.c): bounded registration, TZ/guard-band/deny-set
# validation, whole-entry claims via el2_agx_map_keep, revoke-before-reuse. tz_map.c and the ADT shim are
# linked for el2_agx_blockers (tz_band) and fill_adt's ADT walk; the pure tests do not touch an ADT.
S := ../../openboot/src

CC := clang
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -I$(S) -I../agxkmd_host

# agxmem: the `hwprobe agxmem` resolver (openboot/src/dbg/dbg_hwprobe.c, T-MEM/HWQ-A25): ADT pair resolution,
# bounded read-only walks, reply truncation, gate/fault refusal. The ADT shim walks the blob the test builds;
# dbg_util.c comes with the DBG_HOST hooks of agxpwr_host.c; ptd_decode/tsens_t6050 are dbg_hwprobe.c's other tables.
GROUPS := irqfwd reserve agxpwr agxpwr_meas agxmap agxmem agxstat fwboot restart pwrblk pwrblk2 dvfs adtpow guest attach
# the power-block and DVFS headers are not part of the public tree: the groups that include them are skipped without them
HELD_PWR := pwrblk pwrblk2 agxpwr fwboot adtpow attach
HELD_DVFS := dvfs fwboot
ifeq ($(wildcard ../../win/gpu/agxkmd/core/agx_pwrblk.h ../../win/gpu/agxkmd/core/agx_pwrblk2.h),)
GROUPS := $(filter-out $(HELD_PWR),$(GROUPS))
$(info agx_el2_host: SKIPPED $(HELD_PWR) (the power-block headers are not part of the public tree, see win/gpu/agxkmd/README.md))
endif
ifeq ($(wildcard ../../win/gpu/agxkmd/core/agx_dvfs.h),)
GROUPS := $(filter-out $(HELD_DVFS),$(GROUPS))
$(info agx_el2_host: SKIPPED $(HELD_DVFS) (agx_dvfs.h is not part of the public tree, see win/gpu/agxkmd/README.md))
endif
SRC_irqfwd := $(S)/agx_irqfwd.c
# guest (task H): the pure AGX_GUEST launch gate, the IRQ take plan and the stage-2 self-check (openboot/src/agx_guest.c).
SRC_guest := $(S)/agx_guest.c $(S)/guest_reset.c
# Task H flags, the same switches as openboot/Makefile (default 0; the tests pass with every combination, see HANDOVER): `make test AGX_GUEST=1`,
# `make test AGX_GUEST=1 AGX_GUEST_FW1_IRQ=1`, `make test AGX_GUEST=1 AGX_GUEST_DISK_OK=1`. The groups that include the flag-dependent headers (agx_irqfwd.h,
# el2_agx_map.h, via dbg/dbg_config.h) are built with -DDBG_HOST, as the image reads the switches from build/dbg_cfg.h. The stamp rebuilds them when a value changes.
AGX_GUEST ?= 0
AGX_GUEST_FW1_IRQ ?= 0
AGX_GUEST_DISK_OK ?= 0
$(foreach f,AGX_GUEST AGX_GUEST_FW1_IRQ AGX_GUEST_DISK_OK,$(if $(filter $($(f)),0 1),,$(error $(f) must be 0 or 1)))
ifneq ($(AGX_GUEST),1)
ifneq ($(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK),00)
$(error AGX_GUEST_FW1_IRQ=1 and AGX_GUEST_DISK_OK=1 need AGX_GUEST=1)
endif
endif
GUEST_DEFS := -DDBG_HOST $(if $(filter 1,$(AGX_GUEST)),-DAGX_GUEST) $(if $(filter 1,$(AGX_GUEST_FW1_IRQ)),-DAGX_GUEST_FW1_IRQ) $(if $(filter 1,$(AGX_GUEST_DISK_OK)),-DAGX_GUEST_DISK_OK)
GUEST_STAMP := build/guest_$(AGX_GUEST)$(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK).stamp
build/test_irqfwd build/test_reserve build/test_agxmap build/test_guest: CFLAGS += $(GUEST_DEFS)
build/test_irqfwd build/test_reserve build/test_agxmap build/test_guest: $(GUEST_STAMP)
build/guest_%.stamp:
	@mkdir -p build
	@rm -f build/guest_*.stamp
	@touch $@
# restart: the pure stop plan of `agxfw stop` (win/gpu/agxkmd/core/agx_restart.c, Task E): ordered steps, refusals, exhaustive input sweep.
SRC_restart := ../../win/gpu/agxkmd/core/agx_restart.c
build/test_restart: CFLAGS += -I../../win/gpu/agxkmd/core
SRC_reserve := $(S)/agx_reserve.c
SRC_agxmap := $(S)/el2_agx_map.c $(S)/tz_map.c ../dbg_host/adt_shim.c ../dbg_host/ob_layout_stub.c
SRC_agxmem := $(S)/dbg/dbg_hwprobe.c $(S)/dbg/dbg_util.c agxpwr_host.c $(S)/ptd_decode.c $(S)/soc/t6050/tsens_t6050.c ../dbg_host/adt_shim.c ../../win/gpu/agxkmd/core/agx_diag_fmt.c ../../win/gpu/agxkmd/core/agx_crash.c
build/test_agxmem: CFLAGS += -DDBG_HOST -I../../include -I../../win/gpu/agxkmd/core
# agxstat: the `hwprobe agxstat` resolver (dbg_hwprobe.c, the S1-H2-INIT gate): ps_gfx first, the three H1 rows only
# when GFX is on, factual stop on off/fault/SError, no write path. Same objects as agxmem (the resolver file is shared).
SRC_agxstat := $(SRC_agxmem)
build/test_agxstat: CFLAGS += -DDBG_HOST -I../../include -I../../win/gpu/agxkmd/core
# fwboot: the EL2 host of the AGX driver core (openboot/src/agx_os_el2.c, agx_fwboot.c: `agxfw`, AGX_FWBOOT=1) with the whole core
# (win/gpu/agxkmd/core) against the agxkmd_host fake_os and its scripted gfx-asc
K := ../../win/gpu/agxkmd/core
SRC_fwboot := $(S)/agx_os_el2.c $(S)/agx_fwboot.c $(K)/agx_restart.c $(S)/agx_rplfile.c $(S)/agx_rtqfile.c $(S)/agx_rndbench.c $(S)/agx_multi.c $(K)/agx_bringup.c $(K)/agx_mm.c $(K)/agx_probe.c $(K)/agx_power.c $(K)/agx_uat.c \
	$(K)/agx_fwinit.c $(K)/agx_handoff.c $(K)/agx_logbuf.c $(K)/agx_chan.c $(K)/agx_irq.c $(K)/agx_rtkit.c $(K)/agx_asc_mbox.c \
	$(K)/agx_submit.c $(K)/agx_fwring.c $(K)/agx_gpu.c $(K)/agx_perfmon.c $(K)/agx_gpu_job.c $(K)/agx_crash.c $(K)/agx_gpu_render.c $(K)/agx_kicklat.c $(K)/agx_gpu_submit.c $(K)/../../agxumd/agx_submit_abi.c $(K)/agx_render.c $(K)/agx_render_replay.c $(K)/agx_render_clear.c $(K)/agx_fbc.c $(K)/agx_fbc_view.c $(K)/agx_fbc_rt.c $(K)/agx_fbc_judge.c $(S)/agx_fbc_cmd.c ../agxkmd_host/fake_os.c ../agxkmd_host/fake_uat_walk.c ../agxkmd_host/fake_fw.c
# AGX_DIAG=1 builds the read-only diagnostics of agx_fwboot.c in (openboot/Makefile AGX_DIAG); the default build leaves them out, as the EL2 image does.
# `make test` passes with both: `make clean test` and `make clean test AGX_DIAG=1`. The stamp rebuilds the fwboot binary when the value changes.
AGX_DIAG ?= 0
# Task F: AGX_MULTI=1 / AGX_MULTI_DESTROY_INFLIGHT=1 build the `agxfw render 20 <test>` family in; the tests pass with all of 0 / 1 / 1+1: `make clean test AGX_MULTI=1 AGX_MULTI_DESTROY_INFLIGHT=1` (never part of AGX_STOP_ALL)
AGX_MULTI ?= 0
AGX_MULTI_DESTROY_INFLIGHT ?= 0
# AGX_RND_REBIND=1 builds `agxfw render 21` (the once-only render setup repeated between two jobs) in: `make clean test AGX_DIAG=1 AGX_MULTI=1 AGX_RND_REBIND=1`; default 0 checks the refusal
AGX_RND_REBIND ?= 0
# Task E (`agxfw stop`, openboot/Makefile AGX_STOP_* / AGX_FW_SNAPSHOT, default 0 = every UNKNOWN step refuses): `make test AGX_STOP_ALL=1` builds the fwboot group with every candidate on
# (the cycle tests then run: boot, render setup, stop, boot again, 10 cycles); each flag can also be given alone (make test AGX_STOP_ASC_HALT=1). The default build checks the refusals.
# `make test-both` runs the default and the all-on settings one after the other. The stamp rebuilds the binary when any value changes.
AGX_STOP_ALL ?= 0
AGX_STOP_FLAGS := AGX_STOP_ASC_HALT AGX_STOP_RTKIT_PWR AGX_STOP_DEVCTL AGX_STOP_POWER AGX_STOP_PARKED AGX_STOP_CTX0_CLEAR AGX_STOP_UAT_FULL AGX_FW_SNAPSHOT AGX_STOP_RTKIT_WAKE
$(foreach f,$(AGX_STOP_FLAGS),$(eval $(f) ?= $(AGX_STOP_ALL)))
empty :=
space := $(empty) $(empty)
# Task E power-up / hand-off candidates (numeric or 0|1, never part of AGX_STOP_ALL): wait ms, order, parent words, keep the raised hand-off qword
AGX_PWR_ON_WAIT_MS ?= 0
AGX_PWR_ON_ORDER ?= 0
AGX_PWR_PARENTS ?= 0
AGX_HANDOFF_KEEP ?= 0
AGX_STOP_GFX_RESET ?= 0
AGX_PWR_ON_CLR11 ?= 0
AGX_PWR_ON_DIS10 ?= 0
AGX_PWR_OFF_NORET ?= 0
PWR_FLAGS := AGX_PWR_ON_WAIT_MS AGX_PWR_ON_ORDER AGX_PWR_PARENTS AGX_HANDOFF_KEEP AGX_STOP_GFX_RESET AGX_PWR_ON_CLR11 AGX_PWR_ON_DIS10 AGX_PWR_OFF_NORET
STOP_STAMP := $(subst $(space),,$(foreach f,$(AGX_STOP_FLAGS),$($(f))))_$(AGX_PWR_ON_WAIT_MS)_$(AGX_PWR_ON_ORDER)_$(AGX_PWR_PARENTS)_$(AGX_HANDOFF_KEEP)_$(AGX_STOP_GFX_RESET)$(AGX_PWR_ON_CLR11)$(AGX_PWR_ON_DIS10)$(AGX_PWR_OFF_NORET)
build/test_fwboot: CFLAGS += -I$(K) -pthread -DAGX_HOST_TEST -DAGX_DIAG=$(AGX_DIAG) -DAGX_MULTI=$(AGX_MULTI) -DAGX_MULTI_DESTROY_INFLIGHT=$(AGX_MULTI_DESTROY_INFLIGHT) -DAGX_GPU_UCTX_N=$(if $(filter 1,$(AGX_MULTI)),8u,3u) -DAGX_RND_REBIND=$(AGX_RND_REBIND) $(foreach f,$(AGX_STOP_FLAGS) $(PWR_FLAGS),-D$(f)=$($(f))) $(if $(AGX_POOL_EXTRA_MB),-DAGX_POOL_EXTRA_MB=$(AGX_POOL_EXTRA_MB)u) # AGX_POOL_EXTRA_MB=<n>: a bigger pool, as the image flag (the big-target sets; rm build/test_fwboot when it changes)
build/test_fwboot: build/diag_$(AGX_DIAG)_$(STOP_STAMP)_m$(AGX_MULTI)$(AGX_MULTI_DESTROY_INFLIGHT)_r$(AGX_RND_REBIND).stamp
build/diag_%.stamp:
	@mkdir -p build
	@rm -f build/diag_*.stamp build/test_fwboot
	@touch $@
# attach: the persistent descriptor of `agxfw detach` / `agxfw attach` (win/gpu/agxkmd/core/agx_attach.c): seal, check, checksum, version / layout refusal, the timestamp read-back.
SRC_attach := $(K)/agx_attach.c $(K)/agx_mm.c $(K)/agx_probe.c $(K)/agx_power.c $(K)/agx_uat.c $(K)/agx_fwinit.c $(K)/agx_handoff.c $(K)/agx_logbuf.c $(K)/agx_chan.c $(K)/agx_irq.c $(K)/agx_rtkit.c $(K)/agx_asc_mbox.c \
	$(K)/agx_submit.c $(K)/agx_fwring.c $(K)/agx_render.c $(K)/agx_render_replay.c $(K)/agx_render_clear.c $(K)/agx_fbc.c $(K)/agx_fbc_view.c $(K)/agx_fbc_rt.c ../agxkmd_host/fake_os.c ../agxkmd_host/fake_uat_walk.c ../agxkmd_host/fake_fw.c
build/test_attach: CFLAGS += -I$(K) -pthread -DAGX_HOST_TEST
# pwrblk: the header-only power block fill (win/gpu/agxkmd/core/agx_pwrblk.h): soft float helpers against the host FPU, bytes for the M5 Pro inputs.
SRC_pwrblk :=
build/test_pwrblk: CFLAGS += -I$(K)
# pwrblk2: the extended part of the block (win/gpu/agxkmd/core/agx_pwrblk2.h, generated from the kext static analysis): pinned M5 Pro bytes, F/base dependence, refusals, no overlap with the base fill.
SRC_pwrblk2 :=
build/test_pwrblk2: CFLAGS += -I$(K)
# dvfs: the header-only DVFS words and host checks (win/gpu/agxkmd/core/agx_dvfs.h): clamp, config caps, kick guard (the hwq4-7c combination), state request.
SRC_dvfs :=
build/test_dvfs: CFLAGS += -I$(K)
# adtpow: the monitor's reader of the /arm-io/sgx power properties (openboot/src/agx_adt_power.c, F10 of review 2) over an ADT blob the test builds (tests/dbg_host/adt_shim.c)
SRC_adtpow := $(S)/agx_adt_power.c ../dbg_host/adt_shim.c
build/test_adtpow: CFLAGS += -DDBG_HOST -I../../include -I../../win/gpu/agxkmd/core
SRC_agxpwr := $(S)/dbg/dbg_agxpwr.c $(S)/dbg/dbg_util.c agxpwr_host.c ../../win/gpu/agxkmd/core/agx_probe.c
build/test_agxpwr: CFLAGS += -DDBG_HOST -I../../include -I../../win/gpu/agxkmd/core
SRC_agxpwr_meas := $(S)/dbg/dbg_agxpwr.c $(S)/dbg/dbg_util.c agxpwr_host.c
build/test_agxpwr_meas: CFLAGS += -DDBG_HOST -I../../include

.SECONDEXPANSION:
.PHONY: all test test-both clean asan
all: $(addprefix build/test_,$(GROUPS))

test: all
	@set -e; for g in $(GROUPS); do build/test_$$g; done
	@echo "agx_el2_host: ALL PASS"

test-both:
	$(MAKE) test AGX_STOP_ALL=0
	$(MAKE) test AGX_STOP_ALL=1

define compile_and_depend
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)
	@$(CC) $(CFLAGS) -MM -MP -MT $@ $(filter %.c,$^) > $@.d
endef

build/test_%: test_%.c ../agxkmd_host/agx_test_main.c $$(SRC_$$*)
	$(compile_and_depend)

test_%: build/test_%
	build/test_$*

# asan: the fwboot group built with gcc -fsanitize=address,undefined (clang here has no asan runtime; the pool is one static array, so ASan sees overruns of the whole pool and
# of the heap copies the tests make, not of one allocation inside it). Investigation tool (a parallel work stream-fixes, defect 1): `make asan`. Two wake_reset tests differ under gcc's float code.
comma := ,
asan: build/test_fwboot_asan
	build/test_fwboot_asan
build/test_fwboot_asan: test_fwboot.c ../agxkmd_host/agx_test_main.c $$(SRC_fwboot) build/diag_$(AGX_DIAG)_$(STOP_STAMP).stamp
	@mkdir -p build
	gcc $(subst -Werror,,$(subst -fsanitize=undefined -fsanitize-trap=undefined,-fsanitize=undefined$(comma)address -fno-sanitize-recover=undefined -fno-omit-frame-pointer,$(CFLAGS))) -I$(K) -pthread -DAGX_HOST_TEST -DAGX_DIAG=$(AGX_DIAG) $(foreach f,$(AGX_STOP_FLAGS) $(PWR_FLAGS),-D$(f)=$($(f))) -o $@ $(filter %.c,$^)

clean:
	$(RM) -r build

-include $(wildcard build/*.d)
