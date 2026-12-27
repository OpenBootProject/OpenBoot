+++
title = "Apple M5 Series"
summary = "The M5 Series in OpenBoot: SoCs, devices with a descriptor, support tier and the pages of this generation."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++


This is the entry page of everything that is specific to the M5 Series. Generic pages describe mechanisms; the hardware reality of this generation is here.

## SoCs and devices

| SoC | Marketing name | Device | Board id | Tier |
|---|---|---|---|---|
| T6050 | M5 Pro | [Mac17,8 (J716s)](devices/t6050-j716s.md) | `0x0c` | supported |
| T6050 | M5 Max | [Mac17,10 (K116c)](devices/t6050-k116c.md) | `0x06` | experimental |
| T6051 | unknown | [T6051 on J716s (unverified)](devices/t6051-j716s.md) | `0x0c` | experimental |

## State in one line

- Mac17,8 (J716s): 8 works, 13 experimental (21 features). Details on the [status page](status.md).
- Mac17,10 (K116c): 13 experimental, 8 nothing known (-) (21 features). Details on the [status page](status.md).
- T6051 on J716s (unverified): 21 nothing known (-) (21 features). Details on the [status page](status.md).

## Pages of this generation

| Page | Content |
|---|---|
| [Status](status.md) | feature matrix per device |
| [Hardware results](hardware-results.md) | what was observed on real hardware, by area |
| [Hardware blocks](hardware.md) | device-tree nodes and the drivers that bind them |
| [Boot and bring-up](boot.md) | what the boot path does on this generation |
| [Platform blocks](platform.md) | interrupt controller, IOMMU, memory controller, coprocessors |
| [CPU and power](cpu-power.md) | cores, frequency, memory scaling, thermal |
| [Input](drivers/input.md) | driver stream |
| [Storage](drivers/storage.md) | driver stream |
| [USB-C](drivers/usb-c.md) | driver stream |
| [Wi-Fi](drivers/wifi.md) | driver stream |
| [Bluetooth](drivers/bluetooth.md) | driver stream |
| [GPU](drivers/gpu.md) | driver stream |
| [Display](drivers/display.md) | driver stream |
| [External displays](drivers/display-external.md) | driver stream |
| [Battery, lid and brightness](drivers/power.md) | driver stream |
