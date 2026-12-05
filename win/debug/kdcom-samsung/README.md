# kdcom-samsung — UNTESTED SKELETON

kdcom-class kernel-debug serial transport for the Apple Samsung S5L-family
UART (`uart-1,samsung`) on T6050 / Apple M5. **Nothing here has been compiled
with a WDK, loaded, or run against hardware.** Treat every line as a design
sketch.

Register model (from analysis of the stock serial driver, PROVEN from its
code, awaiting read-only hardware confirmation):

| Offset | Register | Use |
|---|---|---|
| +0x18 | UFSTAT (32-bit) | TXFULL bit 9, RXFULL bit 8, RXCNT bits 3:0 |
| +0x20 | UTXH (32-bit) | TX byte, bits 7:0 |
| +0x24 | URXH (32-bit) | RX byte, bits 7:0 |

Base PA 0x505200000, window 0x4000, all accesses 32-bit. This is NOT a 16550
(no LSR at +0x05) and NOT a PL011 (UARTFR meanings differ at +0x18).

## Layout

- `kdcom_samsung.c` — register access core (`SamsungUartPutByte`,
  `SamsungUartGetByte`) plus transport-glue placeholders
  (`KdSamsungInitialize/SendBytes/ReceiveByte`). The glue is deliberately
  shape-only: sync the prototypes from the WDK `kdcom.h` of the target
  Windows build (`KD_TRANSPORT_INTERFACE` on recent releases, or the legacy
  serial contract) before attempting a build.
- `sources` — WDK build file (`TARGETTYPE=DYNLINK`). Build from an EWDK/WDK
  command prompt with `build -cZ` once the prototypes are pinned.
- `kdcom_samsung.inf` — placeholder package manifest only; it records the
  DBG2 subtype contract (see below) and attribution. A kdcom transport is
  staged by the boot environment, not by a normal PNP install.

## Firmware contract this pairs with

`uefi/OpenBootPkg` (built with `OPENBOOT_ACPI_DBG2=1`, off by default)
publishes a DBG2 table for the Samsung console: PortType 0x8000 (serial),
**PortSubtype 0xE501** (`OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART`,
OpenBoot-private OEM value, not Microsoft-allocated), GAS SystemMemory /
32-bit / DWORD at 0x505200000, device AddressSize 0x4000. See
`uefi/notes/serial-debug.md`.

## Transport selection — UNRESOLVED, do not decide here

How Windows picks this transport instead of the stock kdcom serial path is
an open design decision. Documented options:

1. **DBG2 OEM data** — firmware tags the transport in the DBG2 OEM data
   blob; needs a consumer that reads it (stock kdcom dispatch does not).
2. **Boot setting / BCD** — select the custom transport via boot
   configuration (debug transport override).
3. **kdcom.dll replacement** — ship this as the platform kdcom; simplest
   plumbing, widest blast radius, hardest to co-exist with other debug
   configurations.

Before any of these can be evaluated, the Microsoft DbgPort2 spec revision
(or WDK ARM64 kernel-debugger transport text) covering consumer-accepted
subtypes must be obtained first.

## Build instructions (after the skeleton stops being a skeleton)

Prereqs: Windows 11 WDK or EWDK for the target Windows ARM64 build; a
checked-out Windows source tree or the WDK kdcom sample for the interface
header.

```bat
:: EWDK / WDK command prompt
cd win\debug\kdcom-samsung
:: 1. Sync KD_TRANSPORT_INTERFACE (or legacy serial contract) prototypes
::    from %WDK%\...\kdcom.h into kdcom_samsung.c glue section.
:: 2. Adjust TARGETNAME if the selection mechanism wants a specific DLL name.
build -cZ
```

Expect compile errors on first attempt — the glue signatures are
placeholders. Do not sign, do not package, do not deploy.

## Licence

GPL-2.0-or-later (see the SPDX header in `kdcom_samsung.c`).
