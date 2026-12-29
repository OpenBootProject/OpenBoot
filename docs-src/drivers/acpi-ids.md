+++
title = "ACPI id registry"
summary = "Every OpenBoot ACPI hardware id: function, emitting firmware file and condition, binding driver, hardware contract and status."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The firmware describes the hardware that Windows has no inbox driver for as
ACPI devices with ids of OpenBoot's own. They are not Apple ids. The ACPI
DXE driver (`uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe`) emits them from
records of the firmware hand-off; the Windows drivers bind them by
hardware id. INF paths below that begin with `drivers/` are in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers).
The ids are the output of this command in both repositories:

```text
git grep -hoE 'OB[A-Z]{1,3}[0-9]{4}' -- uefi/OpenBootPkg '*.inf' | sort -u
```

## Rules

- One id per function and interface revision. An interface change that an
  installed driver cannot follow gets a new id (for example `OBG0002`
  next to `OBG0001`); the old id keeps its meaning.
- A hardware-bound id is emitted only for a registered hardware generation.
- Known gap, not changed here: `SsdtAgx.c` emits `OBG0001` whenever the GPU
  record exists, with no check of the GPU generation. A generation
  discriminator there is a follow-up in the GPU stream.
- `OBTB0001` and `OBAC0001` are emitted only by a firmware built with
  `OPENBOOT_ACPI_TB=1`, and only when the hand-off carries the Thunderbolt
  record (type 23, produced by an EL2 image built with `TB_SVC_PWR=1`). The
  firmware patches the table's interrupt numbers from that record: the blocks
  EL2 forwards the Thunderbolt lines into. The table still carries the addresses of the
  supported machine.
- Existing ids are frozen: installed systems and the driver signing policy
  depend on them.

## ACPI ids

All tables below are built only in firmware builds with the virtual
interrupt controller flag (`OPENBOOT_ACPI_MADT`), because the interrupts of
the nodes exist only there. "No record, no node" means the table is not
installed when the hand-off lacks the record.

