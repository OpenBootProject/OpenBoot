# Third-party notices

The full list of third-party works is in `NOTICE`; the licence texts are in `LICENSES/`. This file records the
parts that need more than a line: files of `uefi/OpenBootPkg` that derive from edk2.

## edk2 / TianoCore (BSD-2-Clause-Patent)

Upstream: https://github.com/tianocore/edk2, licence text in `THIRD_PARTY/edk2-License.txt` (verbatim copy of edk2's
`License.txt`, "Copyright (c) 2019, TianoCore and contributors", SPDX BSD-2-Clause-Patent).

Binary distributions of the firmware image link edk2 code. A binary distribution (the firmware image `.fd`/`.bin`, or
anything that contains it) must reproduce the edk2 copyright notices and the licence text of
`THIRD_PARTY/edk2-License.txt` and the copyright lines listed below in its documentation or other materials, as
BSD-2-Clause-Patent clause 2 requires. The edk2 submodule itself keeps its own per-file notices.

The following files are derived from edk2 and keep BSD-2-Clause-Patent and the upstream copyright lines in their
headers (plus `Copyright (c) 2026, Sasha Kot` for the OpenBoot changes). Files of `uefi/OpenBootPkg` not listed here
were written for this project (GPL-2.0-or-later) and share only interface prototypes with edk2.

| OpenBootPkg file | Derived from (edk2) | Upstream copyright holders |
| --- | --- | --- |
| `Library/OpenBootBootManagerLib/OpenBootBootManagerLib.c` | `ArmPkg/Library/PlatformBootManagerLib/PlatformBm.c` | Red Hat 2015-2016; Arm Ltd 2014-2023; Intel 2004-2018; Linaro 2016; Semihalf 2021 |
| `Library/OpenBootBootManagerLib/OpenBootBootManagerLib.inf` | PlatformBootManagerLib `.inf` files | as the `.inf` header |
| `Sec/OpenBootSec.c` | `ArmPlatformPkg/PeilessSec/PeilessSec.c` | ARM Limited 2011-2017 |
| `Sec/AArch64/ArchOpenBootSec.c` | `ArmPlatformPkg/PeilessSec/AArch64/ArchPeilessSec.c` | ARM Limited 2011-2017 |
| `Sec/OpenBootSec.inf` | `ArmPlatformPkg/PeilessSec/PeilessSec.inf` | as the `.inf` header |
| `Library/OpenBootMemoryInitPeiLib/OpenBootMemoryInitPeiLib.c` | `ArmPlatformPkg/MemoryInitPei/MemoryInitPeiLib.c`, `ArmVirtPkg/Library/ArmVirtMemoryInitPeiLib/ArmVirtMemoryInitPeiLib.c` | ARM Limited 2011-2015; Linaro 2014 |
| `Library/OpenBootMemoryInitPeiLib/OpenBootMemoryInitPeiLib.inf` | `ArmPlatformPkg/MemoryInitPei/MemoryInitPeiLib.inf` | as the `.inf` header |
| `Library/OpenBootPlatformLib/OpenBootPlatformLib.c` (the three `ArmPlatform*` stubs) | `ArmPlatformPkg/Library/ArmPlatformLibNull/ArmPlatformLibNull.c` | ARM Limited 2011-2012 |
| `Library/OpenBootPlatformLib/AArch64/ArmPlatformHelper.S` | `ArmPlatformPkg/Library/ArmPlatformLibNull/AArch64/ArmPlatformHelper.S` | ARM Limited 2012-2013 |
| `Library/OpenBootPlatformLib/OpenBootPlatformLib.inf` | `ArmPlatformPkg/Library/ArmPlatformLibNull/ArmPlatformLibNull.inf` | as the `.inf` header |
| `Drivers/OpenBootGopDxe/OpenBootGopDxe.c` | `MdeModulePkg/Universal/Console/GraphicsOutputDxe/GraphicsOutput.c` | Intel 2016 |
| `Library/OpenBootDebugLib/OpenBootDebugLib.c`, `.inf` | `MdePkg/Library/BaseDebugLibSerialPort/DebugLib.c` | Intel 2006-2019 (.inf: 2006-2018) |

Reviewed and found independent (interface prototypes and generic parameter checks only, no attribution needed):
`OpenBootXhciPciDxe` (its buffer mapping follows the EFI_PCI_IO_PROTOCOL contract, with its own slot table and DART allocation), `OpenBootAicDxe`, `OpenBootNvStoreDxe`,
`OpenBootRealTimeClockLib`, `OpenBootDmaLib`, `OpenBootResetSystemLib`, `OpenBootAcpiDxe`, `OpenBootNvmeDxe`,
`OpenBootStorageDxe`, `OpenBootPlatformPeiLib`, and `Sec/AArch64/ModuleEntryPoint.S`.

## Fonts (OFL-1.1)

The bitmap tables `uefi/OpenBootPkg/Library/OpenBootSerialPortLib/font8x16.h` and `uefi/OpenBootPkg/Sec/font5x7.h` are
generated from Source Code Pro Bold (Copyright 2010-2023 Adobe, Reserved Font Name "Source") by
`tools/ui/gen_font8x16.py` and `tools/ui/gen_font5x7.py` and carry the SIL Open Font License 1.1
(`LICENSES/OFL-1.1.txt`).
