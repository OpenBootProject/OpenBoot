/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef EDK2_HANDOFF_H_
#define EDK2_HANDOFF_H_

#include "types.h"
#define OPENBOOT_HANDOFF_STANDALONE
#define CONST const
#include "../../uefi/OpenBootPkg/Include/OpenBootHandoff.h"

#define EDK2_HANDOFF_PRODUCER_VERSION 1U
#define EDK2_HANDOFF_LAYOUT_SIZE(Version) ((UINT32)sizeof(EDK2_HANDOFF_LAYOUT))

//
// Layout->Flags bit: the caller supplies a validated Dialog SPMI PMU RTC
// reading (6-byte upcount at ADT info-rtc and 6-byte signed clock offset at
// ADT info-clock_offset). The stage-1 producer has no SPMI transport of its
// own, so this stays clear until one exists.
//
#define EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID  BIT0

//
// Layout->Flags bit, read with EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID: the reader
// asserts that the PMU clock offset counts from the Unix epoch (calendar zero 0)
// and that RtcUpcountTicks is already scaled to 32768 Hz (pmu_rtc.c). Only the
// EL2 reader under PMU_RTC=1 sets it; an openboot,rtc-calendar-zero ADT property,
// where one exists, takes precedence. See design-rtc.md (calendar zero is [I]).
// BIT8 by the project's layout-flag registry (BIT6 CPUPERF, BIT7 BOOTPOLICY, BIT9 CPU speed are other branches').
//
#define EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX  (1U << 8) // BIT8; OpenBootHandoff.h defines BIT0..BIT7 only

//
// Layout->Flags bit: debug mode is on and the debug fields below are valid.
// DebugCpuIndex is the ADT index of the CPU reserved for the debug core and
// must be the last cpus/ node: the SMP extension drops it, the AIC extension
// keeps every vector. -1 means no CPU is reserved (the boot gave it to the
// guest): nothing is dropped and the DEBUG record carries CpuMpidr 0; the rest
// of the debug layout (ranges, USB) stays. DebugPort is the usb-drd index the debug core owns: it
// is never described as XHCI, and the EXT_DEBUG record names it. DebugRanges
// are the stage-1 memory UEFI must never see; the producer refuses any that
// overlaps SystemMemory, the frame buffer or the AIC.
//
#define EDK2_HANDOFF_LAYOUT_DEBUG  BIT1

//
// Layout->Flags bit: UEFI runs at EL1 under OpenBoot's EL2 and the EXT_EL2
// record is written with El2Flags. The producer refuses it without the HVC
// PSCI conduit: EL1 has no other way to reach EL2.
//
#define EDK2_HANDOFF_LAYOUT_EL2  BIT2

//
// Layout->Flags bit: the EL2-emulated xHCI exists and the EXT_VXHCI record is written from VxhciBase and VxhciIntid
// (read with this flag). Only honoured together with EDK2_HANDOFF_LAYOUT_EL2; the producer refuses a window or an
// INTID the validator would refuse.
//
#define EDK2_HANDOFF_LAYOUT_VXHCI  BIT3

//
// Layout->Flags bit (NVME_MED): the EL2-emulated vANS NVMe window exists and the EXT_VANS record is written from VansBase,
// VansIntid and VansCca; the EXT_NVME record is then not written (and EXT_ANS_START never is), so no firmware code touches the
// real ANS. Only honoured together with EDK2_HANDOFF_LAYOUT_EL2; without EL2 the flag is a build failure (there would be no
// NVMe record and nobody to serve the window).
//
#define EDK2_HANDOFF_LAYOUT_VANS  BIT4

//
// Layout->Flags bit (USBPT): EL2 passes the xHCI ports in UsbptPorts to the guest. One EXT_USBPT record per port is written
// from UsbptIntid, UsbptCca, UsbptHid and UsbptUninit, and the port's EXT_XHCI record gets OPENBOOT_XHCI_EL2_DART. Only
// honoured together with EDK2_HANDOFF_LAYOUT_EL2; every port must be in XhciPorts and not the debug port, else the build fails.
//
#define EDK2_HANDOFF_LAYOUT_USBPT  BIT5

