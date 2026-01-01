# RTC epoch on T6050 (Apple M5): confirmed chain, hypotheses, hardware procedure

Date: 2026-11-05. a development stream.
Sources: static analysis of the macOS SMC and SPMI PMU drivers. Proof tags are
PROVEN / INFERRED / UNRESOLVED.

## What is confirmed (PROVEN)

1. **SMC carries no date.** The vendor SMC driver's set-time callback writes CLKT as
   `(local offset + platform seconds) % 86400` and a fixed 8-byte CLKH
   (`0x708000011940`). No date is ever read in the SMC time path; the write is
   reachable only from the PM TimeZone setting. EpochSeconds cannot come from
   SMC keys. (SMC driver; CLKT = seconds-of-day only.)
2. **PMU RTC formula.** `AppleDialogSPMIPMURTC::getUTCTimeOfDay`:
   UTC seconds = `(upcount + clock offset) >> 15`, i.e.
   32768 Hz ticks. Implemented 1:1 in `OpenBootPMURtcLib`.
3. **Register layout on this machine** (raw-EL2 ADT, spmi-abbeyL1, the only
   `is-primary` PMU, hw-name `abbey`, SID 0x0e):
   - `info-rtc` = 0x2002 — upcount, 6 bytes, 47-bit, 32768 Hz;
   - `info-clock_offset` = {0x2100, count 6} — signed 6-byte offset;
   - `info-leg_scrpad` = 0xf800; alarm registers 0x2000/0x2008/0x200e.
4. **Read retry pattern.** `_readRTCUpcountTicks`: up to 4 outer attempts,
   each polls the RTC helper up to 0x29 times with 1 ms steps, then a 20 ms
   settle, then up to 0x15 direct reads with 1 ms steps; failure returns 0
   ticks (a value the epoch validator must reject via plausibility).
5. **Offset write shape** (for a future setter, NOT implemented):
   `setUTCTimeOfDay` computes `_setClockOffsetTicks(this, ((target_ns << 15) /
   1e9 + target_s * 0x8000) - upcount)`, written as 6 bytes at 0x2100. Flag
   `this+0x108` (`pmu-rtc-offset-readonly` / `rtc-offset-readonly` boot-arg)
   is read in `handleStart`; write-open is the default absent a boot-arg.
6. **SMC key transport layout** (for reference only): 8-byte request word —
   byte0 cmd (0x10 READ / 0x11 WRITE / 0x12 KEY_FROM_INDEX / 0x13 KEY_INFO),
   byte1 tag<<4|sub, byte2 size (1..0x78), bits 63:32 = key big-endian;
   reply byte0 = result (0 ok). START_EP 0x20 is verified on hardware; the identity
   "SMC key endpoint == RTBuddy endpoint 0x20" is INFERRED (no SMC driver code
   sets the endpoint id; the +0x88 writer is unfound).
7. **Hazard (observed on hardware).** Never map `0x28c600000` (SMC ASC control:
   hangs). Mailbox words core+0x8800/0x8808 fall in that block by INFERRED
   address arithmetic. Nothing in OpenBoot maps or touches it; all RTC tests
   are host-only.

## What is hypothesis / unresolved (do not build on without evidence)

- **Calendar zero of the PMU offset — UNRESOLVED.** A PMU-derived value is
  seconds from an unknown base. CLKT's "platform seconds" are INFERRED to be
  `getUTCTimeOfDay` via IOPlatformExpert slot 0x9a0, whose slot identity is
  UNRESOLVED. Until closed, `EpochSeconds` is optional and emitted only with
  `OPENBOOT_RTC_EPOCH_VALID`.
- **SPMI stage-1 transport — UNRESOLVED.** Read-only access to 0x2002/0x2100
  is not confirmed in the observation; the extended (long) SPMI packet layout is only
  partly known (address/count placement).
- **PMU IRQ number CONFLICT** (2 on abbeyL1 vs 62 on F1/F2) and the AIC-side
  meaning of hardware IRQ 2.
- Whether any OS ever wrote the offset (NVRAM `com.apple.System.rtc-offset`
  mirror is off without a boot-arg).
- SMC doorbell: the only proven kick `ringDoorbell(1)` has no found caller.

## Implementation (this branch)

- `OpenBootPMURtcLib` (`uefi/OpenBootPkg/Library/OpenBootPMURtcLib/`): pure,
  host-testable epoch math from observation fact 2 with range validation (47-bit
  upcount, signed 6-byte offset, negative tick sum fails, plausibility band
  2020..2200 UTC). No MMIO, no invented calendar zero.
- Stage-1 producer (`openboot/src/edk2_handoff.c`, `produce_rtc`): sets
  `EpochSeconds | OPENBOOT_RTC_EPOCH_VALID` only when ALL of the following
  hold, else fails closed (flag clear, current behavior):
  1. the caller sets `EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID` and supplies
     `RtcUpcountTicks`/`RtcOffsetTicks` (stage-1 has no SPMI transport yet);
  2. ADT `arm-io/nub-spmi0/spmi-abbeyL1` carries the proven layout
     (`info-rtc` = 0x2002, `info-clock_offset` = {0x2100, 6});
  3. the OpenBoot-defined ADT property `openboot,rtc-calendar-zero` exists
     and passes validation. No in-tree ADT carries it today, and none may be
     added without documented provenance.
- `OpenBootRealTimeClockLib`: `LibGetTime`/`LibRtcInitialize` additionally
  require the epoch to be inside the PMU-plausible band.
  `LibSetTime`/alarms stay `EFI_UNSUPPORTED` (offset-write flag not settled).

