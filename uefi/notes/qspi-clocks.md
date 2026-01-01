# QSPI clocks: nclk and NOR SPI clock on T6050 (Mac17,8)

Status of the two frequencies that gate `OPENBOOT_NVSTORE_CLOCK_CONFIGURED`.
Evidence is static only (no hardware access, no writes); levels follow the
convention PROVEN / INFERRED / UNRESOLVED.

## Decoded ADT arrays (Python parse of the full ADT dump)

`clock-frequencies` (arm-io, line 1598) and `clock-frequencies-nclk`
(line 1619) are parallel u32 arrays, 267 entries each.

- `clock-frequencies[i]` is a frequency in Hz (values are nominal Apple
  frequencies with the usual small offset, e.g. `0x016e3600` = 24,000,000).
- `clock-frequencies-nclk[i]` is a name marker, not Hz. Disassembly of
  `AppleARMIO::getIODeviceClocks` in the local
  AppleARMPlatform slice proves the semantics: for each index it stores
  `clock-frequencies[i]` as the entry value and, from the nclk array,
  marker 1 -> name "pclk", 2 -> name "nclk", 3 -> name "sclk"
  (the names are string literals in the kext; unknown markers hit the
  "incompatible iBoot and AppleARMIO" log path).

Nonzero markers (index: value):

| index | id (base 0x100) | marker | name  | clock-frequencies[i] |
|-------|-----------------|--------|-------|----------------------|
| 36    | 0x124           | 2      | nclk  | 47,972,352 (~48 MHz) |
| 37    | 0x125           | 2      | nclk  | 47,972,352           |
| 42    | 0x12a           | 1      | pclk  | 47,972,352           |
| 52    | 0x134           | 2      | nclk  | 288,000,000          |
| 53    | 0x135           | 2      | nclk  | 288,000,000          |
| 184   | 0x1b8 (qspi)    | 2      | nclk  | **405,000,000**      |
| 192   | 0x1c0           | 1      | pclk  | 120,000,000          |
| 193-198 | 0x1c1-0x1c6 (SPI family; spi2=0x1c3, spi4=0x1c5) | 2 | nclk | 24,000,000 |
| 201   | 0x1c9 (uart0)   | 1      | pclk  | 24,000,000           |

No `sclk` (3) markers exist on this SoC.

## nclk lookup chain (PROVEN mechanism, INFERRED base)

Disassembly of the chain
`AppleARMIODevice::getClockFrequency(char*)` (0x8c92c18) ->
`AppleARMIO::getClockFrequency(char*)` (0x8c92170) ->
`AppleARMIO::getClockFrequency(OSSymbol*, ids, count)` (0x8c9220c) and of
`getIODeviceClocks` gives, for a device clock-id:

```
index = clock_id - this->clock_base(+0xd4)   // unsigned; borrow -> skip
accept only if index < entry_count(+0xd0)    // len(clock-frequencies)/4
entry value = clock-frequencies[index]       // returned as the Hz
entry name  = nclk/pclk/sclk per nclk-marker[index]
first id in the device clock-ids list whose entry name matches the
requested name wins; a total miss falls back to a static GOT table
(unresolvable statically, see open questions).
```

The base (this+0xd4) is stored by `getIODeviceClocks` from its caller's
param_3 (vtable slot +0x920 on AppleARMIO). That caller could not be located
statically: the kext uses boot-time fixups, so no vtable contains a
followable pointer, and no direct `bl` to 0x8c92360 exists. `AppleARMIO::start`
(0x8c919f8) only zeroes +0xd4 and calls its own slot +0x7c0.

Base selection is therefore constrained, not proven:

- index 440 - B must be < 267 -> B in [174, 440].
- The qspi driver requests "nclk" with clock-id 0x1b8=440 and must land on a
  marker-2 entry -> B in {256, 387, 388, 403, 404, 242..247}.
- `validSPIConfig` requires 2 * nclkPeriod <= cfg clock <= 256 * nclkPeriod
  with the spinor cfg clock = 25 (see below) -> nclk >= ~83.4 MHz, which
  kills 242..247 (24 MHz), 403/404 (47.97 MHz).
- B = 0x100 (256) is the only base under which every named cluster maps onto
  a real device family: qspi 0x1b8 -> 405 MHz nclk, the SPI family
  0x1c0-0x1c6 (pclk 120 MHz head, nclk 24 MHz per instance, including the
  present spi2/spi4), uart0 0x1c9. Under B = 0x184 (388) only qspi (-> idx 52,
  288 MHz) and uart (-> idx 53) hit named entries and the whole 0x1c1-0x1c6
  SPI cluster names nothing.
- With B = 0x100, uart's "nclk" query (PROVEN string) misses its pclk entry
  and lands in the static fallback table, consistent with m1n1 hard-coding
  24 MHz for the same UART.

**nclk = clock-frequencies[0x1b8 - 0x100 = 184] = 0x1823CF40 =
405,000,000 Hz [INFERRED; mechanism PROVEN, base single consistent
hypothesis 0x100, runner-up 0x184 -> 288 MHz].**

## NOR SPI clock

the vendor SPI driver copies the 32-byte spinor `reg` property verbatim
into the device config (word0 -> +0xa0 ... word3 -> +0xb8);
the SPI controller code hands
`device+0xa0` to the controller `setSPIConfig`, and
`AppleQSPIMCController::setSPIConfig` writes:

```
C+0x64 = ceil(cfg.clock(+4) / this->periodNs) - 1
```

