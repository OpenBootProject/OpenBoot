## @file
# OpenBoot raw EL2 handoff to an upstream EDK II DXE/BDS firmware stack.
#
# SPDX-License-Identifier: BSD-2-Clause-Patent
# SPDX-FileCopyrightText: 2026 Sasha Kot
# SPDX-FileCopyrightText: 2014-2023, Intel Corporation
# SPDX-FileCopyrightText: Microsoft Corporation
# SPDX-FileCopyrightText: 2024, Google LLC
# SPDX-FileCopyrightText: Qualcomm Technologies, Inc. and/or its subsidiaries
##

[Defines]
  PLATFORM_NAME           = OpenBoot
  PLATFORM_GUID           = afb2a43c-2aab-449b-920a-28cb661081a6
  PLATFORM_VERSION        = 0.1
  DSC_SPECIFICATION       = 0x00010005
  OUTPUT_DIRECTORY        = Build/OpenBoot-AArch64
  SUPPORTED_ARCHITECTURES = AARCH64
  BUILD_TARGETS           = DEBUG|RELEASE|NOOPT
  SKUID_IDENTIFIER        = DEFAULT
  FLASH_DEFINITION        = OpenBootPkg/OpenBootPkg.fdf

  DEFINE FD_BASE = 0x10110000000
  DEFINE FD_SIZE = 0x00800000
  DEFINE FD_NUM_BLOCKS = 0x800
  #
  # Explicit opt-in for the OpenBoot-private Samsung UART DBG2 subtype.
  # OFF by default; build with OPENBOOT_ACPI_DBG2=1 ./uefi/build.sh.
  #
  DEFINE OPENBOOT_ACPI_DBG2 = FALSE
  #
  # Explicit opt-in for the DBG2 table of the guest's emulated debug UART (KD_VUART images): standard PL011 / SBSA subtype, Windows kernel debugging over
  # serial. OFF by default; build with OPENBOOT_KD_VUART=1 ./uefi/build.sh.
  #
  DEFINE OPENBOOT_KD_VUART = FALSE
  #
  # Explicit opt-in for the virtual-GIC MADT (Madt.c), OFF by default:
  # OPENBOOT_ACPI_MADT=1 ./uefi/build.sh. OPENBOOT_VGIC_GICD_BASE=<addr> moves
  # the emulator window; 0 keeps the Madt.c default.
  #
  DEFINE OPENBOOT_ACPI_MADT = FALSE
  DEFINE OPENBOOT_VGIC_GICD_BASE = 0
  # Single-vCPU MADT: one GICC (the boot vCPU) and one 0x20000 GICR frame. Explicit opt-in,
  # OFF by default; requires OPENBOOT_ACPI_MADT.
  DEFINE OPENBOOT_VGIC_SINGLE_CPU = FALSE
  # A/B switch: every GICC publishes ProcessorPowerEfficiencyClass 0 (default FALSE keeps the cluster-based class).
  # Requires OPENBOOT_ACPI_MADT; MADT_FLAT_EFF_CLASS=1 ./uefi/build.sh.
  DEFINE MADT_FLAT_EFF_CLASS = FALSE
  # ACPI0007 processor devices C000.. (CpuSsdt.c), from the OPENBOOT_EXT_CPUPERF record. Explicit opt-in, OFF by default; requires
  # OPENBOOT_ACPI_MADT and an openboot image built with CPUPERF_EXT=1; OPENBOOT_ACPI_CPUS=1 ./uefi/build.sh.
  DEFINE OPENBOOT_ACPI_CPUS = FALSE
  # PPTT (Pptt.c): package, per-cluster L2 and cluster nodes and one leaf per CPU, from the same record. Explicit opt-in, OFF by
  # default; requires OPENBOOT_ACPI_CPUS; OPENBOOT_ACPI_CPUS=1 OPENBOOT_ACPI_PPTT=1 ./uefi/build.sh.
  DEFINE OPENBOOT_ACPI_PPTT = FALSE
  # Stage 2: _CPC (revision 3, SystemMemory registers in the EL2 window at the record's CppcBase) and _PSD (HW_ALL, one domain per
  # cluster) in the CPUS SSDT, only for a record with CPPC_VALID. Explicit opt-in, OFF by default; requires OPENBOOT_ACPI_CPUS. The
  # window is not backed by anything until the stage-2b EL2 trap exists; OPENBOOT_ACPI_CPUS=1 OPENBOOT_ACPI_CPPC=1 ./uefi/build.sh.
  DEFINE OPENBOOT_ACPI_CPPC = FALSE
  #
  # Secure-boot capability (PHASE-A-PLAN 1): real AuthVariableLib, image verification
  # and the one-shot provisioning driver are compiled in only when this is TRUE.
  # Default OFF: the capability-off build must stay byte-identical to the stock FD.
  # OPENBOOT_SECURE_BOOT=1 ./uefi/build.sh.
  #
  DEFINE SECURE_BOOT_ENABLE = FALSE
  #
  # Thunderbolt SSDT (OpenBootTbAcpiDxe: TbAcpi.asl patched from the type-23 hand-off record, OBTB0001 / OBAC0001 for ports 2 and 3; no record, no table).
  # Explicit opt-in, OFF by default: the module is neither built nor placed in the FV, so the default FD is unchanged. Requires
  # OPENBOOT_ACPI_MADT. M5 Pro addresses; known gap: no handoff record gates it (docs-src/drivers/acpi-ids.md). OPENBOOT_ACPI_TB=1 ./uefi/build.sh.
  #
  DEFINE OPENBOOT_ACPI_TB = FALSE
  #
  # DP event line + "dp-regs" in the Thunderbolt SSDT (OpenBootTbAcpiDxe built with -DOPENBOOT_ACPI_TB_DP: the TBN _CRS carries a 32nd interrupt,
  # the DP event line, so a driver that expects 31 refuses it). Needs OPENBOOT_ACPI_TB. With it OFF the TB FD is byte-identical to one built
  # before this switch existed (uefi/tests/check_fd_tbacpi_identity.sh). OPENBOOT_ACPI_TB=1 OPENBOOT_ACPI_TB_DP=1 ./uefi/build.sh.
  #
  DEFINE OPENBOOT_ACPI_TB_DP = FALSE