//
// Layout->Flags bit (boot policy): the EXT_BOOTPOLICY record is written from BootTarget (OPENBOOT_BOOT_TARGET_*) and BootEspGuid (the chosen entry's
// partition: the window's ESP for the internal Windows, a stick's for a removable entry). Without the flag there is no record and the firmware ranks volumes as it always did. INTERNAL
// needs a named ESP: the producer refuses to write it with a zero GUID (the firmware downgrades the target to AUTO before it asks, when this boot's slot opened no window).
//
#define EDK2_HANDOFF_LAYOUT_BOOTPOLICY  BIT7

// Layout->Flags bit 19, with BOOTPOLICY and BootTarget INTERNAL: BootEspGuid may be all zero. The ESP of the internal Windows is the one inside the slot-derived window, which is
// decided after the handoff is built; the record is then written with a zero GUID and edk2_handoff_set_boot_esp fills it (or downgrades the target to AUTO) before the launch.
// A handoff left unpatched carries INTERNAL with no ESP, which the validator refuses.
#define EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING  (1U << 19)

// Layout->Flags bit (CPUSPEED_EXT): the OPENBOOT_EXT_CPUSPEED record (type 19) is produced: the processor name, the guest CPU to
// cluster map, each cluster's L2 size, its boot-time speed (the PSC reading at launch) and its maximum speed (the ADT p-state table's top state)
// in MHz, from CpuSpeedPsc and the ADT p-state tables. Only in CPUSPEED_EXT images: an FD whose validator predates the record skips
// nothing and refuses the unknown extension type; a newer FD skips a record version it does not know. Every unknown value is published as unknown
// (0 MHz), and an ADT that does not describe the clusters omits the record, so the handoff stays valid. BIT6..BIT8 belong to other
// branches (CPUPERF, BOOTPOLICY, PMU_RTC_UNIX).
//
#define EDK2_HANDOFF_LAYOUT_CPUSPEED  (1U << 9)

#define EDK2_HANDOFF_CPUSPEED_CLUSTERS  4U

//
// MTP passthrough (the built-in keyboard and trackpad for obhid): MtpBase, MtpSize, MtpIntid and MtpFlags. No layout flag bit (see
// ABI-NUMBERS.md: none is taken): the records are produced exactly when MtpSize[0] or MtpSize[1] is nonzero, and then both must be
// valid, or the build fails (one device is the pair, OpenBootHandoff.h "Kind 1"). Needs EDK2_HANDOFF_LAYOUT_EL2 (the claim is an EL2
// hypercall) and the HVC PSCI conduit. Port 0 is the mailbox window, Port 1 the DockChannel data window; Intid (0 = none, else
// 32..1019 except the vxhci/vANS lines) and MtpFlags (OPENBOOT_USBPT_MTP_*) belong to the Port 0 record. The caller fills them after the
// input settle (uefi_launch.c), because TP_LOADED and KBD_READY are the settle's verdicts.
//
// Layout->Flags bit (CPUPERF_EXT): the OPENBOOT_EXT_CPUPERF record is produced from the ADT (cpus/cpuN cluster-id, cluster-type,
// l2-cache-size for the first GuestCpuCount CPUs; the /arm-io/pmgr voltage-statesN-sram tables). The record is omitted, and the rest of
// the handoff produced as before, when anything does not match T6050 (a missing property, a cluster id of 4 or more or not dense from
// 0, a cluster whose CPUs disagree on L2 size or type, a table of another length, first row or order). Without this bit no record is
// written, because the validator of an older FD refuses an unknown extension type. Shim reason: Windows has no Apple DVFS or SMC
// driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
//
#define EDK2_HANDOFF_LAYOUT_CPUPERF  BIT6

