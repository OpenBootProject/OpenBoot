+++
title = "Hardware results"
summary = "What has been observed on real hardware (MacBook Pro with M5 Pro and with M5 Max), by area, with the result words used and the raw logs left out."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++

A summary of what has been verified on real hardware. Unless a section says otherwise, the machine is a
MacBook Pro with M5 Pro (Mac17,8, T6050). The results of the MacBook Pro with M5 Max are in
[their own section](#macbook-pro-m5-max).
Results are listed by area. "Pass" means the behaviour was observed on the device; "open" means it was
seen but not explained. Raw logs are not part of this repository.

How the image was loaded differs between areas, and this summary records it only where the result
itself depends on it:

| Area | How the image was loaded |
|---|---|
| Debug link (OBLink) | The first two rows use the plain-USB link ([OBLink](../oblink/overview.md)); the third row is a 48 MiB image sideloaded and started over that link alone, with no m1n1 proxy. How the image that was running when the link came up got onto the machine is not recorded here. |
| Boot image at EL2 | As for the debug link rows it cites. |
| Battery, lid and brightness; External display at 120 Hz; MacBook Pro M5 Max | The image was installed on the internal disk as the machine's boot object (2026-12-26). |
| All other areas | Not recorded in this summary. The load path of those runs is unknown here; do not infer it from the debug link rows. |

The debug host is a computer on the other end of the USB cable; the summary does not record which
kind. The normal boot path is described in [Boot flow](../boot/overview.md).

Note: the earlier debug channel over Apple's native KIS port was removed (its code is no longer in the tree). Its results are
at the end of this page for history. The current debug link is OBLink ([overview](../oblink/overview.md)).

Where a row names a "development build", the short hash identifies the image in the project's
development history; it is given so that two results can be told apart, not as a commit of this
repository.

Hardware-facing code is validated on the device first. Host-side tests (`tests/`) are written afterwards
from the captured behaviour, so a passing host test does not by itself prove a hardware behaviour.

## Debug link (OBLink)

| Item | Result |
|---|---|
| Over a plain USB connection (no vendor-defined messages): host `ping`, `info` and reading the hold log work | Pass |
| Pushing a 32 MiB image runs at about 9.6 MB/s; the design target of 20 MB/s is not met (the figure is also recorded in `tools/oblink/PROTOCOL.md`) | Measured |
| A 48 MiB image is sideloaded and started over OBLink alone, with no m1n1 proxy and no vendor-defined messages | Pass |

## Boot image at EL2

| Item | Result |
|---|---|
| The M5 Pro has neither GXF nor SPTM at the point OpenBoot starts (`supports_gxf 0`, `sptm_boot 0`) | Observed |
| OpenBoot runs at EL2 and starts a guest at EL1 under it: Windows PE reaches Setup (see "Virtual GIC and guest interrupts") | Pass |
| A 48 MiB development image is sideloaded and started over OBLink alone | Pass |

## Built-in keyboard

| Item | Result |
|---|---|
| Internal keyboard works on raw EL2: keyboard reports, DockChannel desync counter 0 | Pass |
| Keyboard types in Windows Setup | Pass |
| The input core sleeps in `wfi` when idle | Pass (second run; the first run failed and was fixed) |

## Built-in trackpad

| Item | Result |
|---|---|
| Internal trackpad works on raw EL2: touch reports and pointer events with dx/dy, DockChannel desync counter 0 | Pass |
| The trackpad works in the boot menu and moves the pointer in the installed Windows (2026-12-26) | Pass |
| Gestures and palm rejection in Windows | Not recorded |

The trackpad needs its firmware. The firmware is never shipped here; the
build takes it from the machine's own macOS installation; `MTFW_NONE=1` builds an image without the
trackpad (see the top-level README). The Windows driver's
registry value `Collections` = 7 switches on everything. Up to obhid 0.1.2 the INF set 1, the keyboard
only, on each install and update, so the trackpad was off until the value was set.

## Virtual GIC and guest interrupts

The M5 Pro has no GIC; Windows expects one. EL2 emulates a GICv3 on top of the Apple interrupt controller.

| Item | Result |
|---|---|
| EL1 probes (`el1probe`, `ichprobe`): hypervisor control registers and list registers behave as needed | Pass |
| Windows discovers the emulated GIC distributor and redistributors; walk of the per-CPU redistributors matches | Pass |
| Redistributor configuration including byte priorities, first local ICC register access, no rejected accesses | Pass |
| 30 minute Windows PE soak on the final virtual GIC (2026-11-09, development build `8abebcb`) | Pass |
| Windows PE reaches Setup with the xHCI IOVA reuse fix in place | Pass |

The history behind the redistributor register layout (the `GICR_TYPER` affinity packing and the MADT
shape) is recorded in `uefi/notes/vgic.md`.

## Display

| Item | Result |
|---|---|
| UEFI GOP in BGRX8888: BasicDisplay maps the shadow buffer, scanout CRC equals shadow CRC on Setup | Pass |
| Zero-copy GOP through the display coprocessor: swap committed in 1347 ms (2026-11-09, development build `2fc2152`), scanout equals the buffer Windows draws into, installer visible, colours normal | Pass |
| Fallback converter path (`zc=0`) | Pass |
| An intermittent SError right after ExitBootServices on some early images | Open |

The zero-copy path is not in the default build: it needs `DCP_ZC=1` at build time (`zc=0` at launch
selects the fallback converter). The value of `DCP_ZC_MODE120` (default 0) used in each run is not
recorded in this summary.

## Guest SMP

| Item | Result |
|---|---|
| Windows on one vCPU, regression of the earlier items | Pass |
| Guest vCPU count raised in stages; later runs bring up all 16 guest CPUs | Pass |

The build flag is `EL2_GUEST_CPUS`. Its default is 1 (one vCPU); 0 means every eligible core, and N
means at most N. The default build therefore does not run the 16-CPU case.

## Internal storage

The Windows storage driver (`obans`) in its native mode, where Windows drives the internal NVMe
controller itself. Runs of 2026-11-17 and 2026-11-18 in Windows PE, read only, last run on
development build `a8fd41d3`:

| Item | Result |
|---|---|
| The driver starts in Windows PE and reads the internal disk; nothing is written | Pass |
| The same data read by EL2 and through the driver: CRC32 of 1 MiB at offset 0 and at 700 GiB equal | Pass |
| Sequential read of 1 GiB: 2600 MB/s | Measured |
| 4 KiB random reads, queue depth 1: 18,498 IOPS, average 53 us, 99th percentile 90 us | Measured |
| 4 KiB random reads, queue depth 32: 87,119 IOPS with one thread, 130,800 with four | Measured |
| The installed Windows starts from the internal disk with `obans` as its boot-start storage driver (2026-11-16, the Secure Boot run below) | Pass |
| Stop and reset paths of the driver, a crash dump, any write through the driver | Not run |

The status stays experimental: these are single runs, and the write path has no published result.

## Secure Boot

One run on 2026-11-16 (development build `a11f61c6`, firmware build `898133c7`), with the project's
own Secure Boot keys enrolled and a Windows code-integrity policy that trusts the project's own
driver-signing certificate:

| Item | Result |
|---|---|
| The firmware reports Secure Boot on and deployed mode (`SecureBoot=1`, `SetupMode=0`, `DeployedMode=1`); the Windows boot manager is verified against `db` and started | Pass |
| The installed Windows reaches the desktop with test signing off (no "Test Mode" watermark) | Pass |
| The storage (boot-start), input and Bluetooth drivers, signed with the project's own key, load | Pass |
| A driver signed by a certificate the policy does not list is refused by code integrity | Pass |

The status stays experimental: this is one run, and the enrolment steps are not published.

## GPU

The Windows GPU driver (kernel-mode WDDM driver and Direct3D 11 user-mode driver) on the installed
Windows, driver package 199, 2026-11-28. Direct3D 11 only; Direct3D 12 is not provided.

| Item | Result |
|---|---|
| Wine's Direct3D 11 conformance tests, built as a separate test binary: 108 pass, 55 fail, 2 crash, of 165 | Measured |

The status is experimental: the driver is under active development and the figures change from
package to package.

## Battery, lid and brightness

M5 Pro, installed Windows, 2026-12-26, development build `1f90c984`:

| Item | Result |
|---|---|
| Windows shows the battery percentage | Pass |
| Windows notices the charger being connected and removed | Pass |
| Windows notices the lid closing and opening | Pass |
| Panel brightness set to 10, 50 and 100 percent from Windows, with a newer GPU driver that is not in this tree | Pass |
| Capacity in mWh compared with another source | Not run |
| Sleep on lid close or low battery | Not run |

## External display at 120 Hz

M5 Pro, one Studio Display XDR, 2026-12-26, development build `1f90c984`, with a newer GPU driver that is
not in this tree:

| Item | Result |
|---|---|
| 3840x2160 at 120 Hz: 118 to 120 images a second | Measured |
| Five cable replugs in a row; the picture came back in 4 to 8 seconds each time (`obtb` 1.2.25.0) | Pass |
| A refused eject is asked for again (`obtb` 1.2.26.0) | Installed, not tried with a cable |
| 5120x2880 at 120 Hz | Not built |

## MacBook Pro M5 Max

One machine (Mac17,10, K116c, 64 GB), 2026-12-26, development build `e45e80d2`:

| Item | Result |
|---|---|
| OpenBoot starts from the internal disk and shows its menu | Pass |
| Keyboard and trackpad in the menu; in Windows both devices start (`Collections` = 7) | Pass |
| Windows 11 installed to the internal disk with the standard Windows Setup, and started from it | Pass |
| Windows runs with 17 CPUs | Pass |
| Secure Boot on, test signing off, with drivers signed by the project's own key | Pass |
| Wi-Fi connects | Pass |
| Bluetooth: the radio starts | Pass |
| Bluetooth pairing | Not run |
| Graphics acceleration, external displays | Not in this tree for this machine |

## Reading the older run logs

Earlier revisions of this file were a run-by-run lab log. They are not published because they depend on
private captures; the conclusions are carried by the tables above and by the design notes in `uefi/notes/`.

## Removed debug channel (native KIS port)

| Item | Result |
|---|---|
| Channels appear on the host (`/dev/cu.kis-*-ch-0`, `ch-1`) and echo both ways | Pass |
| Console from the first boot line on ch-0 (63 lines in order; a 10 minute run with no host KIS errors) | Pass |
| lldb attaches over ch-1 (GDB remote protocol): registers, memory reads, `monitor` commands (21 of 21 answered) | Pass |
| Only DRAM is readable through lldb; reads at address 0x8 and in the debug region fail with an error and the machine stays up | By design |
| Console backlog larger than 4 KiB (a 807 KB log) arrives complete after the push-frame fix | Pass |
| Host to device throughput is about 40 B/s; a faster path (the RSM/RPM family) is not implemented | Open |

These results are of the removed KIS channel; the section is kept for history.