!include MdePkg/MdeLibs.dsc.inc

[BuildOptions.common.EDKII.DXE_CORE,BuildOptions.common.EDKII.DXE_DRIVER,BuildOptions.common.EDKII.UEFI_DRIVER,BuildOptions.common.EDKII.UEFI_APPLICATION]
  GCC:*_GCC_*_DLINK_FLAGS = -z common-page-size=0x1000
  GCC:*_CLANGDWARF_*_DLINK_FLAGS = -z common-page-size=0x1000
  CLANGPDB:*_*_*_DLINK_FLAGS = /ALIGN:0x1000

[BuildOptions.common.EDKII.DXE_RUNTIME_DRIVER]
  GCC:*_GCC_*_DLINK_FLAGS = -z common-page-size=0x10000
  GCC:*_CLANGDWARF_*_DLINK_FLAGS = -z common-page-size=0x10000
  CLANGPDB:*_*_*_DLINK_FLAGS = /ALIGN:0x10000

[BuildOptions]
  GCC:*_*_*_CC_FLAGS = -fno-jump-tables -DDISABLE_NEW_DEPRECATED_INTERFACES
  GCC:RELEASE_*_*_CC_FLAGS = -DDEBUG_PRINT_ENABLED

[LibraryClasses.common]
  AmlLib|DynamicTablesPkg/Library/Common/AmlLib/AmlLib.inf
  AcpiHelperLib|DynamicTablesPkg/Library/Common/AcpiHelperLib/AcpiHelperLib.inf
  GptLib|MdeModulePkg/Library/GptLib/GptLib.inf
  # Warnings and errors reach the screen; every level reaches the lifeline ring.
  DebugLib|OpenBootPkg/Library/OpenBootDebugLib/OpenBootDebugLib.inf
  DebugPrintErrorLevelLib|MdePkg/Library/BaseDebugPrintErrorLevelLib/BaseDebugPrintErrorLevelLib.inf
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  SafeIntLib|MdePkg/Library/BaseSafeIntLib/BaseSafeIntLib.inf
  BmpSupportLib|MdeModulePkg/Library/BaseBmpSupportLib/BaseBmpSupportLib.inf
  SynchronizationLib|MdePkg/Library/BaseSynchronizationLib/BaseSynchronizationLib.inf
  PerformanceLib|MdePkg/Library/BasePerformanceLibNull/BasePerformanceLibNull.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  PeCoffGetEntryPointLib|MdePkg/Library/BasePeCoffGetEntryPointLib/BasePeCoffGetEntryPointLib.inf
  PeCoffLib|MdePkg/Library/BasePeCoffLib/BasePeCoffLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsicArmVirt.inf
  UefiDecompressLib|MdePkg/Library/BaseUefiDecompressLib/BaseUefiDecompressLib.inf
  CpuLib|MdePkg/Library/BaseCpuLib/BaseCpuLib.inf
  ImagePropertiesRecordLib|MdeModulePkg/Library/ImagePropertiesRecordLib/ImagePropertiesRecordLib.inf
  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  DxeCoreEntryPoint|MdePkg/Library/DxeCoreEntryPoint/DxeCoreEntryPoint.inf
  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf
  UefiApplicationEntryPoint|MdePkg/Library/UefiApplicationEntryPoint/UefiApplicationEntryPoint.inf
  UefiRuntimeLib|MdePkg/Library/UefiRuntimeLib/UefiRuntimeLib.inf
  # Takes the HOB list from the constructor's SystemTable, not gST: see
  # OpenBootSerialPortDxeLib.inf.
  HobLib|ArmVirtPkg/Library/ArmVirtDxeHobLib/ArmVirtDxeHobLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLibDevicePathProtocol/UefiDevicePathLibDevicePathProtocol.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
  DxeServicesLib|MdePkg/Library/DxeServicesLib/DxeServicesLib.inf
  HiiLib|MdeModulePkg/Library/UefiHiiLib/UefiHiiLib.inf
  UefiHiiServicesLib|MdeModulePkg/Library/UefiHiiServicesLib/UefiHiiServicesLib.inf
  SortLib|MdeModulePkg/Library/UefiSortLib/UefiSortLib.inf
  FileExplorerLib|MdeModulePkg/Library/FileExplorerLib/FileExplorerLib.inf
  FrameBufferBltLib|MdeModulePkg/Library/FrameBufferBltLib/FrameBufferBltLib.inf
  PcdLib|MdePkg/Library/DxePcdLib/DxePcdLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLibOptDxe/BaseMemoryLibOptDxe.inf
  ArmLib|MdePkg/Library/ArmLib/ArmBaseLib.inf
  ArmMmuLib|UefiCpuPkg/Library/ArmMmuLib/ArmMmuBaseLib.inf
  CacheMaintenanceLib|ArmPkg/Library/ArmCacheMaintenanceLib/ArmCacheMaintenanceLib.inf
  CpuExceptionHandlerLib|UefiCpuPkg/Library/CpuExceptionHandlerLib/DxeCpuExceptionHandlerLib.inf
  ArmSmcLib|MdePkg/Library/ArmSmcLib/ArmSmcLib.inf
  ArmHvcLib|ArmPkg/Library/ArmHvcLib/ArmHvcLib.inf
  ArmGenericTimerCounterLib|ArmPkg/Library/ArmGenericTimerVirtCounterLib/ArmGenericTimerVirtCounterLib.inf
  TimerLib|ArmPkg/Library/ArmArchTimerLib/ArmArchTimerLib.inf
  ResetSystemLib|OpenBootPkg/Library/OpenBootResetSystemLib/OpenBootResetSystemLib.inf
  PeCoffExtraActionLib|MdePkg/Library/BasePeCoffExtraActionLibNull/BasePeCoffExtraActionLibNull.inf
  DebugAgentLib|MdeModulePkg/Library/DebugAgentLibNull/DebugAgentLibNull.inf
  DebugAgentTimerLib|EmbeddedPkg/Library/DebugAgentTimerLibNull/DebugAgentTimerLibNull.inf
  CapsuleLib|MdeModulePkg/Library/DxeCapsuleLibNull/DxeCapsuleLibNull.inf
  CustomizedDisplayLib|MdeModulePkg/Library/CustomizedDisplayLib/CustomizedDisplayLib.inf
  TpmMeasurementLib|MdeModulePkg/Library/TpmMeasurementLibNull/TpmMeasurementLibNull.inf
  UefiBootManagerLib|MdeModulePkg/Library/UefiBootManagerLib/UefiBootManagerLib.inf
  ReportStatusCodeLib|MdePkg/Library/BaseReportStatusCodeLibNull/BaseReportStatusCodeLibNull.inf
