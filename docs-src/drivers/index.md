+++
title = "Drivers"
summary = "The driver architecture, how drivers are built and test-signed, and the status of each driver stream with the devices it has been verified on."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Windows on Arm has no drivers for most Apple silicon hardware, so the project
writes them. This section has one page per driver: what it does, how it is built
and where its results are. Start with the table under [Streams](#streams).

OpenBoot hands most of a machine's hardware to the guest operating system
instead of emulating it. The guest needs drivers for that hardware, and
Windows on Arm has none for Apple silicon. The
upper half of each driver is generic: it binds by ACPI or PCI id and reads its
device through the firmware's tables. The lower half, the hardware it reaches,
the firmware it needs and the values that apply, belongs to a hardware
generation. This section therefore has two kinds of page per stream: a thin
generic page here (what the driver is to the operating system: binding,
layering, registry values, build, host tests) and one page per generation that
has a descriptor (the hardware reality and the results), linked from the
"Generations" table at the end of each generic page.

**Every driver on these pages is experimental.** None is released, none
is signed for general use, and the only hardware results the project
publishes are on the [hardware results](../m5/hardware-results.md) page (how a
run is made: [Hardware runs](../testing/hw-run-standard.md)), not here. A page says "no published hardware
result" when there is none; that is not a statement that the driver works
or fails. The per-device view of the same information is the status page of
each generation, reached from [Supported hardware](../hardware/index.md).

## Streams

| Page | Hardware | Code |
|---|---|---|
| [Input](input.md) | built-in keyboard and trackpad | `obhid`, driver repository |
| [Storage](storage.md) | internal NVMe disk | `obansn`, driver repository; UEFI drivers under `uefi/OpenBootPkg/Drivers` |
| [USB-C](usb-c.md) | USB-C port glue | `obusbc`, `obtb`, `obatc`, driver repository |
| [Wi-Fi](wifi.md) | built-in wireless function | `obwlan`, driver repository |
| [Bluetooth](bluetooth.md) | built-in Bluetooth function | `obbt`, driver repository |
| [GPU](gpu.md) | Apple GPU | `win/gpu/agxkmd`, `win/gpu/agxumd` |
| [Display](display.md) | panel output | firmware framebuffer, `win/gpu/agxkmd/dod` |
| [External displays](display-external.md) | displays behind USB-C and Thunderbolt | `openboot/src/dcpx`, `win/gpu/agxkmd/wddm/agx_wext.c`, `obtb` |
| [Battery, lid and brightness](power.md) | battery, charger, lid, panel brightness | no driver of our own: ACPI tables in `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe` |
| [Secure Boot](secure-boot.md) | firmware trust set | `uefi/OpenBootPkg/Drivers/OpenBootSecureBootDxe` |

USB4 and Thunderbolt: experimental. An opt-in EL2 service and the drivers `obtb` and `obatc` (driver repository) exist, outside the default release image. Display output and the return of a pulled cable have been seen on hardware. See [USB-C](usb-c.md).

## Per-device values

No Windows driver reads a device descriptor. The descriptor table in
`devices/` is linked into the boot image only; its consumers are the CPU
start code (`smp.c`), the layout code (`ob_layout.c`), the CPU frequency
code (`cpuspeed.c`), the identification code (`devident.c`) and the
analysis code (`devanalyze.c`). The Windows
side gets its per-device information from the firmware's ACPI tables, from
PCI ids and from constants in the driver source. Those constants, such as
the hardware ids a driver binds to and the layout of a register block,
were taken from the machine the drivers were first written against; each
generation page says which values apply to it. Moving them under the
descriptors, so that a new device needs no driver edit, is open work (see
[Help wanted](../developers/help-wanted.md)).

## How the pieces fit

The Windows drivers other than the graphics driver are in their own repository,
[openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers). Code that a driver
shares with the boot object or the firmware stays here in `shared/`, and the driver
repository pins a commit of this one.

A Windows driver here is usually the second half of a pair. The EL2 layer
(see [Architecture](../architecture/overview.md)) hides or reshapes the
real device, and the firmware's ACPI tables describe the result to
Windows with a hardware ID such as `ACPI\OBHD0001` or `ACPI\OBNV0001`
(the IDs `ACPI\OBUC0001` and `ACPI\OBUC0002` of the USB-C driver have no
table in this tree that publishes them).
The driver's INF binds to that ID. The table generator is
`uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe`. Two streams (Wi-Fi and
Bluetooth) bind to PCI IDs instead, because EL2 passes the function through
as a PCI device.

Most drivers keep their logic in a `core/` directory of freestanding C
that touches hardware only through a small table of function pointers, and
a thin Windows layer in `kmdf/` (or `wddm/`, `storport/`) that supplies
those functions. The core is compiled for the host by the test
directories `tests/<driver>_host`, with fake devices, so the logic runs
on Linux without Windows. Host tests do not prove anything about hardware.

## Build, sign and load

The repository documents one path, the test-signed contributor path, and
nothing else. It produces drivers for a machine that has been told to trust
a certificate you generated yourself; the result is not for distribution.

1. **Get a Windows build environment.** Most scripts assume the Enterprise
   WDK (EWDK) for ARM64 at a fixed location on a Windows machine that the
   Linux host reaches over SSH. The default host name and location are set
   in each script under `tools/win/` and can be overridden with an
   environment variable named in the script. `tools/win/fetch-wdk26100.sh`
   fetches the NuGet WDK and SDK packages that the graphics driver needs, with
   pinned versions and checksums. The driver repository has its own build script
   and a continuous integration build.
2. **Run the script.** `tools/win/build-agxkmd.sh` copies the
   sources to the Windows machine, runs the build there (compiler,
   linker, INF check, catalogue) and fetches the result.
3. **Signature.** A self-signed code-signing certificate is generated for
   the build, and the driver and catalogue are signed with it. The
   certificate is never in the repository. A catalogue made this way is
   accepted only by a Windows that trusts that certificate and permits
   test-signed code.
4. **Allow test-signed code.** `tools/win/bcd-testsigning.sh` turns the test
   signing option on in the boot configuration store of a Windows
   Setup medium, from Linux. For an installed Windows the repository does
   not provide a step; use the Windows documentation.
5. **Install.** The repository does not give an install command. Windows
   installs a driver package by matching the INF's hardware ID against the
   device, so a package for a device that OpenBoot's firmware does not
   expose does nothing.

The signed Secure Boot path (drivers trusted without test mode) is
described only in outline on the [Secure Boot](secure-boot.md) page.

## What is not documented

The build scripts under `tools/win/` and the per-driver `build.cmd`,
`mktestcert.ps1` and `sign.ps1` are in the tree, but some carry
assumptions of the original build machine (host name, EWDK path, output
directory), and wrappers that drive a build on a private virtual machine
are not part of the public tree. Where a stream has a `build.cmd`, run that
in your own EWDK environment. The pages describe what the scripts do; they
were not re-run for the documentation.

## Not covered

Vendor firmware is never part of the repository. Where a driver needs
firmware (the trackpad, Bluetooth), the page names the file the driver
expects and states that you supply it from your own machine.
