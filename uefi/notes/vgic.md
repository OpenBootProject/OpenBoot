# Virtual GICv3 over Apple AIC v3 (T6050) — design note

Date: 2026-11-05 (EL2 MMIO + hardware ICH: 2026-11-08; M1 completed on hardware
2026-11-09). Branch: `a development stream`. Status: **M1 complete on the clean
consolidated vGIC milestone (see
`docs-src/m5/hardware-results.md`)**: Windows services the synthetic GICD/GICR window end to end —
discovery (PIDR2 `0x3b`), the corrected GICR_TYPER redistributor walk
(`aff32 << 32`, disassembly-pinned), 1066 configuration writes including byte
IPRIORITYR stores, and the first Group-1 local ICC access directly observed
(`vgic_icc_first=1`, MSR ICC_IGRPEN1_EL1) — with **zero rejected accesses** and no
fatal. The guest then parks in the proven masked `b .` halt with all GIC
configuration complete: that post-ICC stall is recorded as an **unproven M2/timer
hypothesis** (no interrupt is injected in M1; no LR is populated; the legacy FMO
timer path is untouched) — it is the starting point for M2, not a known root cause.
No physical AIC line is enabled yet.

Companion documents: `uefi/notes/interrupt-model.md` (verdict) and the analysis of the macOS
AppleInterruptControllerV3 driver (hardware facts; all offsets below are
established by it unless marked).

## 1. Goal

Present a GICv3 programming model (GICD + per-CPU GICR + ICC_* system
register semantics) to Windows ARM64, and translate every guest-visible effect
into AIC v3 operations executed at EL2. Windows keeps its stock GIC HAL; the
firmware owns the AIC.

Scope of the prototype (`openboot/src/vgic.c`): the *register/translation
model* with a callback backend, so the full guest-visible behaviour is
host-testable without MMIO (`uefi/tests/test_vgic.c`). The model is linked into
the firmware unconditionally and, since then, sits behind the EL2 MMIO
dispatch of `openboot/src/el2_vgic.c`; the real AIC backend for M2 is still out
of scope.

### Model repairs (host-proven)

- **Canonical 32-bit affinity repack**: Aff3 from MPIDR[39:32], Aff2:Aff1:Aff0
  from MPIDR[23:0]; MPIDR control bits (e.g. bit 31 on Apple cores) never leak
  into IROUTER/SGI values, so the registers stay RES1-free.
- **GICR TYPER** carries the same affinity: Aff0 at bits 63:56, Aff3:2:1 at
  bits 47:32, `Last` set on the final redistributor.
- INTID 1023 is a valid SPI when `spi_count = 1024` (TYPER ITLinesNumber 31);
  best-pending uses an internal 0xffffffff sentinel so spurious-1023 delivery
  and EOIR stay correct at the top of the INTID space.

## 2. Guest-visible programming model

INTID space (GICv3): SGI 0–15, PPI 16–31, SPI 32–(32+spi_count-1).

GICD (offsets, GICv3 arch): CTLR `0x0000` (DS bit 6 and ARE bit 4 always
read 1, RWP bit 31 reads 0), TYPER `0x0004`, IIDR `0x0008`, IGROUPR
`0x0080+4*(n/32)`, ISENABLER `0x0100+…`, ICENABLER `0x0180+…`, ISPENDR
`0x0200+…`, ICPENDR `0x0280+…`, ISACTIVER `0x0300+…` (read-only), ICACTIVER
`0x0380+…` (write-only clear), IPRIORITYR `0x0400+4*(n/4)`, ICFGR
`0x0C00+4*(n/16)`, IROUTER `0x6000+8*n` (SPI only, 64-bit; bit 31 is IRM —
1-of-N routes to the lowest vCPU, never an affinity bit). CoreLink ID banks
at `0xFFD0..0xFFDC` (PIDR4=0x44, PIDR5-7=0), `0xFFE0..0xFFEC` (PIDR0
0x92=GICD/0x93=GICR, PIDR1=0xb4, PIDR2=0x3b, PIDR3=0) and CIDR0-3
`0xFFF0..0xFFFC` = `0d/f0/05/b1` — the QEMU `gicv3_idreg` layout; the first
Windows access is a 32-bit read at GICD+`0xFFE8` (PIDR2).

GICR SGI frame (per CPU): CTLR `0x10000` (read-only stub), IGROUPR0
`0x10080`, ISENABLER0 `0x10100`, ICENABLER0 `0x10180`, ISPENDR0 `0x10200`,
ICPENDR0 `0x10280`, ISACTIVER0 `0x10300` (read-only), ICACTIVER0 `0x10380`
(write-only clear), IPRIORITYR0 `0x10400`, ICFGR0 `0x10C00` (SGIs are fixed
edge: reads `0xAAAAAAAA`, writes ignored), ICFGR1 `0x10C04` (PPI polarity),
ID banks at `0x1FFD0`/`0x1FFE0`/`0x1FFF0` with PIDR0 `0x93`.

