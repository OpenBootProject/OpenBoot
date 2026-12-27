# Host tests of the debug core. One binary per group: build/test_<group> from
# test_<group>.c, the runner and SRC_<group>. A task that adds a group appends it
# to GROUPS and defines SRC_<group>.
D := ../../openboot/src/dbg

CC := clang
CFLAGS := -DOBLINK -DDBG_USB_AUTORECOVER=1 -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
	-fsanitize=undefined -fsanitize-trap=undefined -pthread -DDBG_HOST -I../../openboot/src -I../../win/gpu/agxkmd/core -I../../include -I../../uefi/OpenBootPkg/Include -I. -Ibuild -I../fixtures

# SAN=1: build with gcc and AddressSanitizer + UBSan (clang here has no ASan runtime) (make SAN=1 build/test_devanalyze); not part of the default run
ifdef SAN
CC := gcc
CFLAGS := $(filter-out -fsanitize-trap=undefined -fsanitize=undefined,$(CFLAGS)) -fsanitize=address,undefined -fno-omit-frame-pointer
endif

GROUPS := region heap mode util core dwc3_cmd dwc3_ep0 dwc3_bulk dwc3_reenum dwc3_recover dwc3_wedge fake_dwc3 dart dma wdt stall mbox rsp mon mon_kc mon_tso sideload sideload_rec sideload_fault sl_gate uefi_fd fbshot sysregs el2cfg el2cfg_tso el2vtimer el2stage2 mmu_xn tzmap el2mmio el1probe ichprobe fbconv dcpzc dcpzc_dart guestreset input s2probe smpcfg lifeline_gpt lifeline_sync lifeline_sync_noguid nvme_policy nvme_gpt nvme_gpt_policy nvme_wlog nvme_med_gpt nvme_reh nvme_guard nvme_guard_wr nvme_replay nvme_med nvme_med_wr nvme_med_val nvme_med_reh mon_wr el2_nvme_reh nvme_bench el2sea obmedia obmedia_load vxhci vinput vusb vmsc vxhci_msc usbpt_dart usbpt_irq usbpt_holes usbpt_fwd usbpt_mon usbpt_phykick usb_phy2 fdpkg hold hold_ondemand cmdline boot_policy boot_fail lifeline_ring pmu_rtc pmu_errcount nvram nor apfs nvbuild gate bootmac_ui ob_settings ob_settings_write ob_settings_write_on ob_menu cpuspeed nvram_gate med_ram hpm_arm hpm_role usb_watch boot_crumbs usb_ev dwc3_evlog usb_reconnect mtfw_load obhid_inj obhid_claim edk2_usbpt obhid_debug smcproto smceng cpuguard cpupsc smcval cpudata cpuperf hwprobe hwprobe_mon pmp_m5a pmp_m5b pmp_m5b_mon pmp_m5b_mon_fail pmp_m5c pmp_m5c_mon smcprobe cpusvc cpuperfmon cpuplan cpucppc el2cppc el2cppcctr ptddec tsens smcmbox smcsess smcopen smcopen_own cputick cputick_on cputick_isvc notesring notesring_on ansgstat tsensgts gtshost cpuaccw probeui cpuraise fanctl smcpoke mon_raise mon_readonly usb_diag dockch dockch_runtime dockch_diag rsmdart native_kis mon_nogadget svctick svctick_on el2work conrelay tickstatus el2lat actlrtry memdvfs prof wlan_dart wlan_vcfg wlan_retry wlan_fnrst mon_smcpoke wlan_msi smcrestart mon_restart tzmap_agx hwprobe_mon_loginfo agxlog agxpwr_mon agxguest_map usbpt_fwd_agx agxguest_s2 kdvuart mon_kd crumbfollow smctelem power mon_power floor_lease devlayout earlybuf oblayout devtopo devtable devident devanalyze oblink oblink_usb early_logo obslot nvme_derive nvme_wlatch apple_accept ob_ns_guard obslot_fwd obslot_gate mtfw_src fwpin dcpx dcpx_replug dcpx_svc dcpx_hide dcpflip_irq obslot_ownpin obslot_ownpin_off dcpflip edid_read

SRC_devlayout := ../../openboot/src/devlayout.c ../../openboot/src/devtopo.c adt_shim.c
SRC_devtable := ../../openboot/src/devtable.c build/devtable_data.c ../../openboot/src/devlayout.c ../../openboot/src/devtopo.c adt_shim.c
SRC_devanalyze := ../../openboot/src/devcomp.c ../../openboot/src/devanalyze.c ../../openboot/src/devtable.c build/devtable_data.c ../../openboot/src/devlayout.c ../../openboot/src/devtopo.c adt_shim.c
SRC_earlybuf := ../../openboot/src/earlybuf.c
SRC_early_logo := ../../openboot/src/early_logo_core.c
SRC_devident := ../../openboot/src/devident.c ../../openboot/src/devtable.c build/devtable_data.c
SRC_devtopo := ../../openboot/src/devtopo.c
SRC_oblayout := ../../openboot/src/devtable.c build/devtable_data.c ../../openboot/src/ob_layout.c ../../openboot/src/fdpkg.c ../../openboot/src/devlayout.c ../../openboot/src/devtopo.c ../../openboot/src/earlybuf.c adt_shim.c
SRC_region :=
SRC_nvme_policy :=
SRC_heap :=
SRC_uefi_fd :=
SRC_fbshot := $(D)/dbg_fbshot.c
SRC_fbconv := $(D)/dbg_fbconv.c fake_mem.c
SRC_dcpzc := ../../openboot/src/dcp_zc_proto.c
SRC_dcpzc_dart := ../../openboot/src/dcp_zc_dart.c
SRC_dcpflip := ../../openboot/src/dcp_flip_core.c
# the real dcp_zc.c around a model of the internal panel's DCP (dcp_host_zc.h); the switches are those of OB_TB_DISPLAY=1 with OB_PANEL_BRIGHTNESS=1
SRC_dcpflip_irq := dcp_host_zc.c ../../openboot/src/dcp_flip_core.c ../../openboot/src/dcp_zc_dart.c ../../openboot/src/dcp_zc_proto.c ../../openboot/src/dcpx/dcpx_proto.c
build/test_dcpflip_irq: SKIP := ../../openboot/src/dcp_zc.c
build/test_dcpflip_irq: CFLAGS += -DOB_DCP_FLIP=1 -DOB_DCPX=1 -DOB_DCP_FLIP_IRQ -DDCP_HOST_ZC -DUSBPT -DWLAN_BOOT -DAGX_GUEST -DOB_PANEL_BRIGHTNESS -ffunction-sections -fuse-ld=lld -Wl,--gc-sections -Wno-unused-command-line-argument
SRC_edid_read :=
SRC_dcpx_svc := ../../openboot/src/dcp_flip_core.c ../../openboot/src/dcp_zc_dart.c ../../openboot/src/dcpx/dcpx_leaf.c ../../openboot/src/dcpx/dcpx_svc_core.c ../../openboot/src/dcpx/dcpx_proto.c ../../openboot/src/tbcore/dp_seq.c
SRC_dcpx_hide := ../../openboot/src/el2_stage2.c ../../openboot/src/dcpx/dcpx_hide.c ../../openboot/src/dcp_flip_core.c ../../openboot/src/dcpx/dcpx_svc_core.c ../../openboot/src/dcpx/dcpx_proto.c ../../openboot/src/tbcore/dp_seq.c
SRC_dcpx := ../../openboot/src/dcp_zc_proto.c ../../openboot/src/dcpx/dcpx_proto.c ../../openboot/src/dcpx/dcpx_sess.c ../../openboot/src/dcpx/dcpx_txq.c
# the real dcpx.c and dcpx_el2.c around a model of the DCP (dcpx_hostshim.h); the switches are those of OB_TB_DISPLAY=1
SRC_dcpx_replug := dcpx_host_sess.c dcpx_host_el2.c ../../openboot/src/dcp_flip_core.c ../../openboot/src/dcp_zc_dart.c ../../openboot/src/dcp_zc_proto.c ../../openboot/src/dcpx/dcpx_hide.c ../../openboot/src/dcpx/dcpx_leaf.c \
	../../openboot/src/dcpx/dcpx_proto.c ../../openboot/src/dcpx/dcpx_sess.c ../../openboot/src/dcpx/dcpx_svc_core.c ../../openboot/src/dcpx/dcpx_txq.c ../../openboot/src/tbcore/dp_seq.c
