# OpenBoot ABI number registry

One page for every small integer id that two streams could pick twice: handoff record types, handoff header flag bits, layout flag bits and EL2 hypercall function ids. The definitions stay in the headers named below; this table is the ruling.

How to take a number: add a RESERVED row here in main FIRST, in its own small commit (next free value of the namespace, your stream and branch as maintainer), then use that value on your branch. When your branch merges, flip its rows to `defined` in the same merge. Values compiled into shipped Windows driver binaries (obhid.sys and others) are never renumbered: the other side moves.

`uefi/tests/check_abi_numbers.sh` (run by `uefi/test.sh`) fails when: two defines in the headers share a value within one namespace; a define has no row or its value differs from its row; a define takes a value a RESERVED row assigns to a different name; a `defined` row has no define; two rows share a name or a value. RESERVED rows with no define are accepted.

Row format (parsed by the check): `| namespace | value | NAME | state | maintainer |`, state `defined` (in this tree) or `RESERVED` (owned by a named stream or branch, not in this tree yet).

Namespaces: `ext` = `OPENBOOT_EXT_*` record type (OpenBootHandoff.h), `hdr` = `OPENBOOT_HANDOFF_HAS_*` bit number (OpenBootHandoff.h), `layout` = `EDK2_HANDOFF_LAYOUT_*` bit number (openboot/src/edk2_handoff.h), `hvc` = EL2 HVC function id (openboot/src/el2_guest_cfg.h and any `*HVC_FID*` define under openboot/, win/, uefi/OpenBootPkg).

Next free: ext 31, hdr 7, layout 19, hvc 0xC600000A (0xC6000100..0xC6000107 is the TB_SVC block; the next free value outside it is 0xC600000A).