// Layout->Flags bit 10 (CPUPERF_CPPC, needs CPUPERF_EXT): the CPUPERF record carries the stage-2 CPPC window (CPPC_VALID, CppcBase,
// CppcSize) and the per-cluster CeilingIndex becomes the cluster's Highest state (M 14, P 18) instead of the guard ceiling, so the SSDT's
// _CPC advertises Highest = Nominal = that state. Only in an image whose EL2 serves the window (el2_cppc.c); an FD built with
// OPENBOOT_ACPI_CPPC publishes the _CPC objects, one built without ignores the flag.
#define EDK2_HANDOFF_LAYOUT_CPPC  (1U << 10)
// Layout->Flags bit 11 (WLAN_BOOT): the OPENBOOT_EXT_WLAN record is produced from WlanEcamBase, WlanBarBase, WlanBarSize, WlanDmaOffset, WlanHvcFid,
// WlanMsiSpiCount and WlanBdAddr (when WlanHasBdAddr). Only honoured together with EDK2_HANDOFF_LAYOUT_EL2 and the HVC conduit; a window the validator would refuse is a
// build failure.
#define EDK2_HANDOFF_LAYOUT_WLAN  (1U << 11)
// Layout->Flags bit 12 (a development stream): emit OPENBOOT_EXT_SECBOOT with Request = REQ_ON for this boot only. Set by
// uefi_launch.c when the boot command line asks for it (ob.secureboot=1|on); nothing persists it. An FD without the
// secure-boot capability ignores the record (OpenBootSecureBootDxe is absent and the OFF path is stock).
#define EDK2_HANDOFF_LAYOUT_SECBOOT  (1U << 12)

// Layout->Flags bit 13 (AGX, AGX_EXT images): the OPENBOOT_EXT_AGX record (type 18) is produced from the ADT /arm-io/sgx
// gfx-* region properties by produce_agx (agx_ext_fill). The record is omitted, and the rest of the handoff produced as
// before, when the flag is clear or the sgx node/properties do not match (then the GPU is not published: no SSDT, no
// reservations, and the EL2 forwarder table, built by the same flag, forwards lines no Windows device enables). An older
// FD's validator refuses an unknown extension type, so the flag only rides AGX_EXT images whose FD knows type 18.
#define EDK2_HANDOFF_LAYOUT_AGX  (1U << 13)
// Layout->Flags bit 14 (AGX_GUEST images, needs bit 13): the OPENBOOT_EXT_AGX_GUEST record (type 29) with the gfx1 shared-ro pair from the ADT
// (/arm-io/sgx gfx1-data-shared-ro-base/size). Bit 15 (AGX_GUEST_FW1_IRQ images, needs bit 14): the same record also carries the INTIDs 144..147 of
// the gfx1-asc lines. The record is omitted when neither the pair nor the INTIDs exist. An older FD refuses the unknown type, so the bits only ride
// AGX_GUEST images whose FD knows type 29.
#define EDK2_HANDOFF_LAYOUT_AGX_GUEST      (1U << 14)
#define EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1  (1U << 15)
// Layout->Flags bit 16 (KD_VUART images): the OPENBOOT_EXT_SERIAL record describes the guest's virtual PL011 (kdvuart.h: UartBase = KDV_BASE, UartIrq 0,
// Flags OPENBOOT_SERIAL_VUART_PL011) instead of the console UART. Bit 17 (KD_VUART_SBSA images, needs bit 16): Flags OPENBOOT_SERIAL_VUART_SBSA. An FD built
// with OPENBOOT_KD_VUART=1 publishes it as DBG2 (PL011 0x0003 / SBSA 0x000E); an FD without that flag publishes no DBG2 for it; an FD older than this change refuses
// the unknown Flags value, so the bits only ride KD_VUART images.
#define EDK2_HANDOFF_LAYOUT_KDVUART       (1U << 16)
#define EDK2_HANDOFF_LAYOUT_KDVUART_SBSA  (1U << 17)
// Layout->Flags bit 18 (SMC_TELEM images): the OPENBOOT_EXT_SMCTELEM record (type 30) announces the EL2-served SMC telemetry window (smc_telem.h; read-only, loads are
// answered by EL2). An FD that knows type 30 publishes \_TZ thermal zones over it (OPENBOOT_ACPI_SMCTELEM) and GPU0 `_DSM` function 3; an older FD refuses the unknown
// type, so the bit only rides SMC_TELEM images whose FD is built from the same tree. The window equals smc_telem.h SMCT_WIN_BASE / SMCT_WIN_SIZE (uefi_launch.c asserts it).
#define EDK2_HANDOFF_LAYOUT_SMCTELEM  (1U << 18)
// Layout->Flags bit 20 (TB_SVC_PWR images): the OPENBOOT_EXT_THUNDERBOLT record (type 23), the guest INTID block of each Thunderbolt port that EL2 forwards
// (tbsvc/tbsvc_irq.h). Produced from the ADT alone by produce_tb, compiled only with EDK2_HANDOFF_TB (the Makefile's TB_SVC_PWR block); an FD that knows
// type 23 patches and installs the TB SSDT from it, an older FD refuses the unknown type, so the bit only rides TB_SVC_PWR images with such an FD.
#define EDK2_HANDOFF_LAYOUT_TB  (1U << 20)
#define SMCT_HANDOFF_WIN_BASE  0x1F001300000ULL
#define SMCT_HANDOFF_WIN_SIZE  0x1000ULL
// The window and the Highest states of that record;// The window and the Highest states of that record; equal to cppc_model.h CPPC_WIN_BASE / CPPC_WIN_SIZE and el2_cppc.h EL2_CPPC_MAX_IDX_*
// (uefi_launch.c asserts it in CPUPERF_CPPC images; this header cannot include them, it is shared with the host-built FD tests).
#define CPPC_HANDOFF_WIN_BASE  0x1F001200000ULL
#define CPPC_HANDOFF_WIN_SIZE  0x1000ULL
#define CPPC_HANDOFF_MAX_IDX_M  14U
#define CPPC_HANDOFF_MAX_IDX_P  18U