!if $(SECURE_BOOT_ENABLE) == TRUE
  # Real authenticated variables (PK/KEK/db/dbx + mode variables) and compiled-in
  # X.509/PKCS#7 verification; CryptoPkg BaseCryptLib over OpenSSL, the AAVMF pattern
  # (ArmVirt.dsc.inc SECURE_BOOT_ENABLE). PcdEmuVariableNvModeEnable stays TRUE: the
  # trust set is provisioned into the volatile store on every enabled boot and no
  # NOR writer appears (uefi/notes/volatile-variables.md).
  AuthVariableLib|SecurityPkg/Library/AuthVariableLib/AuthVariableLib.inf
  IntrinsicLib|CryptoPkg/Library/IntrinsicLib/IntrinsicLib.inf
  OpensslLib|CryptoPkg/Library/OpensslLib/OpensslLibCrypto.inf
  RngLib|MdePkg/Library/BaseRngLib/BaseRngLib.inf
  BaseCryptLib|CryptoPkg/Library/BaseCryptLib/BaseCryptLib.inf
  # Maintainer-gated physical presence: TRUE only for the one-shot secure-boot boot,
  # never the OVMF TRUE-dummy (PHASE-A-PLAN 1.1).
  PlatformSecureLib|OpenBootPkg/Library/OpenBootPlatformSecureLib/OpenBootPlatformSecureLib.inf