# the two are compiled inside dcpx_host_*.c; the -MM pass lists them, and the next make would compile them as units of their own
build/test_dcpx_replug: SKIP := ../../openboot/src/dcpx/dcpx.c ../../openboot/src/dcpx/dcpx_el2.c
build/test_dcpx_replug: CFLAGS += -DOB_DCP_FLIP=1 -DOB_DCPX=1 -DOB_DCPX_AUTOMODE=1 -DOB_DCPX_EDID=1 -DOB_DCPX_LATCH=1 -DOB_DCPX_LATCH_DONE -DOB_DCPX_IRQ -DOB_DCPX_DISP_XDR2 -I../../openboot/src/soc/t6050 -ffunction-sections -fuse-ld=lld -Wl,--gc-sections -Wno-unused-command-line-argument
SRC_sysregs := $(D)/dbg_sysregs.c $(D)/dbg_util.c fake_mem.c
SRC_guestreset := ../../openboot/src/guest_reset.c
SRC_lifeline_gpt := ../../openboot/src/lifeline_gpt.c $(D)/dbg_util.c fake_mem.c
SRC_lifeline_sync := ../../openboot/src/lifeline_exfat.c ../../openboot/src/lifeline_gpt.c $(D)/dbg_util.c fake_mem.c fake_nvme_disk.c
SRC_lifeline_sync_noguid := $(SRC_lifeline_sync)
SRC_nvme_gpt := ../../openboot/src/nvme_gpt.c $(D)/dbg_util.c fake_mem.c gpt_fixture.c
SRC_nvme_gpt_policy := ../../openboot/src/nvme_gpt_policy.c $(SRC_nvme_gpt)
SRC_nvme_wlog := ../../openboot/src/nvme_med_wlog.c $(SRC_nvme_gpt)
SRC_nvme_med_gpt := ../../openboot/src/nvme_med_gpt.c ../../openboot/src/nvme_gpt_policy.c $(SRC_nvme_gpt)
SRC_nvme_reh := ../../openboot/src/nvme_med_reh.c $(D)/dbg_util.c fake_mem.c
SRC_nvme_guard := ../../openboot/src/nvme_med_guard.c $(SRC_nvme_gpt)
SRC_nvme_replay := r1_replay.c ../../openboot/src/nvme_derive.c ../../openboot/src/obslot.c ../../openboot/src/sha256.c ../../openboot/src/nvme_med_gpt.c ../../openboot/src/nvme_gpt_policy.c $(SRC_nvme_guard)
SRC_nvme_bench := ../../openboot/src/nvme_bench_core.c ../../openboot/src/nvme_tcb.c
SRC_nvme_med := ../../openboot/src/nvme_tcb.c ../../openboot/src/nvme_med.c ../../openboot/src/nvme_med_io.c ../../openboot/src/nvme_med_guard.c ../../openboot/src/nvme_med_wlog.c ../../openboot/src/nvme_med_gpt.c ../../openboot/src/nvme_gpt_policy.c $(SRC_nvme_gpt) fake_ans.c
SRC_med_ram := ../../openboot/src/med_ram.c $(SRC_nvme_med)
SRC_obmedia := ../../openboot/src/obmedia.c
SRC_mtfw_load := ../../openboot/src/mtfw_load.c
SRC_obhid_inj := $(D)/dbg_obhid_inj.c
SRC_obhid_claim := ../../openboot/src/el2_obhid.c ../../openboot/src/input_ring.c $(D)/dbg_util.c ../../openboot/src/edk2_usbpt.c ../../openboot/src/mtfw_load.c ../../openboot/src/el2_guest_cfg.c ../../openboot/src/el2_vcpu.c ../../openboot/src/el2_stage2.c \
	$(D)/dbg_mbox.c fake_mem.c # el2_obhid.c's registration calls dbg_mbox_core_up
SRC_edk2_usbpt := ../../openboot/src/edk2_usbpt.c
# P:T16: the registration hypercall (el2_obhid.c and its callees) with the monitor's inject routing and `obhid` read, recursive: SRC_mon is defined below
SRC_obhid_debug = ../../openboot/src/el2_obhid.c ../../openboot/src/edk2_usbpt.c ../../openboot/src/mtfw_load.c \
	../../openboot/src/el2_guest_cfg.c ../../openboot/src/el2_vcpu.c ../../openboot/src/el2_stage2.c $(SRC_mon)
SRC_obmedia_load := ../../openboot/src/obmedia.c $(D)/dbg_util.c fake_mem.c
SRC_vmsc := ../../openboot/src/vmsc.c
SRC_usbpt_dart := ../../openboot/src/usbpt_dart.c
SRC_wlan_dart := ../../openboot/src/wlan_dart.c ../../openboot/src/usbpt_dart.c
SRC_wlan_vcfg := ../../openboot/src/wlan_vcfg.c
SRC_wlan_retry :=
SRC_wlan_fnrst :=
SRC_wlan_msi := ../../openboot/src/wlan_msi.c
SRC_usbpt_irq := ../../openboot/src/usbpt_irq.c
SRC_usbpt_holes := ../../openboot/src/usbpt_holes.c ../../openboot/src/usbpt_dart.c
SRC_usbpt_fwd := ../../openboot/src/el2_usbpt_fwd.c ../../openboot/src/usbpt_irq.c fake_aic.c
SRC_usbpt_phykick := ../../openboot/src/usbpt_phykick.c
SRC_usb_phy2 := ../../openboot/src/usb_phy2.c
SRC_fdpkg := ../../openboot/src/fdpkg.c
SRC_apple_accept = ../../openboot/src/apple_accept.c $(SRC_nvme_derive)
SRC_ob_ns_guard = $(SRC_el2cfg)
SRC_nvme_wlatch := ../../openboot/src/nvme_wlatch.c
SRC_nvme_derive := ../../openboot/src/nvme_derive.c ../../openboot/src/obslot.c ../../openboot/src/sha256.c ../../openboot/src/nvme_med_guard.c $(SRC_nvme_gpt)
SRC_obslot := ../../openboot/src/obslot.c ../../openboot/src/sha256.c
SRC_fwpin := ../../openboot/src/fwpin.c ../../openboot/src/sha256.c
SRC_obslot_fwd := ../../openboot/src/apple_accept.c ../../openboot/src/obslot_boot.c ../../openboot/src/nvme_wlatch.c ../../openboot/src/fdpkg.c ../../openboot/src/lifeline_gpt.c $(SRC_nvme_derive)
SRC_obslot_gate = $(SRC_obslot_fwd)
SRC_mtfw_src := ../../openboot/src/mtfw_src.c $(SRC_obslot_fwd)
# the N1 pin of a sideloaded development image (OB_SIDELOAD_OWN_PIN): the same test file with the switch (obslot_ownpin) and without it (obslot_ownpin_off, the default build)
SRC_obslot_ownpin := $(SRC_obslot_fwd) ../../openboot/src/fwpin.c
SRC_obslot_ownpin_off = $(SRC_obslot_ownpin)
build/test_obslot_ownpin: CFLAGS += -DOB_SIDELOAD_OWN_PIN=1
build/test_obslot_ownpin_off: test_obslot_ownpin.c dbg_test_main.c $(SRC_obslot_ownpin_off) | build/quirk_ids.h
	$(compile_and_depend)