| Id | Function | Interface revision | Emitted by, and when | Bound by | Hardware contract | Status |
|---|---|---|---|---|---|---|
| `OBNV0001` | The register window that EL2 shows in place of the real ANS NVMe controller (device `NVM0`) | 1 | `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Ssdt.c` (`VansSsdtBuild`), when the hand-off holds the vANS record; the table also holds a resource-less `NVM1` placeholder with `OBNV0002` | None any more: the driver package that bound it is not built | None in the ADT: window, interrupt and coherency come from the firmware layout, and EL2 serves the window | Emitter and driver in the tree; see [Storage](storage.md) |
| `OBNV0002` | The guest-owned real ANS controller (device `NVM1`) | 1 | `Ssdt.c` (`NativeAnsSsdtBuild`), when the NVMe record has the `OPENBOOT_NVME_F_NATIVE` flag and there is no vANS record; the placeholder form (no resources) comes with `OBNV0001` | `drivers/storage/obansn.inf` | The ADT nodes `arm-io/ans` and `arm-io/sart-ans`, read by `produce_nvme` in `openboot/src/edk2_handoff.c`: NVMe BAR, ASC and SART windows | Emitter and native build path in the tree; see [Storage](storage.md) |
| `OBHD0001` | The built-in keyboard and trackpad coprocessor (device `MTP0`) | 1 | `Ssdt.c` (`UsbptSsdtBuild`), when the hand-off holds both passthrough records of kind 1 (mailbox window and DockChannel window); one window alone is refused | `drivers/input/obhid.inf` | The two windows come from the firmware layout (`produce_mtp` in `openboot/src/edk2_handoff.c`) | Emitter and driver in the tree; see [Input](input.md) |
| `OBG0001` | The render GPU node (`GPU0`) with its `_DSM` region table | 1 | `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SsdtAgx.c`, whenever the GPU record exists; no generation check (see the known gap) | `agxkmd.inf`, the `agxkmd-umd*.inf` files and `sys/agxsys.inf` in `drivers/gpu/agxkmd` of the driver repository (alternatives, one package installed) | The ADT node `arm-io/sgx` and its `gfx-*` region properties, read by `produce_agx` in `openboot/src/edk2_handoff.c` | Emitter and drivers in the tree; see [GPU](gpu.md) |
| `OBD0001` | The display-only node (`DSP0`), no resources | 1 | `SsdtAgx.c`, in the same table as `OBG0001` | `dod/agxdod.inf`, same place | None: the node has no `_CRS`; the record it rides on comes from `arm-io/sgx` | Emitter in the tree, driver in the driver repository; see [Display](display.md) |
| `OBUC0001`, `OBUC0002` | One node per USB-C port | 1 | Nothing in this tree emits them: the firmware here has no table that publishes them | `drivers/usb/controller/obusbc.inf` | Not defined by firmware code in the tree | Driver present, node not emitted; see [USB-C](usb-c.md) |
| `OBTB0001` | One node per Thunderbolt / USB4 host interface block (`TBN1`, `TBN2`) | 1 | `uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe`, the iasl output of `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/TbAcpi.asl`, only in a firmware built with `OPENBOOT_ACPI_TB=1` (which needs `OPENBOOT_ACPI_MADT=1`), and only with the type-23 hand-off record; with `OPENBOOT_ACPI_TB_DP=1` as well the node has a 32nd interrupt (the DP event line) and a `dp-regs` property | `drivers/usb/thunderbolt/obtb.inf` | Register windows, interrupt lines and properties in the SSDT source; the interrupt numbers come from the type-23 record (EL2-forwarded blocks; obtb connects RX ring 0 and the HPM event line) | Emitted by the opt-in firmware only; not run on hardware |
| `OBAC0001` | One node per USB-C PHY and USB device block of a Thunderbolt port (`ATC1`, `ATC2`) | 1 | Same table and condition as `OBTB0001` | `drivers/usb/phy/obatc.inf` | Interrupt lines and register rows in the SSDT source; placeholder interrupt numbers in the port's block that nothing raises | Emitted by the opt-in firmware only; not run on hardware |
| `OBHP0001` | The Type-C connector model of Thunderbolt ports 2 and 3 | none | Nothing emits it and no SSDT device exists yet: the id is a proposal of the driver skeleton | `drivers/usb/port-controller/obhpm.inf` (skeleton) | None: the cable state will come from the EL2 event queue | Proposed, not emitted, not run on hardware |
| `OBTX0001` | Former id of the emulated xHCI node | none | Not emitted. It appears only in a comment of `Ssdt.c`: the first build used it with a compatible id and Windows installed no driver, so the node now uses the standard xHCI id | none | none | Retired; do not reuse |

Nodes that carry a standard id (the passed-through xHCI controllers, the
processor devices) are not in this registry because they are not OpenBoot
ids.

## Standard ids

The battery, the AC adapter and the lid use the standard ids `PNP0C0A`,
`ACPI0003` and `PNP0C0D`, because Windows has drivers for them. They come from
`SmcBatterySsdt.c`, and only when the hand-off holds the SMC telemetry record
(an image built with `SMC_TELEM=1`). See [Battery, lid and brightness](power.md).

## PCI-bound drivers

Two drivers bind a PCI function, not an ACPI node, so they have no id here.
The vendor and device id pairs are in the INF files, `drivers/wifi/obwlan.inf`
for the Wi-Fi function and `drivers/bluetooth/obbt.inf` for the Bluetooth function,
and both belong to the wireless module of the first supported machine. The
firmware side is the module bring-up in `openboot/src/wlan_boot.h`; the
Bluetooth function is made visible to Windows by `WlanPt.c` in the ACPI DXE
driver. For another radio chip, see the layout rule in the README of the driver
repository.
