# OpenBoot EDK II firmware

This directory contains the target firmware architecture: raw EL2 OpenBoot
hands a versioned descriptor to an upstream EDK II SEC, which builds PI HOBs
and enters the unmodified EDK II DXE Core. Boot Services, the PE/COFF loader,
protocol database, events/TPL, memory map, DiskIo/Partition/FAT/UDF and Boot
Manager are EDK II implementations, not the legacy `efi/**` smoke core.

## Provenance

`edk2` is the official `https://github.com/tianocore/edk2.git` submodule pinned
to **edk2-stable202608**, commit
`2970e5699ba6267f3384ffab20f96647578aebc8`. EDK II and its used components are
under `BSD-2-Clause-Patent`; the submodule is not patched. The files of OpenBootPkg that derive from EDK II keep `BSD-2-Clause-Patent` and the upstream notices; the files written for this project are `GPL-2.0-or-later`. The SPDX tag in each file governs (see `LICENSE` and `THIRD_PARTY.md`).

Native register contracts come from analysis of the macOS drivers and from working OpenBoot code:
`AppleUSBXHCI`, `AppleT8110DART`, `AppleSART`, `IONVMeFamily`, `AppleQSPIMC`,
`AppleARMPlatform` SPI NOR, the SMC driver, `AppleSamsungSerial`,
`AppleInterruptControllerV3`, and `openboot/src/smp.c`.

The B.1-B.4 driver-gap findings are kept in private notes.
Its QSPI JEDEC/geometry, custom-AIC model, SMC epoch boundary and Samsung UART
conclusions are implemented here. Remaining implementation and research items
are tracked separately (not published).

## Build

Prerequisites are a C toolchain supported by EDK II (the default is `CLANGDWARF`
with clang/lld), GNU make, Python 3 and BaseTools dependencies. From the
repository root:

```sh
git submodule update --init uefi/edk2
./uefi/build.sh
```