# the same test file built with the gate flag (its parent-slot tests drop out, the gate tests run)
build/test_obslot_gate: test_obslot_fwd.c dbg_test_main.c $(SRC_obslot_gate) | build/quirk_ids.h
	$(CC) $(CFLAGS) -DOB_GATE_IGNORE_PARENT_SLOT=1 -o $@ $(filter %.c,$^)
SRC_sideload := ../../openboot/src/sideload.c ../../openboot/src/fdpkg.c
SRC_sideload_rec := ../../openboot/src/sideload_rec.c
SRC_sideload_fault := ../../openboot/src/sideload_fault.c
SRC_sl_gate :=
SRC_oblink := ../../openboot/src/dbg/oblink_core.c ../../openboot/src/dbg/dbg_util.c fake_mem.c
SRC_oblink_usb = $(SRC_dwc3_cmd) ../../openboot/src/dbg/oblink_core.c
build/test_oblink_usb: CFLAGS += -DOBLINK -DDWC3_IN_SIMPLE=1 -DDWC3_OUT_SIMPLE=1 -DDWC3_OUT_CHAIN=1 -DDWC3_IN_KICK=0 -DDWC3_OUT_KICK=0
SRC_hold := ../../openboot/src/hold_decide.c ../../openboot/src/proxy_read.c ../../openboot/src/hpm_arm_core.c
SRC_cmdline := ../../openboot/src/ob_cmdline.c
SRC_boot_policy := ../../openboot/src/boot_policy.c ../../openboot/src/boot_fail.c ../../openboot/src/ob_settings.c ../../openboot/src/nvram_parse.c
SRC_boot_fail := ../../openboot/src/boot_fail.c
SRC_lifeline_ring := ../../openboot/src/lifeline_ring.c
SRC_pmu_errcount := ../../openboot/src/pmu_errcount_core.c adt_shim.c
SRC_hpm_arm := ../../openboot/src/hpm_arm_core.c
SRC_hpm_role := ../../openboot/src/hpm_role_core.c ../../openboot/src/hpm_arm_core.c
SRC_hold_ondemand := ../../openboot/src/hold_ondemand_core.c ../../openboot/src/hpm_arm_core.c
SRC_usb_watch := ../../openboot/src/usb_watch_core.c
SRC_usb_diag := ../../openboot/src/usb_diag_core.c $(SRC_dwc3_cmd)
SRC_usb_reconnect := ../../openboot/src/usb_reconnect_core.c ../../openboot/src/hpm_arm_core.c ../../openboot/src/usb_watch_core.c
SRC_boot_crumbs := ../../openboot/src/boot_crumbs_core.c
SRC_pmu_rtc := ../../openboot/src/pmu_rtc.c ../../openboot/src/pmurtc.c
build/test_pmu_rtc: CFLAGS += -I../../uefi/OpenBootPkg/Include
# pmurtc.c #includes the OpenBootPMURtcLib.c of the firmware; the -MM pass lists it, and the next make would compile it as a second unit
build/test_pmu_rtc: SKIP := ../../openboot/src/../../uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c
SRC_smcproto := ../../openboot/src/smc_proto.c
SRC_smceng := ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c fake_smc.c
SRC_smcmbox := ../../openboot/src/smc_xport_mbox.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c fake_mbox.c
SRC_smcsess := ../../openboot/src/smc_session.c ../../openboot/src/smc_xport_mbox.c ../../openboot/src/smc_proto.c fake_mbox.c
SRC_smcopen := ../../openboot/src/smc_session.c ../../openboot/src/smc_xport_mbox.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c
SRC_smcopen_own := $(SRC_smcopen)
SRC_smcprobe := ../../openboot/src/smc_probe.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c ../../openboot/src/smc_value.c fake_smc.c
SRC_cpuguard := ../../openboot/src/cpuperf_guard.c
SRC_cpupsc := ../../openboot/src/cpuperf_psc.c fake_psc.c
SRC_cpuaccw := ../../openboot/src/cpuperf_accw.c
SRC_cpudata := ../../openboot/src/soc/t6050/cpuperf_t6050.c ../../openboot/src/cpuperf_guard.c
SRC_cpuperf := ../../openboot/src/cpuperf_policy.c ../../openboot/src/cpuperf_plan.c ../../openboot/src/cpuperf_psc.c ../../openboot/src/cpuperf_guard.c ../../openboot/src/soc/t6050/cpuperf_t6050.c fake_psc.c
SRC_cpusvc := ../../openboot/src/cpuperf_svc.c ../../openboot/src/cpuperf_raise.c ../../openboot/src/cpuperf_greq.c ../../openboot/src/cpuperf_policy.c ../../openboot/src/cpuperf_plan.c ../../openboot/src/cpuperf_psc.c ../../openboot/src/cpuperf_guard.c ../../openboot/src/soc/t6050/cpuperf_t6050.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c ../../openboot/src/smc_value.c fake_smc.c fake_psc.c ../../openboot/src/tsens_gts.c ../../openboot/src/soc/t6050/tsens_t6050.c
SRC_probeui :=
SRC_cpuplan := ../../openboot/src/cpuperf_plan.c
SRC_cpucppc := ../../openboot/src/cpuperf_policy.c ../../openboot/src/cpuperf_plan.c ../../openboot/src/cpuperf_psc.c ../../openboot/src/cpuperf_guard.c ../../openboot/src/soc/t6050/cpuperf_t6050.c ../../openboot/src/cppc_model.c ../../openboot/src/cppc_ctr.c
SRC_cpuraise := $(SRC_cpusvc) ../../openboot/src/tsens_gts.c ../../openboot/src/soc/t6050/tsens_t6050.c
SRC_smcval := ../../openboot/src/smc_value.c
SRC_el2cppc := ../../openboot/src/cppc_model.c ../../openboot/src/cppc_ctr.c
SRC_el2cppcctr := ../../openboot/src/cppc_ctr.c ../../openboot/src/cppc_model.c
SRC_ptddec := ../../openboot/src/ptd_decode.c
SRC_tsens := ../../openboot/src/soc/t6050/tsens_t6050.c
# B8-GUARD / plan BU4-2: the pure G-TS round over the 63 cluster sites and its seqlock carrier
SRC_tsensgts := ../../openboot/src/tsens_gts.c ../../openboot/src/soc/t6050/tsens_t6050.c ../../openboot/src/cpuperf_guard.c
# the G-TS producer of the EL2 service core (cpuperf_gts_host.c); its hardware glue is the test's recorders
SRC_gtshost := ../../openboot/src/cpuperf_gts_host.c ../../openboot/src/tsens_gts.c ../../openboot/src/soc/t6050/tsens_t6050.c ../../openboot/src/cpuperf_guard.c
GPUDIAG_SRC := ../../win/gpu/agxkmd/core/agx_crash.c ../../win/gpu/agxkmd/core/agx_diag_fmt.c
SRC_hwprobe := $(GPUDIAG_SRC) $(D)/dbg_hwprobe.c $(D)/dbg_util.c fake_mem.c ../../openboot/src/ptd_decode.c ../../openboot/src/soc/t6050/tsens_t6050.c adt_shim.c
# M5A (plan 2026-11-15-pmp-m5a.md): the pure read-only resolver behind `hwprobe pmp`
SRC_pmp_m5a := $(D)/dbg_pmp_m5a.c $(D)/dbg_util.c fake_mem.c
# M5B (plan 2026-11-15-pmp-m5b.md): the pure patch/span/policy/write-set of `pmp-m5b`
SRC_pmp_m5b := $(D)/dbg_pmp_m5b.c $(D)/dbg_util.c fake_mem.c
# agxlog: the `hwprobe agxlog` reader (H2-INIT6 P-LOG) as a pure formatter over its own fixture (fake_mem for dbg_dmb)
SRC_agxlog := $(GPUDIAG_SRC) $(D)/dbg_hwprobe.c $(D)/dbg_util.c fake_mem.c ../../openboot/src/ptd_decode.c ../../openboot/src/soc/t6050/tsens_t6050.c adt_shim.c
SRC_cpuperfmon := $(D)/dbg_cpuperf.c $(D)/dbg_util.c fake_mem.c
# B8-TICK (design.md section 26): the tick host and the dead-man of both hosts; built three times, without a switch (svc host),
# with this stream's switch and with the svc-tick branch's switch (the test checks which host the headers select)
SRC_cputick := ../../openboot/src/cpuperf_tick.c $(SRC_cpusvc)
SRC_cputick_on := $(SRC_cputick)
SRC_cputick_isvc := $(SRC_cputick)
SRC_notesring :=
SRC_notesring_on :=
SRC_ansgstat :=
SRC_svctick := ../../openboot/src/input_svc_tick.c ../../openboot/src/input_ring.c ../../openboot/src/smp_cfg.c $(D)/dbg_util.c fake_mem.c
SRC_svctick_on := $(SRC_svctick)
SRC_el2work := ../../openboot/src/el2_work.c
SRC_conrelay := ../../openboot/src/el2_con_relay_core.c
SRC_el2lat := ../../openboot/src/el2_lat.c
SRC_prof := $(D)/dbg_prof_core.c
SRC_tickstatus := ../../openboot/src/el2_tick_status.c
SRC_memdvfs := ../../openboot/src/memdvfs.c
SRC_crumbfollow := ../../openboot/src/el2_crumb_core.c
build/test_el2work: CFLAGS += -DCPUPERF_GUARD=1 -DINPUT_SVC_TICK=1
SRC_usbpt_mon := $(D)/dbg_usbpt.c $(D)/dbg_util.c fake_mem.c
SRC_rsmdart := $(D)/dbg_rsmdart.c $(D)/dbg_util.c ../../openboot/src/usbpt_dart.c fake_mem.c
SRC_native_kis := $(D)/native_kis_core.c
SRC_vxhci_msc := ../../openboot/src/vxhci.c ../../openboot/src/vusb_dev.c ../../openboot/src/vkbd.c ../../openboot/src/vmsc.c fake_xhci_drv.c
SRC_cpuspeed := ../../openboot/src/cpuspeed.c ../../openboot/src/devtable.c build/devtable_data.c
SRC_el2cfg := ../../openboot/src/el2_guest_cfg.c ../../openboot/src/el2_vcpu.c ../../openboot/src/el2_stage2.c
SRC_el2cfg_tso := $(SRC_el2cfg)
build/test_el2cfg_tso: CFLAGS += -DTSO_GUEST
build/test_el2cfg_tso: test_el2cfg.c dbg_test_main.c $(SRC_el2cfg_tso)
	$(compile_and_depend)
