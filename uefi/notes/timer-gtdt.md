# Timer / GTDT on T6050: findings, implementation and hardware procedure

Date: 2026-11-05. Branch: `a development stream`. Sources: static analysis of the macOS
AppleInterruptControllerV3 and AppleARMPlatform drivers.

## 1. What the observed behaviour establishes (PROVEN)

- The ADT has **no GIC and no `armv8-timer` node**; `arm-io/aic-timebase` (PA
  `0x280580000`, len `0x1000`) has **no `interrupts` property** and no
  `interrupt-parent` (AIC §13.2).
- The 18 CPU nodes each carry **one** AIC vector: cpu0-5 = 69, 72, 75, 78, 81,
  84; cpu6-11 = 101, 104, 107, 110, 113, 116; cpu12-17 = 133, 136, 139, 142,
  145, 148. Purpose of these per-core vectors is **UNRESOLVED** (AIC §13.7;
  AppleARMPlatform: "do not read these as timer or IPI lines").
- The AIC kext contains **no timer code**; the IRQ path is IACK-only (AIC §13.5,
  section E). The AppleARMPlatform kext has **no `CNT*`/`FIQ` code at all**
  (§15.1 PROVEN over 3032 bodies); per-core timer setup lives in XNU
  (`arm_init_cpu` writes `CNTP_CTL_EL0 = 2`: disabled + masked).
- m1n1 treats the ARM generic timer (CNTP/CNTV) and the core PMU as **FIQ
  class** on this SoC family: `exception.c:133-138` keeps CNTx enabled and
  masked, `exc_fiq` (`exception.c:396-423`) services `CNTx_CTL == 0x5` and masks
  it. Fast IPI is also FIQ class (AppleARMPlatform §17.2/§17.3).
- CNTFRQ candidate: **24 MHz** from cpu0 `timebase-frequency = 0x16e3600`
  (AIC §13.3, PROVEN ADT value). The stage-1 producer already hands it off in
  `OPENBOOT_RTC_EXTENSION.CounterFrequency`.

## 2. Hypotheses (the analysis does not resolve the timer GSIV)

- **H1 — timer is FIQ-only, no AIC line** (medium confidence, INFERRED from
  m1n1 on Apple Silicon + absence of timer code in the AIC kext + no timer
  interrupts property in the ADT). If true, **no AIC vector exists for the
  timer**, a GTDT GSIV cannot name a routable line, and Windows timer delivery
  needs a FIQ-based contract (or a GIC/AIC shim) — separate decision.
- **H2 — one of the per-core AIC vectors carries the timer as IRQ** (low
  confidence; observation explicitly UNRESOLVED). The per-core step of 3 (69+32c+3i)
  would give cpu0 = 69, cpu1 = 72, … Only a hardware measurement can promote
  this to PROVEN.

Decision: neither hypothesis is published. `TimerVector/TimerFlags` stay 0 and
no GTDT is emitted until the measurement below has been run.

## 3. Implementation

- `uefi/OpenBootPkg/Include/OpenBootHandoff.h`: added `OPENBOOT_AIC_TIMER_EDGE`
  (BIT1) next to `OPENBOOT_AIC_TIMER_VALID`; it maps to the GTDT
  edge-triggered flag. `TimerVector` semantics: per-core AIC vector of the
  non-secure EL1 physical timer on the boot CPU.
- `HandoffValidate.c`: the AIC extension rejects unknown `TimerFlags` bits and
  enforces flag↔vector pairing (VALID set ⇒ vector nonzero; VALID clear ⇒
  vector zero). Unchanged behavior for the shipped zero default.