!else
  AuthVariableLib|MdeModulePkg/Library/AuthVariableLibNull/AuthVariableLibNull.inf
!endif
  VarCheckLib|MdeModulePkg/Library/VarCheckLib/VarCheckLib.inf
  VariableFlashInfoLib|OpenBootPkg/Library/OpenBootVariableFlashInfoLib/OpenBootVariableFlashInfoLib.inf
  VariablePolicyLib|MdeModulePkg/Library/VariablePolicyLib/VariablePolicyLib.inf
  VariablePolicyHelperLib|MdeModulePkg/Library/VariablePolicyHelperLib/VariablePolicyHelperLib.inf
  OrderedCollectionLib|MdePkg/Library/BaseOrderedCollectionRedBlackTreeLib/BaseOrderedCollectionRedBlackTreeLib.inf
  PlatformBootManagerLib|OpenBootPkg/Library/OpenBootBootManagerLib/OpenBootBootManagerLib.inf
  OpenBootHandoffLib|OpenBootPkg/Library/OpenBootHandoffLib/OpenBootHandoffDxeLib.inf
  OpenBootLogLib|OpenBootPkg/Library/OpenBootLogLib/OpenBootLogLib.inf
  OpenBootDmaLib|OpenBootPkg/Library/OpenBootDmaLib/OpenBootDmaLib.inf
  OpenBootQspiLib|OpenBootPkg/Library/OpenBootQspiLib/OpenBootQspiLib.inf
  OpenBootAnsStartLib|OpenBootPkg/Library/OpenBootAnsStartLib/OpenBootAnsStartLib.inf
  RealTimeClockLib|OpenBootPkg/Library/OpenBootRealTimeClockLib/OpenBootRealTimeClockLib.inf
  OpenBootPMURtcLib|OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.inf
  TimeBaseLib|EmbeddedPkg/Library/TimeBaseLib/TimeBaseLib.inf
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortLib.inf
  UefiUsbLib|MdePkg/Library/UefiUsbLib/UefiUsbLib.inf
  UefiScsiLib|MdePkg/Library/UefiScsiLib/UefiScsiLib.inf

[LibraryClasses.common.SEC]
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  HobLib|EmbeddedPkg/Library/PrePiHobLib/PrePiHobLib.inf
  CpuExceptionHandlerLib|UefiCpuPkg/Library/CpuExceptionHandlerLib/SecPeiCpuExceptionHandlerLib.inf
  MemoryAllocationLib|EmbeddedPkg/Library/PrePiMemoryAllocationLib/PrePiMemoryAllocationLib.inf
  ExtractGuidedSectionLib|EmbeddedPkg/Library/PrePiExtractGuidedSectionLib/PrePiExtractGuidedSectionLib.inf
  PrePiLib|EmbeddedPkg/Library/PrePiLib/PrePiLib.inf
  PrePiHobListPointerLib|ArmPlatformPkg/Library/PrePiHobListPointerLib/PrePiHobListPointerLib.inf
  PeilessSecMeasureLib|SecurityPkg/Library/PeilessSecMeasureLib/PeilessSecMeasureLibNull.inf
  StackCheckLib|MdePkg/Library/StackCheckLibNull/StackCheckLibNull.inf
  ArmTransferListLib|ArmPkg/Library/ArmTransferListLib/ArmTransferListLib.inf
  ArmPlatformLib|OpenBootPkg/Library/OpenBootPlatformLib/OpenBootPlatformLib.inf
  MemoryInitPeiLib|OpenBootPkg/Library/OpenBootMemoryInitPeiLib/OpenBootMemoryInitPeiLib.inf
  PlatformPeiLib|OpenBootPkg/Library/OpenBootPlatformPeiLib/OpenBootPlatformPeiLib.inf
  OpenBootHandoffLib|OpenBootPkg/Library/OpenBootHandoffLib/OpenBootHandoffSecLib.inf
  OpenBootLogLib|OpenBootPkg/Library/OpenBootLogLib/OpenBootLogLib.inf