## Read-only hardware procedure (NOT executed by this work)

Purpose: capture one live PMU RTC sample and confirm the register layout.
Read-only. No writes anywhere (no SPMI enum-3/write frames, no WRSR, no
SMC mailbox, no NVRAM). One address at a time.

0. Pre-flight. Boot a diagnostic environment (m1n1 proxy or equivalent). Confirm you are on the
   primary PMU: ADT node `arm-io/nub-spmi0/spmi-abbeyL1` has `is-primary` = 1
   and `hw-name` "abbey"; its `reg` cell 0 = 0x0e is the SPMI SID. Do NOT map
   `0x28c600000`. Do not touch the SMC mailbox words 0x8800/0x8808.
1. Map the SPMI bus main window: PA `0x28a000000` (arm-io/nub-spmi0,
   window 0, 0x4000 bytes). Do not map the fault window for this procedure.
2. Per AppleSPMIPMU §6 the request word is: opcode byte (bits 7:0) from
   `spmiCmdMapping` — long extended READ is enum 4 (opcode base 0x38) —
   SID 0x0e in bits 11:8, interrupt-wait bit 15 set on the last packet only,
   16-bit address in bits 31:16. The extended (multi-byte) packet layout
   (where the count `count-1` and the 16-bit address 0x2002 sit) is PARTLY
   UNRESOLVED — derive it from the `AppleSPMI` handler code (command engine /
   `registerReadWriteCommand` request shape) before touching hardware, and
   record it in this note.
3. Check the request and response FIFO status (window 0 offsets +0x200,
   +0x210, +0x220 per XSPMI §15) are idle.
4. Read the upcount: long extended read, SID 0x0e, address 0x2002, 6 bytes.
   Poll the IRQ-status word (bit (irq & 31) of word (irq >> 5) in the array at
   window 0 +0x600; use irq = 2 per the ADT "interrupts" cell, IODelay(2)
   steps) or wait for the interrupt; then check the response header/error
   code. Repeat per the observation retry pattern (up to 4 outer attempts, 1 ms polls,
   20 ms settle) and keep the last two samples to confirm monotonicity.
5. Read the offset: identical frame with address 0x2100, 6 bytes. Record it
   as a SIGNED 48-bit value.
6. Sanity: `sample_seconds = (upcount + offset) >> 15` must be non-negative
   and, if the offset was ever written by macOS, within a few years of the
   wall clock. The calendar zero remains UNKNOWN after these reads — a live
   sample alone does not close it.
7. Close the calendar zero separately (static, no hardware):
   - identify IOPlatformExpert slot 0x9a0 (vtable slot) and its caller;
   - find the platform caller of `AppleDialogSPMIPMURTC::getUTCTimeOfDay`;
   - find the creator of the SMC RTBuddyEndpoint and the writer of its +0x88
     endpoint id (RTBuddy::createEndpoint family) to
     confirm or refute endpoint 0x20;
   - confirm the default of the PMU flag +0x108 (`pmu-rtc-offset-readonly`)
     before any RTC-set design.
8. Report the raw hex of both reads, the SPMI request/response words and the
   extended packet layout back into this note. Only then may stage-1 grow an SPMI
   read transport, and only with a deliberate decision on the mapping.


## 9. SPMI SESSION EXECUTED on hardware (2026-11-05) - TRANSPORT CLOSED

Session via m1n1 proxy on the M5 Pro. The register interface is the Gen4
command-FIFO model (m1n1 `hw/spmi4.py`, PROVEN on this machine):

- nub-spmi0 window 0 = **reg cell 0 = PA 0x28A014000** (the earlier
  0x28a000000 note was wrong: 0x28a000000 is a config/fault window; 0x28A004000
  is the fault window).
- STATUS @+0x200: RX_EMPTY bit30, TX_EMPTY bit14, counts in bits 23:16 / 7:0.
- CMD @+0x210 (WO): one word = EXTRA[31:16] (16-bit register address) |
  ALERT bit15 (set on last frame) | SLAVE_ID[11:8] | OPCODE[7:0] with
  byte-count-minus-1 ORed into the opcode low bits (long ext read opcode
  0x38 | (n-1)). For a 6-byte read of 0x2002 from SID 0x0e the word is
  exactly 0x00068e3d | 0x8000.
- REPLY @+0x220 (RO): response header (SLAVE_ID/OPCODE echoed,
  FRAME_PARITY ack bits 16+, ACK bit), then ceil(n/4) payload words, LE.

Measured values (live):
- upcount @0x2002: **monotonic**, 913371323716 -> 913371652984 over
  5.022 s = **65562.6 Hz (~64 kHz, 2x the documented 32768 Hz)**.
- offset @0x2100: constant 58324210322098 (= 1779913645 s as >>15-scale),
  consistent with a macOS write around 2026-06-06.
- With the kext formula `(upcount+offset)>>15` the result advances at
  **2x wall speed** (10 s computed over 5.022 s). Either the effective rate
  under m1n1 is 64 kHz (macOS/PMU clock-select difference) or the shift is
  16 on this machine. Calibration decision for stage 1: measure the rate at
  runtime (two reads + known delay) or settle the clock-source question
  before trusting absolute time.

Retry pattern worked: queue check, one header, poll RX_EMPTY, read
header + payload. No queue-reset writes are needed when the bus is idle;
do NOT poke W0+0x004 or wrong-format frames - a desynced controller keeps
failing m1n1's own setup SPMI write until a real SoC reboot.