CPU interface (system registers, emulated as functions):
`ICC_IAR1_EL1` (acknowledge), `ICC_EOIR1_EL1` (EOI), `ICC_HPPIR1_EL1`,
`ICC_RPR_EL1`, `ICC_PMR_EL1`, `ICC_IGRPEN1_EL1`, `ICC_SGI1R_EL1` (IPI send).
These are the **software fallback for host tests only**: the production EL2 path
services local ICC accesses with the hardware ICH (brought up lazily by
`el2_vgic.c`, see §3a) and must never call them.

Device side ("wires into the emulator"): `vgic_spi_set_line(spi, level)`,
`vgic_ppi_set_line(cpu, ppi, level)` — model level-triggered sources.

### Deliberate simplifications (documented, safe for a bring-up prototype)

- **Single security state.** All interrupts are treated as non-secure Group 1;
  IGROUPR is stored but not enforced. Windows runs non-secure Group 1 on WoA.
- **EOImode = 0**: `ICC_EOIR1` drops priority *and* deactivates in one step.
  `ICC_DIR` is accepted as an alias and otherwise unused.
- **IROUTER affinity** is reduced to a target-CPU index in the low byte
  (matching the 4-bit "target/flags" ExtIntrCfg field, observation — semantics
  UNRESOLVED). Aff0 of the written affinity value selects the CPU.
- SGIs have no ack bookkeeping: `ICC_SGI1R` sets a pending bit on each target
  CPU; EOI clears it. (Hardware SGIs are self-clearing; the model keeps a
  simple pending set.)
- No LPI/ITS, no GICv4, no virtual CPU interface (GICV/GICH = 0 in MADT).
  MSIs remain blocked at the PCIe layer (DRIVER-GAPS A.4), unchanged.

## 3. Translation to AIC effects (backend callbacks)

The model never touches MMIO. All hardware effects go through
`struct vgic_aic_backend` (see `vgic.h`), which the EL2 layer implements with
real AIC register writes (offsets from observation):

| Guest action | Model state change | AIC effect (backend callback) |
|---|---|---|
| GICD_CTLR enable (Grp0/Grp1/Grp1A) | gicd_enabled | `global_enable()` → aicglbcfg `0x280400014` \|= 1 (once) |
| ISENABLER SPI n | enabled=1 | `mask_clear(spi_vector(n))` → MaskClr `0x280414600 + die*0x4a00 + (inDie>>5)*4`, bit `inDie&31` |
| ICENABLER SPI n | enabled=0 | `mask_set(spi_vector(n))` → MaskSet `0x280414400 …` |
| IROUTER SPI n → CPU k | route=k | `route(vector, k)` → ExtIntrCfg `0x280410000 + die*0x4a00 + inDie*4`, low byte = k (field meaning UNRESOLVED, observation) |
| SPI line asserted (device) | pending |= line | none — AIC asserts the line itself once unmasked |
| ICC_IAR1 → SPI n | pending→active | none (IACK at `+0x40000` stays a host-side concern of the trap layer) |
| ICC_EOIR1 SPI n | active→inactive | `mask_clear(vector)` — EOI == MaskClr per the vendor driver's interrupt path (observation) |
| GICR ISENABLER0 PPI p | ppi_enabled bit | `mask_clear(cpu_vectors[cpu])` — per-core AIC vector |
| ICC_EOIR1 PPI | ppi active cleared | `mask_clear(cpu_vectors[cpu])` |
| ICC_SGI1R → targets | sgi_pending bits on targets | `sgi_raise(target, sgi)` — **no AIC register exists**; the fast-IPI system-register path (`IPI_RR_GLOBAL_EL1`) is used at EL2 (observation; all cpu nodes carry `no-aic-ipi-required`) |
| PPI line (timer) asserted | ppi_pending bit | none in the model; delivery to the guest is the trap layer's per-core AIC IRQ (per-core vectors, observation — purpose UNRESOLVED, emulator policy) |

`spi_vector(n) = spi_vector_base + (n - 32)`; `die = vector / irqs_per_die`,
`inDie = vector % irqs_per_die` (P = CAP0[15:0] per kext; conflict open, see
`interrupt-model.md`).

## 3a. The EL2 vGIC layer and the hardware ICH

`openboot/src/el2_vgic.c` connects the model to the guest:

- **Synthetic window.** GICD at IPA `0x1F000000000` (64 KiB), GICR at
  `0x1F000010000` (RD frame at +0x0, SGI frame at +0x10000, stride 0x20000 for
  the one vCPU). The window sits above the stage-2 DRAM map, so every guest
  access translation-faults to EL2 with a valid HPFAR; a zero HPFAR falls back
  to AT S1E1R with PAR preserved. Only this window reaches the model — nothing
  else is claimed. A stage-1 PAR fault (PAR.F) or an access the layer refuses
  is forwarded to the guest's own synchronous vector, never emulated as GIC.