| namespace | value | NAME | state | maintainer |
|---|---|---|---|---|
| ext | 1 | OPENBOOT_EXT_XHCI | defined | base |
| ext | 2 | OPENBOOT_EXT_NVME | defined | base |
| ext | 3 | OPENBOOT_EXT_RTC | defined | base |
| ext | 4 | OPENBOOT_EXT_NVSTORE | defined | base |
| ext | 5 | OPENBOOT_EXT_SMP | defined | base |
| ext | 6 | OPENBOOT_EXT_AIC | defined | base |
| ext | 7 | OPENBOOT_EXT_SERIAL | defined | base |
| ext | 8 | OPENBOOT_EXT_RUNTIME | defined | base |
| ext | 9 | OPENBOOT_EXT_ANS_START | defined | base |
| ext | 10 | OPENBOOT_EXT_DEBUG | defined | base |
| ext | 11 | OPENBOOT_EXT_EL2 | defined | base |
| ext | 12 | OPENBOOT_EXT_DISPLAY | defined | base |
| ext | 13 | OPENBOOT_EXT_VXHCI | defined | base |
| ext | 14 | OPENBOOT_EXT_VANS | defined | NVMe |
| ext | 15 | OPENBOOT_EXT_USBPT | defined | USB passthrough (Kind 0 xHCI; Kind 1 MTP and Hid 2 OBHD0001 are record-internal, see 27) |
| ext | 16 | OPENBOOT_EXT_CPUPERF | defined | a development stream (compiled there, also in cpuperf-int, drivers-int) |
| ext | 17 | OPENBOOT_EXT_BOOTPOLICY | defined | standalone boot (boot policy record: target, partition GUID, loader path) |
| ext | 18 | OPENBOOT_EXT_AGX | defined | a development stream (compiled there as 18; first compiled on a development stream) |
| ext | 19 | OPENBOOT_EXT_CPUSPEED | defined | a development stream |
| ext | 20 | OPENBOOT_EXT_WLAN | defined | a development stream (WLAN_BOOT: the passed N1 Bluetooth function, OpenBootHandoff.h) |
| ext | 28 | OPENBOOT_EXT_SECBOOT | defined | a development stream (one-shot volatile secure-boot request, OpenBootHandoff.h) |
| ext | 21 | OPENBOOT_EXT_TYPEC | RESERVED | a development stream |
| ext | 22 | OPENBOOT_EXT_ATCPHY | RESERVED | a development stream |
| ext | 23 | OPENBOOT_EXT_THUNDERBOLT | defined | the Thunderbolt stream (TB_SVC_PWR images: per-port forwarded INTID blocks, openboot/src/tbsvc/tbsvc_irq.h; OpenBootTbAcpiDxe patches the TB SSDT from it) |
| ext | 24 | OPENBOOT_EXT_TB_PCIE | RESERVED | a development stream |
| ext | 25 | OPENBOOT_EXT_DP_ALT | RESERVED | a development stream |
| ext | 26 | OPENBOOT_EXT_USB_PORTS | RESERVED | a development stream |
| ext | 27 | OPENBOOT_EXT_INPUT_MTP | RESERVED | a development stream (only if its Kind 1 MTP records need a type) |
| ext | 29 | OPENBOOT_EXT_AGX_GUEST | defined | a feature branch (task H, AGX_GUEST images: gfx1 shared-ro pair for GPU0 `_DSM` fn 2, gfx1-asc INTIDs for GPU0 `_CRS`); picked as the first free number after the reserved rows, was 28 on a feature branch; moved to 29 at the merge with a development stream, which owns 28 |
| ext | 30 | OPENBOOT_EXT_SMCTELEM | defined | a development stream (SMC_TELEM images: the EL2-served SMC telemetry window, base/size/version) |
| hdr | 0 | OPENBOOT_HANDOFF_HAS_FRAME_BUFFER | defined | base |
| hdr | 1 | OPENBOOT_HANDOFF_HAS_AIC | defined | base |
| hdr | 2 | OPENBOOT_HANDOFF_HAS_STORAGE | defined | base |
| hdr | 3 | OPENBOOT_HANDOFF_HAS_ADT | defined | base |
| hdr | 4 | OPENBOOT_HANDOFF_HAS_RESET | defined | base |
| hdr | 5 | OPENBOOT_HANDOFF_HAS_PSCI | defined | base |
| hdr | 6 | OPENBOOT_HANDOFF_HAS_PCIE_WLAN | RESERVED | a development stream (compiled there as BIT6) |
| layout | 0 | EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID | defined | base |
| layout | 1 | EDK2_HANDOFF_LAYOUT_DEBUG | defined | base |
| layout | 2 | EDK2_HANDOFF_LAYOUT_EL2 | defined | base |
| layout | 3 | EDK2_HANDOFF_LAYOUT_VXHCI | defined | base |
| layout | 4 | EDK2_HANDOFF_LAYOUT_VANS | defined | NVMe |
| layout | 5 | EDK2_HANDOFF_LAYOUT_USBPT | defined | USB passthrough |
| layout | 6 | EDK2_HANDOFF_LAYOUT_CPUPERF | defined | a development stream (compiled there as BIT6) |
| layout | 7 | EDK2_HANDOFF_LAYOUT_BOOTPOLICY | defined | standalone boot |
| layout | 8 | EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX | defined | rtc |
| layout | 9 | EDK2_HANDOFF_LAYOUT_CPUSPEED | defined | a development stream (1U << 9) |
| layout | 10 | EDK2_HANDOFF_LAYOUT_CPPC | defined | a development stream (1U << 10) |
| layout | 11 | EDK2_HANDOFF_LAYOUT_WLAN | defined | a development stream (1U << 11, WLAN_BOOT) |
| layout | 12 | EDK2_HANDOFF_LAYOUT_SECBOOT | defined | a development stream (1U << 12; emits OPENBOOT_EXT_SECBOOT with REQ_ON; moved from 11 at the wlan2 merge, bit 11 is WLAN) |
| layout | 13 | EDK2_HANDOFF_LAYOUT_AGX | defined | a development stream (1U << 13; the AGX_EXT image's OPENBOOT_EXT_AGX record) |
| layout | 14 | EDK2_HANDOFF_LAYOUT_AGX_GUEST | defined | a feature branch (1U << 14; the AGX_GUEST image's OPENBOOT_EXT_AGX_GUEST record, needs layout 13) |
| layout | 15 | EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1 | defined | a feature branch (1U << 15; with 14: the record carries the four gfx1-asc INTIDs, AGX_GUEST_FW1_IRQ=1) |
| layout | 16 | EDK2_HANDOFF_LAYOUT_KDVUART | defined | a development stream (1U << 16; KD_VUART images: the OPENBOOT_EXT_SERIAL record carries OPENBOOT_SERIAL_VUART_PL011 = the guest's virtual debug UART, no new record type) |
| layout | 17 | EDK2_HANDOFF_LAYOUT_KDVUART_SBSA | defined | a development stream (1U << 17; with 16: OPENBOOT_SERIAL_VUART_SBSA, DBG2 subtype 0x000E) |
| layout | 18 | EDK2_HANDOFF_LAYOUT_SMCTELEM | defined | a development stream (1U << 18; SMC_TELEM images: emit OPENBOOT_EXT_SMCTELEM) |
| layout | 19 | EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING | defined | the boot-policy record is built with a zero ESP for target INTERNAL; edk2_handoff_set_boot_esp fills it once the slot window is decided (or downgrades the target to AUTO) |
| layout | 20 | EDK2_HANDOFF_LAYOUT_TB | defined | the Thunderbolt stream (1U << 20; TB_SVC_PWR images: emit OPENBOOT_EXT_THUNDERBOLT, produced by edk2_handoff.c built with EDK2_HANDOFF_TB) |
| hvc | 0xC6000000 | EL2_HVC_FID_VERSION | defined | base |
| hvc | 0xC6000001 | EL2_HVC_FID_FIQ_DONE | defined | base |
| hvc | 0xC6000002 | EL2_HVC_FID_OBHID_CLAIM | defined | a development stream (compiled there and in shipped obhid.sys) |
| hvc | 0xC6000003 | EL2_HVC_FID_OBHID_TEST | defined | a development stream (debug obhid.sys test input) |
| hvc | 0xC6000004 | OPENBOOT_HVC_FID_BOOT_FAIL | defined | standalone boot (EL2 spells it EL2_BOOT_FAIL_FID) |
| hvc | 0xC6000005 | EL2_HVC_FID_WLAN_FW | defined | a development stream (WLAN_BOOT firmware hand-over; the firmware reads the id from the OPENBOOT_EXT_WLAN record; x1 blob, x2 length, x3 the MADT's MSI frame OPENBOOT_WLAN_FW_FRAME_TAG \| base << 16 \| count, a different frame is refused with WLAN_BOOT_E_FRAME -9) |
| hvc | 0xC6000006 | EL2_HVC_FID_GPU_TLBI | defined | a development stream (agxkmd GPU TLB invalidate in the EL2&0 regime; agxkmd.sys spells it AGX_EL2_GPU_TLBI_FID; TLB.md) |
| hvc | 0xC6000007 | EL2_HVC_FID_DCP_FLIP | defined | the TB5 DP stream (display flip service, OB_DCP_FLIP / OB_DCPX images; v1 ops 0..7, v2: display index in x1 bits 16..23; agxkmd calls it and requires PROBE version 1; the handler is ported in a later W1 step, only the number is defined here; W2 v2 ops 8 DPX_TUNNEL (x2 port bits 0..7 | DP-IN index << 8 | dir << 16 | flags << 24, x3 cookie), 9 DPX_CALL_GET, 10 DPX_REPLY, op 11 DPX_EV_ACK (display 0 only, x2 port 2 / 3; EL2 lowers the port's TB DP line, answers x1 display mask, x2 queued forwarded calls), ops 12..14 DCPF_E_INVALID; DPX_TUNNEL flags bit 0 FWD accepted for a port with a DP line (OB_DCPX, record DP_EV); link failure reason LF_TRAIN 6; informational: the TB DP event line is INTID port block + 40 = 616 (port 2) / 680 (port 3) in OPENBOOT_ACPI_TB_DP FDs, virtual, raised by EL2; error -7 NO_PIPE; PROBE(d >= 1) x1 bit 4 BOUND and bits 8..11 link stage 0 IDLE .. 7 FAILED) |
| hvc | 0xC6000008 | EL2_HVC_FID_GPU_BUSY | RESERVED | the memory-floor stream (GPU-busy hint, ops 0..2; agxkmd.sys has it compiled in as AGX_EL2_GPU_BUSY_FID, opt-in) |
| hvc | 0xC6000009 | EL2_HVC_FID_GPU_FLOOR | defined | the GPU clock-floor lease (openboot/src/floor_lease.h; SMC_TELEM images; agxkmd calls it and refuses a clock floor without it) |
| hvc | 0xC6000100 | TBSVC_FID_PWR | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_PWR); x1 port, x2 op (QUERY, ACIO, EDGE, EDGE_STATUS, LSTX, SETTLE, RELEASE_PORT), x3 arg; the ops are TB_PWR, TB_SVC_PWR=1, openboot/src/tbsvc/tbsvc_pwr.h; the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000101 | TBSVC_FID_HPM_GET | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_HPM_GET); x1 port; returns x1 = flags (bit0 snapshot, bit1 stale possible, byte 4 of the word in bits 8..15), x3 = bytes 0..3 of reg 0x5f, x2 = 0, TBSVC_E_NODATA when no snapshot, ports 2 and 3 only, pre-launch snapshot, TB_SVC_PWR images; a queued live event answers first with x1 bit2 LIVE, x2 its seq, x1 bits 16..39 reg 0x14 bytes 0..2, bits 48..63 the plug count; the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000102 | TBSVC_FID_HPM_ACK | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_HPM_ACK); x1 port, x2 op (ACK 0 with x3 seq, ENABLE 1, DISABLE 2, SERVICE 3, LOWER 4, STAT 5: the live HPM events of openboot/src/tbsvc/tbsvc_hpm.h, TB_SVC_PWR images); the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000103 | TBSVC_FID_HPM_CMD | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_HPM_CMD); x1 port, x2 4CC, x3/x4 payload; the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000104 | TBSVC_FID_DART | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_DART); x1 port (2 = dart-apciec1, 3 = dart-apciec2; one instance per DART, a port without one refused), x2 op (QUERY 0, INSTALL 1, REMOVE 2, STATUS 3; INSTALL / REMOVE resumable: PENDING until done, at most 40 DART accesses per call; openboot/src/tbsvc/tbsvc_dart.h; TB_SVC_PWR=1 + USBPT=1); the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000105 | TBSVC_FID_RC | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_RC); x1 port (2 = apciec1, 3 = apciec2; one instance per root, a port without one refused), x2 op (QUERY 0, PCIE 1 gate on/off, MSI 2 program/clear, P0STAT 3, IRQSTAT 4), x3 arg; openboot/src/tbsvc/tbsvc_rc.h, TB_SVC_PWR=1; used since P2c step 3 for the apciec1 root complex, per root since EVENTS-PORTS C; the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000106 | TBSVC_FID_MON | RESERVED | the Thunderbolt service, TB_SVC=1 (openboot/src/tbsvc/tbsvc.h, TBSVC_FID(TBSVC_CALL_MON); x1 command, no port; TB_MON builds only; the defines carry no HVC_FID in their name, so the check sees them only once they are renamed) |
| hvc | 0xC6000107 | TBSVC_FID_DPCLK | RESERVED | the TB5 DP stream (TB_SVC call 7, DP_CLK service of the Thunderbolt block, TB_SVC=1, built in W2; openboot/src/tbsvc/tbsvc.h TBSVC_CALL_DPCLK; x1 port, x2 op QUERY 0 / SET 1 / STATUS 2, x3 pclk | rate << 8; OB_DCPX + TB_SVC_PWR images; the define carries no HVC_FID in its name, like the other TBSVC_FID rows; in every TB_SVC=1 image the FID belongs to TB_SVC, so without OB_DCPX + TB_SVC_PWR it answers E_NOSYS / E_PORT1 and does not fall through to the unknown-FID path) |

