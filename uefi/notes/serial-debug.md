# Serial / kernel-debug (Windows) for the Apple Samsung UART

Status: 2026-11-05. Firmware-side generator implemented and host-tested;
Windows-side code is an **untested skeleton**. No hardware was touched and no
NOR write was made.

Evidence base: static analysis of the macOS AppleSamsungSerial driver and the
device tree. Tags: PROVEN (established by that analysis), INFERRED, UNRESOLVED,
CONFLICT.

## 1. Register model (uart0, `uart-1,samsung`)

| Offset | Register | Access | Fields |
|---|---|---|---|
| +0x18 | UFSTAT | 32-bit read | RXCNT bits 3:0, RXFULL bit 8, TXCNT bits 7:4, TXFULL bit 9 |
| +0x20 | UTXH | 32-bit write | TX byte in bits 7:0 |
| +0x24 | URXH | 32-bit read | RX byte in bits 7:0 |

- PROVEN: every uart0 register access in the kext is 32-bit; the kext
  functions are `hwSendTxData`, `hwGetRxData` and `hwGetTxFIFOLevel`.
- PROVEN: the layout is **not** 16550 (no LSR at +0x05; that byte belongs to
  UCON at +0x04) and **not** PL011 (UARTFR bit meanings at +0x18 differ).
  Samsung/Exynos S5L-family UART (INFERRED, last bullet of observation).
- Window: 0x4000 bytes at CPU PA 0x505200000. ADT `reg` is arm-io-relative
  0x305200000 length 0x4000 (`openboot-adt-full.txt` L6177); the +0x200000000
  CPU offset is INFERRED (same convention as the other arm-io blocks).
- TX path: poll UFSTAT bit 9 (TXFULL) clear, then store the byte to UTXH.
  Awaiting a read-only hardware confirmation (observation).

## 2. DBG2 contract (firmware, implemented)

Published only when built with the explicit flag `OPENBOOT_ACPI_DBG2=1`
(`./uefi/build.sh`; DSC `DEFINE OPENBOOT_ACPI_DBG2 = FALSE` by default).
Without the flag no DBG2 table is emitted at all.

- PortType 0x8000 (serial), PortSubtype **0xE501**
  (`OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART`). 0xE501 is assigned by OpenBoot
  in the private/experimental range; it is not a Microsoft-allocated subtype
  and must not be claimed as one. 16550 (0x0000/0x0012), PL011 (0x0003) and
  SAM5250 are deliberately never emitted.
- GAS: AddressSpaceId SystemMemory (0), RegisterBitWidth 32,
  RegisterBitOffset 0, AccessSize DWORD (3), Address = UartBase from
  `OPENBOOT_SERIAL_EXTENSION` (0x505200000 for uart0).
- DBG2 device AddressSize 0x4000; one GAS; zero-length namespace string (the
  exact ACPI device name/_HID/_CRS are UNRESOLVED, observation, so none is
  invented); no OEM data.
- Generator: `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiDbg2.c`. It is
  fail-closed: it publishes only when the handoff serial extension exists and
  `Flags == OPENBOOT_SERIAL_SAMSUNG`; a dockchannel console produces no DBG2.
- Host tests: `uefi/test.sh` compiles `test_acpi` twice — without the flag it
  asserts DBG2 absence; with `-DOPENBOOT_ACPI_DBG2` it asserts the subtype,
  GAS fields, AddressSize, table checksum, and the dockchannel negative case.

## 3. Serial console discriminator (stage-1 producer)

`openboot/src/edk2_handoff.c` `produce_serial` selects the console from the
ADT: if `/chosen` `stdout-path` contains the substring `dockchannel-uart`,
`OPENBOOT_SERIAL_EXTENSION` describes `arm-io/dockchannel-uart` with
`Flags = OPENBOOT_SERIAL_DOCKCHANNEL`; otherwise it describes `arm-io/uart0`
(Samsung, `Flags = OPENBOOT_SERIAL_SAMSUNG`). Fixed an off-by-one in the
substring scan (`index + 16 < length` skipped a property exactly equal to the
needle; now `<=`), no test changes were needed.

## 4. debug-console CONFLICT and how to close it

- CONFLICT (observation): the ADT names the Samsung uart0 as the
  debug-console (`arm-io/uart0/debug-console`, `openboot-adt-full.txt`
  L6186), while the iBoot write path is cited from `boot-iboot` §19 via
  AppleSamsungSerial §13.2 as dockchannel — the ADT line for
  `arm-io/dockchannel-uart` (L6189) shows only the node, not the writer.
- Proposed resolution: keep the read-only `/chosen stdout-path`
  discriminator above — it names the console the firmware was actually
  configured to write to, which is what a kernel-debug transport must match.
  This does not silently decide the conflict; it defers to the one live ADT
  fact that both sides agree expresses the configured console.

### Hardware procedure (read-only, no writes)

1. Boot the target on a debug rig and capture the raw ADT used by
   stage 1 (the same blob `edk2_handoff_build` consumes).
2. Print the `/chosen` node property list and record the exact bytes of
   `stdout-path` (path string, including any `:` options suffix).
3. Report: does `stdout-path` reference `uart0` or `dockchannel-uart`?
4. If `stdout-path` is absent, capture whether iBoot output appears on the
   Samsung uart0 pins or on the dockchannel path, and record that instead.
5. Optional confirmation of the register model: read-only MMIO read of
   UFSTAT (0x505200000 + 0x18) while idle and while the console is spewing;
   bit 9 must be set when the TX FIFO is full and RXCNT must advance on
   received bytes. No writes; do not store to UTXH outside a TX-full poll.

With (3)/(4) the discriminator is confirmed or adjusted; until then the
Samsung/dockchannel choice follows `stdout-path` and DBG2 is emitted for the
Samsung side only.

## 5. Windows-side status

- `win/debug/kdcom-samsung/` is an **untested skeleton**: `kdcom_samsung.c` with
  the UFSTAT/UTXH/URXH polling core (TXFULL bit 9, 32-bit accesses),
  placeholder `sources` (WDK `build -cZ`) and a placeholder `.inf`. Nothing
  was compiled with a WDK; the transport prototypes must be synced from the
  kdcom.h of the target Windows build before it can build.
- Selection mechanism is UNRESOLVED by design (observation). Documented options,
  decision left to the Windows-side maintainer:
  1. **DBG2 OEM data**: carry a transport tag in the DBG2 device OEM data
     blob; requires a consumer that reads it (not standard kdcom dispatch).
  2. **Boot setting / BCD**: select the custom transport at boot
     configuration time (kdcom replacement or KD transport override).
  3. **kdcom.dll replacement**: ship the Samsung transport as the platform
     kdcom; simplest plumbing, widest blast radius.
- Open Windows-side items: kdcom-class dispatch for non-standard subtypes
  (Microsoft DbgPort2 spec revision / WDK transport text not in observation, §14.7
  item 1), exact `KD_TRANSPORT_INTERFACE` prototypes, IRQ-driven vs polled
  receive (handoff carries UartIrq; the skeleton polls only), baud/clock
  setup (no UART clock source is characterized yet).


## MEASURED /chosen (2026-11-05, live ADT via m1n1 proxy)

`/chosen` has **no `stdout-path` property** (full property dump captured;
grep for stdout-path: 0 hits). The debug-console CONFLICT therefore resolves
to the ADT evidence: `arm-io/uart0/debug-console` names the Samsung uart0.
The producer discriminator (substring "dockchannel-uart" -> dockchannel,
else Samsung) selects **Samsung uart0** in this configuration, which matches
the ADT. iBoot's actual write path remains a boot-log observation item, not
an ADT property.
