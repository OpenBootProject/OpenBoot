+++
title = "M5 Series status"
summary = "Feature support of the M5 Series: which hardware blocks work, per device, with footnotes."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++


This page lists the state of each hardware block on the devices of the M5 Series that have a descriptor. The status words are defined in [Status words](../hardware/status-words.md). Statements come from the hardware results and from the code in the tree. The project gives no ETAs.

## Devices

| Device | SoC | Chip id | Board id | Tier |
|---|---|---|---|---|
| [Mac17,8 (J716s)](devices/t6050-j716s.md) | T6050 (M5 Pro) | `0x6050` | `0x0c` | supported |
| [Mac17,10 (K116c)](devices/t6050-k116c.md) | T6050 (M5 Max) | `0x6050` | `0x06` | experimental |
| [T6051 on J716s (unverified)](devices/t6051-j716s.md) | T6051 (unknown) | `0x6051` | `0x0c` | experimental |

## Feature matrix

Each row is a hardware block or function. A footnote number follows the status when the page has something to add.

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| Descriptor tier | supported | experimental | experimental |

### Boot and initialisation

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| [Boot image at EL2](boot.md) | works [1] | experimental [2] | - |
| [UEFI firmware and Windows Setup](boot.md) | works [3] | experimental [4] | - |
| [Guest SMP](boot.md) | works [5] | experimental [6] | - [7] |
| [Boot menu and persistent settings](../boot/menu-and-settings.md) | experimental | experimental [8] | - |
| [Secure Boot trust set](../drivers/secure-boot.md) | experimental [9] | experimental [10] | - |

### Platform control

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| [Interrupt controller (virtual GICv3)](platform.md) | works [11] | experimental | - |
| [Memory frequency scaling](cpu-power.md) | experimental [12] | - [13] | - [14] |
| [Carveout protection through the device tree](platform.md) | experimental [15] | experimental [15] | - [14] |
| [Battery, charger and lid in Windows](drivers/power.md) | works [16] | - [17] | - |
| [Panel brightness from Windows](drivers/power.md) | experimental [18] | - | - |

### Coprocessor-backed blocks

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| [Display output (through the display coprocessor)](drivers/display.md) | works [19] | experimental [20] | - |
| [External displays](drivers/display-external.md) | experimental [21] | - [22] | - |
| [Built-in keyboard](drivers/input.md) | works [23] | experimental | - |
| [Built-in trackpad in Windows](drivers/input.md) | experimental [24] | experimental [25] | - |
| [Internal storage](drivers/storage.md) | experimental [26] | experimental | - |

### I/O

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| [USB-C ports](drivers/usb-c.md) | experimental [27] | - | - |
| [USB4 and Thunderbolt](drivers/usb-c.md) | experimental [28] | - | - |
| [Wi-Fi](drivers/wifi.md) | experimental | experimental | - |
| [Bluetooth](drivers/bluetooth.md) | experimental | experimental [29] | - |
| [GPU (Windows display driver and Direct3D)](drivers/gpu.md) | experimental [30] | - [31] | - |

### Debug and tooling

| Feature | Mac17,8 (J716s) | Mac17,10 (K116c) | T6051 on J716s (unverified) |
|---|---|---|---|
| [OBLink debug link over plain USB](../oblink/overview.md) | works [32] | - | - |

## Notes

1. [Hardware results, area "Boot image at EL2"](hardware-results.md#boot-image-at-el2). OpenBoot runs at EL2 on this machine, which has neither GXF nor SPTM. A 48 MiB image was sideloaded and started over the debug link.
2. Boots from the internal disk (one machine).
3. [Hardware results, area "Virtual GIC and guest interrupts"](hardware-results.md#virtual-gic-and-guest-interrupts). Windows PE reaches Setup.
4. Windows 11 was installed with the standard Setup and starts from the internal disk (one machine).
5. [Hardware results, area "Guest SMP"](hardware-results.md#guest-smp). All 16 guest CPUs start. This needs a build with EL2_GUEST_CPUS set to a value other than the default 1 (0 means every eligible core, N at most N); the default image starts one guest CPU.
6. Windows runs with 17 CPUs.
7. The start-mask stride is shared with the T6050 descriptor; no machine has run it.
8. The menu runs with keyboard and trackpad.
9. One run is recorded in the hardware results, area "Secure Boot".
10. Windows started with Secure Boot on and signed drivers.
11. [Hardware results, area "Virtual GIC and guest interrupts"](hardware-results.md#virtual-gic-and-guest-interrupts). The machine has no GIC; EL2 emulates one on top of the Apple interrupt controller.
12. Selected by the pmc-dvfs-voter quirk and only in images built with MEMDVFS=1.
13. The pmc-dvfs-voter quirk is not listed for this descriptor yet.
14. The quirk is not listed for this descriptor.
15. Selected by the mcc-adt-carveouts quirk.
16. [Hardware results, area "Battery, lid and brightness"](hardware-results.md#battery-lid-and-brightness). Needs an image built with SMC_TELEM=1 and a firmware from the same tree.
17. Not checked on this machine.
18. This tree has the boot image's half only (OB_PANEL_BRIGHTNESS=1). The Windows half is in a newer GPU driver that is not published, so the slider does not work with this tree alone.
19. [Hardware results, area "Display"](hardware-results.md#display). Zero-copy UEFI graphics output. It needs a build with DCP_ZC=1; the default image does not link it, and zc=0 at launch selects the converter fallback. Whether DCP_ZC_MODE120 (default 0) was set in the evidence run is not recorded. The guest's own GPU driver is a separate row.
20. The panel is 3472x2266. Without acceleration: the GPU driver of this tree does not support the 40-core GPU.
21. Studio Display XDR: two at 5120x2880 and 60 Hz, one at 3840x2160 and 120 Hz; a cable put back brings the picture back. 120 Hz was run with a newer GPU driver that is not in this tree. Needs an image built with OB_TB_DISPLAY=1 (not in the default release image). 5K at 120 Hz, 10 bits per channel, HDR and sleep are not done.
22. Needs the GPU driver, which does not support this machine yet.
23. [Hardware results, area "Built-in keyboard"](hardware-results.md#built-in-keyboard). Keyboard reports on raw EL2, and the keyboard types in Windows Setup.
24. Works in the boot menu and in the installed Windows. In Windows it must be switched on: the driver's default Collections value (0x1) is the keyboard only, 0x7 is everything. It needs firmware taken from the machine's own macOS.
25. This board sends its touch frames in another format (report 0x5a); the menu and the obhid driver read it on this board only. In Windows it needs Collections set to 0x7.
26. Read-only by default. Single measured runs are in the hardware results, area "Internal storage"; they only read. The installed Windows runs from this disk, but no separate test of the write path is published.
27. The obusbc driver has no published hardware result; USB devices work through passed-through xHCI nodes (basic, unstable).
28. Opt-in EL2 service and Windows drivers in the tree, not in the default release image. Display output works, and five cable replugs in a row came back. USB4 storage and power delivery are not verified.
29. The radio starts; pairing was not tested.
30. Direct3D 11 only. The largest and least finished driver stream; one conformance figure is in the hardware results, area "GPU".
31. The driver of this tree is written for the 20-core GPU of the M5 Pro. Do not install it on this machine.
32. [Hardware results, area "Debug link (OBLink)"](hardware-results.md#debug-link-oblink). Host ping, info and reading the hold log work; the throughput target is not met.