## Known conflicts to resolve at merge (found 2026-11-11 on the local branches)

- `a development stream` defines `OPENBOOT_HANDOFF_HAS_PCIE_WLAN BIT6` in the HEADER flags (`hdr`), not a layout bit. That is a different namespace from layout BIT6 (CPUPERF), so there is no collision; it is registered as hdr 6. wlan defines no record type and no layout bit yet; its record type is 20.
- `a development stream` has a comment that 17 is left for stream D; the registry gives 17 to BOOTPOLICY (standalone-boot compiles 17) and 20 to WLAN. Fix the comment at merge.
- `a development stream` and `a development stream` share no number. No two existing branches compile the same value in one namespace.

Not in the check (informational): AIC to vGIC INTIDs claimed by streams (obhid 98 planned; AGX 140 outbox, 141 MCW, 142 SAPT, 143 drain row; display events SPI 148 (OB_DCPX, TB5 DP stream); SMC telemetry changes SPI 149 (SMC_TELEM, lid and power source; _CRS of \_SB.GEDB); obtb DP tunnel INTID per port reserved for W2 inside the +37..+63 "DP tunnels" range of the port block of tbsvc_irq.h (TBIRQ_BASE 512 + TBIRQ_STRIDE 64 * (p - 1)), at block + 40: port 2 = 616, port 3 = 680, port 1 never emitted; tbsvc_irq.h does not define the offset yet); the one GICv2m MSI frame from SPI 160: 32 SPIs (160..191) in a WLAN_BOOT image, 96 SPIs (160..255) when it also carries the Thunderbolt roots' devices (TB_SVC_PWR); its count travels in the OPENBOOT_EXT_WLAN record (MsiSpiCount, 0 = 32) and the MADT publishes that count; it ends at or below SPI 255 (OPENBOOT_WLAN_MSI_SPI_END: a TB root's MSI table has 256 entries indexed by the SPI); each TB root maps the whole frame onto its own block of AIC lines, block = lowest ADT pcic msi-vector-base + root ordinal * frame count (tbrc_msi_plan; apciec0 0x80, apciec1 0xe0, apciec2 0x140 with the 96 frame), inside the host's 512 lines; USB passthrough forwarder rows are in `openboot/src/el2_usbpt_fwd.c`. Record-internal numbers (`OPENBOOT_USBPT_KIND_*`, Hid codes) live next to their record in OpenBootHandoff.h.