where `this->periodNs = ceil(1e9 / cclkHz)` and cclkHz is the "nclk" value
from the lookup above (`<name>.cclk` boot arg overrides). Since cfg.clock is
compared in `validSPIConfig` against `2*periodNs .. 256*periodNs`, cfg.clock
is a **period in nanoseconds**, not Hz. spinor `reg` word0 = 0x1900000000,
so cfg+4 (word0 byte 4) = 0x19 = **25**.

- NOR SPI clock target period = **25 ns (= 40 MHz requested)**
  [field source PROVEN by verbatim copy; ns semantics INFERRED from the
  unit analysis of validSPIConfig/setSPIConfig; same field reads 83 for
  spi4/dp855 and 244 for spi2/mesa].
- Divider with the primary nclk: nclkPeriod = ceil(1e9/405e6) = 3,
  C+0x64 = ceil(25/3) - 1 = **8** -> SCLK = 405 MHz / 9 = **45 MHz**.
  With the runner-up 288 MHz: C+0x64 = 6 -> 41.14 MHz [both INFERRED].

## Runtime path implemented

- `openboot/src/edk2_handoff.c`: `edk2_nvstore_clocks_from_adt()` mirrors the
  driver loop (first clock-id with `id - 0x100` in range and marker == 2),
  reads the spinor reg byte 4, and applies the shared
  `OpenBootNvStoreClocksValid()` check (the validSPIConfig range rule plus
  `SpiClockHz == 1e9 / SpiClockPeriodNs`). Only on success does
  `produce_nvstore()` fill `NclkHz` / `SpiClockPeriodNs` / `SpiClockHz`
  (appended at the end of `OPENBOOT_NVSTORE_EXTENSION`) and set
  `OPENBOOT_NVSTORE_CLOCK_CONFIGURED`. Any missing property, wrong marker,
  or range violation leaves the fields zero and the flag unset; the handoff
  itself still succeeds.
- `OpenBootQspiLib.c`: when `CLOCK_CONFIGURED` is set, `OpenBootQspiInitialize`
  re-validates the fields and programs C+0x64 = ceil(period/nclkPeriod) - 1
  (the AppleQSPIMC setSPIConfig formula). Inconsistent fields fail
  initialization outright (fail closed). Without the flag the divider is
  never touched and writes still return `EFI_WRITE_PROTECTED`.
- `HandoffValidate.c`: rejects a handoff whose `CLOCK_CONFIGURED` state
  disagrees with the clock fields.
- Host tests: `uefi/tests/test_qspi_clock.c` (added at the end of
  `uefi/test.sh`) covers the observation golden values (405 MHz/25 ns/40 MHz,
  divider 8), the 288 MHz runner-up (divider 6), clock-id -> marker mapping,
  every missing-property case (flag stays unset, writes stay
  `EFI_WRITE_PROTECTED`), and the range checks; `test_handoff_producer.c`
  asserts the same values against the real runtime ADT;
  `test_nvstore.c` checks the divider 8 lands on the mock C+0x64.

## Open questions

1. **Hardware confirmation of C+0x64** after the clock gate is on (C is ADT
   reg 1, 0x505118800, so C+0x64 = 0x505118864 and C+0x38 = 0x505118838): read
   C+0x38 (FIFO depths) and the divider register value written by macOS on
   a reference Mac, if a read-only kext patch or dump is ever permitted.
   This would settle 45 MHz (base 0x100) vs 41.14 MHz (base 0x184).
2. **The static fallback nclk** (a GOT global in the kext, cell raw
   0x0010000005944450) is a boot-time-relocated pointer that does not decode
   statically; it is what uart sees under base 0x100 and what spi2/spi4
   children would see if their named lookup missed.
3. **periodNs rounding**: `ceil(1e9/cclkHz)` is derived from firmware analysis of the
   pseudocode; floor vs ceil changes borderline validity (e.g. dp855's 83 ns
   against a 24 MHz nclk: 2*42 = 84 > 83 rejects under ceil, accepts under
   floor). OpenBoot uses ceil exactly as decoded.
4. **cfg.clock semantics** (ns period) is inferred from the unit analysis;
   nobody has observed the register-side SCLK on hardware.
5. Whether macOS's AppleQSPIMCController actually started on the reference
   snapshot (`!registered, !matched` in ioreg-service.txt) is UNRESOLVED; if
   it never ran there, the 45 MHz figure is unchecked against the OS driver.


## MEASURED QSPI controller state (2026-11-05, m1n1 proxy, read-only)

CORRECTION (2026-11-07): these reads were taken at 0x505118000 + offset. By the ADT (`arm-io/qspi` reg 0
0x305118000, reg 1 0x305118800) and by the code (`c_base` = reg 1 in `nor_flash.c` and `OpenBootQspiLib`) the
block at 0x505118000 is **P**, and **C** is 0x505118800. So the values below are P+0x64, P+0x14, P+0x30 and
P+0x3c, not the C registers. The C divider (C+0x64 = 0x505118864) and C+0x38 have **not** been measured; the
"divider = 0, never programmed" conclusion is not supported by this read, and no value is known for the
`div=` before value that `nvram` prints. The 45 MHz / divider-8 prediction stays unconfirmed: the first run
that programs C+0x64 must read it back.

Block at 0x505118000 (= P) under m1n1 (no macOS driver ran):
- P+0x64 = 0x0 (not the divider, which is C+0x64).
- P+0x14 = 0x10000003, P+0x30 = 0x10230, P+0x3c = 0x20000 (recorded).