# actlrtry: the pure side of `monitor actlr-try` — the selector/refusal path of el2_guest_cfg.c and
# the one-line format of tso_actlr_try.c (its run() is DBG_HOST-compiled out; the format is the unit)
SRC_actlrtry := ../../openboot/src/tso_actlr_try.c $(SRC_el2cfg_tso) $(D)/dbg_util.c fake_mem.c
build/test_actlrtry: CFLAGS += -DTSO_GUEST
build/test_actlrtry: test_actlrtry.c dbg_test_main.c $(SRC_actlrtry)
	$(compile_and_depend)
SRC_el2vtimer := $(SRC_el2cfg)
SRC_el2stage2 := ../../openboot/src/el2_stage2.c ../../openboot/src/el2_s2_ans.c fake_adt.c
SRC_mmu_xn := ../../openboot/src/mmu_pt.c
SRC_tzmap := ../../openboot/src/tz_map.c ../../openboot/src/el2_agx_map.c adt_shim.c
# S1-H1B: the same sources as tzmap plus the real page-table builder, compiled with -DAGX_EXT (the gpu keep is
# #ifdef AGX_EXT in tz_map.c; the default tzmap binary stays the no-AGX_EXT parity proof)
SRC_tzmap_agx := ../../openboot/src/tz_map.c ../../openboot/src/el2_agx_map.c ../../openboot/src/mmu_pt.c adt_shim.c
build/test_tzmap_agx: CFLAGS += -DAGX_EXT
SRC_el2sea := ../../openboot/src/el2_sea.c
SRC_el2mmio := ../../openboot/src/el2_mmio.c ../../openboot/src/el2_stage2.c
SRC_el1probe := ../../openboot/src/el1_probe.c $(D)/dbg_util.c fake_mem.c
SRC_s2probe := ../../openboot/src/s2probe.c ../../openboot/src/el2_stage2.c $(D)/dbg_util.c fake_mem.c
SRC_smpcfg := ../../openboot/src/smp_cfg.c ../../openboot/src/input_ring.c $(D)/dbg_util.c fake_mem.c
SRC_ichprobe := ../../openboot/src/ich_probe.c $(D)/dbg_util.c fake_mem.c
SRC_mode := $(D)/dbg_mode.c
SRC_util := $(D)/dbg_util.c fake_mem.c
SRC_dwc3_cmd := $(D)/dbg_dwc3.c $(D)/dbg_desc.c $(D)/dbg_util.c fake_dwc3.c fake_mem.c
SRC_dwc3_ep0 := $(SRC_dwc3_cmd)
SRC_dwc3_bulk := $(SRC_dwc3_cmd)
SRC_dwc3_reenum := $(SRC_dwc3_cmd)
SRC_dwc3_recover := $(SRC_dwc3_cmd)
SRC_dwc3_wedge := $(SRC_dwc3_cmd)
SRC_dwc3_evlog := $(SRC_dwc3_cmd)
SRC_usb_ev := ../../openboot/src/usb_ev_core.c ../../openboot/src/usb_watch_core.c $(SRC_dwc3_cmd)
SRC_fake_dwc3 := fake_dwc3.c fake_mem.c
SRC_dart := $(D)/dbg_dart.c
SRC_runtime := $(D)/dbg_core.c $(D)/dbg_oblink.c $(D)/oblink_core.c $(D)/dbg_dwc3.c $(D)/dbg_desc.c $(D)/dbg_link.c $(D)/dbg_chan.c $(D)/dbg_console.c $(D)/dbg_sideload_scan.c \
	$(D)/dbg_rsp.c $(D)/dbg_mon.c $(D)/dbg_prof_core.c $(D)/dbg_obhid_inj.c $(D)/dbg_usbpt.c $(D)/dbg_fbshot.c $(D)/dbg_fbconv.c $(D)/dbg_mbox.c $(D)/dbg_util.c fake_dwc3.c fake_mem.c
