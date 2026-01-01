# PSCI-over-HVC layer on top of the spin-table SMP (stage 1, EL2)

Windows ARM64 starts secondary CPUs only through PSCI. Stage 1 now exposes a
PSCI 1.1 subset through the HVC conduit, implemented on top of the existing
spin-table SMP code, and advertises it to EDK II in the UEFI handoff.

## Architecture

- `openboot/src/psci.c` + `psci.h` — pure, host-testable PSCI 1.1 subset
  core. Holds the affinity map (target MPIDR → CPU index) and per-CPU state
  machine (OFF/ON/ON_PENDING). No MMIO or register dependencies; all platform
  actions go through a `struct psci_ops` vtable (cpu_on, cpu_off,
  system_reset, system_off).
- `openboot/src/psci_plat.c` — EL2 platform glue. Initializes the core with
  the HVC conduit when running at EL2 (only EL2 can intercept HVC), wires the
  ops to the spin-table implementation and the existing reset path
  (`flush_and_reboot()`).
- `openboot/src/smp.c` — spin-table side of the glue:
  `smp_psci_register_all()` registers every ADT CPU with the PSCI-visible
  MPIDR (AFF0=core, AFF1=cluster, AFF2=die by the ADT formula, i.e. `core | cluster << 8 | die << 16`; real cores read other Aff2 values, e.g. cpu0 0x040000). A UEFI launch replaces this table with `smp_psci_register_guest()`, the real `MPIDR_EL1 & 0xFFFFFF` of each guest vCPU, the same value as the MADT.
  `smp_psci_cpu_on()` starts a never-booted core through the PMGR core-start
  registers, or redirects an already-running/parked core by writing its
  spin-table target (entry point) and args (x0 = PSCI context_id) and kicking
  it with an IPI/SEV. `smp_psci_park_this_cpu()` is the CPU_OFF park loop.
- `openboot/src/exception.c` — HVC dispatcher. A `hvc #0` from EL1 with a PSCI
  function ID in x0 (0x840000xx / 0xC40000xx) is dispatched to the PSCI core.
  The function-ID range cannot collide with the internal `el1_call` return
  path (`hvc #0` with a small status value in x0). After dispatch, ELR_EL2 is
  advanced past the HVC unless the handler redirected it (CPU_OFF parks the
  CPU at EL2 instead of returning; SYSTEM_RESET/SYSTEM_OFF never return).

## Supported calls (conduit = HVC, version 1.1)

| Function               | Behavior                                             |
|------------------------|------------------------------------------------------|
| PSCI_VERSION           | 0x00010001                                           |
| PSCI_FEATURES          | 0 for implemented calls, NOT_SUPPORTED otherwise (CPU_ON: NOT_SUPPORTED while the guest has one vCPU, `psci_set_cpu_on_supported`) |
| CPU_ON                 | start/redirect target MPIDR, x0 = context_id         |
| CPU_OFF                | park calling CPU at EL2 until a later CPU_ON         |
| AFFINITY_INFO          | ON/OFF/ON_PENDING from the PSCI state table          |
| CPU_SUSPEND            | NOT_SUPPORTED                                        |
| MIGRATE*               | NOT_SUPPORTED / MIGRATE_INFO_TYPE = TOS_NOT_SUPPORTED|
| MEM_PROTECT*           | NOT_SUPPORTED                                        |
| SYSTEM_RESET           | existing `flush_and_reboot()` path (no warm/cold)    |
| SYSTEM_OFF             | no true poweroff yet: the guest's other vCPUs are halted, the panel "Windows has shut down. Hold the power button to power off." is drawn and every core parks; no restart (design O11, `el2_shutdown_panel_park`) |

Fail-closed behavior: an MPIDR outside AFF2:AFF1:AFF0 or one that does not
match a registered ADT CPU is rejected with INVALID_PARAMETERS; CPU_ON on a
running CPU is ALREADY_ON; CPU_OFF from the boot CPU is DENIED; with the
conduit disabled every call returns NOT_SUPPORTED.

## UEFI advertisement

`OPENBOOT_UEFI_HANDOFF` grew two trailing fields in ABI version 2 (existing
offsets unchanged; the fields sit after the CRC-covered region and are
consistency-checked by `OpenBootHandoffValidate` instead):

- `PsciConduit` — 0 = none, 1 = HVC (`OPENBOOT_PSCI_CONDUIT_*`)
- `PsciVersion` — (major << 16) | minor, 0 when no conduit

The producer (`openboot/src/edk2_handoff.c`) fills them from the PSCI core
conduit and sets `OPENBOOT_HANDOFF_HAS_PSCI`. Nothing in DXE consumes them
yet; the follow-up is an ACPI FADT with `PSCI_USE_HVC` + the PSCI UINT32
registers in `OpenBootAcpiDxe` so Windows picks the HVC conduit.

## Host tests

`uefi/tests/test_psci.c` (run at the end of `uefi/test.sh`) covers the
dispatch table, MPIDR mapping (valid/unknown/out-of-range), repeated CPU_ON,
AFFINITY_INFO states, CPU_OFF park/failure paths, SYSTEM_RESET/SYSTEM_OFF
stubs, SMC64 spellings, and conduit-disabled fail-closed behavior. The
handoff producer test asserts the advertised conduit/version fields.

## Open items / hardware validation needed

- End-to-end HVC dispatch is only compile-checked; the EL1→EL2 HVC path, the
  PMGR core-start from PSCI CPU_ON on a never-booted core, and the CPU_OFF
  park loop all need a real-hardware (or VDM) run.
- The UEFI FD entry path that keeps stage 1 resident at EL2 with these
  vectors installed is separate work; PSCI is live only while stage 1's EL2
  exception handlers remain installed.
- SYSTEM_OFF does not power down: it parks on the shut-down panel until the power button is held (documented above). It no longer restarts the machine into Windows.
- HVC 0xC6000004 (`OPENBOOT_HVC_FID_BOOT_FAIL`) is OpenBoot's own call, not PSCI: x1 is the reason, EL2 never returns from it (`boot_fail_from_firmware`).
  3 = the firmware started nothing, 4 = a named loader ran and returned (EFI_SUCCESS or an error): both are E3 (panel, restart and count when dark, parked when a debug host is attached) before the firmware's reset.
  5 = no boot record (a developer boot): the menu returned or a loader exited; E8, never restarted and never counted, the firmware parks without a reset.
  The firmware has no silent dead loop of its own after this point.
- CPU_SUSPEND / SYSTEM_SUSPEND are not implemented; Windows idle paths that
  require them will see NOT_SUPPORTED.
- FADT PSCI advertisement in `OpenBootAcpiDxe` is not done yet.