- `OpenBootAcpiDxe/Gtdt.c` (+ shared `AcpiTable.c/.h`): `InstallGtdt` builds an
  ACPI 6.5 rev-3 GTDT **only** when the AIC extension carries
  `OPENBOOT_AIC_TIMER_VALID`. All values come from the handoff:
  `NonSecurePL1TimerGSIV = TimerVector`, `OPENBOOT_AIC_TIMER_EDGE` → GTDT
  interrupt-mode flag. Secure/virtual/EL2 slots stay 0 (absent);
  `CntControlBase`/`CntReadBase` stay 0 — the Apple generic timer is CPU-
  sysreg only, no memory-mapped control frame exists in the observation evidence;
  `PlatformTimerCount = 0`. GTDT carries no frequency field; the counter
  frequency is `CNTFRQ_EL0` (firmware sets it from the RTC-extension value).
- `OpenBootAcpiDxe.c`: calls `InstallGtdt` only when the flag is set. With the
  default handoff the table set is unchanged (DSDT/FACS/FADT, no GTDT).
- `openboot/src/edk2_handoff.c` (`produce_aic`): explicit zero assignment with
  a documented comment — the producer fills `TimerVector/TimerFlags` only
  after the measurement below confirms the source. No behavior change.
- Tests: `uefi/tests/test_gtdt.c` (end of `uefi/test.sh`) — default ⇒ no GTDT;
  VALID ⇒ GTDT with correct signature/revision/length/checksum and
  phys-GSIV = handoff vector; EDGE flag mapping; negatives: VALID-without-
  vector, vector-without-VALID, unknown flag bits. `test_acpi.c` still
  requires GTDT absence by default.

## 4. Read-only hardware procedure (NOT executed here)

Goal: decide H1 vs H2, get CNTFRQ, and learn edge/level — the four values the
producer needs (`TimerVector`, `OPENBOOT_AIC_TIMER_VALID`, optionally
`OPENBOOT_AIC_TIMER_EDGE`; CNTFRQ is already sourced at 24 MHz).

Session: m1n1 proxy on the target (any m1n1 proxy setup). Hard rules
from the observation: **never read IACK (`0x280440000`) as a probe** (consume-on-read,
AIC §I); never write any AIC register; do not touch `0x28c600000` (SMC hang
block). Steps 3-5 only read AIC `HwIntMon`/`Mask` words; steps 4-7 write the
**CPU-local timer sysregs**, exactly as m1n1 itself does at boot
(`exception.c:133-138`) — no MMIO writes.

1. On cpu0 read `CNTFRQ_EL0` (`mrs`). Expect `24000000`. Record the actual
   value; if it differs, report it (handoff frequency sourcing needs review).
2. Baseline AIC: read `HwIntMon` die-0 word covering vectors 64..95:
   `read32(0x280414800 + 4*2)`, plus the mask words `read32(0x280414400 + 4*2)`
   and `read32(0x280414600 + 4*2)`. Record all three. (HwIntMon address from
   AIC §5 table; verify the offset prints in the m1n1 register dump before
   trusting a nonzero delta.)
3. Arm the EL1 physical timer on cpu0 only: `msr CNTP_TVAL_EL0, 0x2000`
   (~0.34 ms at 24 MHz), then `msr CNTP_CTL_EL0, 1` (ENABLE=1, IMASK=0).
   Boot CPU DAIF is `0` in m1n1 (`exception.c:158-161`), so both FIQ and IRQ
   are observable.
4. Wait ≥ 1 ms, then record:
   - whether m1n1's `exc_fiq` reported a timer (`CNTx_CTL == 0x5` path prints;
     `exception.c:396-423`) — a "yes" confirms the FIQ delivery path;
   - the same `HwIntMon` word again. A newly set bit identifies the timer's
     AIC vector (H2). Candidate bits: 5 (69), 8 (72), 11 (75). No bit change
     with a confirmed FIQ report supports H1 (no AIC line).
5. Edge/level: with the bit (if any) still under observation, clear the timer
   source `msr CNTP_CTL_EL0, 7` (m1n1 mask value). If the `HwIntMon` bit
   clears by itself once the CPU consumes the interrupt, the line behaves
   pulse/edge-like; if it stays set until serviced, it is level. Repeat the
   arm/wait/clear cycle 3× to check reproducibility. Map the result to
   `OPENBOOT_AIC_TIMER_EDGE`.