SRC_core := $(SRC_runtime)
SRC_dma := $(SRC_dwc3_cmd)
SRC_wdt :=
SRC_stall := $(SRC_runtime)
SRC_mbox := $(D)/dbg_mbox.c fake_mem.c
# dbg_link.c drains the push channels through the real driver's push queue
# dbg_mon.c restarts the DWC3 core, so the group links the driver and its fake
SRC_mon := $(SRC_dwc3_cmd) $(D)/dbg_rsp.c $(D)/dbg_mon.c $(D)/dbg_prof_core.c $(D)/dbg_obhid_inj.c $(D)/dbg_usbpt.c $(D)/dbg_fbshot.c $(D)/dbg_mbox.c
SRC_rsp := $(SRC_mon)
SRC_fanctl := ../../openboot/src/fanctl.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c ../../openboot/src/smc_value.c fake_smc.c
build/test_fanctl: CFLAGS += -DCPUPERF_FANS
SRC_smctelem := ../../openboot/src/fanctl.c ../../openboot/src/smc_telem.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c ../../openboot/src/smc_value.c fake_smc.c
# the monitor's `power` line over a scripted telemetry page
SRC_power := ../../openboot/src/floor_lease.c $(D)/dbg_power.c $(D)/dbg_cpuperf.c $(D)/dbg_util.c fake_mem.c
SRC_floor_lease := ../../openboot/src/floor_lease.c
SRC_mon_power := $(SRC_mon) $(D)/dbg_cpuperf.c $(D)/dbg_power.c
build/test_mon_power: CFLAGS += -DCPUPERF_GUARD -DSMC_TELEM -DNVME_NO_WRITE=1
build/test_mon_power: SKIP := test_mon.c
build/test_smctelem: CFLAGS += -DCPUPERF_FANS
SRC_smcpoke := ../../openboot/src/smcpoke.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c ../../openboot/src/smc_value.c fake_smc.c
build/test_smcpoke: CFLAGS += -DCPUPERF_SMC_POKE
SRC_mon_raise := $(SRC_mon) $(D)/dbg_cpuperf.c
build/test_mon_raise: CFLAGS += -DCPUPERF_GUARD -DCPUPERF_RAISE -DSMC_PROBE_UI -DNVME_NO_WRITE=1
build/test_mon_raise: SKIP := test_mon.c
# the monitor of an installed object (OB_MON_WRITES=0): the raw writes and the test knobs are refused, the way back stays
SRC_mon_readonly := $(SRC_mon) $(D)/dbg_cpuperf.c
build/test_mon_readonly: CFLAGS += -DCPUPERF_GUARD -DCPUPERF_RAISE -DCPUPERF_FANS -DSMC_PROBE_UI -DNVME_NO_WRITE=1 -DOB_MON_READONLY
build/test_mon_readonly: SKIP := test_mon.c
# the platform restart (smc_restart_core.c): the sequence over recording ops and the one SMC write over the fake SMC
SRC_smcrestart := ../../openboot/src/smc_restart_core.c ../../openboot/src/smc_engine.c ../../openboot/src/smc_proto.c fake_smc.c
# the monitor's `reboot` in an SMC_RESTART image: the guard request, the claim window, the watchdog net (the group includes test_mon.c for its fixture)
SRC_mon_restart := $(SRC_mon) $(D)/dbg_cpuperf.c
build/test_mon_restart: CFLAGS += -DCPUPERF_GUARD -DCPUPERF_RAISE -DSMC_PROBE_UI -DSMC_RESTART -DNVME_NO_WRITE=1
build/test_mon_restart: SKIP := test_mon.c
SRC_hwprobe_mon := $(SRC_mon) $(GPUDIAG_SRC) $(D)/dbg_hwprobe.c $(D)/dbg_pmp_m5a.c ../../openboot/src/ptd_decode.c ../../openboot/src/soc/t6050/tsens_t6050.c adt_shim.c
build/test_hwprobe_mon: CFLAGS += -DHWPROBE -DNVME_NO_WRITE=1
build/test_hwprobe_mon: SKIP := test_mon.c # the -MM pass names the included test_mon.c as a prerequisite; it is part of the one TU
# M5C1: the pure ApplePMPv2 protocol engine and the six-tag write set
SRC_pmp_m5c := ../../openboot/src/soc/t6050/pmp_m5c.c ../../openboot/src/soc/t6050/pmp_m5b_main.c $(D)/dbg_pmp_m5c.c $(D)/dbg_pmp_m5b.c $(D)/dbg_util.c fake_mem.c
build/test_pmp_m5c: CFLAGS += -DPMP_M5C -DPMP_M5B
# M5C1 monitor group: the real command plus the real main-core run over a scripted fake firmware
SRC_pmp_m5c_mon := $(SRC_mon) $(D)/dbg_pmp_m5c.c $(D)/dbg_pmp_m5b.c ../../openboot/src/soc/t6050/pmp_m5c.c ../../openboot/src/soc/t6050/pmp_m5b_main.c
build/test_pmp_m5c_mon: CFLAGS += -DPMP_M5C -DPMP_M5B -DNVME_NO_WRITE=1
build/test_pmp_m5c_mon: SKIP := test_mon.c
# M5B: the monitor binding of `pmp-m5b`; the main-core half (src/soc/t6050/pmp_m5b_main.c) runs with its ASC/RTKit/DART/IOVA
# calls stubbed by the test, and the test serves the posted DBG_CMD_PMP_M5B_START like dbg_main.c's dispatcher
SRC_pmp_m5b_mon := $(SRC_mon) $(D)/dbg_pmp_m5b.c ../../openboot/src/soc/t6050/pmp_m5b_main.c
build/test_pmp_m5b_mon: CFLAGS += -DPMP_M5B -DNVME_NO_WRITE=1
build/test_pmp_m5b_mon: SKIP := test_mon.c
# the HELLO/EPMAP-timeout partial path: the same test with a failing rtkit_boot_bounded
SRC_pmp_m5b_mon_fail := $(SRC_pmp_m5b_mon)
build/test_pmp_m5b_mon_fail: CFLAGS += -DPMP_M5B -DPMP_M5B_MON_FAIL -DNVME_NO_WRITE=1
build/test_pmp_m5b_mon_fail: SKIP := test_mon.c
build/test_pmp_m5b_mon_fail: test_pmp_m5b_mon.c dbg_test_main.c $(SRC_pmp_m5b_mon_fail)
	$(compile_and_depend)