[LibraryClasses.common.DXE_CORE]
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortDxeLib.inf
  HobLib|MdePkg/Library/DxeCoreHobLib/DxeCoreHobLib.inf
  MemoryAllocationLib|MdeModulePkg/Library/DxeCoreMemoryAllocationLib/DxeCoreMemoryAllocationLib.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf
  PerformanceLib|MdeModulePkg/Library/DxeCorePerformanceLib/DxeCorePerformanceLib.inf

[LibraryClasses.common.DXE_DRIVER]
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortDxeLib.inf
  SecurityManagementLib|MdeModulePkg/Library/DxeSecurityManagementLib/DxeSecurityManagementLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf

[LibraryClasses.common.UEFI_DRIVER]
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortDxeLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf

[LibraryClasses.common.UEFI_APPLICATION]
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortDxeLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf

[LibraryClasses.common.DXE_RUNTIME_DRIVER]
  SerialPortLib|OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortDxeLib.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  VariablePolicyLib|MdeModulePkg/Library/VariablePolicyLib/VariablePolicyLibRuntimeDxe.inf
!if $(SECURE_BOOT_ENABLE) == TRUE
  # VariableRuntimeDxe (through AuthVariableLib) verifies image signatures at runtime too.
  BaseCryptLib|CryptoPkg/Library/BaseCryptLib/RuntimeCryptLib.inf
!endif

[PcdsFeatureFlag.common]
  gEmbeddedTokenSpaceGuid.PcdPrePiProduceMemoryTypeInformationHob|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutGopSupport|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdHiiOsRuntimeSupport|FALSE

[PcdsFixedAtBuild.common]
  gArmTokenSpaceGuid.PcdFdBaseAddress|$(FD_BASE)
  gArmTokenSpaceGuid.PcdFdSize|$(FD_SIZE)
  gArmTokenSpaceGuid.PcdFvBaseAddress|0
  gArmTokenSpaceGuid.PcdFvSize|0
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x10000
  gEmbeddedTokenSpaceGuid.PcdPrePiCpuIoSize|16
  gEmbeddedTokenSpaceGuid.PcdTimerPeriod|200000
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVendor|L"OpenBoot"
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareRevision|1
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVersionString|L"OpenBoot EDK II 0.1"
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVariableSize|0x10000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxAuthVariableSize|0x10000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVolatileVariableSize|0x40000
  gEfiMdeModulePkgTokenSpaceGuid.PcdVariableStoreSize|0x10000
  # Volatile variables: UEFI must not write the SPI NOR (uefi/notes/volatile-variables.md).
  gEfiMdeModulePkgTokenSpaceGuid.PcdEmuVariableNvModeEnable|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdEmuVariableNvStoreReserved|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdResetOnMemoryTypeInformationChange|FALSE
  # DEBUG_ERROR | DEBUG_WARN | DEBUG_INFO | DEBUG_LOAD: no POOL, PAGE, GCD,
  # VERBOSE, DISPATCH or EVENT. The fixed level lets the compiler drop the rest.
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000046
  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000046
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x3F
  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0x3
  gEfiMdeModulePkgTokenSpaceGuid.PcdDxeNxMemoryProtectionPolicy|0xC000000000007FD5
!if $(SECURE_BOOT_ENABLE) == TRUE
  # Verify-always for every image source, the ArmVirt SECURE_BOOT_ENABLE values
  # (0x04 = ALWAYS_EXECUTE is gone; 0x00 would silently mean "always execute").
  gEfiSecurityPkgTokenSpaceGuid.PcdOptionRomImageVerificationPolicy|0x04
  gEfiSecurityPkgTokenSpaceGuid.PcdFixedMediaImageVerificationPolicy|0x04
  gEfiSecurityPkgTokenSpaceGuid.PcdRemovableMediaImageVerificationPolicy|0x04