// OPENBOOT_CPUPERF_CLUSTER.CeilingIndex of every cluster: the guard ceiling index (D§5.3.3), equal to CPUPERF_CEIL_IDX
// (openboot/src/soc/t6050/cpuperf_t6050.h; uefi_launch.c asserts the equality in CPUPERF_EXT images).
#define CPUPERF_HANDOFF_CEIL_IDX  4U

typedef struct {
    UINT32 Version;
    UINT32 Size;
    OPENBOOT_UEFI_HANDOFF Core;
    CONST OPENBOOT_RUNTIME_DESCRIPTOR *RuntimeDescriptors;
    UINT32 RuntimeDescriptorCount;
    CONST OPENBOOT_NVME_FIRMWARE_PAIR *FirmwarePairs;
    UINT32 FirmwarePairCount;
    UINT32 Flags;
    INT32 DebugCpuIndex;                  // -1 with EDK2_HANDOFF_LAYOUT_DEBUG: no debug core this boot (a DARK boot gave it to the guest), no CPU is dropped
    UINT32 XhciPorts;                     // bit N: describe arm-io/usb-drdN to UEFI (always read)
    UINT32 DebugPort;
    UINT32 DebugRangeCount;
    OPENBOOT_DEBUG_RANGE DebugRanges[OPENBOOT_DEBUG_MAX_RANGES];
    UINT64 RtcCounterValue;
    UINT64 RtcUpcountTicks;
    INT64 RtcOffsetTicks;
    UINT32 El2Flags;                      // OPENBOOT_EL2_*, read with EDK2_HANDOFF_LAYOUT_EL2
    UINT32 GuestCpuCount;                 // the SMP extension's CpuCount: 1..the non-debug CPU count, else refused (smp_guest_cpus)
    UINT64 DebugCpuMpidr;                 // the debug core's measured MPIDR (dbg_core_hw_mpidr), read with EDK2_HANDOFF_LAYOUT_DEBUG; 0 is refused with a debug core, and required (the record's "none") without one
    INT32 ServiceCpuIndex;                // input_core_cpu() at prepare, -1 for none: the guest's list must not contain it (produce_smp refuses)
    UINT64 VxhciBase;                     // read with EDK2_HANDOFF_LAYOUT_VXHCI
    UINT32 VxhciIntid;                    // read with EDK2_HANDOFF_LAYOUT_VXHCI
    UINT64 VansBase;                      // read with EDK2_HANDOFF_LAYOUT_VANS
    UINT32 VansIntid;                     // read with EDK2_HANDOFF_LAYOUT_VANS
    UINT32 VansCca;                       // read with EDK2_HANDOFF_LAYOUT_VANS: 0 or 1
    UINT32 NvmeFlags;                     // the EXT_NVME record's Flags (OPENBOOT_NVME_F_*): 0, or NATIVE with CCA from an ANS_NATIVE launch; never with EDK2_HANDOFF_LAYOUT_VANS
    UINT32 UsbptPorts;                    // read with EDK2_HANDOFF_LAYOUT_USBPT: bit N, port N is passed
    UINT32 UsbptIntid[8];                 // read with EDK2_HANDOFF_LAYOUT_USBPT: the INTID of each passed port
    UINT32 UsbptCca;                      // read with EDK2_HANDOFF_LAYOUT_USBPT: 0 or 1
    UINT32 UsbptHid;                      // read with EDK2_HANDOFF_LAYOUT_USBPT: 0 (PNP0D10) or 1 (PNP0D15)
    UINT32 UsbptUninit;                   // read with EDK2_HANDOFF_LAYOUT_USBPT: bit N, port N is handed over un-initialised
    UINT32 BootTarget;                    // read with EDK2_HANDOFF_LAYOUT_BOOTPOLICY: OPENBOOT_BOOT_TARGET_*
    UINT8 BootEspGuid[16];                // read with EDK2_HANDOFF_LAYOUT_BOOTPOLICY: the ESP partition GUID (GPT order) the chosen entry names; INTERNAL needs it non-zero
    UINT8 BootLoader[96];                 // read with EDK2_HANDOFF_LAYOUT_BOOTPOLICY: the loader path to start on that ESP (OpenBootLoaderPath.h), empty = none
    UINT64 CpuSpeedPsc[EDK2_HANDOFF_CPUSPEED_CLUSTERS];  // read with EDK2_HANDOFF_LAYOUT_CPUSPEED: the PSC word of cluster N as read
    UINT32 CpuSpeedPscValid;              // read with EDK2_HANDOFF_LAYOUT_CPUSPEED: bit N, CpuSpeedPsc[N] was read (guarded) without a fault
    UINT64 MtpBase[2];                    // MTP windows: [0] the mailbox, [1] the DockChannel data window; read when MtpSize[0] or [1] is nonzero
    UINT64 MtpSize[2];                    // 0 for both: no MTP records
    UINT32 MtpIntid;                      // the Port 0 record's Intid: 0, or 32..1019
    UINT32 MtpFlags;                      // the Port 0 record's Flags: OPENBOOT_USBPT_MTP_*
    UINT64 WlanEcamBase;                  // read with EDK2_HANDOFF_LAYOUT_WLAN
    UINT64 WlanBarBase;
    UINT64 WlanBarSize;
    UINT64 WlanDmaOffset;
    UINT32 WlanHvcFid;
    UINT32 WlanHasBdAddr;                 // 1: WlanBdAddr holds the ADT's address
    UINT8 WlanBdAddr[6];
    UINT16 WlanMsiSpiCount;               // the SPI count of the MSI frame EL2 serves (the record's MsiSpiCount); 0 or OPENBOOT_WLAN_MSI_SPI_COUNT = the 32-SPI frame (fills the padding after WlanBdAddr: the layout's size and offsets stay)
    UINT32 WlanN1Size;                    // the slot's pinned N1 file length, 0 = none (OpenBootHandoff.h OPENBOOT_WLAN_VERSION 2)
    UINT8 WlanN1Pin[8];                   // sha256[0..7] of it
    UINT8 WlanEspGuid[16];                // the ESP that holds it (GPT order)
    UINT32 WlanPinRequired;               // 1: the release profile (OPENBOOT_WLAN_PIN_REQUIRED)
    UINT64 AgxPersistBase;                // AGX_GUEST images (detach / attach): the driver's persistent pool, 16 KiB aligned inside the system memory; 0 = none. Rides slot 6 of the type-18 region table (the ADT has no gfx-data-shared-rw on the M5 Pro), which the FD already publishes as _DSM function 1 pair 6 and reserves when it lies in the system memory
    UINT64 AgxPersistSize;
} EDK2_HANDOFF_LAYOUT;