# hwprobe_mon_loginfo: the same group as the AGX_LOG_IN_INFO=1 image (H2-INIT6 info-at-stop): `info` appends the
# validated hwprobe agxlog answer; the flag-off hwprobe_mon group pins the byte-identical default
SRC_hwprobe_mon_loginfo := $(SRC_hwprobe_mon)
build/test_hwprobe_mon_loginfo: CFLAGS += -DHWPROBE -DNVME_NO_WRITE=1 -DAGX_LOG_IN_INFO=1
build/test_hwprobe_mon_loginfo: SKIP := test_mon.c test_hwprobe_mon.c # both are part of the one TU (the wrapper includes them)
# agxpwr_mon: the `agxpwr` monitor binding of the AGX_PWRPROBE=1 image (stream A, task A9-PWR) over test_mon.c's fixture
SRC_agxpwr_mon := $(SRC_mon) $(D)/dbg_agxpwr.c
build/test_agxpwr_mon: CFLAGS += -DAGX_PWRPROBE -DNVME_NO_WRITE=1
build/test_agxpwr_mon: SKIP := test_mon.c # the -MM pass names the included test_mon.c as a prerequisite; it is part of the one TU
SRC_kdvuart := ../../openboot/src/kdvuart.c
SRC_mon_kd := $(SRC_mon) ../../openboot/src/kdvuart.c
build/test_mon_kd: CFLAGS += -DKD_VUART -DNVME_NO_WRITE=1
build/test_mon_kd: SKIP := test_mon.c # the -MM pass names the included test_mon.c as a prerequisite; it is part of the one TU
SRC_dockch := $(SRC_mon) $(D)/dbg_dockch.c
SRC_dockch_diag := ../../openboot/src/dockch_diag_core.c
SRC_dockch_runtime := $(SRC_runtime) $(D)/dbg_dockch.c
build/test_dockch_runtime: CFLAGS += -DMON_DOCKCHANNEL
SRC_input := ../../openboot/src/input_ring.c $(SRC_mon)
SRC_vxhci := ../../openboot/src/vxhci.c ../../openboot/src/vmsc.c ../../openboot/src/vusb_dev.c ../../openboot/src/vkbd.c fake_xhci_drv.c ../../openboot/src/vinput.c ../../openboot/src/input_ring.c
SRC_vusb := ../../openboot/src/vusb_dev.c ../../openboot/src/vkbd.c
SRC_vinput := ../../openboot/src/vkbd.c ../../openboot/src/vinput.c ../../openboot/src/input_ring.c $(SRC_mon)
SRC_nvram := $(D)/../nvram_parse.c $(D)/../bootmac_value.c
SRC_nor := $(D)/../nor_flash.c $(D)/../nor_write.c
SRC_apfs := $(D)/../apfs_read.c $(D)/../bootmac_value.c
SRC_nvbuild := $(D)/../nvram_parse.c $(D)/../nvram_build.c
SRC_gate := $(D)/../altboot_gate.c $(D)/../nvram_parse.c $(D)/../nvram_build.c
SRC_bootmac_ui := $(D)/../bootmac_ui.c
SRC_ob_settings := $(D)/../ob_settings.c $(D)/../nvram_parse.c $(D)/../hold_cfg.c
SRC_ob_settings_write := $(D)/../ob_settings_write.c $(D)/../ob_settings.c $(D)/../nvram_parse.c $(D)/../nvram_build.c $(D)/../altboot_gate.c
SRC_ob_settings_write_on := $(SRC_ob_settings_write)
SRC_ob_menu = $(D)/../ob_menu.c $(D)/../ob_settings.c $(D)/../nvram_parse.c $(SRC_apple_accept)
# mon_nogadget: the monitor as a DBG_GADGET=0 image has it, with no dwc3 and no KIS channel code in the link
SRC_mon_nogadget := $(D)/dbg_rsp.c $(D)/dbg_mon.c $(D)/dbg_prof_core.c $(D)/dbg_obhid_inj.c $(D)/dbg_usbpt.c $(D)/dbg_fbshot.c $(D)/dbg_mbox.c $(D)/dbg_util.c fake_mem.c
build/test_mon_nogadget: CFLAGS += -DDBG_GADGET=0 -DNVME_NO_WRITE=1
# the RSP and monitor as a Linux process on a pty; the driver and KIS counters are local stubs
SRC_rsp_pty := $(D)/dbg_rsp.c $(D)/dbg_mon.c $(D)/dbg_prof_core.c $(D)/dbg_obhid_inj.c $(D)/dbg_usbpt.c $(D)/dbg_fbshot.c $(D)/dbg_mbox.c $(D)/dbg_util.c fake_mem.c ob_layout_stub.c

# the test includes smc.c (SMC_INIT_PROBE): a prerequisite through the .d file, not a unit to compile. smcopen_own is the same
# test built as an SMC_SESSION_OWN unit (the own recipe; the Makefile refuses that flag for images, U-B25).
build/test_smcopen: CFLAGS += -DSMC_INIT_PROBE
build/test_smcopen: SKIP := ../../openboot/src/smc.c
build/test_smcopen_own: CFLAGS += -DSMC_INIT_PROBE -DSMC_SESSION_OWN
build/test_smcopen_own: SKIP := ../../openboot/src/smc.c
build/test_smcopen_own: test_smcopen.c dbg_test_main.c $(SRC_smcopen_own)
	$(compile_and_depend)
# cputick_on and cputick_isvc are test_cputick.c built with the tick-host switch of this stream and of the svc-tick branch
build/test_cputick_on: CFLAGS += -DCPUPERF_TICK_HOST
build/test_cputick_on: test_cputick.c dbg_test_main.c $(SRC_cputick_on)
	$(compile_and_depend)
build/test_cputick_isvc: CFLAGS += -DINPUT_SVC_TICK=1
build/test_cputick_isvc: test_cputick.c dbg_test_main.c $(SRC_cputick_isvc)
	$(compile_and_depend)
# notesring_on is test_notesring.c built with the switch; the test includes iodev.c: a prerequisite through the .d file, not a unit to compile
build/test_notesring build/test_notesring_on: SKIP := ../../openboot/src/iodev.c
build/test_notesring_on: CFLAGS += -DTICK_NOTES_RING
build/test_notesring_on: test_notesring.c dbg_test_main.c
	$(compile_and_depend)
# the test includes ans_gstat.c: a prerequisite through the .d file, not a unit to compile
build/test_ansgstat: SKIP := ../../openboot/src/ans_gstat.c
# tsensgts (plan BU4-2) is test_tsens_gts.c, the file name the plan gives
build/test_tsensgts: test_tsens_gts.c dbg_test_main.c $(SRC_tsensgts)
	$(compile_and_depend)

# the test includes el2_obmedia.c: a prerequisite through the .d file, not a unit to compile
build/test_obmedia_load: SKIP := ../../openboot/src/el2_obmedia.c

# test_svctick_on.c includes test_svctick.c: a prerequisite through the .d file, not a unit to compile
build/test_svctick_on: SKIP := test_svctick.c

