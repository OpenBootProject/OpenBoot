RUSTARCH ?= aarch64-unknown-none-softfloat

ifeq ($(shell uname),Darwin)
USE_CLANG ?= 1
$(info INFO: Building on Darwin)

ifeq ($(shell command -v llvm-config 2>/dev/null),)
BREW ?= $(shell command -v brew)
LLVMCONFIG ?= $(shell $(BREW) --prefix llvm)/bin/llvm-config
else
LLVMCONFIG ?= $(shell command -v llvm-config)
endif
TOOLCHAIN ?= $(shell $(LLVMCONFIG) --bindir)/
$(info INFO: Toolchain path: $(TOOLCHAIN))

ifeq ($(shell ls $(TOOLCHAIN)ld.lld 2>/dev/null),)
BREW ?= $(shell command -v brew)
LLDDIR ?= $(shell $(BREW) --prefix lld)/bin/
else
LLDDIR ?= $(TOOLCHAIN)
endif
ifneq ($(TOOLCHAIN),$(LLDDIR))
$(info INFO: LLD path: $(LLDDIR))
endif
endif

ifeq ($(shell uname -m),aarch64)
ARCH ?=
else
ARCH ?= aarch64-linux-gnu-
endif

ifeq ($(USE_CLANG),1)
CC := $(TOOLCHAIN)clang --target=$(ARCH)
AS := $(TOOLCHAIN)clang --target=$(ARCH)
LD := $(LLDDIR)ld.lld
OBJCOPY := $(TOOLCHAIN)llvm-objcopy
CLANG_FORMAT ?= $(TOOLCHAIN)clang-format
EXTRA_CFLAGS ?=
else
CC := $(TOOLCHAIN)$(ARCH)gcc
AS := $(TOOLCHAIN)$(ARCH)gcc
LD := $(TOOLCHAIN)$(ARCH)ld
OBJCOPY := $(TOOLCHAIN)$(ARCH)objcopy
CLANG_FORMAT ?= clang-format
EXTRA_CFLAGS ?= -Wstack-usage=2048
endif

ifeq ($(V),)
QUIET := @
else
ifeq ($(V),0)
QUIET := @
else
QUIET :=
endif
endif

BASE_CFLAGS := -O2 -Wall -g -Wundef -Werror=strict-prototypes -fno-common -fno-PIE -DRAW_USB_HOST \
	-Werror=implicit-function-declaration -Werror=implicit-int \
	-Wsign-compare -Wunused-parameter -Wno-multichar \
	-ffreestanding -fpic -ffunction-sections -fdata-sections -fno-jump-tables \
	-nostdinc -isystem $(shell $(CC) -print-file-name=include) -isystem sysinc \
	-Isrc -Isrc/hv -Ibuild -I../include \
	-fno-stack-protector -mstrict-align -march=armv8.2-a \
	$(EXTRA_CFLAGS)

CFLAGS := $(BASE_CFLAGS) -mgeneral-regs-only

CFG :=
ifeq ($(RELEASE),1)
CFG += RELEASE
endif

# Debug build switches go to build/dbg_cfg.h, never to CFG: CFG is a prerequisite of librust.a.
DBG_CFG :=
ifeq ($(DBG_INLINE),1)
DBG_CFG += DBG_INLINE
endif
ifeq ($(DBG_TEST_HANG_MAIN),1)
DBG_CFG += DBG_TEST_HANG_MAIN
endif
ifeq ($(DBG_DMA_NONCOHERENT),1)
DBG_CFG += DBG_DMA_NONCOHERENT
endif
# TSO_GUEST=1: force ACTLR_EL1 bit 1 on every guest vCPU and trap/emulate guest ACTLR accesses. Default off.
TSO_GUEST ?= 0
ifneq ($(filter $(TSO_GUEST),0 1),$(TSO_GUEST))
$(error TSO_GUEST must be 0 or 1)
endif
ifeq ($(TSO_GUEST),1)
DBG_CFG += TSO_GUEST
endif
# OB_TB_DISPLAY=1 (default 0): the external displays behind USB-C / Thunderbolt under Windows, as one switch. It only sets defaults (?=) of the switches below, a value on the
# command line still wins, and it adds no code of its own:
#   DCP_ZC=1 OB_DCP_FLIP=1                             the zero-copy GOP and the flip service (the display index rides on it)
#   OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_DISP_XDR2=1   the dcpext sessions, the first mode set by itself at the link, display map 1 = dcpext0, 2 = dcpext2
#   OB_DCPX_LATCH=1 OB_DCPX_LATCH_DONE=1               a flip ends when the DCP says the frame is out, which 120 Hz needs
#   OB_DCPX_IRQ=1 (with WLAN_BOOT=1)                   the mailbox interrupt of their DCPs: without it a flip waits for the 10 ms ticks and 2 of 100 miss their refresh at 120 Hz
#   USBPT=1 TB_SVC_PWR=1 TB_EDGE_P3=1 USBPT_PHY_KICK=0 the TB power / clock services and the interrupt rows of the Windows drivers
#   AGX_EXT=1 AGX_GUEST=1                              the GPU surface of the guest
# OB_DCPX excludes OB_DCP_FLIP_FAST and DCP_FLIP_WAIT (R-D7), so the internal panel's commands go one by one; with
# OB_DCP_FLIP_IRQ=1 (set here with WLAN_BOOT=1) its DCP's mailbox interrupt takes the replies, else the tick. No lab switch (OB_DCPX_LAB_*, TB_MON) belongs to the set. Refused with
# RELEASE=1 like its members.
OB_TB_DISPLAY ?= 0
ifneq ($(filter $(OB_TB_DISPLAY),0 1),$(OB_TB_DISPLAY))
$(error OB_TB_DISPLAY must be 0 or 1)
endif
ifeq ($(OB_TB_DISPLAY),1)
ifeq ($(RELEASE),1)
$(error OB_TB_DISPLAY=1 is not allowed in a RELEASE image)
endif
DCP_ZC ?= 1
OB_DCP_FLIP ?= 1
OB_DCPX ?= 1
OB_DCPX_AUTOMODE ?= 1
OB_DCPX_DISP_XDR2 ?= 1
OB_DCPX_LATCH ?= 1
OB_DCPX_LATCH_DONE ?= 1
OB_DCPX_IRQ ?= $(if $(filter 1,$(WLAN_BOOT)),1,0)
OB_DCP_FLIP_IRQ ?= $(if $(filter 1,$(WLAN_BOOT)),1,0)
TB_SVC_PWR ?= 1
TB_EDGE_P3 ?= 1
USBPT ?= 1
USBPT_PHY_KICK ?= 0
AGX_EXT ?= 1
AGX_GUEST ?= 1
endif
# OB_MON_WRITES=0 (default 1): the debug link's monitor of this image refuses its raw writes and test commands (wr8..wr64, call, payload run, the guard's test knobs, the hang and
# fault tests, `dcpx latch <mode>`) and the gdb stub refuses M / X. Reads, sideload, reboot, altboot and the launch commands stay (src/dbg/dbg_mon.c mon_write_refused).
OB_MON_WRITES ?= $(if $(filter 1,$(OB_INSTALL)),0,1)
ifneq ($(filter $(OB_MON_WRITES),0 1),$(OB_MON_WRITES))
$(error OB_MON_WRITES must be 0 or 1)
endif
ifeq ($(OB_MON_WRITES),0)
DBG_CFG += OB_MON_READONLY
endif
# DCP state probe, run with "monitor call <base + dcp_probe> <step>" (src/dcp_probe.c); the default image does not link it
ifeq ($(DCP_PROBE),1)
DBG_CFG += DCP_PROBE
endif
# MON_DOCKCHANNEL=1 (src/dbg/dbg_dockch.c): the debug core also serves the RSP monitor on the dockchannel-uart FIFO, which the SoC's native KIS carries on channel 0 after the host's
# `macvdmtool debugusb`; the console shares that FIFO. Together with the gadget's channel 1 (both may be active, a reply goes back where its command came from). Default off.
MON_DOCKCHANNEL ?= 0
ifeq ($(MON_DOCKCHANNEL),1)
DBG_CFG += MON_DOCKCHANNEL
endif

# RSM_DART_TEST=1 (src/dbg/dbg_rsmdart.c): the monitor command `rsmdart` (diag, buf, map, bypass, off, inval): programs dart-rsm so the native TADFU device's DMA to the header's Base IOVA lands in
# a buffer of the DBG region ("dart-rsm programming"). Volatile register and RAM writes. Not a default; needs MON_DOCKCHANNEL=1 to be
# reached over the native KIS.
RSM_DART_TEST ?= 0
ifeq ($(RSM_DART_TEST),1)
DBG_CFG += RSM_DART_TEST
endif

# NATIVE_KIS=1 (src/dbg/native_kis_core.c): a debugusb record in hpm0 reg 0x4d is posted to the debug core as a native event (src/usb_reconnect.c), and a port the debug core has latched as native
# declines the gadget reconnects. The debug core (src/dbg/dbg_native.c) maps the sideload window in dart-rsm and publishes the native TADFU header on that record, withdraws it before a handover
# and a launch, and a port the previous image left native starts it without the gadget. Serves the RSP monitor over the native KIS, so it needs MON_DOCKCHANNEL=1. Default off: the image is as without it.
NATIVE_KIS ?= 0
ifneq ($(filter $(NATIVE_KIS),0 1),$(NATIVE_KIS))
$(error NATIVE_KIS must be 0 or 1)
endif
ifeq ($(NATIVE_KIS),1)
ifneq ($(MON_DOCKCHANNEL),1)
$(error NATIVE_KIS=1 needs MON_DOCKCHANNEL=1: the native service is the monitor on the dockchannel-uart FIFO)
endif
DBG_CFG += NATIVE_KIS
endif

# DBG_GADGET=0 (this branch's default whenever NATIVE_KIS=1 and MON_DOCKCHANNEL=1 are given, so a build of the old kind with neither keeps the gadget; DBG_GADGET=1 for a rollback or legacy build): the image has no dwc3 debug gadget (KIS, TADFU, descriptors, the gadget DART, reconnect and
# the link's vital signs). The debug core is native-only: the monitor is the dockchannel one, the sideload target is the native TADFU. Needs NATIVE_KIS=1 and MON_DOCKCHANNEL=1.
# Every such link is checked by tests/dbg_host/check_no_gadget.sh.
# OBLink is the only debug link (KIS removed 2026-12-03): the debug core serves OBLink (CDC-ACM gadget 1209:316d, framing of tools/oblink/PROTOCOL.md,
# src/dbg/dbg_oblink.c) on its gadget; the gadget is in every image (DBG_GADGET=1; 0 stays only for the native-only builds that the native-KIS removal takes out).
DBG_CFG += OBLINK
ifndef DBG_GADGET
DBG_GADGET := $(if $(and $(filter 1,$(NATIVE_KIS)),$(filter 1,$(MON_DOCKCHANNEL))),0,1)
endif
ifneq ($(filter $(DBG_GADGET),0 1),$(DBG_GADGET))
$(error DBG_GADGET must be 0 or 1)
endif
ifeq ($(DBG_GADGET),0)
ifneq ($(NATIVE_KIS),1)
$(error DBG_GADGET=0 needs NATIVE_KIS=1: without the gadget the native KIS is the only debug link)
endif
ifneq ($(MON_DOCKCHANNEL),1)
$(error DBG_GADGET=0 needs MON_DOCKCHANNEL=1: the monitor is the one on the dockchannel-uart FIFO)
endif
endif

# DWC3_OUT_UPDXFER=1 (default; src/dbg/dbg_dwc3.h): the debug core's bulk OUT endpoint gets an UpdateTransfer after every re-arm of its TRBs and from the watchdog when it has
# been quiet with the hardware owning TRBs. 0: the old behaviour, a re-arm waits for an XferNotReady.
DWC3_OUT_UPDXFER ?= 1
ifneq ($(filter $(DWC3_OUT_UPDXFER),0 1),$(DWC3_OUT_UPDXFER))
$(error DWC3_OUT_UPDXFER must be 0 or 1)
endif
# DWC3_IN_KICK=1 (default; src/dbg/dbg_dwc3.h): the same for the IN endpoints (EP 0x81, 0x82): data queued, nothing completed for 2 s -> UpdateTransfer, then end and restart.
# KIS_PUSH_REARM=1 (default; src/dbg/dbg_chan.h): a push the host switched off and neither switched on nor polled for 3 s is switched on again.
# OBLink: DWC3_IN_KICK and DWC3_OUT_KICK (the OUT watchdog's quiet-endpoint UpdateTransfer; the UpdateTransfer after each OUT re-arm stays) default to 0 and DWC3_IN_SIMPLE (src/dbg/dbg_dwc3.h) to 1: no UpdateTransfer kicks, the hold gadget's one-TRB IN path (hw 2026-12-03).
DWC3_IN_KICK ?= 0
DWC3_OUT_KICK ?= 0
DWC3_IN_SIMPLE ?= 1
DWC3_OUT_SIMPLE ?= 1
DWC3_OUT_CHAIN ?= 1
DWC3_OUT_MODE_DEFAULT ?= 0