INT32 edk2_handoff_build(CONST VOID *Adt, UINTN AdtSize,
                         CONST EDK2_HANDOFF_LAYOUT *Layout,
                         VOID *Output, UINTN OutputCapacity);

// A handoff built with EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING: fills the boot-policy record's ESP GUID with esp (the ESP inside this boot's window) and seals the CRC again; with esp NULL or
// all zero (the window holds no ESP) the INTERNAL target becomes AUTO and a loader path is dropped. False (nothing changed) for a handoff with no pending record.
bool edk2_handoff_set_boot_esp(VOID *Handoff, CONST UINT8 Esp[16]);

// The AIC register base and size as CPU physical addresses, read the way the producer reads them (arm-io/aic reg[0] plus the producer's fixed
// 0x200000000 arm-io offset, an M5 constant: inventory A9). Size may be NULL. True on success: uefi_launch.c falls back to it when dl_aic_base cannot read the node.
bool edk2_handoff_aic_base(CONST VOID *Adt, UINTN AdtSize, UINT64 *Base, UINT64 *Size);

// Milli-ppi (pixels per inch x 1000) of the panel: arm-io/disp0 dot-pitch-float (4 bytes, LE f32 bits) via
// edid_f32_to_milli, *FromAdt true. EDID_PPI_FALLBACK_MILLI with *FromAdt false when the node or property is
// missing, is not 4 bytes, or decodes to 0.
UINT32 edk2_display_ppi(CONST VOID *Adt, UINTN AdtSize, bool *FromAdt);