# the test includes el2_nvme_reh.c (a one-MiB overlay keeps the heap window small)
SRC_el2_nvme_reh := ../../openboot/src/nvme_med_reh.c $(SRC_nvme_wlog)
build/test_el2_nvme_reh: CFLAGS += -DNVME_REH_CAP_MIB=1
build/test_el2_nvme_reh: SKIP := ../../openboot/src/el2_nvme_reh.c

# dbg_mon.c prints the build-mode line (nvme_s1.h NVME_BUILD_LINE); every group that links it is a no-write build
build/test_dockch build/test_dockch_runtime build/test_runtime build/test_core build/test_stall build/test_kis_push build/test_kis_runtime build/test_mon build/test_rsp build/test_input build/test_vinput build/test_obhid_debug build/rsp_pty: CFLAGS += -DNVME_NO_WRITE=1

# dwc3_wedge: the endpoint-stall recovery as images build it, without the automatic link recovery
build/test_dwc3_wedge: CFLAGS += -UDBG_USB_AUTORECOVER -DDBG_USB_AUTORECOVER=0

# the K11 switch of dbg_dwc3.c, which no other group builds
build/test_dma: CFLAGS += -DDBG_DMA_NONCOHERENT
# B5: the hold verdict as a NATIVE_KIS image has it (a dark boot starts no debug core)
build/test_hold: CFLAGS += -DNATIVE_KIS=1