`BUILD_TARGET=DEBUG`, `JOBS=N`, `EDK2_TOOLCHAIN=GCC` and `FD_BASE=0x...` are
supported (`FD_BASE` defaults to `0x10110000000`, stage 1's `UEFI_FD_BASE_DEFAULT`). `OPENBOOT_ACPI_DBG2=1` additionally emits the DBG2 table with the
OpenBoot-private Samsung UART subtype; it is off
by default. `OPENBOOT_ACPI_TB=1` (needs `OPENBOOT_ACPI_MADT=1`) adds the
Thunderbolt SSDT driver `OpenBootTbAcpiDxe` (TbAcpi.asl, ports 2 and 3,
placeholder INTIDs); off by default, and the default FD does not contain it.
`OPENBOOT_ACPI_TB_DP=1` (needs `OPENBOOT_ACPI_TB=1`) adds the DP event line (a 32nd interrupt of each TBN `_CRS`) and the `dp-regs` property to that
SSDT, for OB_DCPX images; a driver that expects 31 interrupts refuses it, so it is off by default and the TB FD without it is byte-identical
(`uefi/tests/check_fd_tbacpi_identity.sh`; set `EDK2_DIR` when `uefi/edk2` is not initialised in the tree). The default output is
`Build/OpenBoot-AArch64/RELEASE_CLANGDWARF/FV/OPENBOOT.fd`; no output is
committed. `FinalizeFirmware.py` patches the FD branch to the actual SEC entry
and writes `OpenBootHandoff.json` with the FD/FV addresses, sizes and entry. Gate FDs need `OPENBOOT_ACPI_MADT=1` (with `OPENBOOT_VGIC_GICD_BASE=0x1F000000000 OPENBOOT_VGIC_SINGLE_CPU=1` on the M5 Pro); `build.sh` prints one `OpenBoot FD flags:` line, and `uefi/check_fd_acpi.sh` fails unless the built FD carries the MADT/GTDT/vxhci/vans/USBPT SSDT code (run it before every gate).

## Raw EL2 handoff

`OpenBootPkg/Include/OpenBootHandoff.h` is the authoritative ABI. At entry:

- `x0` points to a 296-byte version-1 base header, optionally followed by
  aligned extension records. `TotalSize` covers all records and the UEFI CRC32
  covers the base and every extension.
- Memory is identity-mapped and the FD is loaded at its link-time `FD_BASE`.
- Stage 1 supplies the DXE FV range, usable DRAM, HOB region and stack.
- The base descriptor describes framebuffer, AIC v3 MMIO, bounded storage
  callback, original ADT and reset hook. Native xHCI and ANS do not use the
  storage callback.
- Extensions describe xHCI/DART, ANS/SART, wall-clock epoch/counter, QSPI
  variable/FTW regions, up to 18 spin-table CPUs, custom Apple AIC topology,
  serial metadata and real runtime memory descriptors.
- `OPENBOOT_EXT_AIC` is not a GIC descriptor. It carries AIC revision `0xb`,
  three clusters, die/SoC strides and 18 per-core vectors. No GIC base or timer
  GSIV is inferred from it.
- `OPENBOOT_RTC_EPOCH_VALID` is required before RTC conversion. `Reserved0`
  must be zero; the forbidden SMC block `0x28c600000` and its `0x8800/0x8808`
  mailbox words are never mapped or accessed.
- QSPI writes require both `OPENBOOT_NVSTORE_WRITE_ENABLE` and
  `OPENBOOT_NVSTORE_CLOCK_CONFIGURED`. Stage 1 sets the latter only when it
  derived `NclkHz` (405 MHz on T6050) and `SpiClockPeriodNs` (25 ns) from the
  ADT and they pass the AppleQSPIMC `validSPIConfig` range rule; QspiLib then
  programs the C+0x64 divider as `ceil(period/nclkPeriod)-1`. Missing or
  inconsistent clock data keeps writes `EFI_WRITE_PROTECTED`. Evidence and
  open questions: `uefi/notes/qspi-clocks.md`.
- Runtime descriptors require page-aligned physical and virtual addresses,
  `EFI_MEMORY_RUNTIME`, no overflow and no physical or virtual overlap. They are
  materialized with `AllocatePages(AllocateAddress)` or `AddMemorySpace`; the
  unmodified EDK II RuntimeDxe performs `SetVirtualAddressMap`.

Stage 1 can include the header without EDK II types by defining
`OPENBOOT_HANDOFF_STANDALONE`. The SEC rejects bad signatures, CRCs, ranges,
extension sizes, topologies and address mismatches. No SPTM guest or
`GUEST_DISPATCH` path is used. The variable region is 64 KiB, matching
`PcdVariableStoreSize`.

## Implemented native path

- SEC → compressed FV → DXE Core → BDS.
- `OpenBootXhciPciDxe` supplies `EFI_PCI_IO_PROTOCOL`: MMIO/config access, BAR
  attributes, DART map/unmap, 16 KiB common buffers and bounded polling.
  Upstream `XhciDxe`, `UsbBusDxe`, `UsbMassStorageDxe`, and `UsbKbDxe` implement
  controller/rings, USB enumeration, BOT/SCSI, and SimpleTextInput HID keyboard.
  DiskIo/Partition/FAT/UDF and the console splitter complete those paths.
- `OpenBootNvmeDxe` implements ANS3CGv2 linear admin/IO queues, 64-byte SQEs,
  128-byte NVMMU TCBs, Identify, PRP1/PRP2/PRP-list, SART identity allow-lists,
  bounded completion polling and read-only BlockIo. Writes return
  `EFI_WRITE_PROTECTED`. Cold ANS startup requires the documented boot-ready
  magic; see DRIVER-GAPS A.1.
- `OpenBootRealTimeClockLib` converts a validated epoch plus ARM generic
  counter delta to UEFI time, including timezone/DST and virtual-pointer
  conversion. `CLKT` is not treated as a full date. Setting time and wake
  alarms return `EFI_UNSUPPORTED`.
- `OpenBootQspiLib` checks JEDEC `0xC88317`, limits access to 8 MiB, implements
  bounded PIO transactions, quad reads, WREN/status polling, page program and
  4/64 KiB erase with WRDI. `OpenBootNvStoreDxe` provides an FVB and runtime FV
  shadow for upstream VariableRuntimeDxe. Cache updates are published only
  after successful QSPI I/O; failure and write-disable never become RAM-only
  success. Upstream FaultTolerantWriteDxe supplies the FTW layout, and
  RAM-emulated nonvolatile variables are disabled.
- `OpenBootAcpiDxe` emits only sourced DSDT/FACS/FACP. It does not emit MADT
  GICC/GICD/GICR, GTDT GSIVs, or DBG2 subtypes. AIC is not a GIC, the old
  30/27/26 timer constants are removed, and Samsung UART is not mislabeled as
  16550/PL011. Custom Windows AIC and Samsung debug drivers are separate
  deliverables. DART/SART are not advertised as ARM SMMU/IORT devices.
- `OpenBootRuntimeDxe` injects supplied descriptors into the real UEFI memory
  map and seals it at ExitBootServices. RTC, FVB, reset callback and runtime
  function/data pointers register virtual-address conversion handlers. AIC
  interrupt sources are masked at ExitBootServices. GOP and BlockIo remain
  boot-services protocols.
- EDK II Boot Manager registers `\EFI\Microsoft\Boot\bootmgfw.efi` only after
  opening that exact file through SimpleFileSystem.

## Tests

`./uefi/test.sh` compiles production sources into host harnesses and checks:

- CRC/range/extension rejection and the standalone C ABI;
- bounded storage reads, AIC dispatch/mask/EOI and ExitBootServices masking;
- DART/PciIo mappings, common buffers, NVMe init/Identify/read and PRP-list;
- RTC epoch-valid gating, counter/timezone conversion, forbidden SMC boundary
  and virtual callbacks;
- QSPI JEDEC/header golden vectors, 8 MiB bounds, program/sector/block erase,
  WRDI, write-disable and completion timeout;
- FVB formatting, persistent writes, erase-list validation, cache consistency,
  VariableFlashInfo addresses and failure-without-cache-publication;
- absence of unsourced MADT/GTDT/DBG2, exact custom-AIC topology and checksums
  of the remaining ACPI tables;
- runtime descriptor overlap/alignment rejection, real map injection,
  SetVirtualAddressMap-style pointer conversion, reset callback conversion and
  ExitBootServices sealing;
- final FD entry/manifest and inclusion of real XHCI/USB/BOT/HID, NVMe, NVRAM,
  RTC, ACPI and runtime modules. It also rejects PSCI MP Services.

DMA, NVMe, RTC, QSPI, NV-store, custom-AIC/ACPI and runtime harnesses are also
run with ASan/UBSan. The EDK2 build runs upstream BaseTools tests. These are
host checks, not proof of M5 hardware execution.

## Not yet claimed

No M5 end-to-end Windows boot has been run from this package. Stage-1 extension
production and ANS cold start remain integration work. QSPI `nclk`/SPI Hz,
PMU calendar zero and SPMI transport, AIC CAP0/MAXNUMIRQ/timer source, and the
Samsung/dockchannel `/chosen stdout-path` conflict remain unresolved. Custom
Windows AIC and Samsung debug implementations are still required. Reaching or
completing `bootmgfw.efi`/`ExitBootServices` on M5 is unverified, and Windows
installation/readiness is not claimed. Hardware tests and, especially, NOR
writes are never initiated by these scripts.

SEC budget: `OpenBootSec.efi` must fit the 64 KiB SECFV, which limits SEC `.text` to 47,104 bytes. `uefi/tests/check_sec_headroom.sh` (run by `build.sh` and `test.sh`) prints the room left and fails below 256 bytes. SEC's copy of the handoff validator is built with `OPENBOOT_HANDOFF_SEC_LITE` (framing checks only for the BOOTPOLICY and CPUSPEED records); `OpenBootHandoffGet` in the DXE runs the full validator on the HOB.