// The first OPENBOOT_EXT_DISPLAY record of a built handoff, else NULL. Stops (NULL) on a record Size < 16.
CONST OPENBOOT_DISPLAY_EXTENSION *edk2_handoff_display(CONST VOID *Handoff);
CONST OPENBOOT_RTC_EXTENSION *edk2_handoff_rtc(CONST VOID *Handoff);
// The type-18 (AGX) and type-28 (AGX_GUEST) records of a built handoff, else NULL (the launch gate asks whether the GPU node will exist).
CONST OPENBOOT_AGX_EXTENSION *edk2_handoff_agx(CONST VOID *Handoff);
CONST OPENBOOT_AGX_GUEST_EXTENSION *edk2_handoff_agx_guest(CONST VOID *Handoff);
CONST OPENBOOT_SMCTELEM_EXTENSION *edk2_handoff_smctelem(CONST VOID *Handoff);
// The type-23 record of a built handoff, else NULL (EL2 compares its own plan against it before it adds the forwarder rows).
CONST OPENBOOT_TB_EXTENSION *edk2_handoff_tb(CONST VOID *Handoff);
struct tbirq_plan;
void edk2_handoff_tb_fill(CONST struct tbirq_plan *plan, OPENBOOT_TB_EXTENSION *record);

// Where the GOP shadow sits: the 2 MiB-aligned top of the UEFI window, size
// round_up(Width * 4 * Height, 4 KiB). 0 when Width or Height is 0, the shadow would take more
// than a quarter of the window, the window top is not 2 MiB-aligned (stage 2 forces the shadow
// write-back in whole blocks) or Width is not a multiple of 16 (the debug core's converter refuses
// it and the panel would stay black). Pure, so every uefi_prepare of a launch gets the same answer.
UINT64 edk2_fb_shadow_base(UINT64 WindowBase, UINT64 WindowSize, UINT64 Width, UINT64 Height);

// Fills Core's frame-buffer fields from the iBoot surface; Core starts zeroed. Shadow != 0
// publishes the shadow: base = Shadow, stride = Width * 4, size = round_up(Width * 4 * Height,
// 4 KiB), PixelFormat 1, masks left 0. Shadow == 0 keeps the iBoot surface: size
// round_up(Stride * Height, 4 KiB), depth 30 (low byte) is PixelBitMask x2r10g10b10, anything
// else PixelFormat 1. Sets OPENBOOT_HANDOFF_HAS_FRAME_BUFFER either way.
VOID edk2_fb_publish(OPENBOOT_UEFI_HANDOFF *Core, UINT64 Base, UINT64 Stride, UINT64 Width,
                     UINT64 Height, UINT64 Depth, UINT64 Shadow);

// What draws the GOP after the jump. GOP_ZERO_COPY: the DCP scans the BGRA buffer UEFI draws into (dcp_zc), the
// debug core's converter stays idle. GOP_SHADOW_CONVERTER: UEFI draws a BGRX shadow the debug core converts into
// the iBoot scanout. GOP_NATIVE30: UEFI draws the iBoot surface itself.
enum edk2_gop_path { GOP_NATIVE30, GOP_SHADOW_CONVERTER, GOP_ZERO_COPY };

// Pure. Buffer is what edk2_fb_shadow_base gave (0 when it refused the geometry or the window: no buffer, no
// zero-copy and no shadow). ZERO_COPY iff zc_enabled && zc_swapped && buffer; else SHADOW_CONVERTER iff
// converter_available && depth30 && buffer; else NATIVE30.
enum edk2_gop_path edk2_gop_path(bool zc_enabled, bool zc_swapped, bool converter_available, bool depth30,
                                 UINT64 buffer);

