# Interrupt model on T6050 (M5): verdict and paths

Date: 2026-11-05. Branch: `a development stream`. Basis: static analysis of the macOS
AppleInterruptControllerV3 driver (section 13 of the analysis). Runtime ADT blob:
`runtime-openboot/openboot-adt.bin` (SHA-256
`d8c6055388bfc63278984c235979ed343933b038c6e03bbe156ba40ad51d0fff`).

## Hardware fact (PROVEN by observation)

- There is **no GIC** on M5. A token-level search of the full ADT finds no GIC /
  distributor / redistributor / CPU-interface node.
- The only interrupt controller is **Apple AIC v3**, `compatible = "aic,3"`,
  `aic-rev = 0xb`, PA `0x280400000`, size `0x1cc000`. Its register model (rev,
  CAP0, MAXNUMIRQ, aicglbcfg, IACK, MaskSet/MaskClr, ExtIntrCfg, SW set/clr)
  has **no GIC-shaped register**: no CPU interface, no priority register, no
  distributor at a GIC address (observation). AIC MMIO must never be relabeled
  as GIC MMIO in any table.

## Verdict: stock Windows ARM64 cannot boot on bare AIC

Windows ARM64 owns the interrupt controller in the kernel/HAL itself; there is
no loadable driver slot for the boot interrupt controller:

- Public reverse-engineering of Windows on ARM64 shows the kernel discovers the
  controller directly from the ACPI MADT: `nt!HalpInitializeInterrupts` →
  `nt!HalpGic3Discover` enumerates the APIC (MADT) table, parses GICC/GICD/GICR
  structures, and then *validates the distributor MMIO* via
  `nt!Gic3ValidateIoUnit` ([Windows ARM64 Internals: Pardon The Interruption!](https://connormcgarr.github.io/windows-arm64-interrupts/),
  2026-01). The HAL then drives the GIC CPU interface through ICC_* system
  registers itself.
- Microsoft's ecosystem constraint is the same in practice: every supported
  WoA platform is GIC-based, and the standard way to run Windows 11 ARM64 on
  QEMU is `virt,gic-version=3` — a virtual GICv3 is treated as *required*
  (e.g. [QEMU WoA guide](https://blog.csdn.net/weixin_30983353/article/details/165445266)).
  A MADT without GICC/GICD records yields
  `InterruptProblemMadtParsingFailure` / `InterruptProblemNoControllersFound`.
- Consequence: a **KMDF interrupt-controller driver cannot replace the HAL's
  controller**. Interrupt dispatch, IRQL↔priority mapping, IPI delivery, and
  timer PPI wiring all live inside the kernel image built for GIC. A custom
  "AIC HAL driver" would require a new kernel interrupt framework — only
  Microsoft can ship that. (observation flags the Windows-side acceptance test as
  outside the analysis, UNRESOLVED; nothing in public Windows internals contradicts the
  GIC-only assumption.)

### Realistic paths

| Path | Verdict | Evidence status |
|---|---|---|
| (a) Custom Windows AIC driver | **Only with Microsoft** (signed kernel/HAL change). Not available to this project. | observation: custom-driver-needed; INFERRED that Windows requires it, PROVEN that no pluggable slot exists for the boot controller |
| (b) **Firmware-side virtual GICv3 in EL2**, translating GIC distributor/redistributor MMIO + ICC_* semantics onto AIC effects (mask set/clr, IACK, EOI, per-core lines, fast-IPI) | **The only self-serve path.** Large but bounded; this branch now carries the design (`uefi/notes/vgic.md`) and a host-tested register model (`openboot/src/vgic.c`). | observation previously recorded "no evidence"; this note + `vgic.md` + code is the produced evidence-of-path. Remains UNPROVEN on hardware — see open questions |
| (c) Publish MADT pointing at AIC MMIO as if it were GIC | **Forbidden.** AIC is not GIC; Windows would validate garbage and crash or corrupt. observation PROVEN. | — |

Path (b) is what the observed behaviour called a design decision without evidence
("virtual GIC"): this branch supplies the missing evidence that the path is *specifiable and
implementable* (program model + translation table + host prototype). It does
not claim hardware bring-up.

## What the virtual GIC must present to Windows (observation + public GICv3 model)

- GICD: CTLR, TYPER, IGROUPR/ISENABLER/ICENABLER/ISPENDR/ICPENDR/IPRIORITYR,
  IROUTER for SPIs (minimum for ARM64 Windows boot).
- GICR (per CPU): IGROUPR0/ISENABLER0/ICENABLER0/ISPENDR0/IPRIORITYR0 for
  SGI/PPI.
- CPU interface: ICC_IAR1/EOIR1/PMR/RPR/HPIR/IGRPEN1/ICC_SGI1R (Windows uses
  the system-register interface).
- AIC translation (observation PROVEN offsets): SPI enable/disable → MaskClr/MaskSet
  `0x280414600/0x280414400 + die*0x4a00 + (inDie>>5)*4`, bit `inDie&31`;
  routing → ExtIntrCfg `0x280410000 + die*0x4a00 + inDie*4` (field semantics
  UNRESOLVED — m1n1 calls it target 3:0, the kext calls it flags); EOI →
  MaskClr (the vendor driver's interrupt path does MaskClr after the handler, observation);
  global enable → aicglbcfg `0x280400014` |= 1; SGI → **no AIC path** — the
  fast-IPI system-register path (`IPI_RR_GLOBAL_EL1`; all 18 cpu nodes carry
  `no-aic-ipi-required`, observation); PPI/timers → per-core AIC vectors from the
  handoff vector table (purpose UNRESOLVED, observation — emulator policy assumption).

## CAP0 / MAXNUMIRQ conflict (P = IRQs per die) — procedure

Conflict (observation / §A, §13.9 item 1): the kext computes
`die = irq / P`, `inDie = irq % P` with `P = CAP0[15:0]` (rev ≥ 11,
`GetAICMaxParamsIrqs`), while m1n1 divides by `MAXNUMIRQ[15:0]`. The two agree
only if both low halves are equal. For every known vector (69..148, 411, 721)
both candidate values give die 0, so nothing published so far depends on it —
but the virtual-GIC emulator needs P for mask-word addressing of SPI vectors.

**Closing procedure (read-only; NOT executed in this pass — no hardware used):**

1. Boot the machine into the m1n1 proxy.
2. Read **one address at a time** through the proxy:
   - `read32(0x280400004)` — CAP0: bits 15:0 = P (kext claim), bits 27:24 = dies-1.
   - `read32(0x28040000c)` — MAXNUMIRQ: bits 15:0 = m1n1 max_irq, bits 27:24 = max die index.
3. Record both values. If `CAP0[15:0] == MAXNUMIRQ[15:0]` the conflict is
   moot; otherwise the kext formula (CAP0) is authoritative for this SoC.
4. **Never** read IACK (`0x280440000`) as a probe — a read has
   consume-on-read acknowledge semantics (observation). Do not touch
   `0x28c600000` (SMC ASC control: hangs, observed on hardware).

After P is settled: before any emulator-driven write, read the ExtIntrCfg
reset values for the vectors the emulator will route (observation), i.e.
`read32(0x280410000 + 4*v)` for each allocated SPI vector and the per-core
vectors 69..148, plus the MaskClr words holding them.

## Flag policy (unchanged, now explicit)

- `OPENBOOT_ACPI_MADT` (MADT generator, `OpenBootAcpiDxe/Madt.c`): **default
  OFF**. With the flag off no MADT/GTDT/DBG2 is published — the conformance
  test (`uefi/tests/test_acpi.c`) still requires their absence.
- With the flag ON, MADT describes the *emulator window* of the virtual GIC,
  never AIC MMIO relabeled as GIC. The PA window is a documented hypothesis,
  see `uefi/notes/vgic.md` §"Emulator MMIO window".
- GTDT stays unpublished: timer GSIVs and FIQ/IRQ delivery are UNRESOLVED
  (observation); the old hard-coded 30/27/26 remain removed.


## MEASURED CAP0 / MAXNUMIRQ (2026-11-05, m1n1 proxy, read-only)

- CAP0      @0x280400004 = **0x20080c20**  -> P = 0xc20 = **3104** (kext formula), dies-1 (bits 27:24) = 0
- MAXNUMIRQ @0x28040000c = **0x04001000**  -> max_irq = 0x1000 = **4096** (m1n1 formula), bits 27:24 = 4

Conflict is REAL: P=3104 vs 4096. Per the kext-authority rule, the virtual-GIC
emulator must use **P = CAP0[15:0] = 3104** for die/in-die mask-word math.
ExtIntrCfg reset values for vectors 69..75 are all 0x0 (recorded).
aicglbcfg @0x280400014 = 0xe4000000 (recorded).