- **Access discipline.** The decoder (`el2_mmio.c`) turns the abort
  into size/Rt/direction; 4- and 8-byte accesses are served by the matching
  model entry points. Unknown in-window offsets (a parallel classification of
  the model's coverage — the model's reads cannot distinguish unimplemented
  from architectural RAZ) increment `vgic_mmio_reject` and fail closed: no
  silent RAZ/WI, ELR not advanced. Architectural RAZ/WI subranges (GICD bitmap
  word 0, private INTIDs, IROUTER RES0 halves) stay documented and accepted.
  ELR advances past the one load/store only after a successful emulation.
- **Hardware ICH, lazily.** The first synthetic access brings the virtual
  interface up: all 8 LRs and the active-priority state cleared, ICC_SRE /
  ICC_IGRPEN1 set, `ICH_VMCR = VENG1 | VPMR 0xf0`, then `ICH_HCR.En` (VMCR
  before En, the ICH-probe world-switch order). No interrupt is injected and no
  LR is ever populated in M1. The host ICH state seen at that moment is saved
  and put back by `el2_vgic_restore_host` (via `el2_guest_restore_host`), so
  the el1probe/ichprobe selftests keep owning the interface.
- **Fault delivery.** An abort the layer refuses (a stage-1 PAR fault, an
  unknown in-window offset) is delivered as the guest's own synchronous
  exception, taken at EL1 as the architecture takes it, except for the PSTATE
  bits `el2_guest_vector_pstate` does not model (see its comment). The vector
  slot follows the interrupted mode: `el2_guest_sync_slot` gives EL1t `0x000`,
  EL1h `0x200`, EL0 `0x400`. EC `0x24` becomes `0x25` only for an abort from
  EL1. From EL0 it stays `0x24` (`el2_guest_sync_fwd_esr`). The entry PSTATE
  comes from `el2_guest_vector_pstate`. All three pure helpers are declared in
  el2_guest_cfg.h and host-tested in test_mon.c (slot, ESR) and test_el2cfg.c
  (`el2_guest_vector_pstate`). The first draft used slot 2, the SP0 FIQ entry.
- **Full INTID space, measured AIC, explicit VMPIDR.** `spi_count = 1024`
  (the whole GICv3 space, TYPER ITLinesNumber 31) and `irqs_per_die = 3104`,
  the measured AIC P (CAP0[15:0]). The model's per-CPU affinity is read from
  `VMPIDR_EL2` after the guest registers are loaded, so the GICR TYPER matches
  the MPIDR the guest sees by construction.
- **ICFGR trigger configuration.** GICD `ICFGRn` (`0xC00+4n`, 16 INTIDs per
  register, bit `[2i+1]` = edge) and GICR `ICFGR1` (`0x10C04`) are stored and
  read back; GICD words 0..1 (private INTIDs) are RAZ/WI. SGIs are fixed
  edge by architecture: ICFGR0 reads `0xAAAAAAAA` and writes are ignored
  (strictness item closed). A rising edge of an edge-configured SPI/PPI line
  latches pending until IAR or ICPENDR; a level line re-pends after EOI
  while asserted — the default level semantics the PPI 27/30 architected
  timers rely on. Without this the predictable Windows polarity write would
  have faulted closed.
- **Active-state banks.** GICD `ISACTIVER` (`0x300+4n`, read-only) reports
  the SPI active flags; `ICACTIVER` (`0x380+4n`, write-only, RAZ on read)
  clears them and drops the owning vCPU's priority-stack entry, with no EOI
  AIC effect. GICR `ISACTIVER0`/`ICACTIVER0` do the same across the SGI
  stack and the PPI bitmap. The Windows HAL reads these during bring-up.
- **Broadcast semantics.** `ICC_SGI1R` with IRM=1 signals every vCPU
  **except the sender** (KVM/ARM semantics, pinned by a four-CPU fixture).
  IROUTER bit 31 is the routing-mode bit, not part of the affinity: IRM=1
  is 1-of-N and routes to the lowest vCPU (the one vCPU of M1) — raw bit 31
  is never fed to aff32 matching, or it would alias Aff3 and match nothing.
- **M1 backend.** `struct vgic_aic_backend` is harmless stubs, so no physical
  AIC interrupt can be enabled by guest MMIO; `vgic_icc_trap` stays 0 (no ICC
  trapping; the UEFI timer state machine is untouched for M2).
- **Status.** `monitor el2` prints `vgic_mmio_read/write/reject`, the last
  in-frame offset (`vgic_mmio_last`) and `vgic_icc_trap` from `el2_status`.