ifneq ($(filter $(DWC3_OUT_CHAIN),0 1),$(DWC3_OUT_CHAIN))
$(error DWC3_OUT_CHAIN must be 0 or 1)
endif
ifneq ($(filter $(DWC3_OUT_SIMPLE),0 1),$(DWC3_OUT_SIMPLE))
$(error DWC3_OUT_SIMPLE must be 0 or 1)
endif
ifneq ($(filter $(DWC3_OUT_KICK),0 1),$(DWC3_OUT_KICK))
$(error DWC3_OUT_KICK must be 0 or 1)
endif
ifneq ($(filter $(DWC3_IN_SIMPLE),0 1),$(DWC3_IN_SIMPLE))
$(error DWC3_IN_SIMPLE must be 0 or 1)
endif
ifneq ($(filter $(DWC3_IN_KICK),0 1),$(DWC3_IN_KICK))
$(error DWC3_IN_KICK must be 0 or 1)
endif
KIS_PUSH_REARM ?= 1
ifneq ($(filter $(KIS_PUSH_REARM),0 1),$(KIS_PUSH_REARM))
$(error KIS_PUSH_REARM must be 0 or 1)
endif
# Zero-copy GOP hardware module (src/dcp_zc.c, run once by the loader or, for the smoke, with
# "monitor call <base + dcp_zc_smoke>"); the default image does not link it. May be combined with DCP_PROBE.
ifeq ($(DCP_ZC),1)
DBG_CFG += DCP_ZC
# A/B for the freshness gate: the zero-copy GOP is Normal write-back in stage 2 (FWB) instead of Normal non-cacheable
ifeq ($(ZC_S2_WB),1)
DBG_CFG += ZC_S2_WB
endif
# Ask the DCP for the panel's 120 Hz timing mode (set_mode, op 6) once, after set_power(1) and before swap_begin; the
# console says "dcp_zc: set_mode fps 0x00780001 retcode 0x........" or "dcp_zc: set_mode skipped: <reason>". With 0 the
# image sends nothing new.
DCP_ZC_MODE120 ?= 0
ifeq ($(DCP_ZC_MODE120),1)
DBG_CFG += DCP_ZC_MODE120
endif
# 079: after an accepted 120 Hz set_mode, pin the ProMotion panel at 120 Hz: setProperty APTFixedRR (0x6b) = 2 subframes, then
# read it back (getProperty 0x6b). Console: "dcp_zc: fixed_rr set ..." and "dcp_zc: fixed_rr read back ... value 2: panel pinned
# at 120 Hz". Needs DCP_ZC_MODE120=1 to do anything. DISPLAY.md 10.18.
# 079: while a swap latches, EL2 asks the DCP (op 0x13 dcp_swap_wait_set, poll form) whether its id is still queued; console line
# "dcp_flip: dcp queue (079) ...". The guest may gate on it (op 6 x3 bit 1). DISPLAY.md 10.18.
DCP_FLIP_WAIT ?= 0
ifeq ($(DCP_FLIP_WAIT),1)
DBG_CFG += DCP_FLIP_WAIT
endif
DCP_ZC_FIXED_RR ?= 0
ifeq ($(DCP_ZC_FIXED_RR),1)
DBG_CFG += DCP_ZC_FIXED_RR
endif
# 080: every pipelined swap carries a non-zero present timestamp: op 0x11 dcp_swap_timestamp_set (ts1 = DCPF_TS1_VALUE, a time
# in the DCP's past) between swap_begin and swap_set_layer. With ts1 = 0 and APTFixedRR = 0 the pipe's push_frame
# caps the frame at 4 subframes (60 Hz) on panels other than id 0x1d (DISPLAY.md 16). Console once per second while swaps go on:
# "dcp_flip: swap ts (080) ...", with the gone-to-gone histogram of the op 0x13 polls (needs DCP_FLIP_WAIT=1 for that half).
# Only pipelined swaps (OB_DCP_FLIP_FAST=1) carry it; chained and recovery swaps are counted as untimed.
DCP_SWAP_TS ?= 0
ifneq ($(filter $(DCP_SWAP_TS),0 1),$(DCP_SWAP_TS))
$(error DCP_SWAP_TS must be 0 or 1)
endif
ifeq ($(DCP_SWAP_TS),1)
DBG_CFG += DCP_SWAP_TS
endif
endif
# Display stage 2B (src/dcp_flip.h, DISPLAY.md section 7): the hypercall EL2_HVC_FID_DCP_FLIP
# that lets agxkmd map its primaries into both display DARTs and swap the panel to them through the endpoint-0x23 session dcp_zc
# opened, the reply poll in every vCPU tick, and the flip-event edge on vGIC SPI 148. Off by default: without it the FID answers
# NOT_SUPPORTED and the image is unchanged. Needs DCP_ZC=1. Nothing runs until the guest's first call of the FID.
OB_DCP_FLIP ?= 0
# The fast path (DISPLAY.md 10.8, 7.4 variants 2B.2 + 2B.3): a swap posts swap_begin, set_layer and swap_end back to back, and the
# DCP's mailbox interrupt (AIC 1046, consumed by EL2) runs the reply poll instead of the next tick. A refusal inside a pipelined
# swap recovers as in 7.5 and turns pipelining off for the boot. The interrupt part needs USBPT=1 WLAN_BOOT=1 AGX_GUEST=1 (the
# production shape, src/dcp_zc.h DCPF_IRQ_PATH); other builds pipeline and poll from the tick. Implies OB_DCP_FLIP=1.
OB_DCP_FLIP_FAST ?= 0
ifneq ($(filter $(OB_DCP_FLIP_FAST),0 1),$(OB_DCP_FLIP_FAST))
$(error OB_DCP_FLIP_FAST must be 0 or 1)
endif
# Probe V1 (DISPLAY.md 10.8): 250 ms of read-only AIC HW_STATE sampling of disp0's and the DCP's vectors right after the boot swap,
# one console line per vector ("dcp_v1: ..."): the vector that toggles at the refresh rate is the vblank line. Needs OB_DCP_FLIP=1.
OB_DCP_VBLANK_PROBE ?= 0
ifneq ($(filter $(OB_DCP_VBLANK_PROBE),0 1),$(OB_DCP_VBLANK_PROBE))
$(error OB_DCP_VBLANK_PROBE must be 0 or 1)
endif
ifeq ($(OB_DCP_FLIP_FAST),1)
ifneq ($(OB_DCP_FLIP),1)
ifeq ($(origin OB_DCP_FLIP),command line)
$(error OB_DCP_FLIP_FAST=1 implies OB_DCP_FLIP=1, the command line says OB_DCP_FLIP=$(OB_DCP_FLIP))
endif
OB_DCP_FLIP := 1
endif
DBG_CFG += OB_DCP_FLIP_FAST
endif
# OB_DCP_FLIP_IRQ=1 (default 0; part of OB_TB_DISPLAY): the interrupt half of the fast path alone. The commands of a swap are not pipelined; the DCP's mailbox interrupt (AIC 1046) runs the poll that takes a
# reply and posts the next command, and a "held" of the gone gate is asked again at once. Allowed with OB_DCPX=1 (R-D7): one poll and one command per hold of flip_lock, try-locked, and the dcpext
# tick takes no flip lock as before. Needs the image's AIC reader, as DCPF_IRQ_PATH. The monitor's `dcpx panel off|on` switches it until the next boot.
OB_DCP_FLIP_IRQ ?= 0
ifneq ($(filter $(OB_DCP_FLIP_IRQ),0 1),$(OB_DCP_FLIP_IRQ))
$(error OB_DCP_FLIP_IRQ must be 0 or 1)
endif
ifeq ($(OB_DCP_FLIP_IRQ),1)
ifneq ($(OB_DCP_FLIP)$(USBPT)$(WLAN_BOOT)$(AGX_GUEST),1111)
$(error OB_DCP_FLIP_IRQ=1 needs OB_DCP_FLIP=1 and the image's AIC reader: USBPT=1 WLAN_BOOT=1 AGX_GUEST=1)
endif
DBG_CFG += OB_DCP_FLIP_IRQ
endif
ifeq ($(OB_DCP_VBLANK_PROBE),1)
ifneq ($(OB_DCP_FLIP),1)
$(error OB_DCP_VBLANK_PROBE=1 needs OB_DCP_FLIP=1 (its pure half is in dcp_flip_core.c))
endif
DBG_CFG += OB_DCP_VBLANK_PROBE
endif
ifneq ($(filter $(OB_DCP_FLIP),0 1),$(OB_DCP_FLIP))
$(error OB_DCP_FLIP must be 0 or 1)
endif
ifeq ($(OB_DCP_FLIP),1)
ifneq ($(DCP_ZC),1)
$(error OB_DCP_FLIP=1 needs DCP_ZC=1: the flips run on the endpoint-0x23 session of the zero-copy GOP)
endif
DBG_CFG += OB_DCP_FLIP
# the type-29 record carries the flip SPI to GPU0's _CRS (OPENBOOT_AGX_GUEST_F_DCP_FLIP); edk2_handoff.c does not include dbg_cfg.h
build/edk2_handoff.o build/agx_ext.o: CFLAGS += -DEDK2_HANDOFF_DCP_FLIP
endif
# The internal panel's brightness for Windows (src/dcp_flip.h, op 18 of the display FID, capability bit 12): the DCP's own command 0x14 on the flip service's endpoint-0x23 session,
# 2..400 nits, one command per tick period at most. Without a call of the guest nothing is sent and the panel stays as iBoot left it. Needs OB_DCP_FLIP=1. Off by default; an installed object may carry it.
OB_PANEL_BRIGHTNESS ?= 0
ifneq ($(filter $(OB_PANEL_BRIGHTNESS),0 1),$(OB_PANEL_BRIGHTNESS))
$(error OB_PANEL_BRIGHTNESS must be 0 or 1)
endif
ifeq ($(OB_PANEL_BRIGHTNESS),1)
ifneq ($(OB_DCP_FLIP),1)
$(error OB_PANEL_BRIGHTNESS=1 needs OB_DCP_FLIP=1: the command goes over the flip service's session)
endif
DBG_CFG += OB_PANEL_BRIGHTNESS
endif

# Compile out every write and flush path to the internal disk (src/nvme.c nvme_write/nvme_flush, the lifeline disk log and
# its exFAT file creation in src/lifeline.c, the log sync monitor command). On unless the build names the gate that
# allows writes: NVME_NO_WRITE=0 NVME_WRITE_GATE=<gate name>. The first NVMe console line is "nvme: build NO_WRITE=1" or
# "nvme: build NO_WRITE=0 gate=<gate>" (src/nvme.c nvme_build_banner).
# OB_PROFILE=release|gate (M2; the migration note is docs-src/developers/nvme-write-gate-migration.md). gate (the default) is the compile-time-proof class: NVME_NO_WRITE=1, every write and flush path
# compiled out, `nvme: build NO_WRITE=1`. release is the one write-capable build: the same bytes for every machine, no gate id, no constants of any disk; NVME_NO_WRITE=0, the
# set-once write latch enforced (NVME_WLATCH=1), the positive marker (src/ob_profile.c, OB_RELEASE_PROFILE=1), the banner `nvme: build WRITE-CAPABLE profile=release` and, with
# the slot decision, `nvme: build WRITE-CAPABLE profile=release lab-hold=<0|1> slot=<empty|id> window=<f>-<l>|refused <why>`. What it may write is decided at run time by the install slot.
# NVME_WRITE_GATE (a per-run gate id) is retired.
OB_PROFILE ?= gate
ifneq ($(NVME_WRITE_GATE),)
$(error NVME_WRITE_GATE is retired (M2): a write-capable image is the release profile, OB_PROFILE=release, and its window comes from the install slot. See docs-src/developers/nvme-write-gate-migration.md)
endif
ifeq ($(filter $(OB_PROFILE),gate release),)
$(error OB_PROFILE must be gate or release)
endif
ifeq ($(OB_PROFILE),release)
NVME_NO_WRITE ?= 0
NVME_WLATCH ?= 1
ifeq ($(NVME_NO_WRITE),1)
$(error OB_PROFILE=release is the write-capable profile: it cannot be NVME_NO_WRITE=1 (use OB_PROFILE=gate))
endif
ifneq ($(NVME_WLATCH),1)
$(error OB_PROFILE=release enforces the write latch: NVME_WLATCH=1)
endif
else
ifeq ($(NVME_NO_WRITE),0)
$(error NVME_NO_WRITE=0 without OB_PROFILE=release is retired (M2): a write-capable image is the release profile. See docs-src/developers/nvme-write-gate-migration.md)
endif
endif
NVME_NO_WRITE ?= 1
# the rehearsal image is a NO_WRITE build; this is first so that no write flag has to be named to see the error
NVME_REHEARSAL ?= 0
ifeq ($(NVME_REHEARSAL),1)
ifneq ($(NVME_NO_WRITE),1)
$(error NVME_REHEARSAL=1 is a NO_WRITE build)
endif
endif
DBG_CFG_VAL :=
DBG_CFG_VAL += DBG_GADGET=$(DBG_GADGET)
# TSO_GUEST_MASK=0x..: optional bit-isolation override of the guest ACTLR mask (REPORT.md H2 step 5), for the
# reviewed values only — AFP cores (AIDR bit23=1): 0x12 0x60 0x02 0x20 0x40; legacy cores: 0x02 0x10. Any other
# value refuses the build. Default empty: the full auto mask (0x72 / 0x12 by AIDR bit23). A value valid in itself
# but mismatched against the hardware's AIDR class (e.g. 0x10 on an AFP core) cannot be caught at build time:
# the runtime refuses it (el2_tso_refusal, the vCPU's actlr_refused=2), no write happens. Needs TSO_GUEST=1.
TSO_GUEST_MASK ?=
ifneq ($(TSO_GUEST_MASK),)
ifeq ($(TSO_GUEST),0)
$(error TSO_GUEST_MASK needs TSO_GUEST=1)
endif
ifneq ($(filter 0x12 0x60 0x02 0x20 0x40 0x10,$(TSO_GUEST_MASK)),$(TSO_GUEST_MASK))
$(error TSO_GUEST_MASK must be one of 0x12 0x60 0x02 0x20 0x40 (AFP) or 0x02 0x10 (legacy))
endif
DBG_CFG_VAL += TSO_GUEST_MASK=$(TSO_GUEST_MASK)
endif
# NVME_WLATCH=1 (write builds only, default 0 until .1 sets the latch at boot): both submit points of nvme.c ask the set-once write latch (src/nvme_wlatch.h)
NVME_WLATCH ?= 0
ifeq ($(NVME_NO_WRITE),1)
ifeq ($(NVME_WLATCH),1)
$(error NVME_WLATCH=1 is a write-build switch: refused with NVME_NO_WRITE=1)
endif
DBG_CFG_VAL += NVME_NO_WRITE=1
else
ifeq ($(NVME_WLATCH),1)
DBG_CFG_VAL += NVME_WLATCH_ENFORCE=1
endif
# the compile-time write marker the sources test (fail closed: a write build exists only on this positive define); the profile, not a per-run id, names it
DBG_CFG_VAL += NVME_WRITE_GATE_ID=\"release\"
DBG_CFG_VAL += OB_RELEASE_PROFILE=1
endif

# OB_GATE_IGNORE_PARENT_SLOT (the 3.1 gate image's compile switch) is retired with the gate ids: the empty-slot hardware gate runs the release profile and withholds the
# parent's slot at run time, `sideload image ... noslot` (hw-run --no-parent-slot).
OB_GATE_IGNORE_PARENT_SLOT ?= 0
ifeq ($(OB_GATE_IGNORE_PARENT_SLOT),1)
$(error OB_GATE_IGNORE_PARENT_SLOT is retired (M2): the empty-slot gate is the release profile sideloaded with `noslot` (hw-run --no-parent-slot). See docs-src/developers/nvme-write-gate-migration.md)
endif

# OB_HOLD=1 (default): the hold module (src/dbg_hold.c) brings up the m1n1 proxy's CDC gadget on usb-drd0 right after pmgr_init and stops the boot in the
# proxy, before any NVMe command, when a host sends a valid proxy request within HOLD_CONNECT_MS + HOLD_TOKEN_MS (src/hold_decide.h). OB_HOLD=0 is the sealed
# build: no proxy, no gadget, verdict always DARK (the debug core is never started). The restored proxy objects link only with OB_HOLD=1.
# The release profile never carries the hold: OB_PROFILE=release defaults OB_HOLD to 0, and OB_HOLD=1 there needs OB_LAB_HOLD=1 (a lab object, never published; the marker
# `ob-lab-hold: 1` in src/ob_profile.c is refused by tools/release/mkmanifest.py and by tests/dbg_host/check_release_marker.sh --release-elf).
ifeq ($(OB_PROFILE),release)
ifneq ($(OB_LAB_HOLD),1)
OB_HOLD ?= 0
ifeq ($(OB_HOLD),1)
$(error OB_PROFILE=release with OB_HOLD=1 needs OB_LAB_HOLD=1: the published object has no unauthenticated USB hold)
endif
endif
endif
OB_HOLD ?= 1
build/ob_profile.o build/obslot_boot.o: CFLAGS += -DOB_LAB_HOLD_VAL=$(OB_HOLD)
# OB_LAB_IMAGE=1 (default 0): a trial image for one boot over the cable. It adds the text `ob-lab-image: 1` (src/ob_profile.c), which tools/install/mkkit.py, install-object.sh and
# install-kc.sh refuse, and nothing else. Needs the release profile with the lab hold (another profile is not installable anyway).
# OB_FAULT_PANEL=1 (default 0): a diagnostic image for a new board: an unguarded fault draws its registers and the boot log's tail on the panel and halts (sideload_main.c boot_fault_halt)
OB_FAULT_PANEL ?= 0
ifeq ($(OB_FAULT_PANEL),1)
CFLAGS += -DOB_FAULT_PANEL
endif
OB_LAB_IMAGE ?= 0
ifneq ($(filter $(OB_LAB_IMAGE),0 1),$(OB_LAB_IMAGE))
$(error OB_LAB_IMAGE must be 0 or 1)
endif
ifeq ($(OB_LAB_IMAGE),1)
ifneq ($(OB_PROFILE)$(OB_LAB_HOLD)$(OB_HOLD),release11)
$(error OB_LAB_IMAGE=1 needs OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=1)
endif
build/ob_profile.o: CFLAGS += -DOB_LAB_IMAGE
endif
# OB_SIDELOAD_OWN_PIN=1 (owner decision 2026-12-06; default 0; src/obslot_boot.h): a SIDELOADED release lab image whose parent's slot pins no N1 file takes the N1 pin (n1_size,
# n1_sha256, esp_guid, nothing else) from its own package slot, when that slot parses and names the same install and volume group; EL2 still checks the blob against the pin.
# For development boots of the internal Windows only (hw-run --shadow-slot with --write-image-owner-ok). A lab object: needs OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=1, so the
# shipping builds (tools/release/ci-build.sh and tools/install/build-install-object.sh pass OB_HOLD=0, tools/build_release_image.sh has no lab hold) cannot carry it; the image
# then carries `ob-sideload-own-pin: 1` (src/obslot_boot.c), which mkmanifest.py, seal.py, check_release_marker.sh and those scripts refuse. Unset: dbg_cfg.h and the image are unchanged.
OB_SIDELOAD_OWN_PIN ?= 0
ifeq ($(filter $(OB_SIDELOAD_OWN_PIN),0 1),)
$(error OB_SIDELOAD_OWN_PIN must be 0 or 1)
endif
ifeq ($(OB_SIDELOAD_OWN_PIN),1)
ifneq ($(OB_PROFILE),release)
$(error OB_SIDELOAD_OWN_PIN=1 is for a sideloaded release lab image: it needs OB_PROFILE=release)
endif
ifneq ($(OB_LAB_HOLD)$(OB_HOLD),11)
$(error OB_SIDELOAD_OWN_PIN=1 is a lab object, never sealed or published: it needs OB_LAB_HOLD=1 and OB_HOLD=1)
endif
ifeq ($(RELEASE),1)
$(error OB_SIDELOAD_OWN_PIN=1 is not allowed in a RELEASE image)
endif
DBG_CFG_VAL += OB_SIDELOAD_OWN_PIN=1
endif
# OB_KEYSET (release profile): the Secure Boot key-set id the object prints as `sb: keyset <name>` at boot (src/ob_profile.c). It is the same text as secureboot_keyset in
# seal.json, so `hw-run --expect-keyset` compare equal text. Characters [A-Za-z0-9._=: -] only; default `unset`.
OB_KEYSET ?= unset
ifeq ($(shell printf '%s' '$(OB_KEYSET)' | grep -c '^[A-Za-z0-9._=: -][A-Za-z0-9._=: -]*$$'),0)
$(error OB_KEYSET must be non-empty and use only [A-Za-z0-9._=: -])
endif
build/ob_profile.o: CFLAGS += '-DOB_KEYSET_VAL="$(OB_KEYSET)"'
# OB_HOLD_PLAIN (src/dbg_hold.c): 0 = the VDM/KIS hold, unchanged (default); 1 = the OBLink plain-USB hold (no VDM read, a bus reset plus the host's DTR handshake holds); 2 = hybrid (the VDM record decides as in 0, a bus reset without it needs the handshake).
OB_HOLD_PLAIN ?= 0
ifeq ($(filter $(OB_HOLD_PLAIN),0 1 2),)
$(error OB_HOLD_PLAIN must be 0, 1 or 2)
endif
# The hold's build defaults (src/hold_cfg.h; the NVRAM setting ob-hold overrides each of them at run time): OB_HOLD_WIN_MS = gadget up to first bus reset (500..60000, default 1500 =
# HOLD_CONNECT_MS), OB_HOLD_POLL = 1 runs the main loop's hpm poll (port watch, role ladder) inside the hold's idle hook (default 0). OB_HPM_ARM (below) is the third: UFPf + KDP at the start.
OB_HOLD_WIN_MS ?= 1500
OB_HOLD_POLL ?= 0
ifeq ($(filter $(OB_HOLD_POLL),0 1),)
$(error OB_HOLD_POLL must be 0 or 1)
endif
ifneq ($(shell test $(OB_HOLD_WIN_MS) -ge 500 -a $(OB_HOLD_WIN_MS) -le 60000 && echo ok),ok)
$(error OB_HOLD_WIN_MS must be 500..60000)
endif
build/dbg_hold.o: CFLAGS += -DOB_HOLD_PLAIN=$(OB_HOLD_PLAIN) -DOB_HPM_ARM=$(OB_HPM_ARM) -DOB_HOLD_WIN_MS=$(OB_HOLD_WIN_MS) -DOB_HOLD_POLL=$(OB_HOLD_POLL)
# OB_WDT_ARM=1 with OB_HOLD_PLAIN=1 or 2: the watchdog policy line of src/wdt.c (wdt_report_arm_request). Default 0. The arm-and-pet recipe is not known (observation/K29), so the line only reports the
# banks' state and the watchdog stays disarmed; see tools/oblink/PROTOCOL.md.
OB_WDT_ARM ?= 0
ifeq ($(filter $(OB_WDT_ARM),0 1),)
$(error OB_WDT_ARM must be 0 or 1)
endif
ifeq ($(OB_WDT_ARM)$(OB_HOLD_PLAIN),10)
$(error OB_WDT_ARM=1 needs OB_HOLD_PLAIN=1 or 2)
endif
build/main.o: CFLAGS += -DOB_WDT_ARM=$(OB_WDT_ARM)
# the menu's bottom-right build string names the version the image was built from (same tag as build_tag.h)
OB_BUILD_TAG := $(shell ./version.sh 2>/dev/null | sed -n 's/.*"\(.*\)".*/\1/p' | cut -c1-40)
ifneq ($(OB_BUILD_TAG),)
build/ui_model.o: CFLAGS += -DOB_BUILD_TAG=\"$(OB_BUILD_TAG)\"
endif
ifeq ($(filter $(OB_HOLD),0 1),)
$(error OB_HOLD must be 0 or 1 (got $(OB_HOLD)))
endif
DBG_CFG_VAL += OB_HOLD=$(OB_HOLD)

# OB_STANDALONE=1: this object reads OpenBoot's NVRAM settings (ob-autoboot, ob-default, ob-timeout, ob-lastfail; src/ob_settings.c). With ob-autoboot=1 and
# a default that is found, the boot policy (src/boot_policy.c) starts that entry when the launch time comes (the later of 10 s after the main loop starts,
# the keyboard ready + 500 ms and ob-timeout); Space, ob.boot=menu, a resume flag, an ob. token, three failures in a row or no usable setting say menu.
# 0 (default): a development image never reads the settings and with no instruction sits in its menu as before.
OB_STANDALONE ?= 0
ifeq ($(filter $(OB_STANDALONE),0 1),)
$(error OB_STANDALONE must be 0 or 1 (got $(OB_STANDALONE)))
endif
DBG_CFG_VAL += OB_STANDALONE=$(OB_STANDALONE)

# OB_SETTINGS_WRITE=1: the settings writer (src/ob_settings_write.c) may write OpenBoot's ob-* NVRAM variables (hardware gate N2, after the maintainer's
# go). 0 (default, every other build): every call of it is refused before the flash is read, and the NVRAM commit itself refuses ob-* variables.
# altboot's one-shot alt-boot-volume is not behind this flag.
OB_SETTINGS_WRITE ?= 0
ifeq ($(filter $(OB_SETTINGS_WRITE),0 1),)
$(error OB_SETTINGS_WRITE must be 0 or 1 (got $(OB_SETTINGS_WRITE)))
endif
DBG_CFG_VAL += OB_SETTINGS_WRITE=$(OB_SETTINGS_WRITE)

# OB_SECUREBOOT_DEFAULT=1: the internal-Windows boot (boot-policy target INTERNAL: the menu's "Windows (internal)" and the stored default) asks the firmware
# for Secure Boot ON without any boot-command-line token, so an installed object always boots a Windows whose CKS policy is armed with Secure Boot on.
# The boot command line's ob.secureboot=off|0 still turns it off for one boot, ob.secureboot=on|1 turns it on for any target. 0 (default): nothing changes,
# Secure Boot is only the one-shot ob.secureboot=1|on request.
OB_SECUREBOOT_DEFAULT ?= 0
ifeq ($(filter $(OB_SECUREBOOT_DEFAULT),0 1),)
$(error OB_SECUREBOOT_DEFAULT must be 0 or 1 (got $(OB_SECUREBOOT_DEFAULT)))
endif
DBG_CFG_VAL += OB_SECUREBOOT_DEFAULT=$(OB_SECUREBOOT_DEFAULT)

# OB_FAIL_TEST=<1..6> (test builds only): 20 s after the launch the guest vCPUs' tick raises failure <n> (src/el2_guest.c fail_test_tick), for the
# failure-policy gate. Never in an image that can write the disk as the installed boot object.
OB_FAIL_TEST ?=
ifneq ($(OB_FAIL_TEST),)
ifeq ($(filter $(OB_FAIL_TEST),1 2 3 4 5 6),)
$(error OB_FAIL_TEST must be 1..6 (got $(OB_FAIL_TEST)))
endif
ifeq ($(OB_STANDALONE)$(NVME_NO_WRITE),10)
$(error OB_FAIL_TEST is a test build: refused with OB_STANDALONE=1 NVME_NO_WRITE=0)
endif
DBG_CFG_VAL += OB_FAIL_TEST=$(OB_FAIL_TEST)
endif

# EL2_DRAM_XN=1 (default): on a core without SPRR (the M5 family) EL2's identity map of DRAM is execute-never except the image, so that a
# speculative instruction fetch cannot reach DRAM the application processor may not read (src/mmu_pt.c). Code the
# host puts in RAM runs through its REGION_RX_EL1 view; "call" and "payload run" translate the address. EL2_DRAM_XN=0 restores the old
# DWC3_FROZEN_RECOVER=1 / DWC3_WEDGE_RECOVER=1 (defaults; src/dbg/dbg_dwc3.h): the two automatic re-enumerations that act without DBG_USB_AUTORECOVER ("both directions frozen" and "endpoint commands
# kept timing out"). 0 leaves a wedged link wedged, for diagnosis (`usb reset` in the monitor still restarts it); the OBLink diagnostic candidate builds with both 0.
DWC3_FROZEN_RECOVER ?= 1
DWC3_WEDGE_RECOVER ?= 1
ifneq ($(filter $(DWC3_FROZEN_RECOVER),0 1),$(DWC3_FROZEN_RECOVER))
$(error DWC3_FROZEN_RECOVER must be 0 or 1)
endif
ifneq ($(filter $(DWC3_WEDGE_RECOVER),0 1),$(DWC3_WEDGE_RECOVER))
$(error DWC3_WEDGE_RECOVER must be 0 or 1)
endif
# RWX map for a hardware bisect (the console says "MMU: EL2 DRAM execute-never: OFF"). SPRR cores are never changed.
EL2_DRAM_XN ?= 1
ifneq ($(filter $(EL2_DRAM_XN),0 1),$(EL2_DRAM_XN))
$(error EL2_DRAM_XN must be 0 or 1)
endif
DBG_CFG_VAL += EL2_DRAM_XN=$(EL2_DRAM_XN)
DBG_CFG_VAL += DWC3_OUT_UPDXFER=$(DWC3_OUT_UPDXFER) DWC3_IN_KICK=$(DWC3_IN_KICK) DWC3_OUT_KICK=$(DWC3_OUT_KICK) DWC3_IN_SIMPLE=$(DWC3_IN_SIMPLE) DWC3_OUT_SIMPLE=$(DWC3_OUT_SIMPLE) DWC3_OUT_CHAIN=$(DWC3_OUT_CHAIN) DWC3_OUT_MODE_DEFAULT=$(DWC3_OUT_MODE_DEFAULT) KIS_PUSH_REARM=$(KIS_PUSH_REARM)
DBG_CFG_VAL += DWC3_FROZEN_RECOVER=$(DWC3_FROZEN_RECOVER) DWC3_WEDGE_RECOVER=$(DWC3_WEDGE_RECOVER)
# Two more tightenings, both need EL2_DRAM_XN=1 and both can be bisected alone: EL2_DRAM_DENY=0 keeps the carve-outs above the top of normal RAM in
# EL2's map and the guard bands in stage 2 (the TZ pages region-id-2/-4/-15 leave the maps either way); EL2_EXEC_POOL=0 maps the executable
# REGION_RX_EL1 view over all of normal RAM again instead of the pool `execpool` names (EL2_EXEC_POOL_MIB MiB, default 2).
# A Linux next stage (kboot.c, kboot_gpu.c) reads the sgx and boot-object regions the deny set takes out of EL2's map: unsupported with EL2_DRAM_DENY=1.
# Whatever EL2 dereferences that a coprocessor handed over (RTKit preset-IOVA buffers, rtkit.c) is checked with mmu_el2_readable and refused, not faulted on.
EL2_DRAM_DENY ?= 1
EL2_EXEC_POOL ?= 1
ifneq ($(filter $(EL2_DRAM_DENY),0 1),$(EL2_DRAM_DENY))
$(error EL2_DRAM_DENY must be 0 or 1)
endif
ifneq ($(filter $(EL2_EXEC_POOL),0 1),$(EL2_EXEC_POOL))
$(error EL2_EXEC_POOL must be 0 or 1)
endif
EL2_EXEC_POOL_MIB ?= 2
# the guard bands below the TZ regions (EL2's map and the guest's stage 2), alone: follows EL2_DRAM_DENY unless set
EL2_TZ_BANDS ?= $(EL2_DRAM_DENY)
ifneq ($(filter $(EL2_TZ_BANDS),0 1),$(EL2_TZ_BANDS))
$(error EL2_TZ_BANDS must be 0 or 1)
endif
# hardware bisect of the deny set: deny only entries [LO, HI) of the denied list (ADT order); the default is all
EL2_DENY_LO ?= 0
EL2_DENY_HI ?= 100000
# plain decimals, at most six digits, no sign and no leading zero (C would read 08 as octal): a negative LO compared as unsigned and denied nothing, silently
ifneq ($(shell echo "$(EL2_DENY_LO)" | grep -Ec '^(0|[1-9][0-9]{0,5})$$'),1)
$(error EL2_DENY_LO must be a non-negative decimal of at most six digits)
endif
ifneq ($(shell echo "$(EL2_DENY_HI)" | grep -Ec '^(0|[1-9][0-9]{0,5})$$'),1)
$(error EL2_DENY_HI must be a non-negative decimal of at most six digits)
endif
ifneq ($(shell test "$(EL2_DENY_LO)" -le "$(EL2_DENY_HI)" && echo ok),ok)
$(error EL2_DENY_LO must be <= EL2_DENY_HI (LO <= HI))
endif
DBG_CFG_VAL += EL2_TZ_BANDS=$(EL2_TZ_BANDS) EL2_DENY_LO=$(EL2_DENY_LO) EL2_DENY_HI=$(EL2_DENY_HI)
ifneq ($(shell echo "$(EL2_EXEC_POOL_MIB)" | grep -Ec '^[1-9][0-9]*$$'),1)
$(error EL2_EXEC_POOL_MIB must be a positive number of MiB)
endif
DBG_CFG_VAL += EL2_DRAM_DENY=$(EL2_DRAM_DENY) EL2_EXEC_POOL=$(EL2_EXEC_POOL) EL2_EXEC_POOL_MIB=$(EL2_EXEC_POOL_MIB)

# NVME_GPT_POLICY: what a guest WRITE to a GPT LBA does. refuse (default, every build): it is refused like any write outside the window.
# validate: the write is staged and judged whole by src/nvme_med_gpt.c, then committed backup first; a write build only, maintainer decision.
NVME_GPT_POLICY ?= refuse
ifeq ($(filter $(NVME_GPT_POLICY),refuse validate),)
$(error NVME_GPT_POLICY must be refuse or validate)
endif
ifeq ($(NVME_GPT_POLICY),validate)
ifeq ($(NVME_NO_WRITE),1)
$(error NVME_GPT_POLICY=validate needs a write build (maintainer decision))
endif
DBG_CFG += NVME_GPT_VALIDATE
endif

# CPUSPEED_EXT=1 (src/cpuspeed.c, cpuspeed_hw.c): the CPUSPEED handoff record (type 19). At `uefi launch` each cluster's PSC word is READ once
# (guarded, nothing is written) and the record carries the processor name, the guest CPU to cluster map and each cluster's boot speed in MHz
# (PSC index + the ADT p-state table) and its table maximum; the firmware (OpenBootSmbiosDxe) turns it into SMBIOS Type 4/Type 7 structures. Needs an FD built from a tree
# that has OPENBOOT_EXT_CPUSPEED: an older FD's validator refuses the record (a newer FD skips a record version it does not know,
# and boots without the record from an older hypervisor).
ifeq ($(CPUSPEED_EXT),1)
DBG_CFG += CPUSPEED_EXT
endif

# AGX_PWRPROBE=1 (src/dbg/dbg_agxpwr.c, stream A task A9-PWR): the `agxpwr` monitor command of the debug core, a fixed step with no
# arguments, MAINLOOP only. It powers the GPU's GFX PMGR domain the way ApplePMGR does for the sgx gate (AFR, GPX, GFX, each
# (old & 0xfffffcf0) | 0xf with an 8 ms wait for bits 7:4 == 0xf, a word already on is not written), then reads the stream-A probe
# table (win/gpu/agxkmd/core/agx_probe.c rows plus four hw-queue rows) only if ps_gfx reads on. Volatile register writes only: the three
# PS words 0x2300e80100, 0x2300e80000, 0x2300e80110; nothing is powered off, the GPU firmware is not started. Not a default; the default
# image does not link it and has no `agxpwr` command.
AGX_PWRPROBE ?= 0
ifneq ($(filter $(AGX_PWRPROBE),0 1),$(AGX_PWRPROBE))
$(error AGX_PWRPROBE must be 0 or 1)
endif
ifeq ($(AGX_PWRPROBE),1)
DBG_CFG += AGX_PWRPROBE
endif

# AGX_LOG_IN_INFO=1 (H2-INIT6 info-at-stop): the `info` monitor reply additionally carries the existing
# validated `hwprobe agxlog` answer (the KMD guest-RAM P-LOG reader, src/dbg/dbg_hwprobe.c; AGX_LOG_IN_INFO
# appends it in cmd_info), so the run's info-at-stop.txt capture shows the agxkmd log when a guest failure
# (the Code43 black panel) stops hw-run before --health-extra. Read-only: the only accesses are the hwprobe rd
# callback and the EL2-readability gate, the same pair `hwprobe agxlog` uses; same validation/fault stops.
# Needs HWPROBE=1 (the reader is not linked otherwise). Not a default: with the flag off the `info` reply is
# byte-identical to a build without this flag.
AGX_LOG_IN_INFO ?= 0
ifneq ($(filter $(AGX_LOG_IN_INFO),0 1),$(AGX_LOG_IN_INFO))
$(error AGX_LOG_IN_INFO must be 0 or 1)
endif
ifeq ($(AGX_LOG_IN_INFO),1)
ifneq ($(HWPROBE),1)
$(error AGX_LOG_IN_INFO=1 needs HWPROBE=1)
endif
DBG_CFG += AGX_LOG_IN_INFO
endif

# AGX_FWBOOT=1 (gpu-real milestone 1, src/agx_fwboot.c): the `agxfw` monitor commands. The Windows driver core (win/gpu/agxkmd/core,
# compiled unchanged through src/agxcore/*.c) runs its armed bring-up ladder on the main core at EL2, before any guest: PMGR
# AFR/GPX/GFX on, UAT ctx-0 record, firmware init buffers and the register window in the shared-L2 slot, handoff magic, gfx-ASC RUN,
# RTKit handshake, init word, ready, ack; then `agxfw poll`, `agxfw stat`, `agxfw log`. Volatile register and RAM writes only, nothing
# powered off, the firmware is left running, so `uefi launch` is refused after a boot attempt and the run ends in a reset. Needs
# AGX_EXT=1 (the gfx carve-outs must stay in EL2's map). Not a default; the default image links none of it.
AGX_FWBOOT ?= 0
AGX_FBC ?= 1
AGX_RENDER ?= 1
ifneq ($(filter $(AGX_RENDER),0 1),$(AGX_RENDER))
$(error AGX_RENDER must be 0 or 1)
endif
ifneq ($(filter $(AGX_FWBOOT),0 1),$(AGX_FWBOOT))
$(error AGX_FWBOOT must be 0 or 1)
endif
ifeq ($(AGX_FWBOOT),1)
DBG_CFG += AGX_FWBOOT
endif

# AGX_EXT=1 (GPU S1-A): the Windows GPU device surface of the Apple AGX G17X. Sets EDK2_HANDOFF_LAYOUT_AGX at `uefi launch`, so the
# handoff carries the OPENBOOT_EXT_AGX record (type 18; edk2_handoff.c produce_agx fills it from the ADT /arm-io/sgx gfx-* properties
# via agx_ext_fill), the uefi_launch prepare plans the gfx-* DRAM reservations against the EL2-owned ranges (agx_reserve.c; a named
# overlap/misalignment refuses the launch) and the EL2 launch installs the AIC->vGIC forwarder rows for AIC 2800/2463/2465
# (agx_irqfwd.c via el2_agx_fwd.c; INTIDs 140/141/142). The AIC 450 drain row stays disabled: no proven KMD ring-ready event, so
# agx_fwd_default_rows is called with with_450 = false and agx_ext_fill refuses OPENBOOT_AGX_FLAG_DRAIN_ROW_LIVE (tested). S1-B: the
# gpu allow list (el2_agx_map.c) validates the /arm-io/sgx gfx-* _DSM carve-outs against the TrustZone regions, their guard bands and
# the deny set in the deny-set builder itself (tz_map.c, under AGX_EXT; run gpu-s1-h1b-mem: an mcc.c copy was compiled out — mcc.c
# never saw AGX_EXT — and the gfx carve-outs left EL2's map) and keeps exactly the claimed whole carve-out entries readable at EL2
# (the bounded alternative to EL2_DRAM_DENY=0); uefi_launch prepare re-validates and refuses the launch on a collision. Not a
# default; the default image publishes no GPU. The AGX SSDT (SsdtAgx.c) rides the record: no record, no table.
AGX_EXT ?= 0
ifneq ($(filter $(AGX_EXT),0 1),$(AGX_EXT))
$(error AGX_EXT must be 0 or 1)
endif
ifeq ($(AGX_EXT),1)
DBG_CFG += AGX_EXT
else
ifeq ($(AGX_FWBOOT),1)
$(error AGX_FWBOOT=1 needs AGX_EXT=1)
endif
endif

# AGX_GUEST=1 (task H, default 0; needs AGX_EXT=1; links dbg_agxpwr.o itself, the `agxpwr` monitor command still needs AGX_PWRPROBE=1): hand the Apple GPU to the Windows guest on purpose. At `uefi launch` the monitor
# collects the gate inputs (agx_guest.c, pure: the six rules of DESIGN.md section 6), runs the same GFX power step as `agxpwr` (dbg_agxpwr_run, no new
# register write) before the guest's first entry, prints `agx guest gate: ALLOW ...` or `agx guest gate: REFUSED: <rule>: ...` and refuses the launch on a
# refusal. Also: the GPU forwarder rows are offered when the USB pass-through table is empty (gap 3), the gfx1 shared-ro region joins the planner / allow
# list and rides a new record (type 29, EDK2_HANDOFF_LAYOUT_AGX_GUEST) to `_DSM` function 2, and the built stage-2 tables are checked for the ANS / SART
# ranges. The default image is unchanged. AGX_GUEST=1 with AGX_FWBOOT=1 is allowed: rule 1 refuses the launch once `agxfw boot` ran.
#   AGX_GUEST_FW1_IRQ=1  (needs AGX_GUEST=1) the four gfx1-asc lines AIC 2801..2804 -> INTID 144..147 (level) in the forwarder and, through the record, in the GPU0 node
#   AGX_GUEST_DISK_OK=1  (needs AGX_GUEST=1) the maintainer's switch for rule 6: an image that can write to the disk may hand the GPU over (the GPU has no IOMMU, DESIGN.md section 7)
AGX_GUEST ?= 0
AGX_GUEST_FW1_IRQ ?= 0
AGX_GUEST_DISK_OK ?= 0
$(foreach f,AGX_GUEST AGX_GUEST_FW1_IRQ AGX_GUEST_DISK_OK,$(if $(filter $($(f)),0 1),,$(error $(f) must be 0 or 1)))
ifeq ($(AGX_GUEST),1)
ifneq ($(AGX_EXT),1)
$(error AGX_GUEST=1 needs AGX_EXT=1 (the GPU node, the forwarder and the gfx allow list are AGX_EXT's))
endif
DBG_CFG += AGX_GUEST
ifeq ($(AGX_GUEST_FW1_IRQ),1)
DBG_CFG += AGX_GUEST_FW1_IRQ
endif
ifeq ($(AGX_GUEST_DISK_OK),1)
DBG_CFG += AGX_GUEST_DISK_OK
endif
else
ifneq ($(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK),00)
$(error AGX_GUEST_FW1_IRQ=1 and AGX_GUEST_DISK_OK=1 need AGX_GUEST=1)
endif
endif

# CPU frequency, temperature and fans (stream B; ). Every switch is off by
# default and the default image links none of its objects. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2
# (ACPI CPPC with EL2-backed registers), later a native Windows driver. tests/dbg_host/check_cpuperf_nowrite.sh checks the refusals below.
#   HWPROBE=1          read-only `hwprobe` monitor table
#   SMC_INIT_PROBE=1   SMC session (adopts the trackpad AFE session, design.md section 21) and the read-only request engine
#   SMC_SESSION_OWN=1  the session may run the AFE's own recipe when the AFE path never started (needs SMC_INIT_PROBE=1; object compiles only, U-B25)
#   SMC_KEY_PROBE=1    read-only SMC key walk (needs SMC_INIT_PROBE=1)
#   SMC_PROBE_UI=1     probe-stage call site: the UI loop runs the session and key walk once, then a repeat walk, with no `uefi launch` (needs SMC_KEY_PROBE=1; test/m5-pro-thermal-probe)
#   CPUPERF_GUARD=1    thermal guard (needs SMC_INIT_PROBE=1)
#   CPUPERF_TSENS=1    guard input from the cluster temperature sensors (G-TS), needs CPUPERF_GUARD=1
#   CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=<gate name>   the only build with a PSC store (src/cpuperf_psc_hw.c); needs CPUPERF_GUARD=1
#   CPUPERF_RAISE=1    the monitor commands `cpuperf raise <cluster> <idx>` (one volatile PSC request behind the guard) and `cpuperf bias <mC>`
#                      (test only), with the probe-stage tick as the guard's tick host and the dead-man's judge; needs CPUPERF_GUARD=1,
#                      CPUPERF_TSENS=1 and SMC_PROBE_UI=1, and it IS a PSC_WRITE image: CPUPERF_PSC_WRITE is set, and the gate word defaults to
#                      `cpu-raise` (the banner then reads `cpuperf: build PSC_WRITE=1 gate=cpu-raise`) unless CPUPERF_PSC_GATE names another
#   CPUPERF_LAUNCH=1   static high p-state at launch behind the guard (needs CPUPERF_PSC_WRITE=1); 2 is reserved
#   CPUPERF_EXT=1      CPUPERF handoff record (type 16)
#   CPUPERF_HOST=svc|tick  runtime host of the guard, policy and PSC sequencer (design.md section 26): svc, the EL2 service core
#                      (default unless INPUT_SVC=tick); tick, every vCPU's EL2 tick under a gate and a try-lock (needs CPUPERF_GUARD=1
#                      to matter; the dead-man is judged on every vCPU tick in both hosts)
#   PMP_M5B=1          one-attempt `pmp-m5b` hold-state start of the iBoot-preloaded T6050 PMP (plan 2026-11-15-pmp-m5b.md, design
#                      stage M5B): at most two bootargs stores (DIDB=0x0c, DIVD=1, only when different), no-write dart-pmp0 adoption,
#                      rtkit_boot_bounded as the sole RUN; write-class (tools/install/write-path-identity.sh), not in RELEASE and not
#                      in the default image
# WLAN_UP=1 (src/wlan_up.h, test images only, never RELEASE): the monitor commands `wlan up|port|cfg|log` that bring apcie0 port 0 (the
# Apple N1 Wi-Fi/BT module) up at the hold: the bounded engine of a development stream (stages 0..3, the gP13 power write through the image's SMC
# engine) and the macOS port order to a trained link and the endpoint's configuration space. Needs the SMC session (SMC_INIT_PROBE=1 or
# CPUPERF_GUARD=1).
ifeq ($(WLAN_UP),1)
ifeq ($(RELEASE),1)
$(error WLAN_UP=1 is a test image: not with RELEASE=1)
endif
ifeq ($(OB_PROFILE),release)
$(error WLAN_UP=1 is a test image: not with OB_PROFILE=release (its monitor path `wlan boot <len>` sends an unpinned blob))
endif
ifeq ($(or $(filter 1,$(SMC_INIT_PROBE)),$(filter 1,$(CPUPERF_GUARD))),)
$(error WLAN_UP=1 needs the SMC session (SMC_INIT_PROBE=1 or CPUPERF_GUARD=1))
endif
DBG_CFG += WLAN_UP
build/soc/t6050/apcie_t6050_bringup.o: CFLAGS += -DPCIE_WLAN_PWR_LINK
# the image has about 60 KiB of room left under check_image_layout's headroom: the probe's objects are built for size
build/wlan_up.o build/apcie_smc_gp13.o build/apcie_smc_pwr.o build/apcie_smcfn.o build/soc/t6050/apcie_t6050_bringup.o build/soc/t6050/apcie_t6050_ctrl.o build/soc/t6050/apcie_t6050_params.o build/soc/t6050/apcie_t6050_ps.o build/apcie_tunables.o: CFLAGS += -Oz
endif
# WLAN_BOOT=1 (src/wlan_boot.h, default off): EL2 boots the N1 module at the UEFI launch (power and link at launch, the firmware images when
# the firmware hands over the blob it read from the ESP, hypercall EL2_HVC_FID_WLAN_FW) and passes its Bluetooth function 01:00.2 to the guest
# as the only device of a PCI segment (ECAM window at WLAN_BOOT_ECAM_IPA, the OPENBOOT_EXT_WLAN record). Needs the SMC session; not with the
# WLAN_UP probe (both drive the same port and both define the SMC message builders).
ifeq ($(WLAN_BOOT),1)
ifeq ($(WLAN_UP),1)
$(error WLAN_BOOT=1 and WLAN_UP=1 drive the same port: one of them)
endif
ifeq ($(or $(filter 1,$(SMC_INIT_PROBE)),$(filter 1,$(CPUPERF_GUARD))),)
$(error WLAN_BOOT=1 needs the SMC session (SMC_INIT_PROBE=1 or CPUPERF_GUARD=1))
endif
DBG_CFG += WLAN_BOOT
build/soc/t6050/apcie_t6050_bringup.o: CFLAGS += -DPCIE_WLAN_PWR_LINK
build/edk2_handoff.o: CFLAGS += -DEDK2_HANDOFF_WLAN
build/wlan_boot.o build/wlan_dart.o build/wlan_vcfg.o build/wlan_msi.o build/apcie_smc_gp13.o build/apcie_smc_pwr.o build/apcie_smcfn.o build/soc/t6050/apcie_t6050_bringup.o build/soc/t6050/apcie_t6050_ctrl.o build/soc/t6050/apcie_t6050_params.o build/soc/t6050/apcie_t6050_ps.o build/apcie_tunables.o: CFLAGS += -Oz
# the monitor (55 KiB of .text at -O2, 36 KiB at -Oz, no new undefined symbol) pays for the diagnostics: the .text of the production image sat just under a 16 KiB
# step of openboot-raw.ld, and the poll, its table snapshot and `wlanpt poll` crossed it (the step moved .bss up by 64 KiB: check_image_layout headroom FAIL)
build/dbg/dbg_mon.o: CFLAGS += -Oz
# WLAN_S3_SUPER=1 (diagnostic image for the maintainer's boot, the project notes): stream 3 (Bluetooth) also maps the blob, the secondary memory, the image
# table and the MSI page, exactly as stream 1 does (the EL2 probe's one table served every stream), and the blob stays mapped after the hand-over.
ifeq ($(WLAN_S3_SUPER),1)
DBG_CFG += WLAN_S3_SUPER
endif
# WLAN_S3_TRAP=1 (on top of WLAN_S3_SUPER, bt8): every page of stream 3's 40-bit IOVA space the plan does not map goes to an EL2-held scratch page filled with a marker
# (wlan_plan.h, wlan_dart_trap), and the diagnostics poll checks the scratch pages: a stray DMA write shows as the first change, a stray read as the abort that does not come.
ifeq ($(WLAN_S3_TRAP),1)
ifneq ($(WLAN_S3_SUPER),1)
$(error WLAN_S3_TRAP=1 needs WLAN_S3_SUPER=1)
endif
DBG_CFG += WLAN_S3_TRAP
endif
# WLAN_S3_ZALIAS=1 (on top of WLAN_S3_SUPER, bt9, exclusive with TRAP): only the unmapped pages of the EL2-reserved IOVA gigabyte [0x40000000, 0x80000000) map to one zero page; the poll logs any write to it
ifeq ($(WLAN_S3_ZALIAS),1)
ifneq ($(WLAN_S3_SUPER),1)
$(error WLAN_S3_ZALIAS=1 needs WLAN_S3_SUPER=1)
endif
ifeq ($(WLAN_S3_TRAP),1)
$(error WLAN_S3_ZALIAS=1 and WLAN_S3_TRAP=1 are mutually exclusive)
endif
DBG_CFG += WLAN_S3_ZALIAS
endif
# WLAN_MSI_PROBE=1 (on top of WLAN_S3_SUPER, bt12, diagnostic): the Bluetooth function's MSI is a DMA write into the held MSI page instead of the port's doorbell; the poll counts
# the writes and raises the guest's SPI for each one it sees (how often the firmware sends, apart from the port's capture)
ifeq ($(WLAN_MSI_PROBE),1)
ifneq ($(WLAN_S3_SUPER),1)
$(error WLAN_MSI_PROBE=1 needs WLAN_S3_SUPER=1)
endif
DBG_CFG += WLAN_MSI_PROBE
endif
# WLAN_MSI_REAL (2026-11-17-msi; default 1 in a WLAN_BOOT=1 build): each passed function's MSI raises its own AIC vector (the port's table entries valid, the
# INTR2AXI stream of dart-apcie0 untranslated), Wi-Fi offers the guest sixteen messages. The port-interrupt delivery (every MSI is the port's cause 19) is where
# every boot starts and what stays when the bring-up check of the vectors fails (wlan_msi.h). WLAN_MSI_REAL=0: the port-interrupt delivery only, one message.
ifeq ($(WLAN_BOOT),1)
WLAN_MSI_REAL ?= 1
endif
ifeq ($(WLAN_MSI_REAL),1)
ifneq ($(WLAN_BOOT),1)
$(error WLAN_MSI_REAL=1 needs WLAN_BOOT=1)
endif
DBG_CFG += WLAN_MSI_REAL
endif
# WLAN_MSI_TEST_DEAD=1 (diagnostic): the INTR2AXI stream is not opened, so the vectors are dead and the bring-up check must fall back to the port interrupt
ifeq ($(WLAN_MSI_TEST_DEAD),1)
ifneq ($(WLAN_MSI_REAL),1)
$(error WLAN_MSI_TEST_DEAD=1 needs WLAN_MSI_REAL=1)
endif
DBG_CFG += WLAN_MSI_TEST_DEAD
endif
# WLAN_FN1=1 (wifi1): the Wi-Fi function 01:00.1 (106b:1902) goes to the guest as well, as device 00:01.0 of the same segment: its BAR0 next to the Bluetooth one (the
# record's window doubles), DART stream 2 on the Bluetooth stream's table, its memswap working copy (msww), its real MSI capability enabled before it starts (the firmware asserts without it), an emulated MSI capability and a vendor capability with the DMA
# offset and the machine's Wi-Fi address. Its main stage is not started: the guest's driver does that.
ifeq ($(WLAN_FN1),1)
ifneq ($(WLAN_BOOT),1)
$(error WLAN_FN1=1 needs WLAN_BOOT=1)
endif
DBG_CFG += WLAN_FN1
endif
# WLAN_REENUM_RETRY=1 (opt-in; not run on hardware yet): the module's re-enumeration waits until its functions answer configuration reads, is done again when it fails (at most
# three times, wlan_retry.h), and a failed hand-over prints its last lines to the console. Without it one read right after the link decides (WLAN_BOOT_E_REENUM in about 2 % of the boots).
WLAN_REENUM_RETRY ?= 0
ifeq ($(WLAN_REENUM_RETRY),1)
ifneq ($(WLAN_BOOT),1)
$(error WLAN_REENUM_RETRY=1 needs WLAN_BOOT=1)
endif
DBG_CFG += WLAN_REENUM_RETRY
endif
# WLAN_FN1_RESET=1 (opt-in; not run on hardware yet): the guest's Wi-Fi driver can ask for a function-level reset of 01:00.1 (a dword of the vendor capability, flags bit 1 says that it
# is there): the only way back from a crashed or silent firmware without a reboot. Done in steps by the EL2 tick (wlan_fnrst.h); Bluetooth is not touched.
ifeq ($(WLAN_FN1_RESET),1)
ifneq ($(WLAN_FN1),1)
$(error WLAN_FN1_RESET=1 needs WLAN_FN1=1)
endif
DBG_CFG += WLAN_FN1_RESET
endif
# WLAN_DMA_SHIFT=<bytes> (bt10): the guest's window as the module sees it moves up by that much (IOVA = PA - 2^40 + shift); the handoff record carries the offset to the guest's driver
ifneq ($(WLAN_DMA_SHIFT),)
DBG_CFG_VAL += WLAN_BOOT_DMA_SHIFT=$(WLAN_DMA_SHIFT)
endif
# WLAN_BAR_SEQ=<mask> (bt10, diagnostic): EL2 forwards the guest's accesses to BAR0's first 8 KiB itself and logs them; bit 0: the window/context registers are not written while
# ipc_status is 0, bit 1: their reads come from EL2's copy, bit 2: ipc_control 1 is held back until the driver writes ipc_control 2, then EL2 sends control 1, waits for
# status 1, writes the registers and control 2 back to back (the order of the EL2 probe and of obbt v1)
ifneq ($(WLAN_BAR_SEQ),)
DBG_CFG_VAL += WLAN_BAR_SEQ=$(WLAN_BAR_SEQ)
endif
else
ifeq ($(WLAN_S3_SUPER),1)
$(error WLAN_S3_SUPER=1 needs WLAN_BOOT=1)
endif
ifeq ($(WLAN_S3_TRAP),1)
$(error WLAN_S3_TRAP=1 needs WLAN_BOOT=1)
endif
ifeq ($(WLAN_S3_ZALIAS),1)
$(error WLAN_S3_ZALIAS=1 needs WLAN_BOOT=1)
endif
endif
ifeq ($(HWPROBE),1)
DBG_CFG += HWPROBE
endif
# PMP_M5C=1 (plan 2026-11-15-pmp-m5c1.md): the one-attempt ApplePMPv2 hold-state run. It reuses the whole M5B
# preparation, so it implies PMP_M5B=1; the experiment stays out of RELEASE and the default image either way.
# MEMDVFS=1 (default 0 here; the production KC build turns it on): the AP side of memory/fabric DVFS on the T6050
# (src/memdvfs.h) — the PMC voter enables for the DCS and SOC rails and a load-following CLPC floor from the vCPU
# tick. MEMDVFS=0 leaves the machine at iBoot's state.
MEMDVFS ?= 0
ifeq ($(MEMDVFS),1)
DBG_CFG += MEMDVFS
else ifneq ($(MEMDVFS),0)
$(error MEMDVFS must be 0 or 1 (got $(MEMDVFS)))
endif
# MEMDVFS_GPU=1 (default 0; needs MEMDVFS=1 and AGX_EXT=1; PERF.md section 10): a guest GPU that raises its forwarded interrupts at
# MEMDVFS_GPU_IRQS or more per 100 ms period counts as busy, so the memory floor goes to 0x26 while a GPU-bound app keeps
# its CPU thread asleep (CompletionMode 1). Without it the floor follows the running-vCPU count alone.
MEMDVFS_GPU ?= 0
ifeq ($(MEMDVFS_GPU),1)
DBG_CFG += MEMDVFS_GPU
else ifneq ($(MEMDVFS_GPU),0)
$(error MEMDVFS_GPU must be 0 or 1 (got $(MEMDVFS_GPU)))
endif
ifeq ($(PMP_M5C),1)
PMP_M5B := 1
ifneq ($(RELEASE),1)
DBG_CFG += PMP_M5C
endif
endif
ifeq ($(PMP_M5B),1)
ifneq ($(RELEASE),1)
DBG_CFG += PMP_M5B
endif
endif
ifeq ($(SMC_INIT_PROBE),1)
DBG_CFG += SMC_INIT_PROBE
endif
ifeq ($(SMC_KEY_PROBE),1)
ifneq ($(SMC_INIT_PROBE),1)
$(error SMC_KEY_PROBE=1 needs SMC_INIT_PROBE=1)
endif
DBG_CFG += SMC_KEY_PROBE
endif
ifeq ($(SMC_PROBE_UI),1)
ifneq ($(SMC_KEY_PROBE),1)
$(error SMC_PROBE_UI=1 needs SMC_KEY_PROBE=1)
endif
DBG_CFG += SMC_PROBE_UI
endif
ifeq ($(CPUPERF_GUARD),1)
ifneq ($(SMC_INIT_PROBE),1)
$(error CPUPERF_GUARD=1 needs SMC_INIT_PROBE=1)
endif
DBG_CFG += CPUPERF_GUARD
endif
# CPUPERF_TSENS=1 (plan BU4-3, design.md 23.2 G-TS / 24): the EL2 service core's tick (src/cpuperf_gts_host.c, called from cpuperf_svc_hook; not the debug core, so a DARK boot
# has it too) reads the nine proven cluster temperature sites, one bounded step per call, and publishes rounds; the guard steps on them instead of SMC keys. Loads only.
# Exit path when the service core goes away: the same call from the CNTHP tick of any core (cpuperf_gts_host.h).
ifeq ($(CPUPERF_TSENS),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_TSENS=1 needs CPUPERF_GUARD=1)
endif
DBG_CFG += CPUPERF_TSENS
endif
# CPUPERF_GTS_AUTO=1: the G-TS sweep starts at boot (the mailbox word gts_enable starts at 1), as before cpu-thermal-1b; without it the sweep waits for `cpuperf gts on`.
# SMC_PROBE_UI_AUTO=1: the probe stage's SMC session and key walk start at CPUPERF_PROBE_UI_DELAY_MS, as before; without it they wait for
# `cpuperf start`. Both are off so that a probe image does nothing on its own after TADFU ready (the two suspects of the hang are separated).
ifeq ($(CPUPERF_GTS_AUTO),1)
ifneq ($(CPUPERF_TSENS),1)
$(error CPUPERF_GTS_AUTO=1 needs CPUPERF_TSENS=1)
endif
DBG_CFG += CPUPERF_GTS_AUTO
endif
# CPUPERF_FANS=1: the EL2 fan controller (src/fanctl.c). The default mode leaves the fans to the SMC (F<n>md is never written); only the
# safety-only emergency override takes them (t_eff >= 100 C for 10 s with F0Ac < 2500, or HARD; F0 ramps from F0Ac +60 RPM/s toward Mx;
# back below 92 C for 60 s); `cpuperf fans hybrid|curve|max|auto` are manual test modes. The SMC session starts at boot like with
# SMC_PROBE_UI_AUTO=1. The only SMC writer the image has (smc_eng_allow_op), only F0md F1md F0Tg F1Tg (volatile keys). Needs CPUPERF_GUARD=1.
ifeq ($(CPUPERF_FANS),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_FANS=1 needs CPUPERF_GUARD=1)
endif
DBG_CFG += CPUPERF_FANS
endif
# SMC_RESTART (src/smc_restart.c, smc_restart_core.c): the platform restart as macOS does it, for the guest's PSCI SYSTEM_RESET and the monitor's `reboot`: PMU
# boot_stage := 0, SMC key MBSE := rest then phra, the SoC watchdog's forced expiry only as the fallback after 1 s. Maintainer approval 2026-11-18 for exactly these
# writes. The default follows CPUPERF_FANS (the image that has the SMC session and the write-capable engine); SMC_RESTART=0 is the off switch: the restart is the
# watchdog alone, as before, and no code of the feature is in the image. `reboot wdt` of the monitor is the run-time switch for one reboot. Needs CPUPERF_GUARD=1.
SMC_RESTART ?= $(if $(filter 1,$(CPUPERF_FANS)),1,0)
ifneq ($(filter-out 0 1,$(SMC_RESTART)),)
$(error SMC_RESTART must be 0 or 1)
endif
ifeq ($(SMC_RESTART),1)
ifneq ($(CPUPERF_GUARD),1)
$(error SMC_RESTART=1 needs CPUPERF_GUARD=1 (the SMC session and its engine))
endif
DBG_CFG += SMC_RESTART
endif
# CPUPERF_SMC_POKE=1: the read-only SMC diagnostic (src/smcpoke.c): `cpuperf smc read <4cc>`, the SMC session starts at boot like with
# CPUPERF_FANS=1. Never writes. Needs CPUPERF_GUARD=1. The zETM/SMB feed (CPUPERF_SMC_FEED_*) was disproved and removed on 2026-11-14:
# macOS never feeds zETM and the SMC runs the fans itself.
ifeq ($(CPUPERF_SMC_POKE),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_SMC_POKE=1 needs CPUPERF_GUARD=1)
endif
DBG_CFG += CPUPERF_SMC_POKE
endif
# SMC_TELEM=1 (src/smc_telem.c, el2_smctelem.c): a periodic READ-ONLY sampler of a fixed table of SMC keys (GPU/CPU/skin temperatures, fans, power) on the guard's engine, and
# the telemetry window the guest reads (IPA 0x1F001300000, loads answered by EL2; format in src/smc_telem.h). It starts the SMC session at boot like CPUPERF_FANS=1, needs
# CPUPERF_GUARD=1 and an FD built from the same tree (handoff record type 30: OPENBOOT_ACPI_SMCTELEM publishes the \_TZ zones). No SMC write exists in any of its files.
# SMC_TELEM_GPU_PWR_KEY=<4 characters> names the SMC key that carries the GPU rail power (UNKNOWN on the M5 Pro until the discovery run, see SMC-TELEM.md); without it the
# GPU power channel is never valid.
ifeq ($(CPUPERF_FANS_GPU),1)
ifneq ($(SMC_TELEM),1)
$(error CPUPERF_FANS_GPU=1 needs SMC_TELEM=1)
endif
endif
ifeq ($(SMC_TELEM),1)
ifneq ($(CPUPERF_GUARD),1)
$(error SMC_TELEM=1 needs CPUPERF_GUARD=1)
endif
DBG_CFG += SMC_TELEM
# CPUPERF_FANS_GPU=1 (off by default, never run on hardware): the early fan override follows the hottest GPU sensor of the telemetry sampler as well as the CPU guard's
# temperature (smct_fan_temp). Same curve and thresholds; the CPU guard and its caps do not see the GPU.
ifeq ($(CPUPERF_FANS_GPU),1)
ifneq ($(CPUPERF_FANS),1)
$(error CPUPERF_FANS_GPU=1 needs CPUPERF_FANS=1)
endif
DBG_CFG += CPUPERF_FANS_GPU
endif
# SMC_TELEM_BATT_CAP=1 (the default): three more read-only rows, B0FC B0DC B0CT (battery full and design capacity, cycles), every 60 s. Without it Windows' battery
# has no capacity and so no percentage. On for the battery trial (SMC_TELEM_BATT_CAP=0 leaves them out): the byte order of these keys is not confirmed by a capture
# (smc_telem.c), and a wrong order distorts the mAh figures only, not the percentage (remaining and full come from the same value).
SMC_TELEM_BATT_CAP ?= 1
ifeq ($(SMC_TELEM_BATT_CAP),1)
DBG_CFG += SMC_TELEM_BATT_CAP
endif
# SMC_TELEM_DUMP=1: the EL2 console prints every sampled key (`smctelem: dump KEY=value ...`, 8 per line, a pass every 10 s) for the discovery of the GPU power key. Diagnostic, off by default.
ifeq ($(SMC_TELEM_DUMP),1)
DBG_CFG += SMC_TELEM_DUMP
endif
ifneq ($(strip $(SMC_TELEM_GPU_PWR_KEY)),)
ifneq ($(shell printf '%s' '$(SMC_TELEM_GPU_PWR_KEY)' | wc -c),4)
$(error SMC_TELEM_GPU_PWR_KEY must be exactly four characters)
endif
ifneq ($(shell printf '%s' '$(SMC_TELEM_GPU_PWR_KEY)' | tr -d 'A-Za-z0-9'),)
$(error SMC_TELEM_GPU_PWR_KEY must be four letters or digits)
endif
DBG_CFG_VAL += SMC_TELEM_GPU_PWR_KEY=\"$(SMC_TELEM_GPU_PWR_KEY)\"
endif
endif
ifneq ($(strip $(CPUPERF_SMC_FEED_AUTO)$(CPUPERF_SMC_FEED_KEY)$(CPUPERF_SMC_FEED_FILL)),)
$(error CPUPERF_SMC_FEED_* was removed: the zETM/SMB feed hypothesis is disproved)
endif
ifeq ($(SMC_PROBE_UI_AUTO),1)
ifneq ($(SMC_PROBE_UI),1)
$(error SMC_PROBE_UI_AUTO=1 needs SMC_PROBE_UI=1)
endif
DBG_CFG += SMC_PROBE_UI_AUTO
endif
ifeq ($(CPUPERF_RAISE),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_RAISE=1 needs CPUPERF_GUARD=1)
endif
ifneq ($(CPUPERF_TSENS),1)
$(error CPUPERF_RAISE=1 needs CPUPERF_TSENS=1)
endif
ifneq ($(SMC_PROBE_UI),1)
$(error CPUPERF_RAISE=1 needs SMC_PROBE_UI=1)
endif
DBG_CFG += CPUPERF_RAISE
CPUPERF_PSC_WRITE := 1
ifeq ($(CPUPERF_PSC_GATE),)
CPUPERF_PSC_GATE := cpu-raise
endif
ifneq ($(CPUPERF_PSC_WRITE),1)
$(error CPUPERF_RAISE=1 is a PSC_WRITE image: CPUPERF_PSC_WRITE must not be set to anything else)
endif
endif
ifeq ($(CPUPERF_PSC_WRITE),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_PSC_WRITE=1 needs CPUPERF_GUARD=1)
endif
ifeq ($(CPUPERF_PSC_GATE),)
$(error CPUPERF_PSC_WRITE=1 needs CPUPERF_PSC_GATE=<gate name>)
endif
ifneq ($(words $(CPUPERF_PSC_GATE)),1)
$(error CPUPERF_PSC_GATE must be one word without quotes)
endif
ifneq ($(findstring ",$(CPUPERF_PSC_GATE)),)
$(error CPUPERF_PSC_GATE must be one word without quotes)
endif
ifneq ($(findstring \,$(CPUPERF_PSC_GATE)),)
$(error CPUPERF_PSC_GATE must be one word without quotes)
endif
DBG_CFG += CPUPERF_PSC_WRITE
DBG_CFG_VAL += CPUPERF_PSC_GATE_ID=\"$(CPUPERF_PSC_GATE)\"
endif
CPUPERF_LAUNCH ?= 0
ifeq ($(CPUPERF_LAUNCH),2)
$(error CPUPERF_LAUNCH=2 waits for U-B13 and U-B14 (design.md section 13 A3-A4))
else ifeq ($(CPUPERF_LAUNCH),1)
ifneq ($(CPUPERF_PSC_WRITE),1)
$(error CPUPERF_LAUNCH=1 needs CPUPERF_PSC_WRITE=1)
endif
DBG_CFG_VAL += CPUPERF_LAUNCH=1u
else ifneq ($(CPUPERF_LAUNCH),0)
$(error CPUPERF_LAUNCH must be 0, 1 or 2)
endif
# TICK_NOTES_RING=1: the deferred lines of the guard, the fans, the applier and the SMC telemetry (cpuperf_notes_drain on the tick of a guest vCPU) go to the log ring only, not to the
# serial port. The port is polled at 115200 baud: the telemetry summary every 15 s holds a guest vCPU for 14 ms (seen as single long GPU frames in a game, exactly 15 s apart). The ring, the
# monitor's `log` and the debug link's console still have every line. Off by default until a hardware run has confirmed it; changes nothing in the svc host.
TICK_NOTES_RING ?= 0
ifneq ($(filter-out 0 1,$(TICK_NOTES_RING)),)
$(error TICK_NOTES_RING must be 0 or 1)
endif
ifeq ($(TICK_NOTES_RING),1)
DBG_CFG += TICK_NOTES_RING
endif
# CPUPERF_HOST (design.md 26.6): its default follows the svc-tick branch's INPUT_SVC switch, so one switch selects both hosts there;
# a tick input service has no service core to host the guard, so INPUT_SVC=tick CPUPERF_HOST=svc is refused.
CPUPERF_HOST ?= $(if $(filter tick,$(INPUT_SVC)),tick,svc)
ifeq ($(CPUPERF_HOST),tick)
ifeq ($(CPUPERF_GUARD),1)
DBG_CFG += CPUPERF_TICK_HOST
endif
else ifeq ($(CPUPERF_HOST),svc)
ifeq ($(INPUT_SVC),tick)
$(error CPUPERF_HOST=svc needs a service core (INPUT_SVC=tick has none))
endif
else
$(error CPUPERF_HOST must be svc or tick)
endif
# SMC_SESSION_OWN=1 (design.md section 21.2 SS-2): the cpuperf session may send the AFE's own recipe (AP_PWR_STATE ON, START_EP 0x20,
# INITIALIZE) when the trackpad AFE path never started. No hardware run has exercised that sender (U-B25, maintainer decision), so it is
# allowed only for single objects with a source (build/X.o with src/X.c or src/X.S, build/dbg/X.o) and build/dbg_cfg.h, a dry run
# included: every image goal (all, none named, build/openboot.bin, build/openboot-raw.elf, build/openboot.o, ...) is refused.
ifeq ($(SMC_SESSION_OWN),1)
ifneq ($(SMC_INIT_PROBE),1)
$(error SMC_SESSION_OWN=1 needs SMC_INIT_PROBE=1)
endif
ifeq ($(strip $(MAKECMDGOALS)),)
$(error SMC_SESSION_OWN=1 has no hardware entry yet (design.md section 21, U-B25))
endif
ifneq ($(strip $(filter-out build/dbg_cfg.h build/%.o,$(MAKECMDGOALS))),)
$(error SMC_SESSION_OWN=1 has no hardware entry yet (design.md section 21, U-B25))
endif
ifneq ($(strip $(foreach g,$(filter build/%.o,$(MAKECMDGOALS)),$(if $(wildcard $(g:build/%.o=src/%.c) $(g:build/%.o=src/%.S)),,$(g)))),)
$(error SMC_SESSION_OWN=1 has no hardware entry yet (design.md section 21, U-B25))
endif
DBG_CFG += SMC_SESSION_OWN
endif
# CPUPERF_CPPC=1 (native CPU frequency control, stream cpu-native): the guest's ACPI CPPC registers are served by EL2 (src/el2_cppc.c: the stage-2
# window of cppc_model.h, the pure model, the counters) and the CPPC applier of cpuperf_policy.c is the one runtime PSC writer: the guest's
# DESIRED/MINIMUM/MAXIMUM requests, the max over a cluster's enabled CPUs, clamped by the thermal guard, issued in the interlock-safe order of
# cpuperf_plan.h and verified through the DVFS status word. The CPUPERF record (CPUPERF_EXT=1, set here) declares the window and Highest = the
# cluster's table top (M 14, P 18) so an FD built with OPENBOOT_ACPI_CPUS=1 OPENBOOT_ACPI_CPPC=1 publishes _CPC. Needs the guard with G-TS and a
# PSC store (CPUPERF_RAISE=1 implies it) and a host: the service core (CPUPERF_HOST=svc) or the vCPU tick (CPUPERF_HOST=tick).
# Shim reason: Windows has no Apple DVFS driver; exit path: a native Windows driver.
ifeq ($(CPUPERF_CPPC),1)
ifneq ($(CPUPERF_GUARD),1)
$(error CPUPERF_CPPC=1 needs CPUPERF_GUARD=1)
endif
ifneq ($(CPUPERF_TSENS),1)
$(error CPUPERF_CPPC=1 needs CPUPERF_TSENS=1)
endif
ifneq ($(CPUPERF_PSC_WRITE),1)
$(error CPUPERF_CPPC=1 needs a PSC store: CPUPERF_RAISE=1 or CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=<gate name>)
endif
# (all-cores plan T0: the applier is hosted by either host. In the tick host it is stepped by the try-lock holder of the CNTHP tick of any vCPU
# (cpuperf_tick_step); it was never run there on hardware before G2, and cpuperf_tick_hook does not drain the applier's queued console events.)
CPUPERF_EXT := 1
DBG_CFG += CPUPERF_CPPC
endif
ifeq ($(CPUPERF_EXT),1)
DBG_CFG += CPUPERF_EXT
endif
# KD_VUART=1 (src/kdvuart.c, el2_kdvuart.c): a virtual PL011 for Windows kernel debugging over serial (dev mode).
# The guest sees a UART at KDV_BASE (stage-2 window, EL2 emulation), the FD publishes it in DBG2 when built with OPENBOOT_KD_VUART=1, the host moves the bytes with the monitor
# command `kd` over the debug link. The handoff's serial record then carries KDV_SERIAL_FLAGS_*: pair the image with an FD built with OPENBOOT_KD_VUART=1 (an FD without it
# refuses the record, the boot stops visibly). KD_VUART_SBSA=1 advertises the SBSA generic UART subtype (0x000E) instead of the PL011 (0x0003). Default off: the image is as without it.
KD_VUART ?= 0
ifneq ($(filter $(KD_VUART),0 1),$(KD_VUART))
$(error KD_VUART must be 0 or 1)
endif
KD_VUART_SBSA ?= 0
ifeq ($(KD_VUART),1)
DBG_CFG += KD_VUART
ifeq ($(KD_VUART_SBSA),1)
DBG_CFG_VAL += KD_VUART_SUBTYPE=0x000e
endif
else
ifeq ($(KD_VUART_SBSA),1)
$(error KD_VUART_SBSA=1 needs KD_VUART=1)
endif
endif


# S1 image variants (src/nvme_s1.c): NVME_PROBE_ONLY prints the read-only probe and parks the boot core before the launch (nvme_init is not
# called); NVME_S1_HALT also runs nvme_init, Identify NS and the read-only GPT check, then parks. The default image prints the probe only.
ifeq ($(NVME_PROBE_ONLY),1)
DBG_CFG += NVME_PROBE_ONLY
endif
ifeq ($(NVME_S1_HALT),1)
DBG_CFG += NVME_S1_HALT
endif
# NVME_S1_KC_START=1: `monitor nvme start` in a parked NVME_S1_HALT image tries the unchanged nvme_init sequence once with
# the BOOT_STATUS precheck deliberately bypassed — the KC/arex iBoot leaves ANS stopped, so the bringup gate dead-parks the
# boot. A NO_WRITE halting probe build only: the bringup gate itself is untouched and the command never retries (src/nvme_s1.c).
ifeq ($(NVME_S1_KC_START),1)
ifneq ($(NVME_S1_HALT),1)
$(error NVME_S1_KC_START=1 needs NVME_S1_HALT=1)
endif
ifneq ($(NVME_NO_WRITE),1)
$(error NVME_S1_KC_START=1 is a NO_WRITE build)
endif
DBG_CFG += NVME_S1_KC_START
endif
# NVME_KC_BOOT_START=1 (the daily KC, tools/tso-kc/build.sh): the mediator boot's bringup runs the unchanged init/Identify/GPT tail once when BOOT_STATUS
# says ANS did not boot, in a kernel-collection-layout image only (nvme_s1.h nvme_s1_kc_boot_start). Write or no-write: the opcode allowlists are unchanged.
ifeq ($(NVME_KC_BOOT_START),1)
ifeq ($(filter 1,$(NVME_MED) $(ANS_NATIVE)),)
$(error NVME_KC_BOOT_START=1 needs NVME_MED=1 or ANS_NATIVE=1: an image whose S1 brings the controller up)
endif
DBG_CFG += NVME_KC_BOOT_START
endif
# NVME_BENCH=1: after S1 and before the halt, the read-only bench and coherence probe of src/nvme_bench.c. It needs the
# halting boot: its buffers are the top 64 MiB of the guest window, which a launching boot gives to the guest.
ifeq ($(NVME_BENCH),1)
ifneq ($(NVME_S1_HALT),1)
$(error NVME_BENCH=1 needs NVME_S1_HALT=1)
endif
DBG_CFG += NVME_BENCH
endif

# NVME_HANDOFF_PROBE=1 (native ANS plan, gate G-N1): in the halting image, after S1 (and the bench), the controller is given up and taken again
# by nvme_init in three forms, two rounds each (full nvme_shutdown; RTKit session kept and attached to; RTKit quiesced), a GPT header read after each
# (src/nvme_handoff_probe.c). Reads and the init/shutdown admin commands only.
ifeq ($(NVME_HANDOFF_PROBE),1)
ifneq ($(NVME_S1_HALT),1)
$(error NVME_HANDOFF_PROBE=1 needs NVME_S1_HALT=1)
endif
DBG_CFG += NVME_HANDOFF_PROBE
endif

# ANS_NATIVE=1 (native ANS plan): the guest drives the real ANS. S1 brings the controller up and audits the GPT as in an NVME_MED image, EL2 publishes
# the read-only info page (include/ans_native.h), releases the controller in the QUIESCE form before the jump and never touches it again; the ANS and
# SART pages stay in the guest's stage 2 and the handoff's EXT_NVME record says NATIVE (src/el2_ans_native.c). Not with the mediator.
ifeq ($(ANS_NATIVE),1)
ifeq ($(NVME_MED),1)
$(error ANS_NATIVE=1 is the image without the mediator: NVME_MED=1 is refused)
endif
ifeq ($(NVME_S1_HALT),1)
$(error ANS_NATIVE=1 launches a guest: NVME_S1_HALT=1 is refused)
endif
DBG_CFG += ANS_NATIVE
# ANS_NATIVE_CRC=1 (test images): EL2 prints the CRC32 of 1 MiB at disk offsets 0 and 700 GiB before the release, for rdbench --crc in the guest
ifeq ($(ANS_NATIVE_CRC),1)
DBG_CFG += ANS_NATIVE_CRC
endif
endif
# ANS_GSTAT_SUM=1 (with ANS_NATIVE=1): the running counts of the native NVMe driver go into the log ring as one line a minute instead of a line for each change (in a game 90 % of
# the ring's bytes: 64 KB reach back 13 to 19 s). Start, stop, crash with its dump, refused WRITEs, failed commands, late completions, a request that stands and slow READs are still
# written at once (src/ans_gstat.h). Off by default until a hardware run has confirmed it.
ANS_GSTAT_SUM ?= 0
ifneq ($(filter-out 0 1,$(ANS_GSTAT_SUM)),)
$(error ANS_GSTAT_SUM must be 0 or 1)
endif
ifeq ($(ANS_GSTAT_SUM),1)
ifneq ($(ANS_NATIVE),1)
$(error ANS_GSTAT_SUM=1 needs ANS_NATIVE=1: the words come from the native NVMe driver)
endif
DBG_CFG += ANS_GSTAT_SUM
endif

# The real ANS and SART pages leave the guest's stage 2 at launch; a guest touch is a synchronous external abort and a counter
# (src/el2_s2_ans.c, src/el2_guest.c). Later tasks add the vANS mediator to the same switch.
ifeq ($(NVME_MED),1)
DBG_CFG += NVME_MED
endif
# an unattended boot hands the guest a disk whose layout EL2 audited: the mediated window (NVME_MED), or, since the maintainer's ruling of 2026-11-17 (the native
# driver is the path), the real ANS of an ANS_NATIVE image, whose internal start is refused unless the GPT audit accepted the layout (src/uefi_launch.c)
ifeq ($(OB_STANDALONE),1)
ifeq ($(filter 1,$(NVME_MED) $(ANS_NATIVE)),)
$(error OB_STANDALONE=1 needs NVME_MED=1 or ANS_NATIVE=1)
endif
endif

# NVME_REHEARSAL=1 (R1 rehearsal image): an NVME_NO_WRITE=1 image whose mediator takes every guest WRITE into a RAM overlay of NVME_REH_CAP_MIB MiB
# at the top of DRAM (src/el2_nvme_reh.c, src/nvme_med_reh.c) and publishes the whole disk as its window; no byte reaches the disk. Never a default boot.
NVME_REH_CAP_MIB ?= 1024
ifeq ($(NVME_REHEARSAL),1)
ifneq ($(NVME_MED),1)
$(error NVME_REHEARSAL=1 needs NVME_MED=1)
endif
DBG_CFG += NVME_REHEARSAL
DBG_CFG_VAL += NVME_REH_CAP_MIB=$(NVME_REH_CAP_MIB)
endif

# NVME_MED_FAULT=1: a test image with `monitor nvme drop N` that hides the next N real completions from the mediator (src/el2_nvme_med.c). Not a default, not a write build.
ifeq ($(NVME_MED_FAULT),1)
ifneq ($(NVME_MED),1)
$(error NVME_MED_FAULT=1 needs NVME_MED=1)
endif
ifneq ($(NVME_NO_WRITE),1)
$(error NVME_MED_FAULT=1 is a NO_WRITE build)
endif
DBG_CFG += NVME_MED_FAULT
endif

# USBPT_PROBE=1 (src/usbpt_probe.c): the non-destructive probe image of the USB passthrough design. At `uefi launch`, before the ports are handed over,
# it prints the DART, xHCI and AIC facts of the passed ports and parks the boot core; nothing reaches EDK2.
ifeq ($(USBPT_PROBE),1)
DBG_CFG += USBPT_PROBE
endif

# USBPT=1 (src/el2_usbpt.c, usbpt_holes.c, usbpt_dart.c, usbpt_irq.c): the real dwc3 xHCI controllers of drd1/drd2 go to the guest as they are. EL2 holds a static identity
# DART table in SID 1 of the ports' DARTs (shim S2) and forwards the AIC vector to the vGIC (shim S3); it reads and writes no USB register. Writes no disk or NVRAM.
# USBPT_HID = PNP0D10 (default) or PNP0D15 and USBPT_CCA = 0 (default) or 1 reach the handoff and the guest's ACPI node.
ifeq ($(USBPT),1)
ifeq ($(OBMEDIA),1)
$(error USBPT=1 and OBMEDIA=1 exclude each other: Windows reads the stick itself)
endif
ifeq ($(USBPT_PROBE),1)
$(error USBPT=1 and USBPT_PROBE=1 exclude each other: the probe halts before the hand-over)
endif
USBPT_HID ?= PNP0D10
USBPT_CCA ?= 0
ifeq ($(USBPT_HID),PNP0D10)
DBG_CFG_VAL += USBPT_HID_IDX=0u
else ifeq ($(USBPT_HID),PNP0D15)
DBG_CFG_VAL += USBPT_HID_IDX=1u
else
$(error USBPT_HID must be PNP0D10 or PNP0D15 (got $(USBPT_HID)))
endif
ifeq ($(USBPT_CCA),0)
DBG_CFG_VAL += USBPT_CCA_VAL=0u
else ifeq ($(USBPT_CCA),1)
DBG_CFG_VAL += USBPT_CCA_VAL=1u
else
$(error USBPT_CCA must be 0 or 1 (got $(USBPT_CCA)))
endif
# USBPT_PHY_KICK=1 (default; 0 compiles the trigger and the replay out): src/el2_usbpt_kick.c re-does the USB2 PHY bring-up of a passed port after its device disconnected.
# A stated exception to "EL2 does not write the PHY at runtime". Reason: Windows has no model for the ATC USB2 PHY until obusbc. Exit path: obusbc owns the PHY; then remove.
USBPT_PHY_KICK ?= 1
ifeq ($(USBPT_PHY_KICK),1)
DBG_CFG_VAL += USBPT_PHY_KICK=1
else ifeq ($(USBPT_PHY_KICK),0)
DBG_CFG_VAL += USBPT_PHY_KICK=0
else
$(error USBPT_PHY_KICK must be 0 or 1 (got $(USBPT_PHY_KICK)))
endif
DBG_CFG += USBPT
endif

# PMU_RTC (src/pmu_rtc.c, pmu_rtc_hw.c), ON by default, PMU_RTC=0 turns it off: before the UEFI handoff is built EL2 reads the Dialog PMU RTC once over SPMI
# (read only: three 6-byte long reads, the first two 50 ms apart to measure the upcount rate) and hands the epoch to the firmware, so Windows starts with the
# real date. The register layout, the 65536 Hz upcount and the Unix-epoch base were confirmed on the M5 Pro on 2026-11-11 (utc within 4 s of NTP time).
# A failed read prints one line and leaves the handoff as it is without the flag. A change needs `make clean`.
PMU_RTC ?= 1
ifeq ($(PMU_RTC),1)
DBG_CFG += PMU_RTC
else ifneq ($(PMU_RTC),0)
$(error PMU_RTC must be 0 or 1 (got $(PMU_RTC)))
endif

# RAM media loader (src/el2_obmedia.c, ): before the launch EL2 copies the boot stick's \OBMEDIA\MEDIA.000.. and DRIVER.IMG into a
# 2 MiB aligned reservation at the top of the UEFI window and unmaps it from the guest. Without it nothing is read and nothing is held.
ifeq ($(OBMEDIA),1)
DBG_CFG += OBMEDIA
endif

# The lifeline disk log partition is found by its UNIQUE partition GUID only (src/lifeline.c ll_disk_locate), text form
# AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE. Empty: no GUID compiled in, the disk log stays off.
OBLLLOG_GUID ?=
ifneq ($(OBLLLOG_GUID),)
ifneq ($(NVME_NO_WRITE),1)
$(error OBLLLOG_GUID stays empty in a write build until the maintainer's disk-log decision (amendment D-F.3))
endif
DBG_CFG_VAL += OBLLLOG_GUID=\"$(OBLLLOG_GUID)\"
endif

# A guest PSCI SYSTEM_RESET, SYSTEM_RESET2 or SYSTEM_OFF (UEFI's ResetSystem too) prints one console line and parks the guest
# instead of resetting the machine; the debug monitor stays up (src/guest_reset.c, el2_guest.c). Default image: today's reset.
ifeq ($(GUEST_RESET_HOLD),1)
DBG_CFG += GUEST_RESET_HOLD
endif

# How many vCPUs a UEFI launch gives the guest: 1 (default) = one vCPU, 0 = every eligible core (all but the debug core and the
# EL2 service core), N = at most N. A change needs `make clean`.
EL2_GUEST_CPUS ?= 1
BASE_CFLAGS += -DEL2_GUEST_CPUS=$(EL2_GUEST_CPUS)
CFLAGS += -DEL2_GUEST_CPUS=$(EL2_GUEST_CPUS)

# Who services the built-in keyboard/trackpad (MTP) and the USBPT PHY-kick poll after the launch. core (default): a second EL2 core
# (the service core, the last started core below the debug core) polls every INPUT_POLL_US and is withheld from the guest. tick: no
# core is started or withheld (the guest is offered every core below the debug core, 17 on an 18-core M5 Pro), and every vCPU's 10 ms
# EL2 tick runs one bounded, gated, trylocked service run (src/input_svc_tick.c, src/el2_input_svc.c). input_loop.c and input_vectors.S are in both
# modes, but in a tick image input_core_main is the launch helper (the last guest core serves the EL2 work until the guest's CPU_ON for it), not a
# service core. A change needs `make clean`.
INPUT_SVC ?= core
ifeq ($(INPUT_SVC),tick)
BASE_CFLAGS += -DINPUT_SVC_TICK=1
CFLAGS += -DINPUT_SVC_TICK=1
else ifneq ($(INPUT_SVC),core)
$(error INPUT_SVC must be core or tick (got $(INPUT_SVC)))
endif

# TICK_CONSOLE=1 (default 1 with INPUT_SVC=tick and MON_DOCKCHANNEL=1, maintainer decision 2026-11-14: the relay ships): the EL2 tick copies new lifeline-ring text to the dockchannel TX FIFO while the mailbox says the
# port latched native, so a boot with no debug core still has a console on a late debugusb (TX only: no monitor, no RX). Needs MON_DOCKCHANNEL=1 and INPUT_SVC=tick.
# TICK_STATUS=1 (default 0, test builds only; refused with NVME_NO_WRITE=0): the 10 s `el2: tick status` line into the ring (hw-run's give mode judges it). Needs INPUT_SVC=tick.
TICK_CONSOLE ?= $(if $(and $(filter tick,$(INPUT_SVC)),$(filter 1,$(MON_DOCKCHANNEL))),1,0)
TICK_STATUS ?= 0
ifeq ($(TICK_CONSOLE),1)
ifneq ($(INPUT_SVC),tick)
$(error TICK_CONSOLE=1 needs INPUT_SVC=tick)
endif
ifneq ($(MON_DOCKCHANNEL),1)
$(error TICK_CONSOLE=1 needs MON_DOCKCHANNEL=1 (the relay writes the dockchannel FIFO the debug core's console uses))
endif
BASE_CFLAGS += -DTICK_CONSOLE=1
CFLAGS += -DTICK_CONSOLE=1
else ifneq ($(TICK_CONSOLE),0)
$(error TICK_CONSOLE must be 0 or 1 (got $(TICK_CONSOLE)))
endif
ifeq ($(TICK_STATUS),1)
ifneq ($(INPUT_SVC),tick)
$(error TICK_STATUS=1 needs INPUT_SVC=tick)
endif
ifeq ($(NVME_NO_WRITE),0)
$(error TICK_STATUS=1 is a test-build switch: refused with NVME_NO_WRITE=0)
endif
BASE_CFLAGS += -DTICK_STATUS=1
CFLAGS += -DTICK_STATUS=1
else ifneq ($(TICK_STATUS),0)
$(error TICK_STATUS must be 0 or 1 (got $(TICK_STATUS)))
endif

# CRUMB_FOLLOW=1 (default 0, test builds only; refused with NVME_NO_WRITE=0): while the guest runs, the EL2 tick copies the new records of the agxkmd breadcrumb page
# (reserved range 0x10b56c00000+0x4000) into the lifeline ring / console log every ~50 ms, and the guest-reset hold and the guest fatal dump flush the rest (M1 hang hunt;
# el2_crumb_follow.h). Needs INPUT_SVC=tick (the tick that hosts the work). Exit path: a build without it.
CRUMB_FOLLOW ?= 0
ifeq ($(CRUMB_FOLLOW),1)
ifneq ($(INPUT_SVC),tick)
$(error CRUMB_FOLLOW=1 needs INPUT_SVC=tick)
endif
ifeq ($(NVME_NO_WRITE),0)
$(error CRUMB_FOLLOW=1 is a test-build switch: refused with NVME_NO_WRITE=0)
endif
BASE_CFLAGS += -DCRUMB_FOLLOW=1
CFLAGS += -DCRUMB_FOLLOW=1
else ifneq ($(CRUMB_FOLLOW),0)
$(error CRUMB_FOLLOW must be 0 or 1 (got $(CRUMB_FOLLOW)))
endif

# OB_PROF=1 (default 0): the EL2 sampling profiler of guest PCs (`monitor prof`, el2_prof.h). Off at boot; armed from the monitor it re-arms each listed vCPU's tick
# at ~1 kHz with jitter and records EL0 PCs into a ring of PROF_RING_MB MiB (default 8) that uefi_prepare reserves in OpenBoot's heap below the guest's window
# (no guest RAM; held for the life of the image, exit path: a build without OB_PROF). Read-only towards the guest.
OB_PROF ?= 0
PROF_RING_MB ?= 8
ifeq ($(OB_PROF),1)
ifeq ($(shell echo '$(PROF_RING_MB)' | grep -Eqx '[1-9][0-9]?' && echo ok),)
$(error PROF_RING_MB must be 1..99 MiB (got $(PROF_RING_MB)))
endif
BASE_CFLAGS += -DOB_PROF=1 -DPROF_RING_MB=$(PROF_RING_MB)
CFLAGS += -DOB_PROF=1 -DPROF_RING_MB=$(PROF_RING_MB)
else ifneq ($(OB_PROF),0)
$(error OB_PROF must be 0 or 1 (got $(OB_PROF)))
endif

# Who holds the last core (cpu17 on an 18-core M5 Pro) as the debug core. auto (default): it is reserved at smp_init, and handed back to the guest right after
# the hold verdict (smp_release_dbg, main.c) unless a host listens (verdict DEBUG or HELD), so a DARK boot, the maintainer's unattended one, gives Windows every core.
# keep: the reservation stays in every boot, today's layout (with INPUT_SVC=core the rollback build: 16 vCPUs). The call is compiled out under keep.
DBG_CORE ?= auto
ifeq ($(DBG_CORE),keep)
BASE_CFLAGS += -DDBG_CORE_KEEP=1
CFLAGS += -DDBG_CORE_KEEP=1
else ifneq ($(DBG_CORE),auto)
$(error DBG_CORE must be auto or keep (got $(DBG_CORE)))
endif

# Required for no_std + alloc for now
export RUSTC_BOOTSTRAP=1
RUST_LIB := librust.a
ifeq ($(BUILDSTD),1)
CARGO_FLAGS := -Z build-std=alloc,core
else
CARGO_FLAGS :=
endif

# workaround https://github.com/rust-lang/rust/issues/163614 LLVM 23 regression in rust 1.99.0
CARGO_RUSTFLAGS := --config 'build.rustflags = ["-C", "llvm-args=-disable-loop-idiom-wcslen"]'

# USB4 (Thunderbolt router UUID for the device tree) is an optional feature. It needs a platform constant that is not
# published, so rust/src/usb4.rs exists only in the private tree: USB4 defaults to on there and to off elsewhere
# (the public build links without it; the USB4 device-tree nodes are then left as the firmware provided them).
# Override with USB4=0 or USB4=1.
USB4 ?= $(if $(wildcard rust/src/usb4.rs),1,0)
ifeq ($(USB4),1)
CFG += USB4
CARGO_FLAGS += --features usb4
endif

ifeq ($(CHAINLOADING),1)
CFG += CHAINLOADING
CARGO_FLAGS += --features chainload
endif

LDFLAGS := -EL -maarch64elf --no-undefined -X -Bsymbolic \
	-z notext --no-apply-dynamic-relocs --orphan-handling=warn \
	-z nocopyreloc --gc-sections -pie

MINILZLIB_OBJECTS := $(patsubst %,minilzlib/%, \
	dictbuf.o inputbuf.o lzma2dec.o lzmadec.o rangedec.o xzstream.o)

TINF_OBJECTS := $(patsubst %,tinf/%, \
	adler32.o crc32.o tinfgzip.o tinflate.o tinfzlib.o)

DLMALLOC_OBJECTS := dlmalloc/malloc.o

LIBFDT_OBJECTS := $(patsubst %,libfdt/%, \
	fdt_addresses.o fdt_empty_tree.o fdt_ro.o fdt_rw.o fdt_strerror.o fdt_sw.o \
	fdt_wip.o fdt.o)

CHICKENS_OBJECTS := $(patsubst %,chickens/%, \
	avalanche.o \
	blizzard.o \
	cyclone_typhoon.o \
	everest.o \
	firestorm.o \
	hurricane_zephyr.o \
	icestorm.o \
	monsoon_mistral.o \
	sawtooth.o \
	twister.o)

DCP_OBJECTS := $(patsubst %,dcp/%, \
	dpav_ep.o \
	dptx_phy.o \
	dptx_port_ep.o \
	parser.o \
	system_ep.o)

HV_OBJECTS := $(patsubst %,hv/%, \
	hv.o \
	hv_aic.o \
	hv_amcc.o \
	hv_cpu_power.o \
	hv_asm.o \
	hv_exc.o \
	hv_sprr.o \
	hv_virtio.o \
	hv_vm.o \
	hv_vuart.o \
	hv_wdt.o)

# The trackpad firmware blob is generated from the machine's own multitouch firmware plist into build/; a missing plist fails the build.
# MTFW_NONE=1 links the empty stub instead (an image without the trackpad).
# OB_PROFILE=release (installer plan 5.1): the release image never carries trackpad firmware; the blob comes from the measured slot (mtfw_src.c) or there is none. MTFW_NONE=1 is forced,
# a MTFW_PLIST (command line or environment) and MTFW_NONE=0 are refused.
MTFW_PLIST ?= multitouch.payload.plist
ifeq ($(OB_PROFILE),release)
ifneq ($(filter-out file undefined,$(origin MTFW_PLIST)),)
$(error OB_PROFILE=release carries no embedded trackpad firmware: MTFW_PLIST is refused (the blob comes from the install slot))
endif
ifneq ($(filter-out 1,$(MTFW_NONE)),)
$(error OB_PROFILE=release carries no embedded trackpad firmware: MTFW_NONE=1 is forced, $(MTFW_NONE) is refused)
endif
override MTFW_NONE := 1
endif
ifeq ($(MTFW_NONE),1)
ifneq ($(OB_PROFILE),release)
$(warning MTFW_NONE=1: this image has NO trackpad firmware)
endif
MTFW_OBJECT := ui_mtfw_stub.o
MTFW_SEL := none
else
MTFW_OBJECT := ui_mtfw_blob.o
MTFW_SEL := blob $(MTFW_PLIST)
endif
ifneq ($(wildcard src/ui_mtfw_blob.c),)
$(warning src/ui_mtfw_blob.c is ignored: the blob is generated into build/)
endif

# TB_DP_VIDEO=1 (default off; implies TB_MON_WRITE; never RELEASE): the DP video verbs of the monitor `tb dpx <port> state|attach|link|mode`,
# `tb tmu <port> read|on` and the dpx step of `tb off` (src/soc/t6050/tbmon_dp.c, src/dcpx/), behind their own allow table
# (src/soc/t6050/tbdp_allow_t6050.c), and the launch latch (no guest after `tb dpx attach` in the same boot). Volatile writes only.
# Placed before the TB_SVC_PWR block so that the implied TB_MON_WRITE is seen by its check. Unset: nothing is compiled or linked.
ifeq ($(TB_DP_VIDEO),1)
ifeq ($(RELEASE),1)
$(error TB_DP_VIDEO=1 is not allowed in a RELEASE image)
endif
ifeq ($(TB_SVC_PWR),1)
$(error TB_DP_VIDEO=1 and TB_SVC_PWR=1 exclude each other: one owner of the TB PMGR table)
endif
ifeq ($(TB_SVC),1)
$(error TB_DP_VIDEO=1 and TB_SVC=1 exclude each other: one writer of dpin / dpxbar, and the allow objects would link twice)
endif
override TB_MON_WRITE := 1
DBG_CFG += TB_DP_VIDEO
endif

# TB_SVC_PWR=1 (src/tbsvc/tbsvc_pwr.h; default off; implies TB_SVC=1): the TB_PWR handler (0xC6000100) for the Windows obtb / obatc drivers:
# the ACIO PS domains of port 2 / 3 through a non-blocking settle engine, the CIO reconfig edge and the LSTX pin, on the calling vCPU only
# (no core, timer or poll of its own; <= 20 us of EL2 time per call, then PENDING). Volatile writes only. Refused with RELEASE=1, with
# TB_MON_WRITE=1 (one owner of the TB PMGR table per image; TB_MON read-only stays allowed) and with USBPT_PHY_KICK=1 (the kick could
# replay USB2 PHY stores into a PHY the driver runs in CIO mode; way out: the kick skips a drd whose ACIO is not off, then lift this).
# Unset: nothing below is compiled or linked and the image is byte-identical (tests/dbg_host/check_tbsvc_pwr.sh).
ifeq ($(TB_SVC_PWR),1)
ifeq ($(RELEASE),1)
$(error TB_SVC_PWR=1 is not allowed in a RELEASE image: it joins the default only after a run on hardware has confirmed it)
endif
ifeq ($(TB_MON_WRITE),1)
$(error TB_SVC_PWR=1 and TB_MON_WRITE=1 exclude each other: one owner of the TB PMGR table per image (TB_MON=1 read-only is allowed))
endif
ifeq ($(USBPT_PHY_KICK),1)
$(error TB_SVC_PWR=1 needs USBPT_PHY_KICK=0: the USB2 PHY kick could replay stores into a PHY in CIO mode)
endif
override TB_SVC := 1
DBG_CFG += TB_SVC_PWR
TBSVC_PWR_OBJECTS := tbsvc/tbsvc_irq.o tbsvc/tbsvc_irq_el2.o tbcore/hpm_mediator.o tbcore/hpm_decode.o tbsvc/tbsvc_pwr.o tbsvc/tbsvc_pwr_el2.o tbsvc/tbsvc_hpm.o tbsvc/tbsvc_hpm_job.o tbsvc/tbsvc_hpm_el2.o tbsvc/tbsvc_dart.o tbsvc/tbsvc_dart_el2.o tbsvc/tbsvc_rc.o tbsvc/tbsvc_rc_el2.o tbsvc/tbsvc_pcie_p0.o soc/t6050/tb_pwr_table.o soc/t6050/tb_pwr_engine.o soc/t6050/tb_acio_gates.o
# the OPENBOOT_EXT_THUNDERBOLT producer (edk2_handoff.c produce_tb): only here, so the default image's edk2_handoff.o is unchanged
build/edk2_handoff.o: CFLAGS += -DEDK2_HANDOFF_TB
endif
# TB_EDGE_P3=1 (needs TB_SVC_PWR=1; default off): TB_PWR serves port 3's CIO reconfig edge (write 0x10, busy 0x20: INFERRED from the 2n rule of
# cio_reconfig, port 2's 0x4 / 0x8 is PROVEN; no port-3 capture yet) and offers TBPWR_CAP_EDGE_P3. Without it port 3's EDGE answers E_NOSYS and obtb
# cannot bring port 3 up. Way out: it joins TB_SVC_PWR once a run with a device on port 3 has confirmed the bits.
ifeq ($(TB_EDGE_P3),1)
ifneq ($(TB_SVC_PWR),1)
$(error TB_EDGE_P3=1 needs TB_SVC_PWR=1)
endif
DBG_CFG += TB_EDGE_P3
endif
# Outside the switch: tbsvc_pwr.h takes the per-port table and engine headers from the SoC directory. The hook sites include it when
# build/dbg_cfg.h defines TB_SVC_PWR, and the source checks (check_nvme_nowrite.sh, check_mtp_quiet.sh) compile them with the default
# command in a tree whose dbg_cfg.h may come from a TB_SVC_PWR build. Appended last, so it changes no lookup of the default build.
build/el2_guest.o build/psci_plat.o build/uefi_launch.o build/dbg/dbg_mon.o build/tbsvc/tbsvc_pwr.o build/tbsvc/tbsvc_pwr_el2.o build/tbsvc/tbsvc_hpm_el2.o build/tbsvc/tbsvc_dart_el2.o build/tbsvc/tbsvc_rc.o build/tbsvc/tbsvc_rc_el2.o build/tbsvc/tbsvc_dpclk.o build/tbsvc/tbsvc_dpclk_el2.o: CFLAGS += -Isrc/soc/t6050

# TB_SVC=1 (src/tbsvc/tbsvc.h; default off): the EL2 Thunderbolt service dispatcher, answering the HVC block 0xC6000100..0xC6000106
# (reserved in uefi/OpenBootPkg/Include/ABI-NUMBERS.md). It is event driven (runs only on the guest's HVC: no timer, no poll) and
# refuses port 1 (the debug link) before any handler. With TB_SVC unset nothing below is compiled or linked, build_cfg/dbg_cfg are
# unchanged and the image is byte-identical to a build without these files. Refused with RELEASE=1: it joins the default only after
# a run on hardware has confirmed it.
ifeq ($(TB_SVC),1)
ifeq ($(RELEASE),1)
$(error TB_SVC=1 is not allowed in a RELEASE image yet: it joins the default only after a run on hardware has confirmed it)
endif
DBG_CFG += TB_SVC
TBSVC_OBJECTS := tbsvc/tbsvc.o tbsvc/tbsvc_allow.o soc/t6050/tbsvc_allow_t6050.o tbsvc/tbsvc_el2.o
TBSVC_OBJECTS += $(TBSVC_PWR_OBJECTS)
endif

# TB_MON=1 (src/tbsvc/tbmon.h; default off): the read-only bring-up monitor command `tb` (`tb hpm <port> <reg> [len]`, `tb ps`), served by the main core. It
# reads the HPM registers of port 2 or 3 over SPMI (never port 1, the debug link) and PMGR words; the only HPM write is the select register of the read protocol.
# TB_MON_WRITE=1 (implies TB_MON; default off): adds `tb h3|h4a <port>` and `tb off <port>`: volatile register writes only (the ATC PHY power-up on R39 and the PMGR
# power words of the port's ACIO domains; nothing is written to disk, NVRAM, NOR or a PMU non-volatile store), with `tb off` as the way back. Both are refused with
# RELEASE=1; with both unset nothing below is compiled or linked, build_cfg/dbg_cfg are unchanged and the image is byte-identical to a build without these files.
ifeq ($(TB_MON_WRITE),1)
override TB_MON := 1
endif
# TB_USB_MON=1 (implies TB_MON; default off): adds `tb usb <port 2|3>` (src/tbsvc/tbusb.c): the read-only state of the direct-USB path of a Type-C port (HPM words, PMGR PS words,
# atc-phy USB2 block, pipe handler, dwc3 / xHCI). No write of any kind besides the HPM select register of a read. Refused with RELEASE=1; unset: nothing is compiled or linked.
ifeq ($(TB_USB_MON),1)
override TB_MON := 1
endif
ifeq ($(TB_MON),1)
ifeq ($(RELEASE),1)
$(error TB_MON=1 / TB_MON_WRITE=1 is not allowed in a RELEASE image: a bring-up monitor for hardware runs only)
endif
DBG_CFG += TB_MON
TBMON_OBJECTS := tbsvc/tbmon.o tbsvc/tbmon_glue.o tbcore/hpm_decode.o tbcore/hpm_mediator.o
ifeq ($(TB_USB_MON),1)
DBG_CFG += TB_USB_MON
TBMON_OBJECTS += tbsvc/tbusb.o
endif
ifeq ($(TB_MON_WRITE),1)
DBG_CFG += TB_MON_WRITE
TBMON_OBJECTS += tbsvc/tbsvc_dart.o tbsvc/tbsvc_rc.o tbsvc/tbsvc_pcie_p0.o $(if $(filter 1,$(USBPT) $(WLAN_BOOT)),,usbpt_dart.o) soc/t6050/tbmon_w.o soc/t6050/tb_phy_cio_seq.o soc/t6050/tb_pmgr_ps.o soc/t6050/tb_acio_gates.o soc/t6050/tb_nhi_layout.o tbcore/obcm_pkt.o tbcore/obcm_enum.o tbcore/cable_word.o tbcore/obcm_tunnel.o \
                 tbcore/obcm_policy.o
ifeq ($(USB_SS_DIRECT),1)
TBMON_OBJECTS += soc/t6050/usb_ss_pipe.o
endif
endif
endif
ifeq ($(TB_DP_VIDEO),1)
TBDP_OBJECTS := soc/t6050/tbmon_dp.o soc/t6050/tbdp_allow_t6050.o tbsvc/tbsvc_allow.o soc/t6050/tbsvc_allow_t6050.o \
                tbcore/dp_seq.o tbcore/dp_phyclk.o dcpx/dcpx.o dcpx/dcpx_sess.o dcpx/dcpx_txq.o dcpx/dcpx_proto.o dcpx/dcpx_leaf.o
TBDP_OBJECTS += $(filter-out $(if $(filter 1,$(DCP_ZC)),dcp_zc_proto.o dcp_zc_dart.o),dcp_zc_proto.o dcp_zc_dart.o)
endif
# OB_DCPX=1 (src/dcpx/dcpx_el2.h; default off; never RELEASE): the dcpext0..3 sessions under Windows (W1 of the tb5-dp plan). Before the launch the
# main core attaches each usable dcpext after a read-only gate; the vCPU tick then serves them in no-wait mode, and the display index of
# EL2_HVC_FID_DCP_FLIP (x1 bits 16..23) answers PROBE / STATUS for them. Every register access goes through src/soc/t6050/dcpx_allow_t6050.c.
# Needs DCP_ZC=1 and OB_DCP_FLIP=1. Refused with RELEASE=1, with TB_DP_VIDEO=1 (one owner of the dcpext sessions: the monitor's `tb dpx` owns
# session 0 there), with DCP_FLIP_WAIT=1 and with OB_DCP_FLIP_FAST=1 (R-D7: the tick drain takes no flip lock and the flip lock holds stay short). Builds
# with and without TB_SVC_PWR=1. A latched session keeps the launch latch until the hide of a later commit replaces it. Unset: nothing is compiled or
# linked and the image is byte-identical (tests/dbg_host/check_ob_dcpx.sh).
OB_DCPX ?= 0
ifneq ($(filter $(OB_DCPX),0 1),$(OB_DCPX))
$(error OB_DCPX must be 0 or 1)
endif
ifeq ($(OB_DCPX),1)
ifeq ($(RELEASE),1)
$(error OB_DCPX=1 is not allowed in a RELEASE image: it joins the default only after a run on hardware has confirmed it)
endif
ifeq ($(TB_DP_VIDEO),1)
$(error OB_DCPX=1 and TB_DP_VIDEO=1 exclude each other: one owner of the dcpext sessions)
endif
ifneq ($(DCP_ZC),1)
$(error OB_DCPX=1 needs DCP_ZC=1: the sessions are attached after the zero-copy swap)
endif
ifneq ($(OB_DCP_FLIP),1)
$(error OB_DCPX=1 needs OB_DCP_FLIP=1: the display index rides on EL2_HVC_FID_DCP_FLIP)
endif
ifeq ($(DCP_FLIP_WAIT),1)
$(error OB_DCPX=1 and DCP_FLIP_WAIT=1 exclude each other: the flip lock holds must stay short (R-D7))
endif
ifeq ($(OB_DCP_FLIP_FAST),1)
$(error OB_DCPX=1 and OB_DCP_FLIP_FAST=1 exclude each other (R-D7))
endif
DBG_CFG += OB_DCPX
DCPX_OBJECTS := dcpx/dcpx.o dcpx/dcpx_sess.o dcpx/dcpx_txq.o dcpx/dcpx_proto.o dcpx/dcpx_leaf.o dcpx/dcpx_svc_core.o dcpx/dcpx_hide.o dcpx/dcpx_el2.o soc/t6050/dcpx_allow_t6050.o \
                tbsvc/tbsvc_allow.o soc/t6050/tbsvc_allow_t6050.o tbcore/dp_seq.o
# the type-23 record carries the DP event line (DpIntid, flag DP_EV) of ports 2 and 3: edk2_handoff.c does not include dbg_cfg.h, so it gets the switch here
# (tbirq_dp_policy in src/tbsvc/tbsvc_irq.h); only an image with the record (TB_SVC_PWR) has the object's TB part at all
build/edk2_handoff.o: CFLAGS += -DOB_DCPX
# the DP_CLK call (TB_SVC call 7, src/tbsvc/tbsvc_dpclk.h): only with TB_SVC_PWR=1 too (the TB_PWR init registers it and its port state gates it)
ifeq ($(TB_SVC_PWR),1)
DCPX_OBJECTS += tbsvc/tbsvc_dpclk.o tbsvc/tbsvc_dpclk_el2.o soc/t6050/dpclk_allow_t6050.o tbcore/dp_phyclk.o
endif
DCPX_OBJECTS := $(filter-out $(TBSVC_OBJECTS),$(DCPX_OBJECTS))
# dcpx_el2.c takes the SoC's allow table by its file name (no SoC id in common code)
build/dcpx/dcpx_el2.o: CFLAGS += -Isrc/soc/t6050
endif
# OB_DCPX_AUTOMODE=1 (W2c, default 0; needs OB_DCPX=1; never RELEASE): the dcpext tick starts the mode machine (GET_HPD, GET_TIMING, GET_COLOR, SET_POWER,
# SET_MODE of 1920x1080@60 on the iBoot interface, dcpx_svc_core.h section 2c) once per LINKED edge of a bound link, with no guest call. Unset: no start exists in
# the image, the machine never runs (tests/dbg_host/check_ob_dcpx.sh).
OB_DCPX_AUTOMODE ?= 0
ifneq ($(filter $(OB_DCPX_AUTOMODE),0 1),$(OB_DCPX_AUTOMODE))
$(error OB_DCPX_AUTOMODE must be 0 or 1)
endif
ifeq ($(OB_DCPX_AUTOMODE),1)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_AUTOMODE=1 needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_AUTOMODE=1 is not allowed in a RELEASE image: it joins the default only after a run on hardware has confirmed it)
endif
DBG_CFG += OB_DCPX_AUTOMODE
endif
# OB_DCPX_DISP_XDR2=1 (W5, default 0; needs OB_DCPX=1; never RELEASE): the display numbers of the guest ABI are 1 = dcpext0, 2 = dcpext2, 3 = dcpext1, 4 = dcpext3, so
# the second XDR (macOS: atc1-dpin1 -> dcpext2, ufp 2) is the guest's source / child / target 2 and the guest's source == target ids stay in order. Unset: display d is
# dcpext(d - 1), as before.
OB_DCPX_DISP_XDR2 ?= 0
ifneq ($(filter $(OB_DCPX_DISP_XDR2),0 1),$(OB_DCPX_DISP_XDR2))
$(error OB_DCPX_DISP_XDR2 must be 0 or 1)
endif
ifeq ($(OB_DCPX_DISP_XDR2),1)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_DISP_XDR2=1 needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_DISP_XDR2=1 is not allowed in a RELEASE image: it joins the default only after a run on hardware has confirmed it)
endif
CFLAGS += -DOB_DCPX_DISP_XDR2 # a command-line define: the map macro is used by dcpx_svc_core.[ch] too, which do not include the generated config header
endif
# OB_DCPX_LAB_GOP=1 (W3 A5, default 0; needs OB_DCPX_AUTOMODE=1; never RELEASE; LAB ONLY): once the 1920x1080 mode of external display 1 is SET, EL2 itself maps the
# internal panel's zero-copy boot framebuffer (guest RAM, drawn live by the guest) as the home slot 7 through the same checked MAP path the guest's MAP uses
# (guest-RAM / hide-plan / stage 2 checks, no bypass) and shows its top-left 1920x1080. Unset: no lab code exists in the image (tests/dbg_host/check_ob_dcpx.sh).
OB_DCPX_LAB_GOP ?= 0
ifneq ($(filter $(OB_DCPX_LAB_GOP),0 1),$(OB_DCPX_LAB_GOP))
$(error OB_DCPX_LAB_GOP must be 0 or 1)
endif
ifeq ($(OB_DCPX_LAB_GOP),1)
ifneq ($(OB_DCPX_AUTOMODE),1)
$(error OB_DCPX_LAB_GOP=1 needs OB_DCPX_AUTOMODE=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_LAB_GOP=1 is not allowed in a RELEASE image: it is a lab switch)
endif
DBG_CFG += OB_DCPX_LAB_GOP
endif
# OB_DCPX_LATCH=1 (needs OB_DCPX=1; never RELEASE; part of OB_TB_DISPLAY): while a swap of an external display latches, its session asks the DCP with op 0x13 in the poll form (a question,
# never the blocking form) whether the swap id is still current or pending, and counts the answers (monitor `dcpx latch`). Per-session lock only, so R-D7 holds as before.
# OB_DCPX_LATCH_DONE=1 (needs OB_DCPX_LATCH=1): the start value of the second switch: a flip is done on the DCP's "gone" once the answers have proved themselves
# (dcpx_svc_core.h section 6d), else one period after the commit as before. The monitor's `dcpx latch off|ask|done` changes both until the next boot.
OB_DCPX_LATCH ?= 0
OB_DCPX_LATCH_DONE ?= 0
ifneq ($(filter $(OB_DCPX_LATCH),0 1),$(OB_DCPX_LATCH))
$(error OB_DCPX_LATCH must be 0 or 1)
endif
ifneq ($(filter $(OB_DCPX_LATCH_DONE),0 1),$(OB_DCPX_LATCH_DONE))
$(error OB_DCPX_LATCH_DONE must be 0 or 1)
endif
ifeq ($(OB_DCPX_LATCH_DONE),1)
ifneq ($(OB_DCPX_LATCH),1)
$(error OB_DCPX_LATCH_DONE=1 needs OB_DCPX_LATCH=1)
endif
CFLAGS += -DOB_DCPX_LATCH_DONE
endif
ifeq ($(OB_DCPX_LATCH),1)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_LATCH=1 needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_LATCH=1 is not allowed in a RELEASE image: it goes with OB_DCPX=1)
endif
CFLAGS += -DOB_DCPX_LATCH # a command-line define: dcpx.c does not include the generated config header
endif
# OB_DCPX_IRQ=1 (default 0; part of OB_TB_DISPLAY; never RELEASE): EL2 consumes the mailbox interrupt of each dcpext DCP while its display flips (dcpx_el2.h), so a swap's three commands follow each
# other at once and its end is asked for in step with the panel. Needs the one AIC reader that every build of this shape has (USBPT=1 WLAN_BOOT=1 AGX_GUEST=1, as DCPF_IRQ_PATH): an unmasked level line
# nobody takes is a storm. The internal panel's DCP is not touched. The monitor's `dcpx irq off|on` switches it until the next boot.
OB_DCPX_IRQ ?= 0
ifneq ($(filter $(OB_DCPX_IRQ),0 1),$(OB_DCPX_IRQ))
$(error OB_DCPX_IRQ must be 0 or 1)
endif
ifeq ($(OB_DCPX_IRQ),1)
ifneq ($(OB_DCPX_LATCH),1)
$(error OB_DCPX_IRQ=1 needs OB_DCPX=1 and OB_DCPX_LATCH=1)
endif
ifneq ($(USBPT)$(WLAN_BOOT)$(AGX_GUEST),111)
$(error OB_DCPX_IRQ=1 needs USBPT=1 WLAN_BOOT=1 AGX_GUEST=1: the image's AIC reader)
endif
DBG_CFG += OB_DCPX_IRQ
endif
# OB_DCPX_LAB_NOUNMAP=1 (W3, default 0; needs OB_DCPX=1; never RELEASE; LAB ONLY, a diagnostic): the guest's UNMAP of an external display answers OK without touching
# the DART or the slot (the slot stays mapped: a leak, no way out but a reboot). It tests whether the DCP crash at boot comes from unmapping a surface the DCP still
# reads (W2-LOG, 2026-12-08). Unset: no lab code exists in the image.
OB_DCPX_LAB_NOUNMAP ?= 0
ifneq ($(filter $(OB_DCPX_LAB_NOUNMAP),0 1),$(OB_DCPX_LAB_NOUNMAP))
$(error OB_DCPX_LAB_NOUNMAP must be 0 or 1)
endif
ifeq ($(OB_DCPX_LAB_NOUNMAP),1)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_LAB_NOUNMAP=1 needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_LAB_NOUNMAP=1 is not allowed in a RELEASE image: it is a lab switch)
endif
DBG_CFG += OB_DCPX_LAB_NOUNMAP
endif
# OB_DCPX_LAB_KEEP_PA=<hex PA> (W3, default empty; needs OB_DCPX=1; never RELEASE; LAB ONLY): the one carve-out entry above the top of normal RAM that holds this PA
# stays in EL2's map instead of leaving it (mcc.c, EL2 deny), so the monitor can read the DCP crashlog page the stage 1 check refuses today (W2-LOG 2026-12-08:
# pa 0x10bcfc80000, PAR_EL1 translation fault). Every other entry leaves as before. Unset: no lab code exists in the image.
OB_DCPX_LAB_KEEP_PA ?=
ifneq ($(OB_DCPX_LAB_KEEP_PA),)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_LAB_KEEP_PA needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_LAB_KEEP_PA is not allowed in a RELEASE image: it is a lab switch)
endif
CFLAGS += -DOB_DCPX_LAB_KEEP_PA=$(OB_DCPX_LAB_KEEP_PA)
endif
# OB_DCPX_EDID (W3, default 1; only with OB_DCPX=1; 0 switches it off; never RELEASE, as OB_DCPX itself): each dcpext session also starts endpoint 0x2a (NEP 4), matches the announce
# `dispextN:dcpav-service-epic:0`, opens it, and once at the LINKED stage posts ONE CopyEDID (cmd 7) request (one bounded retry on the next visit). The reply is checked
# (EDID header, block sums), kept in the session and served to the guest through DCPX_OP_EDID_CHUNK. Confirmed on hardware (CopyEDID, 2026-12). Without OB_DCPX=1 the value is
# irrelevant. OB_DCPX_EDID=0: no EDID code and no string of it exists in the image.
OB_DCPX_EDID ?= 1
ifneq ($(filter $(OB_DCPX_EDID),0 1),$(OB_DCPX_EDID))
$(error OB_DCPX_EDID must be 0 or 1)
endif
ifeq ($(OB_DCPX)$(OB_DCPX_EDID),11)
CFLAGS += -DOB_DCPX_EDID
endif
# OB_DCPX_LAB_E1=1 (W3, default 0; needs OB_DCPX=1; never RELEASE; LAB ONLY, a diagnostic, READ ONLY): experiment E1 of the display crash analysis. dcpx.c records the 24 MHz counter in a
# small ring per session at every TLB_CMD write, map / unmap job stage change, swap post and swap completion, and at a DCP crash prints the last 32 entries with deltas to the crash NMI
# time (or the counter at the crash when the crashlog time cannot be read), plus the dart-dispext words +0x0..+0xc, the exception bitmap, the SID 0 / SID 16 error blocks and TLB_CMD (also
# once ~1 s after the flip core opens on a healthy boot). No register write, no behaviour change. Unset: no E1 code exists in the image.
OB_DCPX_LAB_E1 ?= 0
ifneq ($(filter $(OB_DCPX_LAB_E1),0 1),$(OB_DCPX_LAB_E1))
$(error OB_DCPX_LAB_E1 must be 0 or 1)
endif
ifeq ($(OB_DCPX_LAB_E1),1)
ifneq ($(OB_DCPX),1)
$(error OB_DCPX_LAB_E1=1 needs OB_DCPX=1)
endif
ifeq ($(RELEASE),1)
$(error OB_DCPX_LAB_E1=1 is not allowed in a RELEASE image: it is a lab switch)
endif
CFLAGS += -DOB_DCPX_LAB_E1
endif
# OB_INSTALL=1 (default 0): an object the maintainer installs for good on his own machine (1TR kit): the release profile with the debug-host hold (OB_LAB_HOLD=1), never published. It
# adds no code; it refuses every switch that is for one sideloaded boot and every setting that would widen what the object may write, and it demands the services such an object owes.
OB_INSTALL ?= 0
ifneq ($(filter $(OB_INSTALL),0 1),$(OB_INSTALL))
$(error OB_INSTALL must be 0 or 1)
endif
ifeq ($(OB_INSTALL),1)
OB_INSTALL_NEVER := OB_LAB_IMAGE TB_MON TB_MON_WRITE TB_USB_MON TB_DP_VIDEO OB_SIDELOAD_OWN_PIN OB_DCPX_LAB_GOP OB_DCPX_LAB_NOUNMAP OB_DCPX_LAB_E1 WLAN_UP WLAN_S3_SUPER WLAN_MSI_TEST_DEAD KD_VUART \
	AGX_PWRPROBE AGX_FWBOOT DCP_PROBE OB_DCP_VBLANK_PROBE RSM_DART_TEST DBG_TEST_HANG_MAIN DBG_INLINE SMC_TELEM_DUMP CPUPERF_SMC_POKE PMP_M5B PMP_M5C USBPT_PROBE GUEST_RESET_HOLD TICK_STATUS \
	ANS_NATIVE_CRC NVME_BENCH NVME_S1_HALT NVME_PROBE_ONLY NVME_REHEARSAL NVME_MED_FAULT OB_SETTINGS_WRITE OB_MON_WRITES
$(foreach f,$(OB_INSTALL_NEVER),$(if $(filter-out 0,$($(f))),$(error OB_INSTALL=1: $(f)=$($(f)) is not for an installed object)))
$(foreach f,OB_FAIL_TEST OB_DCPX_LAB_KEEP_PA WLAN_BAR_SEQ OBLLLOG_GUID,$(if $(strip $($(f))),$(error OB_INSTALL=1: $(f) is not for an installed object)))
$(foreach f,OB_STANDALONE OB_LAB_HOLD OB_HOLD CPUPERF_GUARD CPUPERF_TSENS CPUPERF_GTS_AUTO CPUPERF_FANS WLAN_BOOT NVME_WLATCH EL2_DRAM_XN EL2_DRAM_DENY,$(if $(filter 1,$($(f))),,$(error OB_INSTALL=1 needs $(f)=1)))
ifneq ($(OB_PROFILE)$(NVME_GPT_POLICY),releaserefuse)
$(error OB_INSTALL=1 needs OB_PROFILE=release and NVME_GPT_POLICY=refuse)
endif
endif
# USB_SS_DIRECT=1 (default off; never RELEASE): the direct-port USB3 SuperSpeed path of ports 2 and 3. usb.c parks their USB3 PIPE on this SoC's
# dummy encoding (0x42, NON_SELECTED NPD 2 | NATIVE_RESET) instead of the Asahi 0x22 / 0x9332 (the debug link keeps those), and with TB_MON_WRITE=1 the
# monitor gets `tb ss <port 2|3> [flags]`: the ATC PHY in USB3 mode (mode 4) and the pipehandler dummy -> USB3 (0x10). Volatile register writes only.
# Unset: nothing is compiled, dbg_cfg is unchanged and the image is byte-identical to a build without this switch.
ifeq ($(USB_SS_DIRECT),1)
ifeq ($(RELEASE),1)
$(error USB_SS_DIRECT=1 is not allowed in a RELEASE image: it joins the default only after a run on hardware has confirmed it)
endif
DBG_CFG += USB_SS_DIRECT
endif
OBJECTS := \
	adt.o \
	afk.o \
	aic.o \
	altboot_gate.o \
	apfs_read.o \
	asc.o \
	bootlogo_48.o bootlogo_128.o bootlogo_lockup_320.o bootlogo_lockup_640.o \
	bootmac.o bootmac_ui.o bootmac_value.o \
	chainload.o \
	chainload_asm.o \
	chickens.o \
	clk.o \
	cpufreq.o \
	dapf.o \
	dart.o \
	dbg/dbg_core.o $(if $(filter 1,$(MON_DOCKCHANNEL)),dbg/dbg_dockch.o) dbg/dbg_fbshot.o dbg/dbg_fbconv.o dbg/dbg_sideload_scan.o dbg/dbg_main.o dbg/dbg_mbox.o dbg/dbg_mode.o dbg/dbg_mon.o dbg/dbg_prof_core.o dbg/dbg_obhid_inj.o dbg/dbg_park.o dbg/dbg_prepare.o dbg/dbg_rsp.o dbg/dbg_sysregs.o dbg/dbg_usbpt.o dbg/dbg_util.o dbg/dbg_vectors.o \
	$(if $(filter 1,$(DBG_GADGET)),dbg/dbg_dart.o dbg/dbg_desc.o dbg/dbg_dwc3.o dbg/dbg_link.o dbg/dbg_chan.o dbg/dbg_console.o dbg/oblink_core.o dbg/dbg_oblink.o) \
	$(if $(or $(filter 1,$(RSM_DART_TEST)),$(filter 1,$(NATIVE_KIS))),dbg/dbg_rsmdart.o) $(if $(filter 1,$(NATIVE_KIS)),dbg/dbg_native.o dbg/native_kis_core.o) \
	$(if $(filter 1,$(HWPROBE)),dbg/dbg_hwprobe.o dbg/dbg_pmp_m5a.o ptd_decode.o soc/t6050/tsens_t6050.o $(if $(filter 1,$(AGX_FWBOOT)),,agxcore/agx_crash.o) agxcore/agx_diag_fmt.o) \
	$(if $(filter 1,$(PMP_M5B)),$(if $(filter 1,$(RELEASE)),,dbg/dbg_pmp_m5b.o)) \
	$(if $(filter 1,$(PMP_M5C)),$(if $(filter 1,$(RELEASE)),,dbg/dbg_pmp_m5c.o)) \
	$(if $(or $(filter 1,$(AGX_PWRPROBE)),$(filter 1,$(AGX_GUEST))),dbg/dbg_agxpwr.o) \
	$(if $(filter 1,$(CPUPERF_GUARD)),dbg/dbg_cpuperf.o) $(if $(filter 1,$(SMC_TELEM)),dbg/dbg_power.o) \
	$(if $(filter 1,$(CPUPERF_TSENS)),tsens_gts.o cpuperf_gts_host.o cpuperf_gts_hw.o $(if $(filter 1,$(HWPROBE)),,soc/t6050/tsens_t6050.o)) \
	$(if $(filter 1,$(DBG_INLINE)),dbg/dbg_inline.o) \
	dcp.o \
	$(if $(filter 1,$(DCP_PROBE)),dcp_probe.o) \
	$(if $(filter 1,$(DCP_ZC)),dcp_zc.o dcp_zc_proto.o dcp_zc_dart.o) $(if $(filter 1,$(OB_DCP_FLIP)),dcp_flip_core.o) \
	$(if $(or $(filter 1,$(GUEST_RESET_HOLD)),$(filter 1,$(NVME_MED)),$(filter 1,$(AGX_GUEST))),guest_reset.o) \
	dcp_iboot.o \
	devicetree.o \
	display.o \
	dockchannel_uart.o $(if $(filter 1,$(MON_DOCKCHANNEL)),dockch_diag_core.o) \
	el1_probe.o \
	ich_probe.o \
	cpuscan.o s2probe.o \
	$(if $(filter 1,$(TSO_GUEST)),tso_h2a.o tso_actlr_try.o) \
	el2_diag.o \
	el2_guest.o el2_guest_asm.o el2_guest_cfg.o el2_obhid.o el2_work.o memdvfs.o el2_mmio.o el2_s2_ans.o el2_sea.o el2_smp.o el2_stage2.o el2_vcpu.o el2_vgic.o usbpt_irq.o el2_vxhci.o vxhci.o vmsc.o vusb_dev.o vkbd.o vinput.o \
	exception.o exception_asm.o \
	fb.o font.o font_retina.o \
	firmware.o \
	openboot_udf.o openboot_fat32.o openboot_exfat.o openboot_ntfs.o openboot_gpt.o \
	openboot_disk.o openboot_boot_media.o openboot_uefi_storage.o \
	openboot_usb_msc.o openboot_xhci.o \
	openboot_usb_raw.o openboot_usb_manager.o openboot_usb_ports.o \
	gxf.o gxf_asm.o \
	heapblock.o \
	hold_decide.o hold_cfg.o hold_ondemand_core.o hold_ondemand.o dbg_hold.o ob_cmdline.o fd_embed.o boot_policy.o boot_fail.o el2_fail_panel.o $(if $(filter 1,$(OB_HOLD)),proxy.o uartproxy.o proxy_read.o ringbuffer.o usb_dwc3.o) \
	i2c.o \
	iodev.o \
	lifeline.o lifeline_ring.o lifeline_exfat.o lifeline_gpt.o \
	iova.o \
	isp.o \
	kboot.o kboot_atc.o \
	kboot_t6020_compat.o \
	main.o \
	mitigations.o \
	mcc.o \
	memory.o memory_asm.o mmu_pt.o tz_map.o devlayout.o devtopo.o devtable.o devtable_data.o devident.o ob_layout.o earlybuf.o early_logo.o early_logo_core.o \
	nor_flash.o \
	nor_write.o \
	$(if $(filter release,$(OB_PROFILE)),ob_profile.o) nvme.o nvme_tcb.o nvme_gpt.o nvme_s1.o nvme_med.o nvme_med_io.o nvme_med_guard.o $(if $(filter-out 1,$(NVME_NO_WRITE)),nvme_wlatch.o) nvme_med_wlog.o $(if $(filter validate,$(NVME_GPT_POLICY)),nvme_med_gpt.o nvme_gpt_policy.o) $(if $(filter 1,$(NVME_REHEARSAL)),nvme_med_reh.o el2_nvme_reh.o) $(if $(filter 1,$(NVME_MED)),el2_nvme_med.o med_ram.o) $(if $(filter 1,$(NVME_BENCH)),nvme_bench.o nvme_bench_core.o) $(if $(filter 1,$(NVME_HANDOFF_PROBE)),nvme_handoff_probe.o) $(if $(filter 1,$(ANS_NATIVE)),el2_ans_native.o) $(if $(filter 1,$(ANS_GSTAT_SUM)),ans_gstat.o) \
	$(if $(filter 1,$(OBMEDIA)),obmedia.o el2_obmedia.o) \
	$(if $(filter 1,$(USBPT_PROBE)),usbpt_probe.o) \
	$(if $(filter 1,$(USBPT) $(ANS_NATIVE)),el2_usbpt.o el2_usbpt_fwd.o) $(if $(filter 1,$(USBPT)),el2_usbpt_kick.o usbpt_phykick.o usbpt_holes.o usbpt_dart.o) \
	$(if $(filter 1,$(AGX_EXT)),agx_reserve.o agx_irqfwd.o el2_agx_fwd.o el2_agx_map.o) \
	$(if $(filter 1,$(AGX_GUEST)),agx_guest.o el2_agx_guest.o) \
	agx_ext.o \
	$(if $(filter 1,$(AGX_FWBOOT)),agx_os_el2.o agx_fwboot.o agx_fwboot_hw.o agx_adt_power.o agx_rtqfile.o $(if $(filter-out 0,$(AGX_RENDER)),agx_rplfile.o agx_rndbench.o agx_multi.o $(if $(filter-out 0,$(AGX_FBC)),agx_fbc_cmd.o $(patsubst %,agxcore/%.o,agx_fbc agx_fbc_view agx_fbc_rt agx_fbc_judge)) $(patsubst %,agxcore/%.o,agx_render agx_render_replay agx_render_clear agx_gpu_render agx_kicklat agx_gpu_submit agx_submit_abi)) $(patsubst %,agxcore/%.o,agx_asc_mbox agx_bringup agx_chan agx_crash agx_fwinit agx_fwring agx_gpu agx_perfmon agx_gpu_job agx_handoff agx_irq agx_logbuf agx_mm agx_power agx_probe agx_restart agx_rtkit agx_submit agx_uat)) $(if $(AGX_REPLAY_C),agx_replay_data.o) \
	fdpkg.o obslot.o sha256.o nvme_derive.o apple_accept.o obslot_boot.o obslot_boot_hw.o \
	sideload.o sideload_fault.o sideload_main.o sideload_rec.o \
	nvram_build.o \
	nvram_parse.o \
	ob_settings.o \
	ob_settings_adt.o \
	ob_settings_write.o \
	ob_menu.o \
	payload.o \
	pcie.o \
	pmgr.o \
	psci.o psci_plat.o \
	read32_shim.o \
	uefi_launch.o \
	edk2_handoff.o \
	edk2_usbpt.o \
	cpuspeed.o \
	$(if $(filter 1,$(CPUSPEED_EXT)),cpuspeed_hw.o) \
	$(if $(filter 1,$(CPUPERF_CPPC)),el2_cppc.o cppc_model.o cppc_ctr.o) \
	$(if $(filter 1,$(KD_VUART)),el2_kdvuart.o kdvuart.o) \
	edid.o \
	pmurtc.o \
	$(if $(filter 1,$(PMU_RTC)),pmu_rtc.o pmu_rtc_hw.o) \
	pmu_errcount.o pmu_errcount_core.o \
	hpm_arm.o hpm_arm_core.o hpm_role_core.o hpm_debug.o boot_crumbs.o boot_crumbs_core.o usb_reconnect.o $(if $(filter 1,$(DBG_GADGET)),usb_watch.o usb_watch_core.o usb_ev.o usb_ev_core.o usb_diag.o usb_diag_core.o usb_reconnect_core.o) $(if $(filter 1,$(NATIVE_KIS)),native_kis.o) \
	rtkit.o \
	$(if $(filter 1,$(PMP_M5B)),$(if $(filter 1,$(RELEASE)),,soc/t6050/pmp_m5b_main.o)) \
	$(if $(filter 1,$(PMP_M5C)),$(if $(filter 1,$(RELEASE)),,soc/t6050/pmp_m5c.o)) \
	$(if $(filter 1,$(WLAN_BOOT)),wlan_boot.o fwpin.o wlan_dart.o wlan_vcfg.o wlan_msi.o $(if $(filter 1,$(USBPT)),,usbpt_dart.o) apcie_smc_gp13.o apcie_smc_pwr.o apcie_smcfn.o soc/t6050/apcie_t6050_bringup.o soc/t6050/apcie_t6050_ctrl.o soc/t6050/apcie_t6050_params.o soc/t6050/apcie_t6050_params_adt.o soc/t6050/apcie_t6050_ps.o apcie_tunables.o) \
	$(if $(filter 1,$(WLAN_UP)),wlan_up.o apcie_smc_gp13.o apcie_smc_pwr.o apcie_smcfn.o soc/t6050/apcie_t6050_bringup.o soc/t6050/apcie_t6050_ctrl.o soc/t6050/apcie_t6050_params.o soc/t6050/apcie_t6050_params_adt.o soc/t6050/apcie_t6050_ps.o apcie_tunables.o) \
	sart.o \
	sep.o \
	sio.o \
	smc.o \
	$(if $(or $(filter 1,$(SMC_INIT_PROBE)),$(filter 1,$(CPUPERF_GUARD))),smc_proto.o smc_engine.o smc_value.o cpuperf_guard.o cpuperf_psc.o cpuperf_psc_hw.o soc/t6050/cpuperf_t6050.o cpuperf_policy.o cpuperf_plan.o cpuperf_raise.o cpuperf_greq.o smc_xport_mbox.o smc_session.o smc_probe.o cpuperf_boot.o cpuperf_svc.o cpuperf_tick.o$(if $(filter 1,$(CPUPERF_FANS)), fanctl.o fanctl_hw.o)$(if $(filter 1,$(SMC_RESTART)), smc_restart.o smc_restart_core.o)$(if $(filter 1,$(CPUPERF_SMC_POKE)), smcpoke.o smcpoke_hw.o)$(if $(filter 1,$(SMC_TELEM)), smc_telem.o el2_smctelem.o floor_lease.o el2_floor_lease.o)) \
	smp.o \
	spmi.o \
	ui_gfx.o \
	ui_model.o \
	ui_assets.o \
	ui_draw.o \
	ui_view_chrome.o \
	ui_view_init.o \
	ui_view_boot.o \
	ui_view_logs.o \
	ui_view_system.o \
	ui_view_settings.o \
	ui_status.o \
	ui_fallback.o \
	ui_exc.o \
	ui_mtp_core.o \
	mtfw_load.o \
	mtfw_src.o \
	$(MTFW_OBJECT) \
	ui_mtp_probe.o \
	log_verbose.o \
	input_ring.o \
	input_svc_tick.o \
	smp_cfg.o \
	input_core.o \
	el2_lat.o $(if $(filter 1,$(OB_PROF)),el2_prof.o) \
	$(if $(filter tick,$(INPUT_SVC)),el2_input_svc.o) input_loop.o input_vectors.o \
	$(if $(filter 1,$(TICK_CONSOLE)),el2_con_relay.o el2_con_relay_core.o) $(if $(filter 1,$(TICK_STATUS)),el2_tick_status.o) $(if $(filter 1,$(CRUMB_FOLLOW)),el2_crumb_follow.o el2_crumb_core.o) \
	ui_boot.o \
	start.o \
	startup.o \
	string.o \
	tunables.o tunables_static.o \
	tps6598x.o \
	uart.o \
	vgic.o \
	usb.o usb_phy2.o \
	utils.o utils_asm.o \
	vsprintf.o \
	wdt.o \
	$(CHICKENS_OBJECTS) \
	$(DCP_OBJECTS) \
	$(TBSVC_OBJECTS) $(filter-out $(TBSVC_OBJECTS),$(TBMON_OBJECTS)) $(TBDP_OBJECTS) $(DCPX_OBJECTS) \
	$(MINILZLIB_OBJECTS) $(TINF_OBJECTS) $(DLMALLOC_OBJECTS) $(LIBFDT_OBJECTS)

FP_OBJECTS := \
	kboot_gpu.o \
	math/expf.o \
	math/exp2f_data.o \
	math/powf.o \
	math/powf_data.o

BUILD_OBJS := $(patsubst %,build/%,$(OBJECTS))
BUILD_FP_OBJS := $(patsubst %,build/%,$(FP_OBJECTS))
BUILD_RUST_LIB := $(patsubst %,build/%,$(RUST_LIB))
BUILD_ALL_OBJS := $(BUILD_OBJS) $(BUILD_FP_OBJS) $(BUILD_RUST_LIB)
NAME := openboot
TARGET := openboot.macho
TARGET_RAW := openboot.bin

DEPDIR := build/.deps

.PHONY: all clean format invoke_cc always_rebuild mtfw-check mtfw-plist
.DELETE_ON_ERROR:
all: build/$(TARGET) build/$(TARGET_RAW)
clean:
	rm -rf build/* build/.deps
format:
	$(CLANG_FORMAT) -i src/*.c src/chickens/*.c src/dcp/*.c src/hv/*.c src/math/*.c src/soc/*/*.c src/*.h src/dcp/*.h src/hv/*.h src/math/*.h src/soc/*/*.h sysinc/*.h
format-check:
	$(CLANG_FORMAT) --dry-run --Werror src/*.c src/chickens/*.c src/dcp/*.c src/hv/*.c src/math/*.c src/soc/*/*.c src/*.h src/dcp/*.h src/hv/*.h src/math/*.h src/soc/*/*.h sysinc/*.h
rustfmt:
	cd rust && cargo fmt
rustfmt-check:
	cd rust && cargo fmt --check

build/$(RUST_LIB): src/../build/build_cfg.h rust/src/*.rs rust/src/gpu/*.rs rust/src/gpu/hw/*.rs rust/Cargo.toml rust/Cargo.lock
	$(QUIET)echo "  RS    $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)cargo build $(CARGO_RUSTFLAGS) $(CARGO_FLAGS) --target $(RUSTARCH) --lib --release --manifest-path rust/Cargo.toml --target-dir build
	$(QUIET)cp "build/$(RUSTARCH)/release/${RUST_LIB}" "$@"

build/%.o: src/%.S
	$(QUIET)echo "  AS    $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)$(AS) -c $(BASE_CFLAGS) -MMD -MF $(DEPDIR)/$(*F).d -MQ "$@" -MP -o $@ $<

$(BUILD_FP_OBJS): build/%.o: src/%.c
	$(QUIET)echo "  CC FP $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)$(CC) -c $(BASE_CFLAGS) -MMD -MF $(DEPDIR)/$(*F).d -MQ "$@" -MP -o $@ $<

build/%.o: src/%.c build-tag build-cfg build-dbgcfg | build/quirk_ids.h
	$(QUIET)echo "  CC    $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)$(CC) -c $(CFLAGS) -MMD -MF $(DEPDIR)/$(*F).d -MQ "$@" -MP -o $@ $<

mtfw-plist:
	@echo "$(MTFW_PLIST)"

mtfw-check:
	@test -e "$(MTFW_PLIST)" || { echo "mtfw: no trackpad firmware plist at $(MTFW_PLIST): set MTFW_PLIST=<path>, or MTFW_NONE=1 for an image without the trackpad" >&2; exit 1; }

# ui_assets.c (glyph atlases and the OpenBoot logo, several MB) is generated, never committed. Needs Pillow and CairoSVG.
src/ui_assets.c: ../tools/ui/gen_ui_assets.py ../tools/ui/uikit.py ../tools/assets/paw.svg $(wildcard ../tools/ui/fonts/*)
	$(QUIET)echo "  GEN   $@"
	$(QUIET)python3 -I ../tools/ui/gen_ui_assets.py src

build/ui_mtfw_blob.c: build/mtfw_sel $(wildcard $(MTFW_PLIST)) ../tools/ui/gen_mtfw_blob.py ../tools/ui_mtp_mtfw.py | mtfw-check
	$(QUIET)echo "  GEN   $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)python3 -I ../tools/ui/gen_mtfw_blob.py "$(MTFW_PLIST)" "$@"

# The device table: generated from the descriptors devices/<soc>/<board>.toml (docs/device-config/schema.md); a bad descriptor fails the build.
DEVICE_TOMLS := $(wildcard ../devices/*/*.toml)
build/devtable_data.c build/quirk_ids.h &: $(DEVICE_TOMLS) ../devices/quirks.toml ../tools/devgen/devgen.py
	$(QUIET)echo "  GEN   build/devtable_data.c build/quirk_ids.h"
	$(QUIET)mkdir -p build
	$(QUIET)python3 -I ../tools/devgen/devgen.py --devices ../devices --out-dir build

build/devtable_data.o: build/devtable_data.c | build/quirk_ids.h
	$(QUIET)echo "  CC    $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)$(CC) -c $(CFLAGS) -Isrc -MMD -MF $(DEPDIR)/devtable_data.d -MQ "$@" -MP -o $@ $<

build/ui_mtfw_blob.o: build/ui_mtfw_blob.c | mtfw-check
	$(QUIET)echo "  CC    $@"
	$(QUIET)mkdir -p $(DEPDIR)
	$(QUIET)$(CC) -c $(CFLAGS) -MMD -MF $(DEPDIR)/ui_mtfw_blob.d -MQ "$@" -MP -o $@ $<

# The debug core may not call libc string functions (spec 5.1); no builtin may turn into one.
build/dbg/%.o: CFLAGS += -fno-builtin
# dbg_hwprobe.c (`hwprobe gpu`) includes the pure text half of the firmware-side hang diagnostics from the Windows driver core (agx_diag_fmt.h, agx_crash.h)
build/dbg/dbg_hwprobe.o: CFLAGS += -I../win/gpu/agxkmd/core
# -Oz: the core is 76 KiB of text at -O2 and the image keeps 64 KiB of .bss headroom (check_image_layout); nothing here is hot
build/agxcore/%.o build/agx_os_el2.o build/agx_fwboot.o build/agx_fwboot_hw.o build/agx_adt_power.o build/agx_rtqfile.o build/agx_rplfile.o build/agx_rndbench.o build/agx_multi.o build/agx_fbc_cmd.o: CFLAGS += -I../win/gpu/agxkmd/core -DAGX_NO_FLOAT -Oz
AGX_KTAB_WIN ?=
AGX_K6_WIN ?=
# AGX_UMA_BLOCKS=<1..32>: 4 MiB blocks in the compute UMA (USC private memory) pool, and as many more MiB in the EL2 GPU pool (mem-pagelist-report.md); unset = 32 (uma-ring-default-report.md: 256x256 draws need the ring form and the 32-block pool, a ray-tracing job needs >= 22; 1 block hangs the second job, uma-pool-hw-report.md); override with AGX_UMA_BLOCKS=<n>
AGX_UMA_BLOCKS ?= 32
# AGX_PBD_TABLE=0: no parameter-buffer descriptor table (state block +0x2d8 / +0x2e0 stay 0, the pre-ta-zero-report image); unset = 1
AGX_PBD_TABLE ?=
build/agxcore/%.o build/agx_os_el2.o build/agx_fwboot.o build/agx_fwboot_hw.o: CFLAGS += $(if $(AGX_UMA_BLOCKS),-DAGX_UMA_BLOCKS=$(AGX_UMA_BLOCKS)) $(if $(AGX_PBD_TABLE),-DAGX_PBD_TABLE=$(AGX_PBD_TABLE))
# the analysis notes (not published) (gate 25, ray tracing). AGX_UMA_RING=1: the UMA page list as the ring macOS describes (capacity = twice the pool, tail = the pool's pages) instead of a 0x400-entry ring; DEFAULT 1 since uma-ring-default-report.md (AGX_UMA_RING=0 = the old form);
# a ray-tracing job needs AGX_UMA_BLOCKS >= 22 (its minimum pool 0x5128000 + 20 cores * 0x34 pages), 32 = its ideal size. AGX_RT_SPLIT=1 / 2: only the 0x17e0 / 0x17d8 bracket / only the
# ray-tracing registers of kernel 452 (experiment). AGX_RT_PTC=<n>: the first 0xa598 entry of a ray-tracing job = n << 32 | 0x400020 (0x200 = the kext's value; 0 = 0x60).
# AGX_RT_DIAG=1: at a kern timeout flush the UMA descriptor cache and print the KSM / power masks and every MMU fault bank. All default 0 (image unchanged).
AGX_UMA_RING ?= 1
AGX_RT_SPLIT ?= 0
AGX_RT_PTC ?= 0
AGX_RT_DIAG ?= 0
build/agxcore/%.o build/agx_os_el2.o build/agx_fwboot.o build/agx_fwboot_hw.o: CFLAGS += -DAGX_UMA_RING=$(AGX_UMA_RING)
build/agxcore/agx_chan.o: CFLAGS += -DAGX_RT_SPLIT=$(AGX_RT_SPLIT) -DAGX_RT_PTC=$(AGX_RT_PTC)
build/agx_fwboot.o: CFLAGS += -DAGX_RT_DIAG=$(AGX_RT_DIAG)
# AGX_POOL_EXTRA_MB=<n>: n more MiB in the EL2 GPU pool (batch 3, gate 21: a tiler heap of PM_BLOCKS > 4 blocks without partial render); unset = 12 with more than 8 UMA blocks (the low area and USC heap of gate 25 and the list of the ring pool were proven with 12; boots ur-*), 0 otherwise
AGX_POOL_EXTRA_MB ?= $(if $(filter-out 1 2 3 4 5 6 7 8,$(AGX_UMA_BLOCKS)),12)
build/agx_fwboot_hw.o: CFLAGS += $(if $(AGX_POOL_EXTRA_MB),-DAGX_POOL_EXTRA_MB=$(AGX_POOL_EXTRA_MB)u)
# AGX_REPLAY_C=<file>: replay data (a C file written by tools/agxcap/gen_replay.py --c-out from a macOS capture; Apple user-driver bytes for replay on the same
# machine, never committed) linked into the AGX_FWBOOT image for `agxfw render 9`. Unset: the image has no replay data and the command says so.
# a bare file name (hw-run allows no '/' in flags) is looked up in the local capture folder
ifneq ($(AGX_REPLAY_C),)
ifeq ($(findstring /,$(AGX_REPLAY_C)),)
override AGX_REPLAY_C := ./scratch/agxcap-m5-2026-11-19/replay/$(AGX_REPLAY_C)
endif
build/agx_replay_data.o: $(AGX_REPLAY_C)
	@mkdir -p $(dir $@)
	$(QUIET)$(CC) -c $(CFLAGS) -Oz -o $@ $<
endif
build/agxcore/agx_chan.o: CFLAGS += $(if $(AGX_KTAB_WIN),-DAGX_KTAB_WIN=$(AGX_KTAB_WIN)) $(if $(AGX_K6_WIN),-DAGX_K6_WIN=$(AGX_K6_WIN))
# AGX_RT_LOW_ALIAS=1: the RT low code heaps of kernel 452 are also mapped at VA + 2^36 (gate 25, open3b-report.md); default 0
AGX_RT_LOW_ALIAS ?= 0
build/agxcore/agx_chan.o: CFLAGS += -DAGX_RT_LOW_ALIAS=$(AGX_RT_LOW_ALIAS)
# AGX_RT_UW: the captured ray-tracing user words of kernel 452 (open3c-report.md): bit 0 = mode words user[0x2f..0x32], bit 1 = pointer / limit words user[0x3f..0x46]; default 2 (the mode words make kernel 452 hang until the missing piece is found), 0 = none
AGX_RT_UW ?= 2
build/agxcore/agx_chan.o: CFLAGS += -DAGX_RT_UW=$(AGX_RT_UW)
# AGX_RT_BUF_MB=<n>: a zeroed n MiB buffer at the VA of RT user word 0x44 (0x16000000000) for kernel 452, AGX_RT_BUF_ALIAS=1 also at +2^36 (open3d); needs AGX_POOL_EXTRA_MB >= n
AGX_RT_BUF_MB ?= 0
AGX_RT_BUF_ALIAS ?= 0
build/agxcore/agx_chan.o: CFLAGS += -DAGX_RT_BUF_MB=$(AGX_RT_BUF_MB) -DAGX_RT_BUF_ALIAS=$(AGX_RT_BUF_ALIAS)
# AGX_GPUPH_LOG=1: after every `agxfw kern` print the role-1 firmware's perf-state residency from statistics type 0x19 (gate 23, rt-fw-prep-report.md); default 0 (image unchanged)
AGX_GPUPH_LOG ?= 0
build/agx_fwboot.o: CFLAGS += -DAGX_GPUPH_LOG=$(AGX_GPUPH_LOG)
# gate 10: the render tables without their explanation strings (the image has no .data / .bss slack for them)
build/agxcore/agx_render.o: CFLAGS += -DAGX_RND_NO_TEXT
# AGX_DIAG=1: the read-only GPU diagnostics of the `agxfw` monitor (recover read-outs and firmware-log reader, the DVFS wake trace `dvfs 10` and utilisation sampler
# `dvfs 12`, util read-out, render buffer hex dump / segment read-out / poke `render 14 / 15`, the render pointer, register-window, buffer-diff and 3D read-outs).
# Default 1 since layout 2 (0x2000000 span, big-layout-report.md): the whole kernel table + render sets + diagnostics fit with MiBs to spare. AGX_DIAG=0 drops them
# (about 14 KiB of code and 14 KiB of strings, tidy-report.md); with 0 the commands stay and say so.
AGX_DIAG ?= 1
ifneq ($(filter $(AGX_DIAG),0 1),$(AGX_DIAG))
$(error AGX_DIAG must be 0 or 1)
endif
# AGX_MULTI=1 (default 0): the `agxfw render 21 <test>` family (20 is the driver-night submission path; renumbered at the 2026-11-22 merge) of several contexts and jobs at once (task F; docs): a: two contexts each render their own set back to back,
# b: render + compute in flight together, c: 8 contexts created / used / destroyed x20 with a leak line, d: a context destroyed with a job in flight (only with AGX_MULTI_DESTROY_INFLIGHT=1). 0: each prints "built only with AGX_MULTI=1; nothing touched".
AGX_MULTI ?= 0
AGX_MULTI_DESTROY_INFLIGHT ?= 0
ifneq ($(filter $(AGX_MULTI),0 1),$(AGX_MULTI))
$(error AGX_MULTI must be 0 or 1)
endif
ifneq ($(filter $(AGX_MULTI_DESTROY_INFLIGHT),0 1),$(AGX_MULTI_DESTROY_INFLIGHT))
$(error AGX_MULTI_DESTROY_INFLIGHT must be 0 or 1)
endif
build/agx_fwboot.o build/agx_fwboot_hw.o: CFLAGS += -DAGX_MULTI=$(AGX_MULTI) -DAGX_MULTI_DESTROY_INFLIGHT=$(AGX_MULTI_DESTROY_INFLIGHT)
# struct agx_gpu (core/agx_gpu.h) holds AGX_GPU_UCTX_N user contexts: 8 with AGX_MULTI=1, else the core default 3. It sizes the struct, so EVERY object that includes agx_gpu.h gets the same value
# (the -I core list above; agx_fwboot.c checks AGX_FWBOOT_UCTX_N == AGX_GPU_UCTX_N at compile time)
build/agxcore/%.o build/agx_os_el2.o build/agx_fwboot.o build/agx_fwboot_hw.o build/agx_adt_power.o build/agx_rtqfile.o build/agx_rplfile.o build/agx_rndbench.o build/agx_multi.o build/agx_fbc_cmd.o build/el2_agx_guest.o: CFLAGS += -DAGX_GPU_UCTX_N=$(if $(filter 1,$(AGX_MULTI)),8u,3u)
# AGX_RND_REBIND=1 (default 0): `agxfw render 21 <op>`: log / repeat the once-only render setup between two jobs (record 0xf re-push, the whole channel setup again, the time-stamp queue rewrite, the
# doorbell words again) and the log lines around every render job. Volatile experiments only; 0: the command prints a refusal line naming this flag and nothing else changes.
AGX_RND_REBIND ?= 0
ifneq ($(filter $(AGX_RND_REBIND),0 1),$(AGX_RND_REBIND))
$(error AGX_RND_REBIND must be 0 or 1)
endif
build/agx_fwboot.o build/agxcore/agx_render.o: CFLAGS += -DAGX_RND_REBIND=$(AGX_RND_REBIND)
# AGX_RND_GROW=<0|1> (default 1): the heap-growth service is the default of every render path: TA_PMFLAG 1, GROW 1, 4 blocks exposed, PM_BLOCKS = the most the pool holds (up to 128).
# 0 builds the old behaviour (4-block heap, no gate, no reply, partial renders and the `render 22` recovery) as the default; `agxfw render 25 <0|1>` (their `render 23`, renumbered in the merge with the driver branch) switches it at run time either way.
AGX_RND_GROW ?= 1
ifneq ($(filter $(AGX_RND_GROW),0 1),$(AGX_RND_GROW))
$(error AGX_RND_GROW must be 0 or 1)
endif
build/agx_fwboot.o: CFLAGS += -DAGX_RND_GROW=$(AGX_RND_GROW)
build/agx_fwboot.o build/agx_fbc_cmd.o build/agxcore/agx_render.o: CFLAGS += -DAGX_DIAG=$(AGX_DIAG)
# AGX_WAKE_RESET=<0|1|2>: the later-wake demand reset of `agxfw kern` (agx_dvfs.h, tidy-report.md): after a busy job, once the GPU has parked, 2 (default) writes PB+0xbd4 = base
# (hardware-proven: jobs within 1 %, ladder 5 of 5), 1 sends one short job instead (does NOT reset the word on hardware: fp-wr1), 0 is off. `agxfw dvfs 13 <mode>` changes it at run time.
AGX_WAKE_RESET ?= 2
ifneq ($(filter $(AGX_WAKE_RESET),0 1 2),$(AGX_WAKE_RESET))
$(error AGX_WAKE_RESET must be 0, 1 or 2)
endif
build/agx_fwboot.o: CFLAGS += -DAGX_WAKE_RESET_DEFAULT=$(AGX_WAKE_RESET)
# AGX_RENDER=0: a compute image. No render code, replay sets or image-verdict decoder is linked (agx_render*.c, agx_rplfile.c, agx_fbc*); `agxfw render` says so.
# Default 1. The render images already take AGX_KTAB_WIN=240241 (only the health-check kernel 240; the generated kernel table is left out of the image by agx_ktab_data.h).
ifeq ($(AGX_RENDER),0)
build/agx_fwboot.o: CFLAGS += -DAGX_RENDER_OFF
endif
# Task E: `agxfw stop` / `agxfw restart`. Every step whose correctness on hardware is UNKNOWN is a flag, default 0; with a flag at 0 the stop
# plan (win/gpu/agxkmd/core/agx_restart.c) refuses the command before anything is touched and names the inventory row and the question. 0 or 1 each:
#   AGX_STOP_ASC_HALT   Q1/Q12  the halt recipe of core/agx_regs.h:187-197 on gfx1-asc then gfx-asc (CPU_CONTROL bit 4, read-back, IDLE_STATUS)
#   AGX_STOP_RTKIT_PWR  Q3      AP_PWR_STATE QUIESCED then IOP_PWR_STATE quiesced with ack waits, role 1 then role 0 (src/rtkit.c:702-753)
#   AGX_STOP_RTKIT_WAKE Q3      the boot after a stop that quiesced the RTKit sends IOP_PWR_STATE 0x220 (rtkit.c:524-533) after each ASC RUN, before the HELLO wait
#   AGX_STOP_DEVCTL     Q4      accepted, NOT implemented (the devctl power-down message is incomplete in the inventory)
#   AGX_STOP_POWER      Q5      `agxfw stop 1` powers the GPU domains off (agx_power_off_stopped, maintainer decision for that call)
#   AGX_STOP_PARKED     Q15     stop an idle-parked GPU without waking it
#   AGX_STOP_CTX0_CLEAR Q7      the stop removes the ctx-0 record + CPU TLBI (candidate B); 0 keeps it (candidate A)
#   AGX_STOP_UAT_FULL   Q6      the boot after a stop may take the never-run full UAT programming path
#   AGX_FW_SNAPSHOT     Q2/C10  copy of the firmware images before the first RUN, restored before a re-RUN; extents AGX_FW0_SNAP_PA / AGX_FW0_SNAP_BYTES / AGX_FW1_SNAP_PA / AGX_FW1_SNAP_BYTES
#                               (default 0 = none: the second boot prints a WARNING that the firmware restarts on a used image)
AGX_STOP_FLAGS := AGX_STOP_ASC_HALT AGX_STOP_RTKIT_PWR AGX_STOP_DEVCTL AGX_STOP_POWER AGX_STOP_PARKED AGX_STOP_CTX0_CLEAR AGX_STOP_UAT_FULL AGX_FW_SNAPSHOT AGX_STOP_RTKIT_WAKE
$(foreach f,$(AGX_STOP_FLAGS),$(eval $(f) ?= 0))
$(foreach f,$(AGX_STOP_FLAGS),$(if $(filter $($(f)),0 1),,$(error $(f) must be 0 or 1)))
AGX_FW0_SNAP_PA ?= 0
AGX_FW0_SNAP_BYTES ?= 0
AGX_FW1_SNAP_PA ?= 0
AGX_FW1_SNAP_BYTES ?= 0
build/agx_fwboot.o build/agx_fwboot_hw.o: CFLAGS += $(foreach f,$(AGX_STOP_FLAGS),-D$(f)=$($(f)))
build/agx_fwboot_hw.o: CFLAGS += -DAGX_FW0_SNAP_PA=$(AGX_FW0_SNAP_PA)ull -DAGX_FW0_SNAP_BYTES=$(AGX_FW0_SNAP_BYTES)ull -DAGX_FW1_SNAP_PA=$(AGX_FW1_SNAP_PA)ull -DAGX_FW1_SNAP_BYTES=$(AGX_FW1_SNAP_BYTES)ull
# Power-up and hand-off candidates of a restart (hardware run rs2, the task notes; sources in core/agx_power.c and core/agx_handoff.h): AGX_PWR_ON_WAIT_MS=<n> (0 = the 8 ms of today), AGX_PWR_ON_ORDER=0|1
# (1 = GPX, AFR, GFX), AGX_PWR_PARENTS=0|1 (print the eight power words around every PS write), AGX_HANDOFF_KEEP=0|1 (1 = leave the raised hand-off qword instead of rewriting it)
AGX_PWR_ON_WAIT_MS ?= 0
AGX_PWR_ON_ORDER ?= 0
AGX_PWR_PARENTS ?= 0
AGX_HANDOFF_KEEP ?= 0
# the task notes candidates: AGX_STOP_GFX_RESET=0|1|2 (the PMGR reset pulse on GFX after a soft stop: 1 = m1n1 pulse, 2 = macOS sequence), AGX_PWR_ON_CLR11, AGX_PWR_ON_DIS10 (GFX power-up variants 5(b)2, 5(b)3),
# AGX_PWR_OFF_NORET (the off write without the 0x300 retention bits, 5(b)4); all 0|1 and default 0
AGX_STOP_GFX_RESET ?= 0
AGX_PWR_ON_CLR11 ?= 0
AGX_PWR_ON_DIS10 ?= 0
AGX_PWR_OFF_NORET ?= 0
$(if $(filter $(AGX_STOP_GFX_RESET),0 1 2),,$(error AGX_STOP_GFX_RESET must be 0, 1 or 2))
$(foreach f,AGX_PWR_ON_CLR11 AGX_PWR_ON_DIS10 AGX_PWR_OFF_NORET,$(if $(filter $($(f)),0 1),,$(error $(f) must be 0 or 1)))
$(if $(filter $(AGX_PWR_ON_ORDER),0 1),,$(error AGX_PWR_ON_ORDER must be 0 or 1))
$(if $(filter $(AGX_PWR_PARENTS),0 1),,$(error AGX_PWR_PARENTS must be 0 or 1))
$(if $(filter $(AGX_HANDOFF_KEEP),0 1),,$(error AGX_HANDOFF_KEEP must be 0 or 1))
$(if $(shell echo $(AGX_PWR_ON_WAIT_MS) | grep -E '^[0-9]+$$'),,$(error AGX_PWR_ON_WAIT_MS must be a number of ms))
build/agxcore/agx_power.o build/agx_fwboot.o: CFLAGS += -DAGX_PWR_ON_WAIT_MS=$(AGX_PWR_ON_WAIT_MS) -DAGX_PWR_ON_ORDER=$(AGX_PWR_ON_ORDER) -DAGX_PWR_PARENTS=$(AGX_PWR_PARENTS) -DAGX_PWR_ON_CLR11=$(AGX_PWR_ON_CLR11) -DAGX_PWR_ON_DIS10=$(AGX_PWR_ON_DIS10) -DAGX_PWR_OFF_NORET=$(AGX_PWR_OFF_NORET)
build/agx_fwboot.o: CFLAGS += -DAGX_STOP_GFX_RESET=$(AGX_STOP_GFX_RESET)
build/agxcore/agx_handoff.o build/agx_fwboot.o: CFLAGS += -DAGX_HANDOFF_KEEP=$(AGX_HANDOFF_KEEP)
AGX_STAMP_STOP = PWRWAIT=$(AGX_PWR_ON_WAIT_MS) PWRORDER=$(AGX_PWR_ON_ORDER) PWRPAR=$(AGX_PWR_PARENTS) HOKEEP=$(AGX_HANDOFF_KEEP) GFXRESET=$(AGX_STOP_GFX_RESET) CLR11=$(AGX_PWR_ON_CLR11) DIS10=$(AGX_PWR_ON_DIS10) NORET=$(AGX_PWR_OFF_NORET) STOP_HALT=$(AGX_STOP_ASC_HALT) STOP_RTKIT=$(AGX_STOP_RTKIT_PWR) STOP_DEVCTL=$(AGX_STOP_DEVCTL) STOP_POWER=$(AGX_STOP_POWER) STOP_PARKED=$(AGX_STOP_PARKED) STOP_CTX0=$(AGX_STOP_CTX0_CLEAR) STOP_UATFULL=$(AGX_STOP_UAT_FULL) STOP_WAKE=$(AGX_STOP_RTKIT_WAKE) SNAP=$(AGX_FW_SNAPSHOT):$(AGX_FW0_SNAP_PA)+$(AGX_FW0_SNAP_BYTES):$(AGX_FW1_SNAP_PA)+$(AGX_FW1_SNAP_BYTES)
# The AGX objects are rebuilt when any of these knobs changes (the stamp is rewritten only when it differs; before this, a changed AGX_KTAB_WIN left a stale agx_chan.o)
AGX_STAMP = GUEST=$(AGX_GUEST)$(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK) MULTI=$(AGX_MULTI)$(AGX_MULTI_DESTROY_INFLIGHT) REBIND=$(AGX_RND_REBIND) GROW=$(AGX_RND_GROW) KTAB_WIN=$(AGX_KTAB_WIN) K6WIN=$(AGX_K6_WIN) DIAG=$(AGX_DIAG) WAKE=$(AGX_WAKE_RESET) RENDER=$(AGX_RENDER) FBC=$(AGX_FBC) UMA=$(AGX_UMA_BLOCKS) RING=$(AGX_UMA_RING) RTS=$(AGX_RT_SPLIT) RTP=$(AGX_RT_PTC) RTD=$(AGX_RT_DIAG) PBD=$(AGX_PBD_TABLE) POOL=$(AGX_POOL_EXTRA_MB) REPLAY=$(AGX_REPLAY_C) $(AGX_STAMP_STOP)
build/agx_flags: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "$(AGX_STAMP)" > build/agx_flags.tmp
	$(QUIET)cmp -s build/agx_flags build/agx_flags.tmp 2>/dev/null && rm -f build/agx_flags.tmp || mv -f build/agx_flags.tmp build/agx_flags
build/agxcore/%.o: build/agx_flags
build/agx_os_el2.o build/agx_fwboot.o build/agx_fwboot_hw.o build/agx_adt_power.o build/agx_rtqfile.o build/agx_rplfile.o build/agx_rndbench.o build/agx_multi.o build/agx_fbc_cmd.o: build/agx_flags
# the AGX_GUEST objects are rebuilt when the guest switches change (dbg_cfg.h covers the objects that include dbg_config.h; this covers the two that do not)
build/agx_guest.o build/el2_agx_guest.o: build/agx_flags
# AGX_FBC=0: the image verdict / framebuffer-compression decoder (`agxfw render 16..18`, agx_fbc_cmd.c, core/agx_fbc*.c) is left out of the image (default 1)
ifeq ($(AGX_FBC),0)
build/agxcore/agx_render.o build/agx_fwboot.o: CFLAGS += -DAGX_FBC_OFF
endif
# the AGX_FWBOOT image sits on the 16 KiB page limit of .text: its other AGX units (launch-time planners, not hot) are built for size
# too. Only with AGX_FWBOOT=1, so every other image keeps its bytes.
ifeq ($(AGX_FWBOOT),1)
build/agx_reserve.o build/agx_irqfwd.o build/agx_ext.o build/el2_agx_map.o build/el2_agx_fwd.o: CFLAGS += -Oz
endif
build/edk2_handoff.o: CFLAGS += -I../uefi/OpenBootPkg/Include
build/edk2_usbpt.o: CFLAGS += -I../uefi/OpenBootPkg/Include
build/pmurtc.o: CFLAGS += -I../uefi/OpenBootPkg/Include
# OB_HPM_ARM=0 (the default): an image that never sends the debug-mux arming sequence to hpm0 (src/hpm_arm.c); the port is still read and logged. OB_HPM_ARM=1 sends it:
# the 4CC arming timed out on the M5 and made the link worse, so it is off until it is understood.
OB_HPM_ARM ?= 0
ifeq ($(filter $(OB_HPM_ARM),0 1),)
$(error OB_HPM_ARM must be 0 or 1 (got $(OB_HPM_ARM)))
endif
build/hpm_arm.o: CFLAGS += -DOB_HPM_ARM=$(OB_HPM_ARM)
# OB_HPM_ROLEFIX=1 (the default): when hpm0 (the debug port) comes up DFP or source with an Apple host on the cable (reg 0x48 ID Header VID 0x05ac + USB host, or
# an Apple VDM when 0x48 holds no identity) the hold's poll sends the 4CC SWUF (DR_Swap to UFP) and then SWSk (PR_Swap to sink) the way the kext's roleSwap sends
# SWUF; bounded per attach and per boot, one `hpm: role: attach #N` line per attach (src/hpm_role_core.h). OB_HPM_ROLEFIX=0: the roles stay as the attach left them.
OB_HPM_ROLEFIX ?= 1
ifeq ($(filter $(OB_HPM_ROLEFIX),0 1),)
$(error OB_HPM_ROLEFIX must be 0 or 1 (got $(OB_HPM_ROLEFIX)))
endif
build/hpm_arm.o: CFLAGS += -DOB_HPM_ROLEFIX=$(OB_HPM_ROLEFIX)
build/pmu_rtc.o: CFLAGS += -I../uefi/OpenBootPkg/Include
build/ob_settings.o: CFLAGS += -I../uefi/OpenBootPkg/Include
build/boot_policy.o: CFLAGS += -I../uefi/OpenBootPkg/Include

# The objects that read INPUT_SVC_TICK are rebuilt when the mode changes (the stamp is rewritten only when it differs), so a stale
# object of the other mode cannot be linked by a later `make` or by a check that builds.
build/input_core.o build/input_loop.o build/el2_guest.o build/el2_usbpt_kick.o build/el2_work.o build/el2_obhid.o: build/input_svc_mode
build/el2_work.o build/el2_guest.o: build/tick_flags
build/tick_flags: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "console=$(TICK_CONSOLE) status=$(TICK_STATUS) crumb=$(CRUMB_FOLLOW)" > build/tick_flags.tmp
	$(QUIET)cmp -s build/tick_flags build/tick_flags.tmp 2>/dev/null && rm -f build/tick_flags.tmp || \
	( mv -f build/tick_flags.tmp build/tick_flags && echo "  MODE  TICK_CONSOLE=$(TICK_CONSOLE) TICK_STATUS=$(TICK_STATUS) CRUMB_FOLLOW=$(CRUMB_FOLLOW)" )
build/input_svc_mode: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "$(INPUT_SVC)" > build/input_svc_mode.tmp
	$(QUIET)cmp -s build/input_svc_mode build/input_svc_mode.tmp 2>/dev/null && rm -f build/input_svc_mode.tmp || \
	( mv -f build/input_svc_mode.tmp build/input_svc_mode && echo "  MODE  INPUT_SVC=$(INPUT_SVC)" )
# the objects that read OB_PROF / PROF_RING_MB, rebuilt when either changes, the same way
build/el2_guest.o build/uefi_launch.o build/el2_prof.o: build/prof_mode
build/prof_mode: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "prof=$(OB_PROF) ring=$(PROF_RING_MB)" > build/prof_mode.tmp
	$(QUIET)cmp -s build/prof_mode build/prof_mode.tmp 2>/dev/null && rm -f build/prof_mode.tmp || \
	( mv -f build/prof_mode.tmp build/prof_mode && echo "  MODE  OB_PROF=$(OB_PROF) PROF_RING_MB=$(PROF_RING_MB)" )
# main.o reads DBG_CORE_KEEP: rebuilt when DBG_CORE changes, the same way
build/main.o: build/dbg_core_mode
build/dbg_core_mode: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "$(DBG_CORE)" > build/dbg_core_mode.tmp
	$(QUIET)cmp -s build/dbg_core_mode build/dbg_core_mode.tmp 2>/dev/null && rm -f build/dbg_core_mode.tmp || \
	( mv -f build/dbg_core_mode.tmp build/dbg_core_mode && echo "  MODE  DBG_CORE=$(DBG_CORE)" )
.PHONY: FORCE
FORCE:

# special target for usage by openboot.loadobjs
invoke_cc:
	$(QUIET)$(CC) -c $(CFLAGS) -Isrc -Isrc/hv -o $(OBJFILE) $(CFILE)

# An NVME_NO_WRITE=1 image (the default) must pass tests/dbg_host/check_nvme_nowrite.sh right after it is linked. NVME_GATE=1 makes a
# missing llvm-nm, llvm-objdump or clang a failure. When the check fails, every bootable artifact of this and of earlier builds is
# removed (both ELFs, the .macho, the .bin and the -asahi.bin), so no step can pick up a stale image; the next make links and checks again.
ifeq ($(NVME_NO_WRITE),1)
NOWRITE_CHECK = $(QUIET)echo "  CHECK nvme no-write $@"; \
	NVME_GATE=1 NVME_NOWRITE_ELF=$@ bash ../tests/dbg_host/check_nvme_nowrite.sh || \
	{ rm -f build/$(NAME).elf build/$(NAME)-raw.elf build/$(NAME).macho build/$(NAME).bin build/$(NAME)-asahi.bin; \
	  echo "check failed: no bootable artifact left in build/"; exit 1; }
else
NOWRITE_CHECK =
endif

# The raw image is the one that is chainloaded: no live data may lie on the pages iBoot leaves behind its boot args (docs/chainload.md,
# tests/dbg_host/check_image_layout.sh). Every link of it is checked, write build or not; a failed check leaves no bootable artifact.
LAYOUT_CHECK = $(QUIET)echo "  CHECK image layout $@"; \
	IMAGE_LAYOUT_GATE=1 IMAGE_LAYOUT_ELF=$@ bash ../tests/dbg_host/check_image_layout.sh || \
	{ rm -f build/$(NAME)-raw.elf build/$(NAME).bin build/$(NAME)-asahi.bin; \
	  echo "check failed: no chainloadable artifact left in build/"; exit 1; }

# With EL2_DRAM_XN the code of the image must lie inside the one range EL2 maps executable, [_base, _rodata_end): a section outside it
# would fault at the first fetch after the MMU is on (tests/dbg_host/check_el2_xn_image.sh). Every link of the raw ELF is checked.
XN_IMAGE_CHECK = $(QUIET)echo "  CHECK el2 xn image $@"; \
	EL2_XN_IMAGE_GATE=1 EL2_XN_IMAGE_ELF=$@ bash ../tests/dbg_host/check_el2_xn_image.sh || \
	{ rm -f build/$(NAME)-raw.elf build/$(NAME).bin build/$(NAME)-asahi.bin; \
	  echo "check failed: no chainloadable artifact left in build/"; exit 1; }

# A DBG_GADGET=0 image must not hold the dwc3 gadget: tests/dbg_host/check_no_gadget.sh on every link of the raw ELF, which is deleted with its images when it fails.
ifeq ($(DBG_GADGET),0)
NO_GADGET_CHECK = $(QUIET)echo "  CHECK no gadget $@"; \
	NO_GADGET_ELF=$@ bash ../tests/dbg_host/check_no_gadget.sh || \
	{ rm -f build/$(NAME)-raw.elf build/$(NAME).bin build/$(NAME)-asahi.bin; \
	  echo "check failed: no chainloadable artifact left in build/"; exit 1; }
else
NO_GADGET_CHECK =
endif

# A NATIVE_KIS=1 image: only debug-core (dbg/) objects may call dart-rsm or the RSM header programming, so a dark boot (no debug core) cannot (check_native_dark.sh).
ifeq ($(NATIVE_KIS),1)
NATIVE_DARK_CHECK = $(QUIET)echo "  CHECK native dark $@"; \
	NATIVE_DARK_OBJS="$(BUILD_OBJS)" bash ../tests/dbg_host/check_native_dark.sh || \
	{ rm -f build/$(NAME)-raw.elf build/$(NAME).bin build/$(NAME)-asahi.bin; \
	  echo "check failed: no chainloadable artifact left in build/"; exit 1; }
else
NATIVE_DARK_CHECK =
endif

build/$(NAME).elf: $(BUILD_ALL_OBJS) build/mtfw_sel openboot.ld
	$(QUIET)echo "  LD    $@"
	$(QUIET)$(LD) -T openboot.ld $(LDFLAGS) -o $@ $(BUILD_ALL_OBJS)
	$(NOWRITE_CHECK)

build/$(NAME)-raw.elf: $(BUILD_ALL_OBJS) build/mtfw_sel openboot-raw.ld
	$(QUIET)echo "  LDRAW $@"
	$(QUIET)$(LD) -T openboot-raw.ld $(LDFLAGS) -o $@ $(BUILD_ALL_OBJS)
	$(NOWRITE_CHECK)
	$(LAYOUT_CHECK)
	$(XN_IMAGE_CHECK)
	$(NO_GADGET_CHECK)
	$(NATIVE_DARK_CHECK)

build/$(NAME).macho: build/$(NAME).elf
	$(QUIET)echo "  MACHO $@"
	$(QUIET)$(OBJCOPY) -O binary --strip-debug $< $@

ifeq ($(LOGO),)
build/$(NAME).bin: build/$(NAME)-raw.elf
	$(QUIET)echo "  RAW   $@"
	$(QUIET)$(OBJCOPY) -O binary --strip-debug $< $@

else
build/$(NAME)-asahi.bin: build/$(NAME)-raw.elf
	$(QUIET)echo "  RAW   $@"
	$(QUIET)$(OBJCOPY) -O binary --strip-debug $< $@

build/$(NAME).bin: build/$(NAME)-asahi.bin build/$(LOGO).logo
	$(QUIET)echo "  RAW   $@"
	$(QUIET)cat $^ > $@
endif

# The raw boot object: build/openboot.bin, the 16 KiB package header, the 256 KiB install slot and the EDK2 FD, OB_OBJECT_SIZE = 0x2844000 bytes (layout 3; tools/obpack.py, src/fdpkg.h).
# (The installed object is the KC, tools/tso-kc/build-native.sh, OB_KC_OBJECT_SIZE = 0x3000000.)
# OB_FD= (empty) packs a development object without firmware. A failed verify or layout check leaves no object behind.
OB_FD ?= ../Build/OpenBoot-AArch64/RELEASE_CLANGDWARF/FV/OPENBOOT.fd
OBPACK := python3 -I ../tools/obpack.py
build/$(NAME)-full.bin: build/$(NAME).bin build/$(NAME)-raw.elf $(OB_FD) ../tools/obpack.py
	$(QUIET)echo "  PACK  $@"
	$(QUIET)$(OBPACK) pack --bin build/$(NAME).bin $(if $(OB_FD),--fd $(OB_FD) --fd-tag "$$(sha256sum $(OB_FD) | cut -c1-16)") \
		--payload-tag "$$(./version.sh | sed 's/.*"\(.*\)".*/\1/' | cut -c1-31)" -o $@ && \
	$(OBPACK) verify --bin build/$(NAME).bin $(if $(OB_FD),--fd $(OB_FD)) $@ && \
	IMAGE_LAYOUT_GATE=1 IMAGE_LAYOUT_MODE=installed IMAGE_LAYOUT_OBJ=$@ IMAGE_LAYOUT_ELF=build/$(NAME)-raw.elf bash ../tests/dbg_host/check_image_layout.sh || \
	{ rm -f $@; echo "check failed: no boot object left in build/"; exit 1; }

.INTERMEDIATE: build-tag build-cfg build-dbgcfg
build-tag src/../build/build_tag.h &:
	$(QUIET)mkdir -p build
	$(QUIET)./version.sh > build/build_tag.tmp
	$(QUIET)cmp -s build/build_tag.h build/build_tag.tmp 2>/dev/null || \
	( mv -f build/build_tag.tmp build/build_tag.h && echo "  TAG   build/build_tag.h" )

build-cfg src/../build/build_cfg.h &:
	$(QUIET)mkdir -p build
	$(QUIET)for i in $(CFG); do echo "#define $$i"; done > build/build_cfg.tmp
	$(QUIET)cmp -s build/build_cfg.h build/build_cfg.tmp 2>/dev/null || \
	( mv -f build/build_cfg.tmp build/build_cfg.h && echo "  CFG   build/build_cfg.h" )

# The trackpad firmware choice (blob and plist, or none) is a link input: switching MTFW_NONE or MTFW_PLIST relinks and regenerates the blob.
# FORCE: the intermediate group member `build-mtfw` is not re-evaluated by GNU make 4.3 (Ubuntu 24.04), so a changed choice left a stale stamp.
build/mtfw_sel: FORCE
	$(QUIET)mkdir -p build
	$(QUIET)echo "$(MTFW_SEL)" > build/mtfw_sel.tmp
	$(QUIET)cmp -s build/mtfw_sel build/mtfw_sel.tmp 2>/dev/null || \
	( mv -f build/mtfw_sel.tmp build/mtfw_sel && echo "  MTFW  build/mtfw_sel" )

# src/dbg/../../build/dbg_cfg.h is how the .d files spell the header that src/dbg/dbg_config.h includes
build-dbgcfg build/dbg_cfg.h src/dbg/../../build/dbg_cfg.h &: always_rebuild
	$(QUIET)mkdir -p build
	$(QUIET)( for i in $(DBG_CFG); do echo "#define $$i"; done; \
	  for i in $(DBG_CFG_VAL); do echo "#define $${i%%=*} $${i#*=}"; done ) > build/dbg_cfg.tmp
	$(QUIET)cmp -s build/dbg_cfg.h build/dbg_cfg.tmp 2>/dev/null || \
	( mv -f build/dbg_cfg.tmp build/dbg_cfg.h && echo "  DBGCFG build/dbg_cfg.h" )

build/%.bin: data/%.bin
	$(QUIET)echo "  IMG   $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)cp $< $@

build/%.o: build/%.bin
	$(QUIET)echo "  BIN   $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)$(OBJCOPY) -I binary -B aarch64 -O elf64-littleaarch64 $< $@

build/%.bin: font/%.bin
	$(QUIET)echo "  CP    $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)cp $< $@

build/%.rgba: data/%.png
	$(eval SIZE := $(lastword $(subst _, ,$*)))
	$(QUIET)echo "  MAGIC $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)magick $< -background black -flatten -depth 8 -crop $(SIZE)x$(SIZE) -resize $(SIZE)x$(SIZE) rgba:$@

build/%.logo: build/%_256.rgba build/%_128.rgba
	$(QUIET)echo "  PAYLOAD $@"
	$(QUIET)mkdir -p "$(dir $@)"
	$(QUIET)echo -n "openboot_logo_256128" > $@
	$(QUIET)cat $^ >> $@

-include $(DEPDIR)/*