# the device table as the image builds it (openboot/Makefile): generated from the repository descriptors
build/devtable_data.c build/quirk_ids.h &: $(wildcard ../../devices/*/*.toml) ../../devices/quirks.toml ../../tools/devgen/devgen.py
	@mkdir -p build
	python3 -I ../../tools/devgen/devgen.py --devices ../../devices --out-dir build
build/test_devident: CFLAGS += -DDEVIDENT_HOST

# The host tests need no trackpad firmware: a tree without the firmware plist (MTFW_PLIST, openboot/Makefile) builds its images with the empty stub.
ifeq ($(wildcard $(shell $(MAKE) -s --no-print-directory -C ../../openboot mtfw-plist 2>/dev/null)),)
export MTFW_NONE := 1
endif

.SECONDEXPANSION:
.PHONY: test boundary-selftest script-tests
test: $(addprefix build/test_,$(GROUPS)) build/rsp_pty build/derive_drv boundary-selftest script-tests
	@set -e; for g in $(GROUPS); do build/test_$$g; done
	@test -e check_nor_readonly.sh # the NOR write rule (docs/boot-macos.md) runs below with the other check_*.sh
	@set -e; for s in $(filter-out check_inline.sh,$(wildcard check_*.sh)); do bash ./$$s; done
	@bash ./stock_clients.sh
	@echo "dbg_host: ALL PASS$$(test -e build/stock_clients_skipped && echo ' (stock clients skipped)')"

# the script tests: every test_*.sh with bash and every test_*.py with unittest; the first non-zero status stops the run
script-tests:
	@set -e; for s in $(wildcard test_*.sh); do bash ./$$s; done; for s in $(wildcard test_*.py); do python3 -I -m unittest discover -s . -p $$s; done

# -MMD with several inputs in one command keeps only the last input's headers in the .d file,
# so the headers come from a separate -MM pass whose rules all name the binary.
define compile_and_depend
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(filter-out $(SKIP),$(filter %.c,$^))
	@$(CC) $(CFLAGS) -MM -MP -MT $@ $(filter-out $(SKIP),$(filter %.c,$^)) > $@.d
endef

# the fixture slot of the synthetic owner disk (tests/fixtures/mk_owner_slot.py): generated here from synthetic values, never tracked
../fixtures/slot-m5pro-owner.bin: ../fixtures/mk_owner_slot.py ../../tools/slot/mkslot.py ../../tools/slot/obslot.py ../../tools/slot/gptmodel.py fixtures/j716s_gpt_raw.bin
	python3 -I ../fixtures/mk_owner_slot.py ../fixtures/slot-m5pro-owner.bin ../fixtures/owner_fx.h
../fixtures/owner_fx.h: ../fixtures/slot-m5pro-owner.bin
	@test -s $@

build/test_%: test_%.c dbg_test_main.c $$(SRC_$$*) | build/quirk_ids.h ../fixtures/owner_fx.h
	$(compile_and_depend)

build/fixture_%: fixture_%.c dbg_test_main.c
	$(compile_and_depend)

# the host CLI over a raw ADT: the same analyzer objects as the devanalyze test group
build/devanalyze: devanalyze_cli.c $(SRC_devanalyze)
	$(compile_and_depend)

# the C side of tools/slot/fuzz_derive.py
SRC_derive_drv := ../../openboot/src/nvme_derive.c ../../openboot/src/obslot.c ../../openboot/src/sha256.c $(SRC_nvme_gpt)
build/derive_drv: derive_drv.c $(SRC_derive_drv)
	$(compile_and_depend)

build/rsp_pty: rsp_pty.c $(SRC_rsp_pty)
	$(compile_and_depend)

# the one-command replay of an R1 run (tools/nvme_r1_replay.sh)
build/nvme_r1_replay: CFLAGS += -DNVME_NO_WRITE=1
build/nvme_r1_replay: nvme_r1_replay.c $(SRC_nvme_replay) | ../fixtures/owner_fx.h
	$(compile_and_depend)

# check_boundary.sh must fail on an object that calls printf, and its source scan must flag the
# fixture's strlen( and memmove( lines.
boundary-selftest: build/bad/dbg_bad.o build/bad_soc/soc/zz/dbg_bad.o
	@! bash ./check_boundary.sh build/bad > build/bad/obj.out
	@grep -q ': printf$$' build/bad/obj.out
	@! bash ./check_boundary.sh build/bad boundary_bad > build/bad/src.out
	@test "$$(grep -c '^boundary-src: ' build/bad/src.out)" -eq 2
	@! bash ./check_boundary.sh build/bad_soc > build/bad_soc/obj.out
	@grep -q ': printf$$' build/bad_soc/obj.out
	@echo "check_boundary: fixture rejected"

build/bad/dbg_bad.o: boundary_bad/boundary_bad.c
	@mkdir -p build/bad
	$(CC) -O1 -fno-builtin -c -o $@ $<

# the same bad object, only under a SoC home: the guard must see build/<dir>/soc/<soc>/*.o
build/bad_soc/soc/zz/dbg_bad.o: boundary_bad/boundary_bad.c
	@mkdir -p build/bad_soc/soc/zz
	$(CC) -O1 -fno-builtin -c -o $@ $<

# nvme_med*.c are the pure units: a write build is the only one where the info page says so and WRITE/FLUSH reach the hardware
build/test_nvme_med_wr: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\"
build/test_nvme_med_wr: test_nvme_med.c dbg_test_main.c $(SRC_nvme_med) # group nvme_med_wr: the nvme_med tests, built as a write build
	$(compile_and_depend)
# nvme_med_val: the same tests as a write build with the validate GPT policy (the refuse-policy tests are compiled out)
build/test_nvme_med_val: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\" -DNVME_GPT_VALIDATE
build/test_nvme_med_val: test_nvme_med.c dbg_test_main.c $(SRC_nvme_med)
	$(compile_and_depend)
# mon_wr: the monitor tests as a write build (the writes-off lines exist only there)
build/test_mon_wr: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\"
build/test_mon_wr: test_mon.c dbg_test_main.c $(SRC_mon)
	$(compile_and_depend)
# mon_tso: the monitor tests with TSO_GUEST=1 (the `tsoh2a` command and the H2 el2cpus fields are compiled in)
SRC_mon_tso := $(SRC_mon)
build/test_mon_tso: CFLAGS += -DTSO_GUEST -DNVME_NO_WRITE=1
build/test_mon_tso: test_mon.c dbg_test_main.c $(SRC_mon_tso)
	$(compile_and_depend)
# mon_kc: the monitor tests with NVME_S1_KC_START=1 (`nvme start` posts DBG_CMD_NVME_S1_KC_START; dbg_cmd_allowed
# admits it in PARKED only; the host plays the parked main core and answers the canned text)
SRC_mon_kc := $(SRC_mon)
build/test_mon_kc: CFLAGS += -DNVME_S1_KC_START -DNVME_S1_HALT -DNVME_NO_WRITE=1
build/test_mon_kc: test_mon.c dbg_test_main.c $(SRC_mon_kc)
	$(compile_and_depend)

# mon_smcpoke: the monitor tests with the CPUPERF_SMC_POKE=1 command table (`cpuperf smc read` exists only there):
# the one-shot secure-boot word must be refused on the text command too, not only on numeric ones
SRC_mon_smcpoke := $(SRC_mon)
build/test_mon_smcpoke: SKIP := test_mon.c
build/test_mon_smcpoke: CFLAGS += -DCPUPERF_SMC_POKE -DNVME_NO_WRITE=1

# ob_settings_write: the settings writer with the gate flag off (every default build); _on: the same tests with OB_SETTINGS_WRITE=1
build/test_ob_settings_write_on: CFLAGS += -DOB_SETTINGS_WRITE=1
build/test_ob_settings_write_on: test_ob_settings_write.c dbg_test_main.c $(SRC_ob_settings_write_on)
	$(compile_and_depend)

# nvme_med_reh: the nvme_med tests as the rehearsal image is built (NO_WRITE plus NVME_REHEARSAL)
build/test_nvme_med_reh: CFLAGS += -DNVME_NO_WRITE=1 -DNVME_REHEARSAL
build/test_nvme_med_reh: test_nvme_med.c dbg_test_main.c $(SRC_nvme_med) ../../openboot/src/nvme_med_reh.c
	$(compile_and_depend)
# lifeline_sync: the disk-log sync as a write build with an OBLLLOG GUID; lifeline_sync_noguid: the same file without one
build/test_lifeline_sync: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\" -DOBLLLOG_GUID=\"11111111-2222-3333-4444-555555555555\"
build/test_lifeline_sync_noguid: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\"
build/test_lifeline_sync_noguid: test_lifeline_sync.c dbg_test_main.c $(SRC_lifeline_sync_noguid)
	$(compile_and_depend)
# nvme_med_gpt: the GPT staging, compiled as the validate-policy write build it belongs to
build/test_nvme_med_gpt: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\" -DNVME_GPT_VALIDATE
# nvme_guard: the LBA window tests as a NO_WRITE build, nvme_guard_wr: the same file as a write build (med_guard_write is compiled in host tests either way)
build/test_nvme_bench: CFLAGS += -DNVME_NO_WRITE=1
build/test_nvme_guard: CFLAGS += -DNVME_NO_WRITE=1
build/test_nvme_replay: CFLAGS += -DNVME_NO_WRITE=1
build/test_nvme_guard_wr: CFLAGS += -UNVME_NO_WRITE -DNVME_WRITE_GATE_ID=\"hosttest\"
build/test_nvme_guard_wr: test_nvme_guard.c dbg_test_main.c $(SRC_nvme_guard)
	$(compile_and_depend)
ifeq ($(NVME_NO_WRITE),0)
build/test_nvme_med build/test_nvme_med_wr build/test_nvme_med_val build/test_nvme_med_reh: CFLAGS += -DNVME_CQ_COPY_HOOK
build/test_nvme_med: CFLAGS += -DNVME_WRITE_GATE_ID=\"hosttest\"
else
build/test_nvme_med: CFLAGS += -DNVME_NO_WRITE=1
endif
build/test_med_ram: CFLAGS += -DNVME_NO_WRITE=1

-include $(wildcard build/*.d)

# the CQ-reader race test: nvme_tcb.c copies through the test's hook (a byte loop with the DMA write inside it)
build/test_nvme_med build/test_nvme_med_wr build/test_nvme_med_val build/test_nvme_med_reh: CFLAGS += -DNVME_CQ_COPY_HOOK

# Task H (AGX_GUEST, tests/agx_el2_host/Makefile has the same switches): the launch gate's collectors and the ninth gfx region on the real ADT
# (agxguest_map: OPENBOOT_RUNTIME_ADT=~/m1n1-work/dumps/adt-t6050.bin runs the real-ADT tests) and the GPU take with an empty USB table
# (usbpt_fwd_agx). Both groups are built with -DAGX_EXT and the guest switches given on the make line: `make test AGX_GUEST=1`,
# `make test AGX_GUEST=1 AGX_GUEST_FW1_IRQ=1`; the stamp rebuilds them when a value changes.
AGX_GUEST ?= 0
AGX_GUEST_FW1_IRQ ?= 0
AGX_GUEST_DISK_OK ?= 0
$(foreach f,AGX_GUEST AGX_GUEST_FW1_IRQ AGX_GUEST_DISK_OK,$(if $(filter $($(f)),0 1),,$(error $(f) must be 0 or 1)))
ifneq ($(AGX_GUEST),1)
ifneq ($(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK),00)
$(error AGX_GUEST_FW1_IRQ=1 and AGX_GUEST_DISK_OK=1 need AGX_GUEST=1)
endif
endif
GUEST_DEFS := $(if $(filter 1,$(AGX_GUEST)),-DAGX_GUEST) $(if $(filter 1,$(AGX_GUEST_FW1_IRQ)),-DAGX_GUEST_FW1_IRQ) $(if $(filter 1,$(AGX_GUEST_DISK_OK)),-DAGX_GUEST_DISK_OK)
GUEST_STAMP := build/guest_$(AGX_GUEST)$(AGX_GUEST_FW1_IRQ)$(AGX_GUEST_DISK_OK).stamp
SRC_agxguest_map := ../../openboot/src/tz_map.c ../../openboot/src/el2_agx_map.c ../../openboot/src/agx_reserve.c ../../openboot/src/agx_guest.c adt_shim.c
SRC_agxguest_s2 := ../../openboot/src/el2_stage2.c ../../openboot/src/el2_s2_ans.c fake_adt.c ../../openboot/src/agx_guest.c
SRC_usbpt_fwd_agx := ../../openboot/src/el2_usbpt_fwd.c ../../openboot/src/usbpt_irq.c fake_aic.c ../../openboot/src/el2_agx_fwd.c ../../openboot/src/agx_irqfwd.c ../../openboot/src/agx_guest.c
build/test_agxguest_map build/test_usbpt_fwd_agx: CFLAGS += -DAGX_EXT
build/test_agxguest_map build/test_usbpt_fwd_agx build/test_tzmap_agx: CFLAGS += $(GUEST_DEFS)
build/test_agxguest_map build/test_usbpt_fwd_agx build/test_tzmap_agx: $(GUEST_STAMP)
build/guest_%.stamp:
	@mkdir -p build
	@rm -f build/guest_*.stamp
	@touch $@