6. Per-core check (optional, cheap): repeat steps 3-5 on cpu1. If H2 holds,
   the vector is 72 (69+3).
7. Clean exit: `msr CNTP_CTL_EL0, 2` (the XNU idle value), confirm `HwIntMon`
   is back to the step-2 baseline, end the proxy session.
8. Report: CNTFRQ, FIQ-path yes/no, vector number (or "none"), edge/level.
   With a confirmed vector, set `TimerVector` + flags in `produce_aic` and the
   GTDT generator publishes the table on the next build. Without one, GTDT
   stays absent and the H1 consequence (FIQ-based Windows timer contract) goes
   to the open design decisions (AIC §13.9 item 4).

Safety: every AIC access above is a 32-bit read of `HwIntMon`/mask words
inside the mapped block `0x280400000..0x205cc000`. Stop on any SError or
unexpected proxy fault. Do not read IACK, do not write ExtIntrCfg/Mask
registers, do not experiment on vectors other than the ones observed.


## 5. MEASURED on hardware (2026-11-05, m1n1 proxy, read-only)

Hardware session results (M5 Pro, mBoot-20457.60.65.0.1, m1n1 base 0x10004de4000):

- **CNTFRQ_EL0 = 0x3b9aca00 (1 GHz)** - NOT 24 MHz. The 24 MHz
  `timebase-frequency` is the fixed timebase, not the ARM generic counter
  frequency. Any GTDT/counter-frequency sourcing must use 1 GHz for CNTFRQ.
- **Timer delivery: H1 CONFIRMED.** Arming CNTP (TVAL=0x2000, CTL=1) three
  times produced m1n1 "Exception: FIQ (from EL2h) ... PHYS timer IRQ" every
  cycle, while AIC HwIntMon (0x280414800+8) stayed 0x0 before/after. The EL1
  physical timer is delivered by FIQ directly and has **no AIC line**.
  GTDT cannot name a GSIV; the FIQ-based Windows timer contract is an open
  design decision (AIC section 13.9 item 4). `OPENBOOT_AIC_TIMER_VALID` stays unset.
- Edge/level: n/a (no AIC line).
- AIC baseline at idle: HwIntMon=0x0, MaskSet word=0xffffffff,
  MaskClr word=0xffffffff (vectors 64..95 word).

## 6. UEFI timer delivery (2026-11-07, after hw run m2a-t7g)

- ArmTimerDxe (ArmGenericTimerPhyCounterLib) arms CNTP_* at EL2. Per section 5 this raises a FIQ, not an AIC
  IRQ. Before this change, DxeCore had no FIQ handler, so the first tick ended in "FIQ Exception" and the 438
  ASSERT. The AIC timer IDs had also aliased handoff `AicTimerIrq` (0), which unmasked AIC line 0.
- OpenBootAicDxe now exposes the timer as one HardwareInterrupt source past the last AIC line
  (`AicDieCount * AicIrqsPerDie`). The `PcdArmArchTimer{Sec,,Virt}IntrNum` IDs name that source, and the Hyp ID
  is 0. Enable, Disable and EOI on that source never touch the AIC: CNTP_CTL.IMASK, owned by TimerDxe, gates it.
  `AicTimerIrq` is no longer used by UEFI.
- The FIQ handler (`EXCEPT_AARCH64_FIQ`) does the following:
  - A firing CNTP (ENABLE, ISTATUS, no IMASK) goes to the TimerDxe handler. If TimerDxe has not registered yet,
    CNTP gets IMASK.
  - A firing CNTV, which UEFI does not use, gets IMASK.
  - Anything else (PMU, fast IPI: FIQ class per section 1, but with no documented acknowledge register in UEFI)
    sets SPSR.F, so FIQs stay masked in the interrupted context.
  - Each kind is logged once. Host test: `uefi/tests/test_aic.c`.
