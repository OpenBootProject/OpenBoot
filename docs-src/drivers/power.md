+++
title = "Battery, lid and brightness"
summary = "How Windows learns the battery level, the charger and the lid, how the panel brightness is set, and which build switches this needs."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental**. The results are on the page of each generation; the
table at the end links them.

On an Apple silicon Mac a small controller, the SMC, watches the battery, the
charger, the lid, the temperatures and the fans. Windows does not know this
controller. OpenBoot reads it and passes the values on in a form that Windows
already understands, so **no extra Windows driver is needed** for the battery,
the charger and the lid.

## Battery, charger and lid

1. The boot image reads a fixed list of SMC values at regular intervals. It only
   reads them.
2. It shows them to Windows in a small read-only memory page.
3. The UEFI firmware describes three standard ACPI devices on top of that page:
   a battery, an AC adapter and a lid. Windows binds its own drivers to them.
4. When the charger or the lid changes, the boot image raises an interrupt, so
   Windows learns it at once.

| Device | ACPI id | Windows uses it for |
|---|---|---|
| Battery | `PNP0C0A` | the percentage, charging or not, the capacity |
| AC adapter | `ACPI0003` | on battery or on mains |
| Lid | `PNP0C0D` | what to do when the lid closes |

The sources are `openboot/src/smc_telem.c` in the boot image and
`SmcBattery.asl` in `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe`.

## Before the first boot with a battery

As soon as Windows sees a battery and a lid, its power plan applies to them. It
may put the machine to sleep when the lid closes or the battery is low, and
sleep has not been tested. Run `tools/win/battery-power-plan.ps1` as administrator **before**
the first boot of such a firmware. It sets these actions to "do nothing", saves
the old values to a file, and puts them back with `-Restore <file>`.

`tools/win/battery-check.ps1` compares what Windows shows with what the boot
image read. It changes nothing.

## Brightness of the built-in panel

The boot image can set the brightness of the built-in panel when the display
driver in Windows asks for it. Until Windows asks, the panel stays as the
machine's own firmware left it.

**This tree has only the boot image's half.** The Windows half is in a newer GPU
driver that is not published yet, so the brightness slider does not work with
this tree alone.

## Build switches

| Switch | Where | Default | What it does |
|---|---|---|---|
| `SMC_TELEM=1` | `openboot/Makefile` | off | reads the SMC and publishes the page; needs `CPUPERF_GUARD=1` and a firmware built from the same tree |
| `SMC_TELEM_BATT_CAP` | `openboot/Makefile` | on | also reads the full capacity, the design capacity and the cycle count; without them Windows shows no percentage |
| `OB_PANEL_BRIGHTNESS=1` | `openboot/Makefile` | off | accepts brightness requests; needs `OB_DCP_FLIP=1` |
| `OPENBOOT_ACPI_MADT=1` | `uefi/build.sh` | off | the firmware that carries the battery, charger and lid tables |

An image without `SMC_TELEM=1` gives Windows no battery at all. That is
intended: no value is better than a made-up one.

## Host tests

The groups `smctelem` and `power` of `tests/dbg_host` cover the reading, and
`uefi/tests/test_smcbat_ssdt.c` and `test_smcbat_aml.py` cover the tables. They
prove nothing about hardware.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/power.md) |