- **Linkage.** `vgic.o`, `el2_mmio.o` and `el2_vgic.o` are unconditional
  objects of the default image (`tests/dbg_host/check_vgic_link.sh` guards it).

## 4. Emulator MMIO window (MADT targets)

The shipped MADT window (FD built with the movable base, commit `eeb0955`;
the UEFI side is unchanged by the EL2 work):

- GICD: PA `0x1F000000000`, size `0x10000`
- GICR discovery: PA `0x1F000010000`, stride `0x20000` per CPU

Stage 2 deliberately maps nothing there: the EL2 layer owns the window by its
stage-2 translation fault (HPFAR valid). `0x1F000000000` was proven free of ADT
collisions by the FD bring-up; the §4 collision question below is retired for
this window.

## 5. Windows boot expectations this model satisfies

- `HalpGic3Discover` needs MADT GICC (+MPIDR, parked/spin address), one GICD
  (GicVersion 3), and GICR discovery ranges; it then validates GICD MMIO
  (TYPER sanity). The prototype answers TYPER with ITLinesNumber derived from
  `spi_count` and behaves as a GICv3 with no ITS/LPI.
- Timers: Windows wires the architected timers via GTDT GSIVs (PPIs 13/14/27
  conventionally) — GTDT stays unpublished until the timer source is measured
  (observation); when published, PPIs 16–31 map onto per-core AIC vectors per
  the policy in §3.
- IPIs: `ICC_SGI1R` is the only IPI mechanism the model exposes; it maps to
  the fast-IPI path, matching `no-aic-ipi-required`.

## 6. Host prototype verification

`uefi/tests/test_vgic.c` (run by `uefi/test.sh`) covers: GICD identification
registers; SPI enable/disable mask translation (exact MaskClr/MaskSet calls
with die/inDie arithmetic, stride `0x4a00`); device line → IAR1 → EOIR
round-trip; IROUTER target isolation between CPUs; priority ordering and PMR
masking; software pending (ISPENDR); SGI delivery to another CPU via the
backend with no AIC mask traffic; PPI timer scenario on a second CPU with
per-core vector EOI; disabled-SPI spurious IAR (1023).

## 7. Open questions (need hardware evidence)

1. **P (CAP0 vs MAXNUMIRQ)** — read-only procedure in
   `uefi/notes/interrupt-model.md`; blocks SPI mask-word addressing for
   vectors ≥ min(CAP0, MAXNUMIRQ).
2. **ExtIntrCfg field semantics** (observation): CPU index vs cluster vs flags; a
   4-bit field cannot name 18 cores. Read reset values (`0x280410000+4*v`)
   for allocated vectors before any routing write.
3. **Per-core vectors 69..148 purpose and FIQ/IRQ class** for timers/PMU
   (observation): which per-core line fires for CNTP/CNTV, and whether delivery is
   FIQ (m1n1 says FIQ; kext has no evidence). Blocks GTDT publication.
4. ~~Window collision check~~ retired for the shipped `0x1F000000000` window
   (FD bring-up proved it free of ADT collisions; see §4).
5. **GICD_NSACR** (non-secure access control, `0x0E00`) is not modelled:
   unimplemented offsets fail closed, so a Windows write there is a loud
   guest fault. Deferred until the Windows sequence shows one.
6. **ICH bring-up order for M2.** Our lazy init and the ichprobe harness use
   *our* validated order (LRs/AP state, then SRE/IGRPEN1/VMCR, En last; the
   restore is En-off, LRs/AP, VMCR, HCR). XNU's order is HCR first, then
   AP0R0/AP1R0/LR0-7, VMCR last — M2 must switch to it. Related, from the
   external research: XNU does **not** set ICH_HCR.En or LR bit 41, so our
   native 5.1 path is validated only by our own probes, not Apple code;
   VMCR bits 18/19/22 are hardware-set VBPR fields, not proven Apple
   extensions; and whether MISR/ELRSR are meaningful with En=0 (XNU parks
   them after clearing En) is unproven — probe on hardware before M2 relies
   on it.
7. **Timer INTID for the GTDT**: CNTV as PPI 27 (third-party M1 evidence)
   vs 18 — unverified against our Windows media. Record the actual Windows
   behavior in before publishing GTDT; CNTP30 stays mandatory per the
   approved spec.
8. **GICD_TYPER IDbits (bit 19)** is left 0 (no 16-bit INTID support,
   consistent with no ITS/LPI); the audit flagged it only as "should expose".
   Revisit if a Windows build refuses TYPER.
9. Windows-side: whether anything else in the ARM64 boot path probes GIC
   registers beyond the emulated set (bring-up will tell; extend the model —
   unknown offsets fail closed into `vgic_mmio_reject`, so a probe is loud).