!endif
  gEfiMdeModulePkgTokenSpaceGuid.PcdBootManagerMenuFile|{0x21,0xaa,0x2c,0x46,0x14,0x76,0x03,0x45,0x83,0x6e,0x8a,0xb6,0xf4,0x66,0x23,0x31}
  # No BDS fallback: BdsEntry's PlatformRecovery would start \EFI\BOOT\BOOTAA64.EFI from any volume. The platform BDS hook never returns to BDS
  # (OpenBootBootManagerLib.c), so this is defence in depth: with it TRUE BDS also creates a PlatformRecovery#### option on every boot.
  gEfiMdeModulePkgTokenSpaceGuid.PcdPlatformRecoverySupport|FALSE
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiACPIReclaimMemory|4
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiACPIMemoryNVS|0x3C
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiReservedMemoryType|0
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiRuntimeServicesData|300
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiRuntimeServicesCode|0x424
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiBootServicesCode|1000
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiBootServicesData|12000
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiLoaderCode|20
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiLoaderData|0

[PcdsDynamicDefault.common]
  gEfiMdePkgTokenSpaceGuid.PcdPlatformBootTimeOut|0
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|0
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|0
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|0
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConInConnectOnDemand|FALSE
  gOpenBootPkgTokenSpaceGuid.PcdNvStoreCacheBase|0
  gOpenBootPkgTokenSpaceGuid.PcdOpenBootVansWinFirst|0
  gOpenBootPkgTokenSpaceGuid.PcdOpenBootVansWinLast|0

