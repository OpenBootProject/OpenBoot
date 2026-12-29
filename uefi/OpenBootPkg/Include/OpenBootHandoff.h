/** @file
  Versioned ABI passed by raw EL2 OpenBoot to the EDK II SEC entry point.

  All addresses are physical and identity-mapped at handoff. Integer fields are
  little-endian AArch64 values. The structure has no implicit trailing data.
  The CRC32 is the UEFI CRC32 of bytes [0, HandoffCrc32).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_HANDOFF_H_
#define OPENBOOT_HANDOFF_H_

#include "OpenBootHandoffSize.h"

#ifdef OPENBOOT_HANDOFF_STANDALONE
#include <stddef.h>
#include <stdint.h>
typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef uint16_t UINT16;
typedef uint8_t UINT8;
typedef int64_t INT64;
typedef int32_t INT32;
typedef uintptr_t UINTN;
typedef void VOID;
typedef struct {
  UINT32  Data1;
  UINT16  Data2;
  UINT16  Data3;
  UINT8   Data4[8];
} EFI_GUID;
#define EFIAPI
#define IN
#define OUT
#define STATIC_ASSERT  _Static_assert
#define OFFSET_OF    offsetof
#define BIT0  (1U << 0)
#define BIT1  (1U << 1)
#define BIT2  (1U << 2)
#define BIT3  (1U << 3)
#define BIT4  (1U << 4)
#define BIT5  (1U << 5)
#define BIT6  (1U << 6)
#define BIT7  (1U << 7)
#else
#include <Uefi/UefiBaseType.h>
#endif

#define OPENBOOT_UEFI_HANDOFF_SIGNATURE  0x313049464545424FULL // "OBUEFI01"
#define OPENBOOT_UEFI_HANDOFF_VERSION    2U

#define OPENBOOT_HANDOFF_HAS_FRAME_BUFFER  BIT0
#define OPENBOOT_HANDOFF_HAS_AIC           BIT1
#define OPENBOOT_HANDOFF_HAS_STORAGE       BIT2
#define OPENBOOT_HANDOFF_HAS_ADT           BIT3
#define OPENBOOT_HANDOFF_HAS_RESET         BIT4
#define OPENBOOT_HANDOFF_HAS_PSCI          BIT5

#define OPENBOOT_PSCI_CONDUIT_NONE  0U
#define OPENBOOT_PSCI_CONDUIT_HVC   1U

#define OPENBOOT_STORAGE_REMOVABLE  BIT0
#define OPENBOOT_STORAGE_READ_ONLY  BIT1

#define OPENBOOT_STORAGE_SUCCESS        0
#define OPENBOOT_STORAGE_IO_ERROR      (-1)
#define OPENBOOT_STORAGE_NO_MEDIA      (-2)
#define OPENBOOT_STORAGE_MEDIA_CHANGED (-3)
#define OPENBOOT_STORAGE_UNSUPPORTED   (-4)
#define OPENBOOT_STORAGE_BAD_ARGUMENT  (-5)

typedef
INT32
(EFIAPI *OPENBOOT_STORAGE_READ)(
  IN VOID    *Context,
  IN UINT64  Lba,
  IN UINTN   BlockCount,
  OUT VOID   *Buffer
  );

typedef
INT32
(EFIAPI *OPENBOOT_RESET_HANDLER)(
  IN VOID    *Context,
  IN UINT32  ResetType
  );

typedef struct {
  UINT64  Signature;                 // 0
  UINT32  Version;                   // 8
  UINT32  HeaderSize;                // 12
  UINT32  TotalSize;                 // 16
  UINT32  Flags;                     // 20

  UINT64  FirmwareBase;              // 24: complete FD, including SEC
  UINT64  FirmwareSize;              // 32
  UINT64  FvBase;                    // 40: compressed DXE FV inside FD
  UINT64  FvSize;                    // 48

  UINT64  SystemMemoryBase;          // 56: DRAM available to EDK II
  UINT64  SystemMemorySize;          // 64
  UINT64  UefiMemoryBase;            // 72: initial HOB region inside DRAM
  UINT64  UefiMemorySize;            // 80
  UINT64  StackBase;                 // 88: inside UefiMemory
  UINT64  StackSize;                 // 96

  UINT64  FrameBufferBase;           // 104
  UINT64  FrameBufferSize;           // 112
  UINT32  FrameBufferWidth;          // 120
  UINT32  FrameBufferHeight;         // 124
  UINT32  FrameBufferStride;         // 128: bytes per scanline
  UINT32  PixelFormat;               // 132: EFI_GRAPHICS_PIXEL_FORMAT value
  UINT32  RedMask;                   // 136
  UINT32  GreenMask;                 // 140
  UINT32  BlueMask;                  // 144
  UINT32  ReservedMask;              // 148

  UINT64  AicBase;                   // 152
  UINT64  AicSize;                   // 160
  UINT64  AicIackOffset;             // 168
  UINT64  AicMaskSetOffset;          // 176
  UINT64  AicMaskClearOffset;        // 184
  UINT32  AicMaskSetStride;          // 192
  UINT32  AicMaskClearStride;        // 196
  UINT32  AicIrqsPerDie;             // 200
  UINT32  AicDieCount;               // 204
  UINT32  AicTimerIrq;               // 208: global source = die * IrqsPerDie + IRQ
  UINT32  AicGlobalConfigOffset;     // 212: zero if already enabled by stage 1

  UINT64  StorageContext;            // 216
  UINT64  StorageRead;               // 224: OPENBOOT_STORAGE_READ
  UINT64  StorageBlockCount;         // 232
  UINT32  StorageMaxTransferBlocks;  // 240: nonzero callback limit
  UINT32  StorageBlockSize;          // 244: 512, 1024, 2048, or 4096
  UINT32  StorageMediaId;            // 248
  UINT32  StorageFlags;              // 252

  UINT64  AdtBase;                   // 256: optional original Apple ADT
  UINT64  AdtSize;                   // 264

  UINT64  ResetContext;              // 272
  UINT64  ResetHandler;              // 280: OPENBOOT_RESET_HANDLER

  UINT32  HandoffCrc32;              // 288
  UINT32  Reserved;                  // 292: must be zero

  // Appended in ABI version 2. These fields trail the CRC32 (which covers
  // bytes [0, HandoffCrc32) plus the extension area) and are covered by the
  // consistency checks in OpenBootHandoffValidate instead.
  UINT32  PsciConduit;               // 296: OPENBOOT_PSCI_CONDUIT_*, none if the PSCI HVC dispatcher is unavailable
  UINT32  PsciVersion;               // 300: (major << 16) | minor, 0 when PsciConduit is none

  // Appended in ABI version 2 (fields at 304+; the SEC entry accepts only
  // OPENBOOT_HANDOFF_HEADER_SIZE).  Persistent debug log carveout written by
  // stage-1 and shared with this firmware: ring header + data, see
  // OpenBootLogLib.
  UINT64  LogCarveoutBase;           // 304: physical == identity-mapped VA
  UINT64  LogCarveoutSize;           // 312: bytes
} OPENBOOT_UEFI_HANDOFF;

STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, FrameBufferBase) == 104, "OpenBoot handoff ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, AicBase) == 152, "OpenBoot handoff ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, StorageContext) == 216, "OpenBoot handoff ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, HandoffCrc32) == 288, "OpenBoot handoff ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, PsciConduit) == 296, "OpenBoot handoff ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_UEFI_HANDOFF, LogCarveoutBase) == 304, "OpenBoot handoff ABI offset");
STATIC_ASSERT (sizeof (OPENBOOT_UEFI_HANDOFF) == OPENBOOT_HANDOFF_HEADER_SIZE, "OpenBoot handoff ABI size");

// TotalSize may include aligned extension records. HeaderSize is sizeof (OPENBOOT_UEFI_HANDOFF).
#define OPENBOOT_HANDOFF_MAX_TOTAL_SIZE  0x10000U

#define OPENBOOT_EXT_XHCI      1U
#define OPENBOOT_EXT_NVME      2U
#define OPENBOOT_EXT_RTC       3U
#define OPENBOOT_EXT_NVSTORE   4U
#define OPENBOOT_EXT_SMP       5U
#define OPENBOOT_EXT_AIC       6U
#define OPENBOOT_EXT_SERIAL    7U
#define OPENBOOT_EXT_RUNTIME   8U
#define OPENBOOT_EXT_ANS_START 9U
#define OPENBOOT_EXT_DEBUG     10U
#define OPENBOOT_EXT_EL2       11U
#define OPENBOOT_EXT_DISPLAY   12U
#define OPENBOOT_EXT_VXHCI     13U
#define OPENBOOT_EXT_VANS      14U
#define OPENBOOT_EXT_USBPT     15U
#define OPENBOOT_EXT_BOOTPOLICY  17U  // the registry (uefi/OpenBootPkg/Include/ABI-NUMBERS.md) gives 17 to this record
#define OPENBOOT_EXT_CPUPERF   16U
#define OPENBOOT_EXT_AGX       18U  // a development stream: the Apple GPU record (compiled here as 18; the ruling above stands)
#define OPENBOOT_EXT_CPUSPEED  19U
#define OPENBOOT_EXT_WLAN      20U  // the registry gives 20 to the Wi-Fi/BT stream
#define OPENBOOT_EXT_SECBOOT   28U
#define OPENBOOT_EXT_SMCTELEM  30U  // a development stream (SMC_TELEM images only): the EL2-served SMC telemetry window, see OPENBOOT_SMCTELEM_EXTENSION
#define OPENBOOT_EXT_AGX_GUEST 29U  // task H (AGX_GUEST images only): what the guest's GPU0 node adds to the type-18 record, see OPENBOOT_AGX_GUEST_EXTENSION
#define OPENBOOT_EXT_THUNDERBOLT 23U  // TB_SVC_PWR images: the guest INTIDs EL2 forwards per Thunderbolt port, see OPENBOOT_TB_EXTENSION

#define OPENBOOT_ANS_ENDPOINT_UNKNOWN  0xFFFFFFFFU

typedef struct {
  UINT32  Type;
  UINT32  Size; // includes this 16-byte header
  UINT64  Reserved;
} OPENBOOT_EXTENSION_HEADER;

// OPENBOOT_EXT_SECBOOT (a development stream): the EL2 side asks for real Secure Boot on this one boot.
// Volatile by construction: the record lives only in this handoff, nothing persists it, and the DXE
// provisioning it gates re-derives everything from the FD on the next boot. The request is honoured
// only by an FD built with the secure-boot capability and only with Request == REQ_ON and
// Version == OPENBOOT_SECBOOT_VERSION; an explicit REQ_OFF record asks for the stock boot in writing.
// The validator refuses a record of this type it cannot read (loud, safe) instead of skipping it.
#define OPENBOOT_SECBOOT_VERSION    1U
#define OPENBOOT_SECBOOT_REQ_OFF    0U
#define OPENBOOT_SECBOOT_REQ_ON     1U

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;    // OPENBOOT_SECBOOT_VERSION
  UINT32                     Request;    // OPENBOOT_SECBOOT_REQ_*: OFF or a one-shot ON for this boot only
  UINT32                     Reserved;   // 0
  UINT32                     Reserved2;  // 0
} OPENBOOT_SECBOOT_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_SECBOOT_EXTENSION) == 32, "OpenBoot secboot extension ABI size");

// OPENBOOT_XHCI_EXTENSION.Flags: EL2 installed an identity DART table for this port's SID 1, so the controller's DMA
// reaches the guest's physical addresses and the Windows xHCI driver needs no DMA remapping of its own.
#define OPENBOOT_XHCI_EL2_DART  BIT0

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  ControllerBase;
  UINT64  ControllerSize;
  UINT64  ConfigBase;
  UINT64  ConfigSize;
  UINT64  DartBase;
  UINT64  DartVmBase;
  UINT32  DartSid;
  UINT32  Flags;                     // OPENBOOT_XHCI_*
} OPENBOOT_XHCI_EXTENSION;

// EXT_NVME Flags (record-internal). NATIVE (an ANS_NATIVE launch): the guest OS drives the real ANS itself. EL2 audited the GPT, released the
// controller in the QUIESCE form before the launch and serves the read-only info page of include/ans_native.h at OPENBOOT_NVME_NATIVE_INFO_BASE.
// The firmware must not start the ANS unless it releases it the same way before ExitBootServices. ACPI describes \_SB.NVM1, _HID "OBNV0002",
// _CRS in this order: the NVMe BAR (NvmeBase, OPENBOOT_NVME_NATIVE_BAR_SIZE), the ASC (AscBase, OPENBOOT_NVME_NATIVE_ASC_SIZE), the SART (SartBase,
// OPENBOOT_NVME_NATIVE_SART_SIZE), the info page; then one level, active-high interrupt when the INTID field is not 0. Without NATIVE the record
// means what it always did and no node is described.
#define OPENBOOT_NVME_F_NATIVE           BIT0
#define OPENBOOT_NVME_F_CCA              BIT1        // _CCA 1: the controller's DMA snoops the CPU caches
#define OPENBOOT_NVME_F_INTID_SHIFT      16          // Flags bits 31:16: the guest SPI INTID of the completion line (32..1019), 0 = polled
#define OPENBOOT_NVME_F_KNOWN            (OPENBOOT_NVME_F_NATIVE | OPENBOOT_NVME_F_CCA | 0xFFFF0000U)
#define OPENBOOT_NVME_NATIVE_INFO_BASE   0x1F001140000ULL  // ANSN_INFO_IPA of include/ans_native.h: above DRAM, every read is answered by EL2
#define OPENBOOT_NVME_NATIVE_INFO_SIZE   0x1000U
#define OPENBOOT_NVME_NATIVE_BAR_SIZE    0x40000U    // the driver reaches NvmeBase + 0x28120; the ADT reg is shorter
#define OPENBOOT_NVME_NATIVE_ASC_SIZE    0x10000U    // CPU_CONTROL at +0x44, the mailbox at +0x8000..0x8840
#define OPENBOOT_NVME_NATIVE_SART_SIZE   0x4000U

typedef struct {
  UINT64  Address;
  UINT64  Size;
} OPENBOOT_NVME_FIRMWARE_PAIR;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  NvmeBase;
  UINT64  NvmeSize;
  UINT64  SartBase;
  UINT64  SartSize;
  UINT64  AscBase;
  UINT64  AscSize;
  UINT32  SartVersion;
  UINT32  SartEntries;
  UINT32  QueueEntries;
  UINT32  Flags;
  UINT32  FirmwarePairCount;
  UINT32  Reserved;
  OPENBOOT_NVME_FIRMWARE_PAIR  FirmwarePairs[3];
} OPENBOOT_NVME_EXTENSION;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  RvbarBase;      // ASC reset-vector block (arm-io/ans reg[1])
  UINT64  RvbarSize;
  UINT32  RvbarOffset;    // offset of the 64-bit RVBAR register in the block; 0 = unknown
  UINT32  NvmeEndpoint;   // RTKit endpoint index of the NVMe management endpoint
  UINT64  FirmwareEntry;  // ASC image entry point
  UINT64  Reserved;
} OPENBOOT_ANS_START_EXTENSION;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  EpochSeconds;
  UINT64  CounterFrequency;
  UINT64  CounterValue;
  UINT64  Reserved0;
  UINT64  Flags;
} OPENBOOT_RTC_EXTENSION;

#define OPENBOOT_RTC_EPOCH_VALID  BIT0

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  ControllerPBase;
  UINT64  ControllerCBase;
  UINT64  VariableBase;
  UINT64  VariableSize;
  UINT64  FtwWorkingBase;
  UINT64  FtwWorkingSize;
  UINT64  FtwSpareBase;
  UINT64  FtwSpareSize;
  UINT32  EraseSize;
  UINT32  Flags;
  UINT32  JedecId;
  UINT32  SectorCount;
  UINT32  PageSize;
  UINT32  BlockEraseSize;
  // Clock fields appended at the end of the ABI; stage 1 fills them from the
  // ADT and sets OPENBOOT_NVSTORE_CLOCK_CONFIGURED only when both clocks were
  // derived and pass the range check (see uefi/notes/qspi-clocks.md).
  UINT32  NclkHz;             // qspi nclk frequency (Hz); 0 = unknown
  UINT32  SpiClockPeriodNs;   // NOR SCLK target period (ns); 0 = unknown
  UINT32  SpiClockHz;         // requested SCLK = 1e9 / SpiClockPeriodNs; 0 = unknown
  UINT32  ClockReserved;      // must be zero
} OPENBOOT_NVSTORE_EXTENSION;

#define OPENBOOT_NVSTORE_WRITE_ENABLE      BIT0
#define OPENBOOT_NVSTORE_CLOCK_CONFIGURED  BIT1
#define OPENBOOT_NVSTORE_WRITE_ALLOWED(Flags)  (((Flags) & \
  (OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED)) == \
  (OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED))

// Shared clock-field validation for stage 1, HandoffValidate and QspiLib.
// Mirrors AppleQSPIMCController::validSPIConfig: with the nclk period
// ceil(1e9 / NclkHz) the requested SCLK period must satisfy
// 2 * nclkPeriod <= SpiClockPeriodNs <= 256 * nclkPeriod, and SpiClockHz must
// be the truncating 1e9 / SpiClockPeriodNs. Returns nonzero when valid.
static inline int
OpenBootNvStoreClocksValid (
  UINT32  NclkHz,
  UINT32  SpiClockPeriodNs,
  UINT32  SpiClockHz
  )
{
  UINT64  NclkPeriodNs;

  if ((NclkHz == 0) || (SpiClockPeriodNs == 0) ||
      (SpiClockHz != (UINT32)(1000000000ULL / SpiClockPeriodNs)))
  {
    return 0;
  }
  NclkPeriodNs = (1000000000ULL + NclkHz - 1) / NclkHz;
  return (SpiClockPeriodNs >= 2 * NclkPeriodNs) &&
         (SpiClockPeriodNs <= 256 * NclkPeriodNs);
}

typedef struct {
  UINT64  Mpidr;
  UINT64  ImplReg;
  UINT64  ReleaseAddress;
} OPENBOOT_SMP_CPU;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32  CpuCount;
  UINT32  BootCpuIndex;
  OPENBOOT_SMP_CPU  Cpus[18];
} OPENBOOT_SMP_EXTENSION;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32  Revision;
  UINT32  ClusterCount;
  UINT64  DieOffsetStride;
  UINT64  SocOffsetStride;
  UINT32  VectorCount;
  UINT32  Reserved;
  UINT32  Vectors[18];
  UINT32  Cap0;
  UINT32  MaxNumIrq;
  UINT32  IrqCount;
  UINT32  TimerVector;
  UINT32  TimerFlags;
  UINT32  Reserved1;
} OPENBOOT_AIC_EXTENSION;

#define OPENBOOT_AIC_TIMER_VALID  BIT0
#define OPENBOOT_AIC_TIMER_EDGE   BIT1 // maps to the GTDT edge-triggered flag
#define OPENBOOT_SERIAL_SAMSUNG   1U
#define OPENBOOT_SERIAL_DOCKCHANNEL  2U
#define OPENBOOT_SERIAL_VUART_PL011  3U // the guest's virtual PL011 (KD_VUART images, openboot/src/kdvuart.h): UartBase = the stage-2 window, UartIrq 0; DBG2 subtype 0x0003
#define OPENBOOT_SERIAL_VUART_SBSA   4U // the same window as an SBSA generic UART: DBG2 subtype 0x000E

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64  UartBase;
  UINT32  UartIrq;
  UINT32  Flags;
} OPENBOOT_SERIAL_EXTENSION;

typedef struct {
  UINT32  Type;
  UINT32  Reserved;
  UINT64  PhysicalStart;
  UINT64  VirtualStart;
  UINT64  NumberOfPages;
  UINT64  Attribute;
} OPENBOOT_RUNTIME_DESCRIPTOR;

STATIC_ASSERT (sizeof (OPENBOOT_RUNTIME_DESCRIPTOR) == 40, "OpenBoot runtime descriptor ABI size");

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32  DescriptorCount;
  UINT32  Reserved;
  // OPENBOOT_RUNTIME_DESCRIPTOR descriptors[DescriptorCount]
} OPENBOOT_RUNTIME_EXTENSION;

#define OPENBOOT_DEBUG_MAX_RANGES  4U

typedef struct {
  UINT64  Base;
  UINT64  Size;
} OPENBOOT_DEBUG_RANGE;

// Debug mode: what stage-1 keeps for itself. UEFI never maps or describes any of it (DC-18).
typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64                     CpuMpidr;        // same scheme as OPENBOOT_SMP_CPU.Mpidr; 0 = no debug core this boot (the guest has every core)
  UINT64                     ControllerBase;  // usb-drd<port> reg[0]
  UINT64                     DartBase;        // dart-usb<port> reg[1], the instance the debug core programs
  UINT32                     RangeCount;      // 1..OPENBOOT_DEBUG_MAX_RANGES
  UINT32                     Flags;           // no bit defined: must be 0
  OPENBOOT_DEBUG_RANGE       Ranges[OPENBOOT_DEBUG_MAX_RANGES];
} OPENBOOT_DEBUG_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_DEBUG_EXTENSION) == 112, "OpenBoot debug extension ABI size");

// UEFI runs at EL1 under OpenBoot's resident EL2. Only valid with PsciConduit HVC.
#define OPENBOOT_EL2_VERSION         1U
#define OPENBOOT_EL2_PMU_TRAP        BIT0  // EL2 traps the PMU registers (EC 0x18)
#define OPENBOOT_EL2_GUEST_CNTP_FIQ  BIT1  // EL2 delivers the guest timer (the virtual timer, G1) as a virtual IRQ; the guest ends it with hvc FiqDoneFid
#define OPENBOOT_EL2_PC_SAMPLER      BIT2  // EL2 fills the OPENBOOT_PC_SAMPLER ring

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;      // OPENBOOT_EL2_VERSION
  UINT32                     Flags;        // OPENBOOT_EL2_*
  UINT32                     FiqDoneFid;   // SMCCC function ID of the FIQ_DONE hvc
  UINT32                     Reserved;     // must be 0
} OPENBOOT_EL2_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_EL2_EXTENSION) == 32, "OpenBoot EL2 extension ABI size");

// The panel's EDID, built by stage 1 from the GOP geometry and arm-io/disp0 dot-pitch-float. Only with
// OPENBOOT_HANDOFF_HAS_FRAME_BUFFER. OpenBootGopDxe installs a copy of Edid on the GOP handle.
#define OPENBOOT_DISPLAY_VERSION       1U
#define OPENBOOT_DISPLAY_PPI_FROM_ADT  BIT0  // MilliPpi is the ADT's dot-pitch-float; clear: the 254.6 ppi fallback

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;      // OPENBOOT_DISPLAY_VERSION
  UINT32                     Flags;        // OPENBOOT_DISPLAY_*
  UINT32                     MilliPpi;     // pixels per inch x 1000
  UINT16                     WidthMm;
  UINT16                     HeightMm;
  UINT8                      Edid[128];    // EDID 1.4 base block, header and checksum valid
} OPENBOOT_DISPLAY_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_DISPLAY_EXTENSION) == 160, "OpenBoot display extension ABI size");

// The EL2-emulated xHCI: a 64 KiB register window above DRAM that faults to EL2, and one level SPI. Only with EXT_EL2.
#define OPENBOOT_VXHCI_VERSION  1U

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;   // OPENBOOT_VXHCI_VERSION
  UINT32                     Intid;     // GIC INTID, 32..1019
  UINT64                     Base;      // 64 KiB aligned, outside SystemMemory
  UINT64                     Size;      // 0x10000
} OPENBOOT_VXHCI_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_VXHCI_EXTENSION) == 40, "OpenBoot vxhci extension ABI size");

// The N1 module's Bluetooth function passed through by EL2 (WLAN_BOOT images, openboot/src/wlan_boot.h). Only with EXT_EL2.
//   The guest gets one PCI segment: EcamBase is the ECAM window of its bus 0 (EcamSize 1 MiB, above DRAM, every access served by EL2), whose
//   only device 00:00.0 is the module's function 01:00.2 (106b:1903). Its BAR0 decodes BarSize bytes at BarBase (a CPU address; the firmware's
//   assignment, the window the host bridge's _CRS offers). The function's DMA reaches guest RAM at device address = guest physical address -
//   DmaOffset (the module takes 40-bit addresses). The device appears only after the firmware handed EL2 the module's firmware blob with
//   `hvc #0`, x0 = HvcFid, x1 = blob address (16 KiB aligned, in SystemMemory), x2 = length; x0 = 0 back when the module is up. Before that, and
//   when the boot failed, the bus is empty. BdAddr is the machine's Bluetooth address from the ADT (valid with OPENBOOT_WLAN_HAS_BDADDR), in
//   the byte order the controller's Write_BD_ADDR (0xfc06) takes it.
//   Version 2 (installer plan 5.2): the firmware file is named by the measured install slot, not searched for. N1Size is the pinned file's length (0 = the slot pins none),
//   N1Pin the first 8 bytes of its sha256 (the file is \EFI\OpenBoot\fw\n1-<16 lower-case hex digits of N1Pin>.bin), EspGuid the unique GUID of the ESP that holds it
//   (GPT byte order); both come from the slot of this boot whether or not the install window opened. EL2 checks the full digest of what it receives (a copy it holds,
//   not the guest's pages), so these fields only say where to look; a wrong one costs the boot its Wi-Fi/Bluetooth, nothing more. OPENBOOT_WLAN_PIN_REQUIRED: the release
//   profile: with N1Size 0 the firmware loads no file (a gate image falls back to \EFI\OpenBoot\n1-firmware.bin on the first file system that has it).
#define OPENBOOT_WLAN_VERSION      2U
#define OPENBOOT_WLAN_ECAM_SIZE    0x100000U
#define OPENBOOT_WLAN_HAS_BDADDR   BIT0
#define OPENBOOT_WLAN_PIN_REQUIRED BIT2
// EL2 serves a GICv2m MSI frame for the function's MSI (openboot/src/wlan_msi.h): 4 KiB at EcamBase + EcamSize, SPIs
// OPENBOOT_WLAN_MSI_SPI_BASE .. + OPENBOOT_WLAN_MSI_SPI_COUNT - 1. The firmware publishes it as the MADT's GIC MSI Frame.
#define OPENBOOT_WLAN_HAS_MSI_FRAME BIT1
#define OPENBOOT_WLAN_MSI_SPI_BASE  160U
#define OPENBOOT_WLAN_MSI_SPI_COUNT 32U
// With the Thunderbolt stack (TB_SVC_PWR EL2) the one frame also carries the TB roots' devices: a device's MSI data is its SPI and indexes the root's
// 256-entry table, so the frame ends at SPI 255 (160 + 96); each TB root maps all of it onto a block of its own AIC lines (tbrc_msi_plan).
#define OPENBOOT_TB_MSI_SPI_COUNT   96U
// the SPI count of the frame EL2 serves: one function for every consumer of the frame (EL2's static assert in uefi_launch.c)
#define OPENBOOT_MSI_FRAME_SPI_COUNT(Tb)  ((Tb) ? OPENBOOT_TB_MSI_SPI_COUNT : OPENBOOT_WLAN_MSI_SPI_COUNT)
// MsiSpiCount: the SPI count of the frame EL2 serves, 0 = OPENBOOT_WLAN_MSI_SPI_COUNT (an EL2 that predates the field writes 0 there). The MADT frame
// publishes this count, not a firmware build switch, so the two cannot differ. Base + count stays at or below OPENBOOT_WLAN_MSI_SPI_END (a TB root's MSI
// table has 256 entries indexed by the SPI); a count above that is refused (no frame).
#define OPENBOOT_WLAN_MSI_SPI_END   256U
// The firmware hand-over hypercall's x3 reports the frame the MADT published: OPENBOOT_WLAN_FW_FRAME_TAG | SPI base << 16 | SPI count (count 0: no
// frame was published). EL2 refuses the hand-over when it differs from the frame it serves (Wi-Fi/Bluetooth stay off, with a console line), and takes
// a hand-over without the tag (older firmware) unchecked.
#define OPENBOOT_WLAN_FW_FRAME_TAG  0x4D53494600000000ULL   // 'MSIF' in bits 63..32

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;    // OPENBOOT_WLAN_VERSION
  UINT32                     Flags;      // OPENBOOT_WLAN_*
  UINT64                     EcamBase;   // 1 MiB aligned, outside SystemMemory
  UINT32                     EcamSize;   // OPENBOOT_WLAN_ECAM_SIZE
  UINT32                     HvcFid;     // the firmware hand-over hypercall
  UINT64                     BarBase;    // BarSize aligned
  UINT64                     BarSize;    // a power of two
  UINT64                     DmaOffset;  // device address = guest PA - DmaOffset
  UINT8                      BdAddr[6];
  UINT8                      Reserved[2];
  UINT32                     N1Size;     // the pinned firmware file's length, 0 = none
  UINT32                     MsiSpiCount; // the MSI frame's SPI count EL2 serves, 0 = OPENBOOT_WLAN_MSI_SPI_COUNT (was Reserved2, always 0)
  UINT8                      N1Pin[8];   // sha256[0..7] of that file
  EFI_GUID                   EspGuid;    // the ESP that holds it; all zero when N1Size is 0
} OPENBOOT_WLAN_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_WLAN_EXTENSION) == 104, "OpenBoot wlan extension ABI size");

// vANS: the 256 KiB window above DRAM that faults to EL2 (the mediated ANS NVMe register shape of include/vans_regs.h) and one level SPI. Only with
// EXT_EL2. With it present the record of the real ANS (EXT_NVME) and EXT_ANS_START are absent: the firmware never touches the real coprocessor.
#define OPENBOOT_VANS_SIZE   0x40000U

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT64                     Base;       // 0x1F001100000, 4 KiB aligned, outside SystemMemory
  UINT32                     Size;       // OPENBOOT_VANS_SIZE
  UINT32                     Intid;      // GIC INTID, 32..1019 (97)
  UINT32                     Cca;        // 1: the controller's DMA snoops the CPU caches (G2b), the guest maps its buffers cacheable; 0 or 1
  UINT32                     Reserved;   // 0
} OPENBOOT_VANS_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_VANS_EXTENSION) == 40, "OpenBoot vans extension ABI size");

// USB passthrough: one record per passed xHCI port (Port has an EXT_XHCI record with the same ControllerBase and Size). The
// guest gets the real controller at Base and one level SPI (Intid). Only with EXT_EL2. Kind 0 is that xHCI; Kind 1 is the MTP
// pair below; a Kind from 2 up is for other controller kinds: consumers filter on Kind and the validator checks no other field.
#define OPENBOOT_USBPT_VERSION    1U
#define OPENBOOT_USBPT_KIND_XHCI  0U
#define OPENBOOT_USBPT_F_UNINIT   BIT0  // the port is handed over un-initialised

// Kind 1: the built-in keyboard and trackpad coprocessor (MTP) for obhid, ACPI node MTP0 with _HID "OBHD0001". One device is exactly
// two records at Version 1: Port 0 = the mailbox window, Port 1 = the DockChannel window (Port is the window index and the _CRS order).
// Intid (0 = no interrupt in the node, else 32..1019) and Flags are the Port 0 record's; Port 1 has both 0. Cca 0, Reserved 0, Hid
// OPENBOOT_USBPT_HID_OBHD0001 (Kind 1 only; Kind 0 still takes Hid 0 or 1). Base and Size are 4 KiB aligned and the window ends at or
// below 2^40. Flags carries these MTP bits, not OPENBOOT_USBPT_F_UNINIT:
#define OPENBOOT_USBPT_KIND_MTP        1U
#define OPENBOOT_USBPT_HID_OBHD0001    2U
#define OPENBOOT_USBPT_MTP_KBD_READY   BIT0  // the keyboard was ready at the end of the EL2 settle (the settle snapshot)
#define OPENBOOT_USBPT_MTP_TP_LOADED   BIT1  // the settle's trackpad firmware load verdict is OK (the console line "mtfw: load ok")
#define OPENBOOT_USBPT_MTP_DEBUG_LINK  BIT2  // the launch carries the debug handoff (the debug page link exists)

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;    // OPENBOOT_USBPT_VERSION
  UINT32                     Kind;       // OPENBOOT_USBPT_KIND_*
  UINT32                     Port;       // usb-drd index, 0..7
  UINT32                     Intid;      // GIC INTID, 32..1019
  UINT64                     Base;       // the port's ControllerBase
  UINT64                     Size;       // the port's ControllerSize
  UINT32                     Cca;        // 0 or 1: the controller's DMA snoops the CPU caches
  UINT32                     Hid;        // Kind 0: 0: ACPI _HID PNP0D10, 1: PNP0D15; Kind 1: OPENBOOT_USBPT_HID_OBHD0001
  UINT32                     Flags;      // Kind 0: OPENBOOT_USBPT_F_*; Kind 1: OPENBOOT_USBPT_MTP_*
  UINT32                     Reserved;   // 0
} OPENBOOT_USBPT_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_USBPT_EXTENSION) == 64, "OpenBoot usbpt extension ABI size");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_USBPT_EXTENSION, Base) == 32, "OpenBoot usbpt extension ABI offset");

// Boot policy (version 2: LoaderPath): which volumes the boot manager offers. On the volume the record names (EspGuid) the firmware starts LoaderPath
// when F_LOADER is set and the file exists, else \EFI\Microsoft\Boot\bootmgfw.efi, else \EFI\BOOT\BOOTAA64.EFI; every other volume offers bootmgfw.efi only. At most one record. Target INTERNAL offers only the in-window ESP whose GUID is
// EspGuid (so INTERNAL needs a non-zero EspGuid); AUTO ranks as before with a non-zero EspGuid first; REMOVABLE offers removable media
// only; MENU registers nothing and shows the Boot Manager Menu. When the record is present and nothing could be started the firmware
// reports OPENBOOT_BOOT_FAIL_NOTHING_STARTED to EL2 with OPENBOOT_HVC_FID_BOOT_FAIL (x1 = code; returns 0) and resets. A named loader that started and
// came back (any status) is reported as OPENBOOT_BOOT_FAIL_LOADER_RETURNED, also with a reset: a firmware never ends silently in a dead loop. With no record
// (a developer boot) the end is reported as OPENBOOT_BOOT_FAIL_NO_RECORD and the firmware parks without a reset (EL2 shows it and does not restart).
#define OPENBOOT_BOOTPOLICY_VERSION       2U
#define OPENBOOT_BOOTPOLICY_F_LOADER      1U   // LoaderPath names the file to start on the EspGuid volume (needs a non-zero EspGuid, not MENU)
#define OPENBOOT_BOOT_TARGET_AUTO         0U
#define OPENBOOT_BOOT_TARGET_INTERNAL     1U
#define OPENBOOT_BOOT_TARGET_REMOVABLE    2U
#define OPENBOOT_BOOT_TARGET_MENU         3U
#define OPENBOOT_HVC_FID_BOOT_FAIL        0xC6000004U
#define OPENBOOT_BOOT_FAIL_NOTHING_STARTED  3U
#define OPENBOOT_BOOT_FAIL_LOADER_RETURNED  4U   // a named loader ran and returned (EFI_SUCCESS or an error); EL2 handles it like code 3
#define OPENBOOT_BOOT_FAIL_NO_RECORD        5U   // no boot-policy record: the developer boot ended (the menu returned or a loader exited); never restarts

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;
  UINT32                     Version;    // OPENBOOT_BOOTPOLICY_VERSION
  UINT32                     Target;     // OPENBOOT_BOOT_TARGET_*
  EFI_GUID                   EspGuid;    // the ESP the payload's window names; all zero = none
  UINT32                     Flags;      // OPENBOOT_BOOTPOLICY_F_*
  UINT32                     Reserved;   // 0
  UINT8                      LoaderPath[96];  // with F_LOADER: the validated path (OpenBootLoaderPath.h), NUL terminated, rest zero; else all zero
} OPENBOOT_BOOTPOLICY_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_BOOTPOLICY_EXTENSION) == 144, "OpenBoot bootpolicy extension ABI size");

// OPENBOOT_EXT_CPUSPEED (informational, skippable): the CPU name and speeds for the firmware's SMBIOS Type 4/Type 7 structures (what
// Windows shows). One entry per CPU cluster: the guest vCPUs in it, its L2 size, the p-state index stage 1 read from the cluster's
// PSC word at launch, the MHz that index has in the cluster's ADT table (BootMhz: a snapshot at launch that nothing refreshes) and
// the table's top state (MaxMhz: what the hardware can run at, a capability, not a promise about the current state). Unknown is 0
// (BootMhz, MaxMhz) or OPENBOOT_CPUSPEED_NO_INDEX, never a guess. The record changes nothing the guest needs to run, so a validator
// that does not know its Version skips it (the handoff stays valid) and an older stage 1 that omits it is fine.
// Version 2: MaxMhz is the table maximum (version 1 carried "the ceiling this image lets the cluster run", never enforced).
#define OPENBOOT_CPUSPEED_VERSION       2U
#define OPENBOOT_CPUSPEED_MAX_CLUSTERS  4U
#define OPENBOOT_CPUSPEED_NAME_SIZE     48U
#define OPENBOOT_CPUSPEED_NO_INDEX      0xFFFFFFFFU
#define OPENBOOT_CPUSPEED_MAX_MHZ       20000U
#define OPENBOOT_CPUSPEED_CL_P          BIT0  // ADT cluster-type "P"
#define OPENBOOT_CPUSPEED_CL_BOOT       BIT1  // PstateIndex and BootMhz are valid (PSC read and table matched)
#define OPENBOOT_CPUSPEED_CL_TABLE      BIT2  // MaxMhz is valid (the ADT table was found for this cluster)

typedef struct {
  UINT32  ClusterId;      // ADT /cpus/cpuN cluster-id
  UINT32  Flags;          // OPENBOOT_CPUSPEED_CL_*
  UINT32  CpuCount;       // guest vCPUs in this cluster
  UINT32  L2CacheSize;    // ADT l2-cache-size, bytes
  UINT32  BootMhz;        // the PSC reading at launch, 0 unknown
  UINT32  MaxMhz;         // the table's top state, 0 unknown, else >= BootMhz
  UINT32  Reserved;       // 0
  UINT32  PstateIndex;    // table index (PSC[4:0] - 2), OPENBOOT_CPUSPEED_NO_INDEX unknown
  UINT64  PscRaw;         // the PSC word as read, 0 when not read
} OPENBOOT_CPUSPEED_CLUSTER;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;                                // Type 19, Size 264
  UINT32  Version;                                                  // OPENBOOT_CPUSPEED_VERSION; read first, a newer layout is skipped
  UINT32  Flags;                                                    // 0
  UINT32  ClusterCount;                                             // 1..4, 3 on T6050
  UINT32  CpuCount;                                                 // == OPENBOOT_SMP_EXTENSION.CpuCount
  UINT8   CpuCluster[18];                                           // guest CPU i -> Clusters[] index (i as in the SMP record)
  UINT8   Reserved8[6];                                             // 0
  UINT8   Name[OPENBOOT_CPUSPEED_NAME_SIZE];                        // NUL-terminated ASCII: the processor name, e.g. "Apple M5 Pro"
  OPENBOOT_CPUSPEED_CLUSTER  Clusters[OPENBOOT_CPUSPEED_MAX_CLUSTERS];
} OPENBOOT_CPUSPEED_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_CPUSPEED_CLUSTER) == 40, "OpenBoot cpuspeed cluster ABI size");
STATIC_ASSERT (sizeof (OPENBOOT_CPUSPEED_EXTENSION) == 264, "OpenBoot cpuspeed extension ABI size");
// OPENBOOT_EXT_CPUPERF (design D§6.5): per-cluster ADT p-state tables, L2 sizes, the guest CPU to cluster map and the
// stage-2 CPPC window. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
// EL2-backed registers), later a native Windows driver.
#define OPENBOOT_CPUPERF_VERSION       1U
#define OPENBOOT_CPUPERF_MAX_CLUSTERS  4U
#define OPENBOOT_CPUPERF_MAX_STATES    24U
#define OPENBOOT_CPUPERF_CL_P          BIT0  // ADT cluster-type "P"
#define OPENBOOT_CPUPERF_CPPC_VALID    BIT0  // extension Flags: CppcBase/CppcSize valid (stage 2)

typedef struct {
  UINT32  ClusterId;                                // ADT /cpus/cpuN cluster-id
  UINT32  Flags;                                    // OPENBOOT_CPUPERF_CL_*
  UINT32  L2CacheSize;                              // ADT l2-cache-size, bytes
  UINT32  StateCount;                               // 15, 15, 20 on T6050
  UINT32  StateKhz[OPENBOOT_CPUPERF_MAX_STATES];    // ADT voltage-statesN-sram first field, kHz
  UINT32  CeilingIndex;                             // guard ceil_idx in this image (stage 2: _CPC Nominal)
  UINT32  Reserved;                                 // 0
} OPENBOOT_CPUPERF_CLUSTER;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;                // Type 16, Size 552
  UINT32  Version;                                  // OPENBOOT_CPUPERF_VERSION
  UINT32  Flags;                                    // OPENBOOT_CPUPERF_CPPC_VALID or 0
  UINT32  ClusterCount;                             // 3 on T6050
  UINT32  CpuCount;                                 // == OPENBOOT_SMP_EXTENSION.CpuCount
  UINT8   CpuCluster[18];                           // guest CPU i -> Clusters[] index
  UINT8   Reserved8[6];
  UINT64  CppcBase;                                 // stage 2 IPA window, 0 in stage 1
  UINT64  CppcSize;
  OPENBOOT_CPUPERF_CLUSTER  Clusters[OPENBOOT_CPUPERF_MAX_CLUSTERS];
} OPENBOOT_CPUPERF_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_CPUPERF_CLUSTER) == 120, "OpenBoot cpuperf cluster ABI size");
STATIC_ASSERT (sizeof (OPENBOOT_CPUPERF_EXTENSION) == 552, "OpenBoot cpuperf extension ABI size");

// The Apple GPU (AGX G17X) for the Windows driver agxkmd: window, interrupt lines and the GFX DRAM regions iBoot
// published in the ADT. Region[] is {base, size} in this order: gfx-handoff, gfx-shared, gfx-shared-l2, gpu-region
// (TTBAT), gfx-data, gfx-data-shared-ro, gfx-data-shared-rw, gfx1-data, rtkit-private-vm (a VA, not a reservation);
// 0/0 is absent. The ADT names are `gfx-handoff-base/size`, `gfx-shared-region-base/size`,
// `gfx-shared-l2-region-base/size`, `gpu-region-base/size`, `gfx-data-base/size`, `gfx-data-shared-ro-base/size`,
// `gfx-data-shared-rw-base/size`, `gfx1-data-base/size`, `rtkit-private-vm-region-base/size` on /arm-io/sgx [PROVEN:
// recon-el2-gpu.md:38 ioreg:12247-12307; HWQ-A9, the 2026-11-04 runtime ADT]. The same order is `enum agx_region` of
// openboot-windows-drivers/drivers/gpu/agxkmd/core/agx_dsm.h (design 8.3) and the `_DSM` function 1 buffer. DRAM entries 0..7 are 16 KiB aligned; entry 8
// is copied as is. Only in AGX_EXT images: without EDK2_HANDOFF_LAYOUT_AGX no record is written, an older FD's validator
// refuses an unknown extension type.
#define OPENBOOT_AGX_VERSION                1U
#define OPENBOOT_AGX_REGIONS                9U
#define OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT  BIT0
#define OPENBOOT_AGX_FLAG_DRAIN_ROW_LIVE    BIT1  // the firmware->host drain row (AIC 450) is forwarded; IntidDrain is then nonzero.
                                                    // Not written by this tree: no proven KMD ring-ready event (S1-A leaves it disabled)

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;      // Type OPENBOOT_EXT_AGX, Size = sizeof
  UINT32                     Version;     // OPENBOOT_AGX_VERSION
  UINT32                     Flags;       // OPENBOOT_AGX_FLAG_*
  UINT64                     GpuBase;     // 0x2300000000
  UINT64                     GpuSize;     // 0x3fdc000
  UINT32                     IntidOutbox; // 140
  UINT32                     IntidMcw;    // 141
  UINT32                     IntidSapt;   // 142
  UINT32                     IntidDrain;  // 0 when the drain row is not live
  UINT64                     Region[OPENBOOT_AGX_REGIONS][2];
} OPENBOOT_AGX_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_AGX_EXTENSION) == 200, "OpenBoot agx extension ABI size");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_EXTENSION, Version) == 16, "OpenBoot agx extension ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_EXTENSION, GpuBase) == 24, "OpenBoot agx extension ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_EXTENSION, IntidOutbox) == 40, "OpenBoot agx extension ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_EXTENSION, Region) == 56, "OpenBoot agx extension ABI offset");

// The additions of AGX_GUEST images to the GPU node (task H; type 29). Presence-driven: GPU0's `_DSM` gets function 2 only with
// OPENBOOT_AGX_GUEST_F_GFX1_RO, and GPU0's `_CRS` gets Fw1Intid[0 .. Fw1IntidCount) as extra Interrupt descriptors AFTER the three of the type-18
// record only with Fw1IntidCount != 0, so an FD without the record's producer builds exactly the node of today. The type-18 record and its
// 144-byte function-1 table are untouched (the driver's enum agx_region, DataLength 144). An older FD's validator refuses an unknown type, so the
// record only rides AGX_GUEST images whose FD knows type 29.
//   Gfx1SharedRo: /arm-io/sgx `gfx1-data-shared-ro-base/size` (0x10002670000 + 0x8000 on the M5 Pro ADT; inside region-id-25), 16 KiB aligned.
//   Fw1Intid: the vGIC INTIDs of the gfx1-asc lines AIC 2801..2804 (144..147), level, roles UNKNOWN.
//   FlipIntid: with OPENBOOT_AGX_GUEST_F_DCP_FLIP (OB_DCP_FLIP images, display stage 2B, DISPLAY.md 7): the vGIC SPI EL2 pulses at the end of a
//   flip (148, edge, no AIC line behind it); GPU0's `_CRS` gets it as one Edge Interrupt descriptor AFTER every other one. 0 without the flag.
#define OPENBOOT_AGX_GUEST_VERSION   1U
#define OPENBOOT_AGX_GUEST_F_GFX1_RO BIT0
#define OPENBOOT_AGX_GUEST_F_FW1_IRQ BIT1
#define OPENBOOT_AGX_GUEST_F_DCP_FLIP BIT2
#define OPENBOOT_AGX_GUEST_FW1_MAX   4U
#define OPENBOOT_AGX_GUEST_FLAGS_KNOWN (OPENBOOT_AGX_GUEST_F_GFX1_RO | OPENBOOT_AGX_GUEST_F_FW1_IRQ | OPENBOOT_AGX_GUEST_F_DCP_FLIP)

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;           // Type OPENBOOT_EXT_AGX_GUEST, Size = sizeof
  UINT32                     Version;          // OPENBOOT_AGX_GUEST_VERSION
  UINT32                     Flags;            // OPENBOOT_AGX_GUEST_F_*
  UINT64                     Gfx1SharedRoBase; // read with OPENBOOT_AGX_GUEST_F_GFX1_RO
  UINT64                     Gfx1SharedRoSize;
  UINT32                     Fw1IntidCount;    // 0, or OPENBOOT_AGX_GUEST_FW1_MAX with OPENBOOT_AGX_GUEST_F_FW1_IRQ
  UINT32                     Fw1Intid[OPENBOOT_AGX_GUEST_FW1_MAX];
  UINT32                     FlipIntid;        // 148 with OPENBOOT_AGX_GUEST_F_DCP_FLIP, else 0 (was Reserved, always 0)
} OPENBOOT_AGX_GUEST_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_AGX_GUEST_EXTENSION) == 64, "OpenBoot agx guest extension ABI size");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_GUEST_EXTENSION, Gfx1SharedRoBase) == 24, "OpenBoot agx guest extension ABI offset");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_AGX_GUEST_EXTENSION, Fw1IntidCount) == 40, "OpenBoot agx guest extension ABI offset");

// OPENBOOT_EXT_SMCTELEM (type 30, SMC_TELEM images): the guest-visible SMC telemetry window that EL2 serves (openboot/src/smc_telem.h). Read-only for the guest: every load
// faults to EL2 and is answered from the page, a store is dropped; the window is above DRAM and described by no UEFI memory-map entry. The page format is in smc_telem.h
// (PageVersion = SMCT_VERSION; magic "OBTM", derived channels at +0x40 in tenths of Kelvin / RPM / mW, validity mask at +0xC0, 16-byte raw entries from +0x100).
// OpenBootAcpiDxe (built with OPENBOOT_ACPI_SMCTELEM) turns it into \_TZ thermal zones that read the channels, and adds GPU0 `_DSM` function 3 (the {base, size} pair) for agxkmd.
// Shim reason: Windows has no SMC driver; exit path: a native Windows SMC/thermal driver. The record is skippable-by-consumer: without OPENBOOT_ACPI_SMCTELEM an FD
// that knows the type still validates it and publishes nothing.
#define OPENBOOT_SMCTELEM_VERSION  1U

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;       // Type 30, Size 40
  UINT32                     Version;      // OPENBOOT_SMCTELEM_VERSION
  UINT32                     PageVersion;  // the page format the EL2 side serves (smc_telem.h SMCT_VERSION); the ASL channel offsets belong to version 1
  UINT64                     Base;         // IPA of the window, 4 KiB aligned, outside SystemMemory
  UINT64                     Size;         // 0x1000
} OPENBOOT_SMCTELEM_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_SMCTELEM_EXTENSION) == 40, "OpenBoot smctelem extension ABI size");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_SMCTELEM_EXTENSION, Base) == 24, "OpenBoot smctelem extension ABI offset");

// OPENBOOT_EXT_THUNDERBOLT (type 23, TB_SVC_PWR images): per Thunderbolt port, the guest INTID block EL2 forwards the port's AIC lines into
// (openboot/src/tbsvc/tbsvc_irq.h: IntidBase + 0..24 acio, + 25..28 acio-cpu, + 29 dart-acio, HpmIntid = IntidBase + 30 the EL2-raised HPM event line).
// Port[i] is port i + 1; port 1 (the debug link) is PRESENT and never ENABLED (IntidBase 0). OpenBootTbAcpiDxe patches the TbAcpi.asl sentinels from it
// and installs the TB SSDT only with a valid record (no record, no table). EL2 builds its rows from the same plan and refuses them when they differ.
#define OPENBOOT_TB_VERSION     1U
#define OPENBOOT_TB_PORTS       3U
#define OPENBOOT_TB_P_PRESENT   BIT0  // the ADT has the acio node
#define OPENBOOT_TB_P_ENABLED   BIT1  // policy: the guest may drive the port (port 1: never)
#define OPENBOOT_TB_P_NHI_FWD   BIT2  // EL2 forwards the 30 lines at IntidBase + 0..29
#define OPENBOOT_TB_P_HPM_EV    BIT3  // EL2 can raise HpmIntid for live HPM events (TB_HPM_ACK ENABLE may still refuse at run time)
#define OPENBOOT_TB_P_PCIE      BIT4  // EL2 serves TB_RC / TB_DART / page 0 for the port's root complex
#define OPENBOOT_TB_P_DP_EV     BIT5  // EL2 can raise DpIntid for forwarded DP port calls (OB_DCPX; never port 1)

typedef struct {
  UINT8     Port;          // 1..3
  UINT8     Flags;         // OPENBOOT_TB_P_*
  UINT8     AcioLines;     // 25 with NHI_FWD
  UINT8     CpuLines;      // 4 with NHI_FWD
  UINT8     DartLines;     // 1 with NHI_FWD
  UINT8     Reserved0[3];
  UINT32    IntidBase;     // 0 without NHI_FWD, else 512 + 64 * (Port - 1)
  UINT32    HpmIntid;      // 0 without NHI_FWD, else IntidBase + 30
  UINT32    DpIntid;       // 0 without DP_EV, else IntidBase + 40
  UINT32    Reserved1;
} OPENBOOT_TB_PORT;

typedef struct {
  OPENBOOT_EXTENSION_HEADER  Header;       // Type 23, Size 104
  UINT32                     Version;      // OPENBOOT_TB_VERSION
  UINT32                     Flags;        // 0
  UINT32                     PortCount;    // OPENBOOT_TB_PORTS
  UINT32                     Reserved;
  OPENBOOT_TB_PORT           Port[OPENBOOT_TB_PORTS];
} OPENBOOT_TB_EXTENSION;

STATIC_ASSERT (sizeof (OPENBOOT_TB_PORT) == 24, "OpenBoot tb port ABI size");
STATIC_ASSERT (sizeof (OPENBOOT_TB_EXTENSION) == 104, "OpenBoot tb extension ABI size");
STATIC_ASSERT (OFFSET_OF (OPENBOOT_TB_EXTENSION, Port) == 32, "OpenBoot tb extension ABI offset");

#define OPENBOOT_EXTENSION_SIZE(Type)  ((UINT32)sizeof (Type))

#endif