// The DCP swap runs once per boot, however often uefi_prepare does. Run returns 0 when the panel scans Fb.
typedef int (*EDK2_ZC_RUN)(UINT64 Fb, UINT32 Width, UINT32 Height, UINT32 Stride);
typedef struct {
    bool Ran;
    bool Swapped;
    UINT64 Buffer;
} EDK2_ZC_CACHE;

// 1 when the swap succeeded, 0 when it failed (the DCP is not scanning Buffer). The first call runs Run for
// Buffer at stride Width * 4 and sets *RanNow; later calls return that outcome without running it. A call for
// another Buffer after a successful swap returns -1: the DCP scans the first one and the GOP cannot move.
INT32 edk2_zc_swap(EDK2_ZC_CACHE *Cache, EDK2_ZC_RUN Run, UINT64 Buffer, UINT32 Width, UINT32 Height,
                   bool *RanNow);

// The buffer a prepare uses (edk2_fb_shadow_base) and withholds from UEFI's SystemMemory. Wanted: zero-copy is on
// or the shadow converter will use it. Once a swap was attempted in this boot (Cache->Ran) the buffer is withheld
// whatever a later prepare asks (zc=0, another mode, no converter): the DARTs may map it and the DCP scans it.
UINT64 edk2_gop_buffer(bool Wanted, CONST EDK2_ZC_CACHE *Cache, UINT64 WindowBase, UINT64 WindowSize,
                       UINT64 Width, UINT64 Height);

// dcp_zc_run's outcome as edk2_zc_swap's Run wants it: 0 only when Rc is 0, the result says swapped, and the result
// was made for Fb. dcp_zc caches its first result for the whole boot (also one made by the smoke for another
// buffer): a cached swap for another buffer is "not swapped" here, the caller falls back, and nothing swaps again.
INT32 edk2_zc_run_status(INT32 Rc, bool Swapped, UINT64 ResultFb, UINT64 Fb);

// What the guest's stage 2 does about the DCP zero-copy bring-up. The pool (live DCP DMA buffers and the DART table
// pages) is unmapped whenever dcp_zc brought one up, swap or no swap; the buffer is mapped non-cacheable only when
// it is the GOP (FbSize 0: no buffer, nothing to remap).
typedef struct {
    UINT64 FbBase;
    UINT64 FbSize;
    UINT64 PoolBase;
    UINT64 PoolSize;
} EDK2_ZC_S2;

// Pure. ZcBuffer is the zero-copy GOP (0 when the path is not zero-copy), WindowTop the end of the UEFI window,
// PoolBase/PoolSize what dcp_zc_state() reports (0 when dcp_zc never ran). Fills *Out and returns true when stage 2
// must be given it; false (Out zeroed) when dcp_zc never ran and there is no zero-copy GOP: stage 2 stays as is.
bool edk2_zc_s2_plan(UINT64 ZcBuffer, UINT64 WindowTop, UINT64 PoolBase, UINT64 PoolSize, EDK2_ZC_S2 *Out);

// Pure part of the pre-launch check: the pool is non-empty, every range is whole 2 MiB blocks, and a buffer has
// both a base and a size or neither. The DRAM test stays with the caller.
bool edk2_zc_s2_shape_ok(CONST EDK2_ZC_S2 *R);

// false when a successful swap is on record and the launch mode has no stage 2 (El1 false): the pool could not
// be taken from the guest and the GOP could not be the buffer.
bool edk2_zc_mode_ok(CONST EDK2_ZC_CACHE *Cache, bool El1);

// Derives the qspi nclk (Hz) and the spinor SCLK target period (ns) from the
// ADT, mirroring AppleARMIO::getClockFrequency("nclk", clock-ids) and the
// spinor SPI config clock field. Returns true only when both values
// were found and pass OpenBootNvStoreClocksValid. Never fails the handoff:
// a false result simply leaves the clock fields zero so the consumer keeps
// writes disabled. See uefi/notes/qspi-clocks.md for the evidence level.
bool edk2_nvstore_clocks_from_adt(CONST VOID *Adt, UINTN AdtSize,
                                  UINT32 *NclkHz, UINT32 *SpiClockPeriodNs,
                                  UINT32 *SpiClockHz);

#endif