[Components.common]
  OpenBootPkg/Sec/OpenBootSec.inf
  MdeModulePkg/Core/Dxe/DxeMain.inf {
    <PcdsFixedAtBuild>
      # DEBUG_ERROR | DEBUG_WARN | DEBUG_LOAD: keeps "Loading driver at ..." and
      # drops the per-call INFO trace (InstallProtocolInterface, VarCheckLib, ...).
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000006
      gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000006
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DxeCrc32GuidedSectionExtractLib/DxeCrc32GuidedSectionExtractLib.inf
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  }
  MdeModulePkg/Universal/PCD/Dxe/Pcd.inf {
    <LibraryClasses>
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
!if $(SECURE_BOOT_ENABLE) == TRUE
  # DxeImageVerificationLib as the NULL instance: the Security2 arch protocol now
  # really verifies loaded images against db/dbx when SecureBoot=1.
  MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf {
    <LibraryClasses>
      NULL|SecurityPkg/Library/DxeImageVerificationLib/DxeImageVerificationLib.inf
  }
!else
  MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
!endif
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
  OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.inf {
    <BuildOptions>
!if $(OPENBOOT_ACPI_DBG2) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_DBG2
!endif
!if $(OPENBOOT_KD_VUART) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_KD_VUART
!endif
!if $(OPENBOOT_ACPI_MADT) == TRUE
!if $(OPENBOOT_VGIC_GICD_BASE) == 0
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_MADT
!else
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_MADT -DOPENBOOT_VGIC_GICD_BASE=$(OPENBOOT_VGIC_GICD_BASE)ULL
!endif
!if $(OPENBOOT_VGIC_SINGLE_CPU) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_VGIC_SINGLE_CPU
!endif
!if $(MADT_FLAT_EFF_CLASS) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_MADT_FLAT_EFF_CLASS
!endif
!if $(OPENBOOT_ACPI_CPUS) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_CPUS
!endif
!if $(OPENBOOT_ACPI_PPTT) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_PPTT
!endif
!if $(OPENBOOT_ACPI_CPPC) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_CPPC
!endif
!if $(OPENBOOT_ACPI_TB) == TRUE
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_TB
!endif
!endif
  }
!if $(OPENBOOT_ACPI_TB) == TRUE
!if $(OPENBOOT_ACPI_MADT) != TRUE
!error "OPENBOOT_ACPI_TB=TRUE needs OPENBOOT_ACPI_MADT=TRUE (the TB SSDT belongs to the MADT / SSDT set)"
!endif
!if $(OPENBOOT_ACPI_TB_DP) == TRUE
  OpenBootPkg/Drivers/OpenBootTbAcpiDxe/OpenBootTbAcpiDxe.inf {
    <BuildOptions>
      *_*_*_CC_FLAGS = -DOPENBOOT_ACPI_TB_DP
  }
!else
  OpenBootPkg/Drivers/OpenBootTbAcpiDxe/OpenBootTbAcpiDxe.inf
!endif
!elseif $(OPENBOOT_ACPI_TB_DP) == TRUE
!error "OPENBOOT_ACPI_TB_DP=TRUE needs OPENBOOT_ACPI_TB=TRUE"
!endif
  # SMBIOS: SmbiosDxe is the protocol; OpenBootSmbiosDxe adds Type 4/Type 7 from the CPUSPEED handoff record (nothing without it).
  MdeModulePkg/Universal/SmbiosDxe/SmbiosDxe.inf
  OpenBootPkg/Drivers/OpenBootSmbiosDxe/OpenBootSmbiosDxe.inf
  OpenBootPkg/Drivers/OpenBootRuntimeDxe/OpenBootRuntimeDxe.inf
  OpenBootPkg/Drivers/OpenBootEfiTraceDxe/OpenBootEfiTraceDxe.inf
  OpenBootPkg/Drivers/OpenBootNvStoreDxe/OpenBootNvStoreDxe.inf
  MdeModulePkg/Universal/FaultTolerantWriteDxe/FaultTolerantWriteDxe.inf
  MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf {
    <PcdsFixedAtBuild>
      # DEBUG_ERROR | DEBUG_WARN | DEBUG_LOAD: keeps "Loading driver at ..." and
      # drops the per-call INFO trace (InstallProtocolInterface, VarCheckLib, ...).
      gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000006
      gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000006
    <LibraryClasses>
      NULL|MdeModulePkg/Library/VarCheckUefiLib/VarCheckUefiLib.inf
  }
  EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  MdeModulePkg/Universal/MonotonicCounterRuntimeDxe/MonotonicCounterRuntimeDxe.inf
  MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  MdeModulePkg/Universal/Metronome/Metronome.inf
  MdeModulePkg/Universal/MemoryTest/NullMemoryTestDxe/NullMemoryTestDxe.inf
  OpenBootPkg/Drivers/OpenBootAicDxe/OpenBootAicDxe.inf
  OpenBootPkg/Drivers/OpenBootPmuEmuDxe/OpenBootPmuEmuDxe.inf
  ArmPkg/Drivers/TimerDxe/TimerDxe.inf
  OpenBootPkg/Drivers/OpenBootXhciPciDxe/OpenBootXhciPciDxe.inf
  MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf
  MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf
  MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  OpenBootPkg/Drivers/OpenBootNvmeDxe/OpenBootNvmeDxe.inf {
    <BuildOptions>
      GCC:*_*_*_DLINK_FLAGS = -z common-page-size=0x10000
      CLANGPDB:*_*_*_DLINK_FLAGS = /ALIGN:0x10000
  }
  OpenBootPkg/Drivers/OpenBootAnsDxe/OpenBootAnsDxe.inf
  OpenBootPkg/Drivers/OpenBootStorageDxe/OpenBootStorageDxe.inf
  OpenBootPkg/Drivers/OpenBootGopDxe/OpenBootGopDxe.inf
  OpenBootPkg/Drivers/OpenBootBootLogoDxe/OpenBootBootLogoDxe.inf
  MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf
  FatPkg/EnhancedFatDxe/Fat.inf
  MdeModulePkg/Universal/Disk/UdfDxe/UdfDxe.inf
  MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf {
    <LibraryClasses>
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf
  MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  MdeModulePkg/Universal/SetupBrowserDxe/SetupBrowserDxe.inf
  MdeModulePkg/Universal/DisplayEngineDxe/DisplayEngineDxe.inf
  MdeModulePkg/Universal/BdsDxe/BdsDxe.inf
  MdeModulePkg/Application/UiApp/UiApp.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DeviceManagerUiLib/DeviceManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootManagerUiLib/BootManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootMaintenanceManagerUiLib/BootMaintenanceManagerUiLib.inf
  }
  MdeModulePkg/Application/BootManagerMenuApp/BootManagerMenuApp.inf
!if $(SECURE_BOOT_ENABLE) == TRUE
  # One-shot provisioning of the compiled-in trust set (runs before BDS by DXE
  # dispatch order; DEPEX on the variable write arch protocol).
  OpenBootPkg/Drivers/OpenBootSecureBootDxe/OpenBootSecureBootDxe.inf
!endif
