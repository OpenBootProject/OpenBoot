# agxkmd and agxdod: WDDM drivers for the Apple GPU (AGX G17X, M5 Pro), experimental, built on EWDK

**Building from the public tree: held-back vendor data you must supply, or regenerate with your own tooling.** The public tree
does not contain vendor-compiled or captured instruction data (kernel programs, state-loader programs, copies of macOS memory). The
first four rows below are replaced by stub files that provide the same symbols as zero (or 0xff) arrays and define a switch to 0; the
code that needs the data reports "vendor data not supplied" and is disabled. The last rows are simply absent and the build stops at their include:

| File | What it is | Without it |
|---|---|---|
| `core/agx_vendor_data.h` (stub, `AGX_VENDOR_DATA 0`) | the store, iota and copy compute kernels, the constant kernel program, the ESL helper program and tail block | `agx_kernel_shader()` returns 0 for store, iota and copy, `agx_esl_min_block()` and `agx_clr_build()` return `AGX_EUNRESOLVED`; `agx_store_abi_fill()` and `agx_store_desc_fill()` write only zeros and the zero-buffer descriptor |
| `core/agx_store_mirror.h` (stub) | slices of a macOS resource used by the store kernel | not used without the kernels |
| `core/agx_render_clear_tmpl.h` (stub) | state-loader templates of a clear pass from a capture | `agx_clr_build()` returns `AGX_EUNRESOLVED` |
| `../agxumd/agxumd_vendor_data.h` (stub, `AGXUMD_VENDOR_DATA 0`, 0xff-filled) | the background, end-of-tile and blend programs of the user-mode driver (`loadmx_bg_*`, `loadmx_tail_*`, `nv12_eot_sig`, `hist_*`, `k_fs_esl_blend`) | the routines that patch those programs refuse ("vendor data not supplied"); `agx_cs_build()` returns `AGX_CS_E_CODE` |
| `core/agx_ktab_data.h` | the kernel table, assembled through the vendor's toolchain | the build stops at the include in `agx_chan.c` |
| `core/agx_pwrblk.h`, `core/agx_pwrblk2.h` | power/DVFS defaults taken from a vendor kernel extension by static analysis | the build stops at the include in `agx_fwinit.h` |
| `core/agx_dvfs.h` | DVFS tables taken from a vendor kernel extension and firmware by static analysis | the build stops at the include in `agx_perfmon.c`; the `dvfs` and `fwboot` groups of `tests/agx_el2_host` skip |
| `tests/agxkmd_host/kernel_vectors.h`, `tests/agxumd_host/data/*_cap.h`, `*_att.h`, `g3fb_*_att.h` | reference bytes of vendor kernels and captured state | the tests that read them are guarded (`#if AGX_VENDOR_DATA`, `#if AGXUMD_VENDOR_DATA`) or skip with a message |

Also held back with the data: `tools/agxcap/gen_kernel_vectors.py` (it embeds vendor byte sequences) and the decoded listings of vendor-compiled
programs under `tools/agx3c/tests/data/*/oracle/`. The compiler that could produce your own kernels is `tools/agx3c`; its public build state is in
`tools/agx3c/README.md` ("Public build": its back end does not build from the public tree, so regenerate the data with your own tooling).

To run the paths that need the data, replace the stubs with your own (from your own captures or your own compiler output) and define the switch as 1.
The addk and mulk kernels are assembled by the project's own assembler (`tools/agx3asm`) and stay in `agx_chan.c`. A few short instruction encodings (for
example the four 4-byte moves `mv[16]` in `agx_chan.c`) are kept as encoding facts. Building the host suites from the public tree: `tests/agxkmd_host`
and `tests/agxumd_host` include the held-back headers above and build only with them present; `tests/agx_el2_host` builds the groups that do not need the
power-block and DVFS headers (`make -C tests/agx_el2_host test`) and skips the others with a message.

**Status.** Experimental: the GPU driver is in development builds on the M5 Pro (see the root README for the current state). The sections below are the dated bring-up record, newest last; this one is the first.

**State on 2026-11-11 (first bring-up).** Both binaries (`agxkmd.sys`, render-only; `agxdod.sys`, display-only) compile, link, catalogue and test-sign on
the EWDK ARM64 toolchain (`tools/win/build-agxkmd.sh`, section "Build notes"). **At that date neither had been loaded on any machine or run against
hardware**, and no firmware image carrying the OpenBoot pieces (E1-E4) had been built. The portable core is host-tested
(`make -C tests/agxkmd_host test`); everything that touches Apple hardware is either a PROVEN constant with its source in a trailing
comment or an explicit `AGX_EUNRESOLVED` path (see "What is UNRESOLVED"). Read this file before touching `win/gpu/agxkmd`.

**The armed ladder still ends before the firmware runs.** The `fw-regwin` step stops it with `AGX_EUNRESOLVED` while the firmware register window
(0x2850 +0x8f0, region 17) has no fwva (design U-13; closes final-review M-1 together with the DataMaster descriptors of AU1-1). Since FR2-N2
(final-review-2 N-2 option a) the rule is checked on the params right after the probe, before `agx_power_on`, so that armed run writes nothing at all
(no PMGR write, no UAT ctx-0 record, no 0xd08030 write, no allocation); the late check before `agx_rtkit_init` stays as the second line. Since AU4-4 a second params pre-check, `shared-l2`, follows it before `agx_power_on`: every firmware-visible buffer lives in the firmware CPU's TTBR1 slot 2 (kext gart ranges 8-11), whose tables hang off the shared L2 page the firmware and the SPTM share, and nothing is written to that page until HWQ-A25 (2) shows its contents and the maintainer sets the registry value `AgxHwqA25Shl2Write` = 1 (absent by default; the glue turns it into `fw.params.shl2_write_ok`, A8-SWITCH below), so that stop writes nothing either. FR2-R1 adds only bookkeeping to the armed path: bring-up and `agx_rtkit` record the VA ranges they map in `agx_mm` (no register access, no write; a range `agx_mm` cannot record stops its maintainer before it maps), and the `_CRS` interrupt roles are credited by index (a log-only change). The tasks of the
unknowns rounds 1-3 (AU1-1..AU3-6, section "Amendment run 2026-11-11 (AU1-AU3)") changed the armed path in three ways: (a) PROVEN writes before the ASC starts (AU1-1..AU1-6); (b) armed-path changes after the ASC starts
(AU1-7 allowlist, AU1-8 buffer units, AU2-2 crashlog offer in `agx_rtkit_boot`, AU2-3 type-4 / type-7 handling inside `agx_fwring_drain`, which the
poll DPC calls at `wddm/agx_wddm.c:314`) and the AU2-4 power-on order; (c) everything else is pure, host-tested code that no armed path calls. The
run table's "armed-path effect" column has the detail per task. Every open id and the hw-queue entry that answers
it are in the table "UNRESOLVED ids after the amendment tasks".

**State on 2026-11-16 (S1-B2, after H1B-MEM2).** The four gfx carve-outs reach the driver all-zero on this KC boot family, so the KMD owns the
init: `agx_handoff_init` writes exactly the two proven magic qwords at handoff +0x00/+0x08 (read-back verified; every other byte untouched;
nonzero foreign state refuses); H2-INIT6 P-LOG: `agx_handoff_publish_logbuf` then publishes the log-mirror PA at +0x10 under the same rules, `agx_handoff_verify` is the pre-ASC gate, and the existing TTBAT/shared-L2 builders are reused unchanged.
A dedicated compile-time variant `AGX_INIT_PROBE=1` builds `agxkmd-init.sys`, whose StartDevice runs the bounded init sequence
(`agx_bringup_init_probe`) and never RTKit/ASC, leaving CPU_CONTROL 0; the normal/armed binaries and their registry consents are unchanged.
See the S1-B2 section at the end and `check_init_probe_gated.sh`.

## Layout

- `core/` - the OS-independent driver core, freestanding C11. It reaches hardware and memory only through the `agx_os` vtable
  (`core/agx_os.h`); shared types and status codes are in `core/agx.h`. One module per block:
  - hardware blocks: `agx_regs.h` (windows and offsets), `agx_power`, `agx_uat` (GPU MMU), `agx_asc_mbox`, `agx_rtkit` (incl. poll mode),
    `agx_fwinit` (image row, 25-qword init block, PIO regions, GART), `agx_chan` (DataMaster / device-control rings, ring table),
    `agx_irq`, `agx_handoff` (GFX handoff region geometry, the KMD-owned two-qword init `agx_handoff_init` and the pre-ASC verify);
  - ladder and policy: `agx_probe` (+ `agx_probe_table.h`: the step-1 read-only probe), `agx_bringup` (the step-1/step-2 ladder, below),
    `agx_mm` (first-fit GPU VA bands, grow-only), `agx_fwring` (AIC 450 drain of the event/trace/statistics/log rings), `agx_submit`
    (allowlisted devctl round trip and the monotonic fence), `agx_dsm` (the `_DSM` region table, gap G-4), `agx_fb` (POST-mode check,
    CPU blit/move, and the disp0/DCP address guard used by agxdod). The AU tasks added pure encoders and decoders inside the existing modules
    (live UAT leaf and kext flags, SPTM invalidate, secure-unmap MemDesc ring in `agx_uat`; DataMaster channel state, header, push and the type-4
    barrier record in `agx_chan`; the recovery packet and the MMU fault record in `agx_fwring`; region 17 and Table D in `agx_fwinit`); these are not called from an armed path.
    The exception is the event type 4 / 7 handling of AU2-3: it is inside `agx_fwring_drain`, which the poll DPC runs.
- `wddm/` - the render-only miniport glue, the only agxkmd code that includes WDK headers. `agx_wddm.c` (DriverEntry, PnP, ISR/DPC,
  1 ms poll timer, adapter info, `_DSM` call, render-path DDIs; StartDevice runs `agx_bringup_run`), `agx_os_wdm.c` implements `agx_os`
  on the kernel (`READ/WRITE_REGISTER_ULONG[64]` on `MmMapIoSpaceEx` windows, `MmAllocateContiguousNodeMemory` below 2^42 for coherent
  memory, `KeFlushIoBuffers` for `dcache_clean`, `KeStallExecutionProcessor`, `vDbgPrintExWithPrefix`); `agx_os_wdm.h` is plain C.
- `dod/` - `agx_dod.c`, `agxdod.inf`, `build-dod.cmd`: the display-only KMDOD for the ACPI node `DSP0` (design step 0, Ruling D-1). It
  takes the POST framebuffer over (`DxgkCbAcquirePostDisplayOwnership`), presents by CPU copies into it, fails closed on width 0, and
  never touches display hardware or the DCP.
- `msvc/` - `stdint.h` / `stdbool.h` shims for `cl`. `build.cmd`, `vmbuild.cmd`, `mktestcert.ps1`, `sign.ps1`, `sources`, `agxkmd.inf`
  - the EWDK build, in-memory test signature and the Display-class INF (binds `ACPI\OBG0001`). `out/` and `obj/` are gitignored.
- `tools/win/build-agxkmd.sh` (repository root) - the build-vm driver script.
- `tests/agxkmd_host/` (repository root) - Linux host tests of the core against `fake_os.c` / `fake_fw.c` (a scripted gfx-asc firmware) /
  `fake_uat_walk.c`, one binary per group: `make -C tests/agxkmd_host test`. Also the guards `check_no_dcp.sh` (+ selftest; the DCP
  never-send list as source tokens and addresses), `check_dod_present.sh` (PresentDisplayOnly reads the source only through a locked
  mapping) and `check_wdk_syntax.sh` (clang `-fsyntax-only` of `wddm/` and `dod/` against the NuGet WDK/SDK 10.0.28000 headers; skipped
  without them).
- `tests/agx_el2_host/` (repository root) - host tests of the EL2 pieces in `openboot/src/`: `agx_irqfwd` (AIC 2800/2463/2465 ->
  vGIC SPI 140-142 forwarder rows, SAPT as a LATCH row, Ruling D-12) and `agx_reserve` (planner for the iBoot gfx-* DRAM regions).
  `make -C tests/agx_el2_host test`.
- The other OpenBoot pieces are pure code and compile-only in this run, **not wired into any image**: `openboot/src/agx_ext.[ch]` (the
  `OPENBOOT_EXT_AGX` record, type 18, 200 bytes; host tests `uefi/tests/test_agx_ext.c`) and
  `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SsdtAgx.c` (the `GPU0` and `DSP0` nodes with `_DSM`; `uefi/tests/test_ssdt_agx.c`); both run
  with `bash uefi/tests/run_agx.sh` (host binaries only, needs the edk2 sources). Wiring them in is a merge step (plan "Integration
  steps").

## Driver model

Two drivers, two ACPI nodes (Ruling D-1). `agxdod.sys` (node `DSP0`) is a display-only KMDOD that keeps the iBoot/GOP framebuffer
visible by CPU blits; the DCP owns scanout and nothing here sends it a message. `agxkmd.sys` (node `GPU0`) is a Display-class,
render-only KMD with zero children and physical addressing (`Patch`/`Render`/`SubmitCommand`), compiled against
`DXGKDDI_INTERFACE_VERSION_WDDM3_0`. A KMDOD cannot host the GPU (no allocation, paging, submit or fence DDIs) and the MCDM model forbids
`Present` and declares `ComputeOnly`; a render-only Display-class adapter is implied legal by `HybridDiscrete` ("have no display
outputs") and `D3DKMT_ADAPTERTYPE.RenderSupported` without `DisplaySupported`. All of this is [WEB, unaudited] from
Whether DWM composes on such an adapter is UNRESOLVED (U-9).
`DriverEntry` keeps the single-driver KMDOD alternative as a comment. Which node Dxgkrnl picks for POST on ARM64 UEFI is UNRESOLVED
(G-1, hardware gate HWQ-A13).

## Bring-up sequence (DxgkDdiStartDevice -> agx_bringup_run)

StartDevice evaluates the `_DSM` region table (`agx_dsm`, absent on any failure), fills `struct agx_bringup` and calls
`agx_bringup_run` (`core/agx_bringup.c`, PASSIVE_LEVEL), which holds the ladder of design section 3 as portable code, so the host tests run
the same sequence. It stops at the first non-`AGX_OK`, records `stop` / `stop_st`, logs `bring-up stopped at <step>: <status>` and the glue
tears down what ran (`agx_bringup_teardown`). `AGX_EUNRESOLVED` is an expected stop. observation order: `the observed behaviour:626-641`
(§16.4), except that the chip read always follows `agx_power_on` (fold K-24, §26.3); the firmware part follows §22.5.

Two modes, selected by the registry value `AgxArmed` (absent or 0 = unarmed; the glue accepts only 0 or 1):

- **Step 1, unarmed:** `agx_probe_run` reads the `agx_probe_reads[]` table (the monitor allowlist of hardware gate H0), `agx_probe_log`
  prints it, and the ladder stops at "armed=0" (`AGX_EPOLICY`; StartDevice returns `STATUS_DEVICE_CONFIGURATION_ERROR` by design). Reads
  only: no write, no allocation, no delay. Gate line `agx: probe done armed=0 ps=0x.. chip=0x.. uat=.. asc=.. rvbar=..`.
- **Step 2, armed, poll mode (Ruling D-14):** the table below, ending in `agx: gfx ready role 0 ack sent`. After a full run a 1 ms timer
  DPC (`AGX_WDDM_POLL_PERIOD_MS`) polls the outbox (`agx_rtkit_poll`), drains the firmware rings (`agx_fwring_drain`) and completes a pending
  devctl request (`agx_submit_poll`); with `AgxDevctlProbe` = 1 StartDevice submits the one allowlisted devctl 0x1b (Ruling D-16; allowlisted only because the firmware does not count it into e718, AU1-7, so the power-assert cookie is never written;
  design step 4). No interrupt is needed for steps 2-4; interrupt mode is step 5 (design 3) and needs the forwarder rows merged.

**Maintainer switches past `AgxArmed` (A8-SWITCH, final-review-4 L-3; design.md "Design note A8-SWITCH"). Superseded by S13a for the normal start: both values are gone from the glue, their effect is the fixed inputs of `agx_gpu_light_inputs` (see "What AgxArmed=1 does now"); the text below describes the pre-S13a start.** Two more REG_DWORD values of the same
driver key, read by StartDevice right after `AgxArmed` and before the ladder. Neither INF names them, so both are absent, and off, by default. The
core decoders (`agx_switch_shl2_write_ok`, `agx_switch_rtkit_buf_flags` in `core/agx_bringup.c`) turn a switch on only for its one value read
cleanly; absent, unreadable, not a REG_DWORD or any other value is off. With both absent an armed run writes nothing more than without them: on
today's glue it stops at `fw-regwin`, and once region 17 is supplied at `shared-l2`, both before the first write. Each name carries the hw-queue
entry that must be answered before the maintainer may set it:

| registry value | on for | sets | must be answered first | effect when on |
|---|---|---|---|---|
| `AgxHwqA25Shl2Write` | 1 | `fw.params.shl2_write_ok` | **HWQ-A25** read (2), the non-zero qwords of the shared L2 page, with addendum 1 (shl2[0x0], shl2[0x60], shl2[0xc0], ctx-0 root[2]) and addendum 2 (fwroot[0..2]); the page must have been readable (not "unreadable") | the `shared-l2` pre-check passes when the `_DSM` row is also well formed (base nonzero and 16 KiB aligned, size exactly 0x4000, AU4-4 review L-2); bring-up then maps the view and links its L3 pages into zero entries only |
| `AgxHwqA18RtkitBufFlags` | 3 | `struct agx_bringup.rtkit_buf_flags`, copied into `agx_rtkit.buf_flags` right after `agx_rtkit_init` | **HWQ-A18 addendum 6 (unk-Q3-r4, the one with items 1-3, not the region-17 addendum 6 of unk-Q4-r4) item 3** (the iovmMapMemory options word of an RTKit endpoint buffer, whose IODMA mapOptions bit 1 decides flags 0x3 or 0x1, design round-4 A.3) answered as flags 0x3 | an RTKit buffer request of eps 1/2/4 is mapped with `AGX_UAT_CLASS_SHARED_RW` in slot 2 and answered; the value 1 (flags 0x1, the other candidate) is logged and stays off, because the driver has no leaf class for it (a code change) |

On the shared-L2 view, which `map_phys` maps no-cache (`MmMapIoSpaceEx` PAGE_NOCACHE), the core uses only aligned 64-bit loads and stores and a
full-system DSB: no compare-and-swap and no cache clean (final-review-4 L-1). Whether an atomic is defined on that memory type is UNRESOLVED. The link
stores into a zero entry and reads its own store back; the unlink stores 0 over the driver's own descriptor and reads it back. A foreign store that
lands between the zero test and the store is not detected; that is the accepted residual, and the design note lists it with S-1..S-4.

`agx_bringup_run` order (`enum agx_bstep` in `core/agx_bringup.h` names how far it got):

| step | maintainer | what |
|---|---|---|
| translated resources | `wddm/agx_wddm.c` | `DxgkCbGetDeviceInformation`; one memory descriptor of length 0x3fdc000 is the `GPU0` window (Ruling D-4: GPU window 0x2300000000, sub-blocks by fixed offsets inside it); separately listed descriptors (Fender 0x177000, gfx-asc 0x88000, RVBAR 0x8) are accepted and told apart by length, a gfx-asc window that is not GPU window + its offset is refused (cross-check); at least one interrupt required |
| probe gate (`AGX_BS_PROBE`) | `core/agx_probe.c` | `agx_probe_run` (the 18-row `agx_probe_reads[]` table, reads only; the rows marked `AGX_PROBE_IF_GFX_ON` are skipped when the GFX PS word shows the domain off); with GFX off (bits 7:4 != 0xf) exactly one read and no more. Unarmed ends here |
| power on (`AGX_BS_POWER`) | `core/agx_power.c` | kext power-on order with the sgx toggle placed as §26.3 recommends for a bare-metal port: PMGR domains AFR -> GPX -> GFX (ApplePMGR's parent walk for GFX 362, VR2 Q5 [PROVEN], plan AU2-4; each read first, written `(old & 0xfffffcf0) \| 0xf` only when its actual bits 7:4 are not 0xf, waited on for 0xf up to 8 ms, ApplePMGR's mach-time bound, then one last read; a word with auto-PM bit 28 set and target field 0xf gets WRITE A `old & 0xeffffcff`, wait, WRITE B, wait; bit 28 with any other target field is `AGX_EUNRESOLVED` with no write, macOS panics on it, maintainer decision; the auto-min field bits 19:16 is kept; GFX_ASC / GFX_SGX have no PS word, ADT flag bit 4, §26.1), then `agx_power_sgx_toggle(on)` = clock gate 0x268 (device 616, no own PS word: a GFX re-write only if not on) + power gate (a `_wasDeviceDisabled` query, no write) + exactly one 10 us delay (§26.2-26.3), then dynamic Fender gating enabled. **When iBoot left GFX on, nothing is written.** `agx_power_off` is refused by default (`AGX_EPOLICY`, Ruling D-6) and is never called on hardware; `fw_power_off_wait` (role-1 block) is `AGX_EUNRESOLVED` |
| chip id (`AGX_BS_CHIP`) | `core/agx_bringup.c` | the probe's CHIP_INFO_0 when the GFX domain was on, else one read after power-on -> `chip_id` 0x17..0x1a, `chip_subvariant`; GPU windows are touched only after power-on (§26.3) |
| UAT (`AGX_BS_UAT`) | `core/agx_uat.c` | `agx_uat_init`, `map_phys`/`unmap_phys` hooks, then `agx_uat_program` = the kext guard plus setupMMUConfig order: read 0xd08000; nonzero = iBoot owns the MMU: `agx_uat_attach` keeps it enabled (no config write, 0xd0802c not rewritten, iBoot's 0x3680d8 stays), maps the page at `(0xd0802c & 0x0fffffff) << 14` through `map_phys`, writes the ctx-0 record there (refuses a nonzero record, `AGX_EUNRESOLVED`), unmaps, then 0xd08030 = ctx << 8, read back; zero = GPTBAT 0xd0802c, 0xd08014/18 = 0x80d8, zero 0xd0800c..28, 0xd08008 = 1, 0xd08004 = 0x3ff, 0xd08000 = 1 last, each read back. **Grow-only once `fw_live` is set** (Ruling D-11): `agx_uat_unmap` and `agx_mm_unmap` return `AGX_EUNRESOLVED` (no TLB invalidate known to reach the GPU, K-02/K-03, U-1) |
| firmware row (`AGX_BS_ROW`) | `core/agx_fwinit.c` | `agx_fwinit_select_row(chip_id, subvariant)`: 8 accepted pairs; an unknown chip or `chip_id` 0x17 (G17G, its bundle is not in the observation) returns `AGX_EUNRESOLVED`; any other pair `AGX_EINVAL`. The M5 Pro is INFERRED to be class 0x18 (g17s); its sub-variant and FTAB row are UNRESOLVED until HWQ-A1/A2 answer (A-1, A-2) |
| firmware data (`AGX_BS_FW_ALLOC`, `AGX_BS_FW_MAPPED`, `AGX_BS_FW_DATA`; boot order, §22.5) | `core/agx_fwinit.c`, `core/agx_chan.c`, `core/agx_bringup.c` | role 0 only (role 1 is not booted, §22.8). `agx_fwinit_gart_build` (13 GART qwords, all final: level mask 0x3ffffffc000) -> `agx_fwinit_alloc` (tables 1 and 2, config and 0xe4 singles, record area, block: kext order, 64-byte packing, explicit zero-fill; table 1 entry 7 is size 0) -> map every buffer (`agx_uat_map` with its kext class from `agx_fwinit_res_kext`, AU4-3; since AU4-4 at slot-2 VAs, range 8 = T2/CFG/RECORD/BLOCK from `AGX_MM_FW8_BASE` 0xfffffc2000000000, range 9 = T1/E4 from `AGX_MM_FW9_BASE` 0xfffffc20c0000000, kext gart records [PROVEN]; the driver's L3 pages are linked into zero entries of the shared L2 page only, leaves `agx_uat_pte_live` bank 1, the driver's own bank-1 root entry 2 is never written) -> `agx_fwinit_init_data` (25-qword block; the 0x4c0 state and 0x1ca0 config fields §24.3 gives values for; accelerator-field inputs stay 0) -> `agx_chan_init_fw` **binds the rings into the firmware tables** (no ring memory of its own, each 0x30-byte header sits in its own 64-byte-packed table-2 entry so the old stride question no longer applies to the firmware's rings: devctl header = table 2 entry 12, records = table 1 entry 22, event/log/trace/statistics = table 2 entries 16-24; design 14 item 2) -> `agx_chan_ringtab_from_fw` + `agx_chan_ringtab_write` write the ring table at state +0x1a0..+0x1c8 into the state block (gap G-2 [PROVEN]: read / cfi / write words of the devctl header, records, event header and records; `AGX_CHAN_RINGTAB_MAPPING_PROVEN` = 1) -> `agx_chan_devctl_reset(fresh=1)` (read := cfi := write := 0) -> `agx_chan_dm_reset` + `agx_chan_dm_desc_from_chans` + `agx_chan_dm_desc_write`: the 12 DataMaster descriptors at state +0x20 + 0x20*i (i = 3k + j) and read := cfi := write on the 12 DataMaster headers (U-12, VR T-2 [PROVEN], plan AU1-1; the DataMaster rings stay empty, no DataMaster submission exists) -> `agx_dcache_clean` of the state block, the 12 DataMaster and both devctl headers -> `agx_fwinit_prepare_boot` (first zeroed 0x18-byte record). `agx_fwinit_init_data` also writes the 0x2850 block's region table (60 entries of 0x28 bytes at +0x640, VR S1 [PROVEN] layout, plan AU1-3) from `fw->params.regions`; the glue supplies none (no override, Ruling unk-verify-r1), so every entry is written as 0. `agx_fwinit_init_data` also writes the PROVEN constants of the 0x2850 block (AU1-4; every accelerator- or object-sourced field and the Table D rows stay 0, AU3-6 pins the no-writer rows), the config fields +0x34 / +0x38 from the accelerator bits and +0x40 = 120 (AU1-5; the cookie +0x1c99 is never written by the host), the e730 / 0x780 cross pointers and init words and +0x4 = 1 in both flag regions (AU1-6), and `agx_chan_auxtab_write` the log, trace and statistics ring slots at state +0x1d0..+0x1f8 (AU1-2, stop `agx_chan_auxtab`). All of this precedes the ASC start, so the firmware's first look at the state block sees it. The accelerator-sourced fields of the blocks stay zero |
| GFX handoff region (`AGX_BS_HANDOFF`) | `core/agx_handoff.c` | S1-B2 (maintainer direction 2026-11-16, after H1B-MEM2 proved the region all-zero on this boot family): the KMD owns the init. `agx_handoff_init` requires the two target qwords zero (or the documented idempotent same-value pair, both already the magic from an earlier run of this builder), writes **exactly** the two proven magic qwords at +0x00 and +0x08 (+0x00: SPTM writes 0x4b1d000000000002 (D 27.4 [PROVEN bytes]); +0x08: the same microPPL magic, which SPTM only compares on the no-ADT path (RTB-FW:800); its writer is UNRESOLVED (D 27.6)), reads both back, unmaps as the visibility point and leaves every other byte untouched; a nonzero pair this builder did not place is reserved (`AGX_EUNRESOLVED`, nothing written, the same rule as the nonzero TTBAT record). Then `agx_handoff_verify` (the +0x08 magic read-back) is the pre-ASC gate: stop `agx_handoff_verify`, `AGX_EIO` on a mismatch. An undescribed region stops the ladder at `agx_handoff_init` (`AGX_EUNRESOLVED`: a non-Apple boot must describe it, RTB-FW:811). No EL2/OpenBoot writer, no payload restore, no speculative fields: the driver never writes +0x18, the per-context records or the 0x80-stride slots. The one extension (H2-INIT6 P-LOG, maintainer direction 2026-11-17): `agx_handoff_publish_logbuf` writes the log-mirror page PA at +0x10 after the magic pair, same zero-check/idempotent/reserved rules; see the `agx_logbuf` row below. The writer of +0x08 and the slot count stay UNRESOLVED (D 27.6, RTB-FW:822). `agx_handoff_inspect` remains as the informational read (Ruling D-10), called by nothing on the ladder. Requirements: report `2026-11-09-fold-rtkitbufs-handoff-irq.md`, H1B-MEM2 capture, S1-INIT-RECON |
| log mirror (H2-INIT6 P-LOG) | `core/agx_logbuf.c` | the guest-RAM P-LOG: every `agx_log` line is additionally mirrored as one record into a 16 KiB Windows-owned coherent page (24-byte header: magic 0x4147584c4f470001, next_seq, count; 80 fixed 192-byte records at +24 + i*192, u32 seq / u16 len / 184-byte NUL-terminated text; append-only, count 80 = full means later lines are dropped with no store). The WDM glue arms it in StartDevice (`agx_os_wdm_logbuf_arm`), formats with `RtlStringCbVPrintfA` after the unchanged `vDbgPrintExWithPrefix`, and disarms it in `agx_os_wdm_free_all` before the blocks go. The ladders publish the page PA at handoff +0x10 (`agx_handoff_publish_logbuf`, non-fatal). The DbgPrint log is authoritative; the mirror is a diagnostic read back by OpenBoot's `hwprobe agxlog`. Never changes power/RTKit/init behavior; no persistent storage |
| firmware register window gate (stop `fw-regwin`, first line after the probe and before `AGX_BS_POWER`, second line before `AGX_BS_LIVE`) | `core/agx_fwinit.c`, `core/agx_bringup.c` | `agx_fwinit_regwin_precheck` on the params right after the probe (final-review-2 N-2 option a, FR2-N2) and `agx_fwinit_regwin_check` before `agx_rtkit_init` (plan AU1-3, design U-13; closes final-review M-1 together with AU1-1), same rule and stop name: the g17s firmware takes 0x2850 +0x8f0 (region-table entry 17) as its register-window base and writes through it in its first scheduler pass right after the ready word (VR V-1 [PROVEN]). Unless region 17 is supplied with a nonzero window (present, base and length nonzero, flags bit 0 clear, fwva nonzero), the ladder logs `agx_fwinit: firmware register window, 0x2850 +0x8f0 = region 17, UNRESOLVED (U-13)` and stops with `AGX_EUNRESOLVED` at the first line, before `agx_power_on`: no register write (no PMGR, no UAT ctx-0 record, no 0xd08030), no allocation, no delay, `reached` stays `AGX_BS_PROBE` and teardown touches nothing. The second line only fires if region 17 changed after the first; it stops before `agx_rtkit_init`: nothing is live, no ASC register is written, teardown frees every fw buffer. The glue supplies no region (no override, Ruling unk-verify-r1), so **an armed run on hardware ends at the first line** until the window is mapped with a decided leaf (U-15) and its fwva is passed. Region 17 itself is PROVEN (AU2-5, VR2 Q1: base 0x2300000000 = the GPU window, length 0x21500, count 1, flags 2, `agx_fwinit_region17`; 0x2850 +0x2728 = 0 as macOS writes it, U-14 closed) but nothing calls the builder, because the fwva is a glue choice in a range-10 mapping whose leaf is open: `AGX_UAT_CLASS_FW_MMIO` = flags 0x7 (AU2-1, AU3-1) rests on one INFERRED-high IOKit link. Lifting the stop is an maintainer decision (hw-queue HWQ-A14 note unk-Q1-r2) |
| RTKit state (`AGX_BS_LIVE`) | `core/agx_rtkit.c` | `agx_rtkit_init`, then **`uat->fw_live = 1` before the ASC can run** (Ruling D-11); from here teardown frees nothing the firmware may still read; a second `agx_bringup_run` on the same structs returns `AGX_EPOLICY` (stop "fw_live") with no register access |
| ASC start / RTKit boot (`AGX_BS_RTKIT`) | `core/agx_rtkit.c`, `core/agx_asc_mbox.c` | `agx_asc_start` (precondition RVBAR bit 0 = firmware resident, a running ASC is left alone: OUTBOX0_CTRL bit 0, then CPU_CONTROL RUN only if not running; no RVBAR write, image preloaded by iBoot), `agx_rtkit_boot` (EP0 handshake, start endpoints, buffer requests). A buffer request of any announced system endpoint 1..0xf is answered with a UAT mapping, not a PA, in range 9 of slot 2 (`AGX_RTKIT_BUF_VA_BASE..END` = 0xfffffc2140000000..0xfffffc2180000000, the upper part of gart record 9, placement INFERRED), reply = the 44-bit VA that the firmware sign-extends from bit 43 (RTB-FW:771-787; a VA outside slot 2 is refused, AU4-4), in the common {unit, count, address} layout for every endpoint except the documented endpoint-specific formats — the analytics endpoint (0x07) takes bit 54 in the reply and hands its records back with bits 55:54 = 11 (S1-C item 5, the analysis e02fb14e); but its leaf class is UNRESOLVED (flags 0x3 or 0x1, HWQ-A18 add. 6 item 3), so since AU4-4 every buffer request returns `AGX_EUNRESOLVED` before any allocation and nothing is mapped or answered (`struct agx_rtkit.buf_flags`, set only from the registry value `AgxHwqA18RtkitBufFlags` = 3, absent by default, A8-SWITCH). Only buffer units 1 (4 KiB) and 2 (1 MiB) are answered, unit 0 / 3 is `AGX_EUNRESOLVED` and count 0 `AGX_EINVAL` (AU1-8, as the g17s builder emits them). The g17s endpoint set is PROVEN (AU2-2, VR2 Q2): 0 management, 1 crashlog, 0x20, 0x21, and 0x22 / 0x23 (started by the firmware itself); it has no syslog or ioreport endpoint, so the static path asks the host for no buffer. The live preloaded firmware is authoritative (S1-C item 5): whatever the roll call announces drives the boot — every announced system endpoint 1..0xf is started (S1-C item 5, the analysis d2a4dc92), 0x20/0x21 first, and every announced endpoint's buffer request is answered; no payload file or image is compared anywhere (`tests/agxkmd_host/check_no_fw_payload.sh`). The crashlog is an *offer* on ep 1: it is recorded and neither answered nor mapped, an offer on any other endpoint stays `AGX_EUNRESOLVED`. The g17s roll-call exchange is pinned word for word in `test_rtkit.c` (AU3-3: `0x0080000000000003`, `0x0088000100000003`; no announced endpoint is echoed in a reply (only bit 0 in the base-0 reply, which the firmware drops), START_EP starts 0x20, 0x21 and 1; no START for 0x22 / 0x23). Still UNRESOLVED: the set-0 activation bit and a START_EP for ep 0 (HWQ-A14 addendum 4), the offer trigger and word (HWQ-A14 addendum 3). Needs the UAT. Teardown: `agx_rtkit_release_buffers` (keeps everything while `fw_live`) |
| init word / ready (`AGX_BS_READY`) | `core/agx_rtkit.c` | `agx_rtkit_gfx_init(dev, agx_fwinit_block_gpu_va(fw))`: `0x81<<48 \| (GPU VA of the role-0 block & 44 bits)` on ep 0x20, then the ready word and the 0x89 ack on ep 0x21. Blocking, PASSIVE_LEVEL, never from the DPC. Then `chans->submission_enabled = 1` (accel+0x662 bit 0, D 18.4). Until it returns StartDevice is the only consumer of the outbox (`enum agx_rx_owner`); on the ready word the maintainer passes to the poll DPC / ISR (see "Outbox ownership"). Log `agx: gfx ready role 0 ack sent` (hardware gate H3, HWQ-A14: not read-only, maintainer decision) |
| after ready | `core/agx_fwring.c`, `core/agx_submit.c`, `core/agx_mm.c` | `agx_fwring` binds the event/trace/statistics/log rings (read-index store + clean per ack, Ruling D-3; an index outside its ring stops that ring and counts a protocol error; type-1 entries carry a stamp mask, gap G-3) and `agx_fwring_ready` is the precondition for wanting AIC 450. Event types 4 and 7 are decoded (AU2-3: a type-7 field outside its PROVEN bound is a protocol stop, type 4 latches a restart that drops types 6 and 9, replies owed for types 6, 7, 9, 0xf are counted and not sent because devctl 8 / 9 / ? / 0x21 are not allowlisted; the type-9 reply is UNRESOLVED, U-16, and devctl 9 answers type 7), the recovery packet and the GPU MMU fault record have pure decoders and the kext's read sequence exists as `agx_mmu_fault_read`, which no path calls (AU3-4, U-16f). `agx_submit_devctl` sends the one allowlisted devctl opcode 0x1b, only because it is an opcode the firmware does not count into e718 so the power-assert cookie is never needed (AU1-7), and completes it by the ring read index; DataMaster stays `AGX_EUNRESOLVED` (`dm-record`, U-4): the entry fields, the channel state and header and the 0x48-byte barrier record exist only as pure code (AU1-9, AU2-6, AU3-5). `agx_mm` hands out GPU VA in the FW8 / FW9 / segment bands (since AU4-4: kext gart records 8 and 9 in slot 2 and the bank-0 segment; REGWIN, record 10, is registered only, HOSTPTR, record 11, is reserved) (no caller maps through it yet; since FR2-R1 bring-up `map_fw` and the `agx_rtkit` buffer path record the ranges they map in it first, `agx_mm_register` before the map, `agx_mm_forget` / `agx_mm_leak` after an unmap / a grow-only leak, when the glue set `agx_dev.mm`); unmap stays grow-only (U-1: the SPTM invalidate encoder of AU1-10 and the MemDesc ring of AU3-2 are pure code) |

Teardown (StopDevice or a failed StartDevice, `agx_bringup_teardown`) reverses the order as far as bring-up got: the ISR and DPC go quiet
first (`agx_rtkit_rx_disarm`, the poll timer cancelled and its DPCs flushed before it), `agx_chan_fini`, then, **if the firmware went live,
nothing is unmapped or freed** (log `firmware live, buffers kept (Ruling D-11)`; the glue keeps the coherent blocks too and logs
`teardown: firmware live, <n> coherent block(s) kept`); before that, the buffers are unmapped and `agx_fwinit_free`d. `agx_power_off` is not called (Ruling D-6): the domains are left
as found. Once the firmware
has said ready, the ISR first pops the gfx-asc outbox FIFO into a bounded receive ring (`agx_rtkit_isr_pull`: AIC 2800 is a level line
that stays up until the FIFO is empty, so only popping lowers it) and queues the DPC, then reads `agx_irq_read_status` (MCW, SAPT) and
dispatches (and acks) through `agx_irq_dispatch`; the DPC consumes the ring through `agx_rtkit_dpc_drain` (ring entry ->
`agx_rtkit_handle`, never a mailbox read) and calls `DxgkCbNotifyDpc`. In poll mode the timer DPC takes the same path through
`agx_rtkit_poll` (ISR pull, then DPC drain, under the same ownership rules).

### Outbox ownership

Exactly one consumer of the gfx-asc outbox at any time. `struct agx_rtkit.rx_owner`: `AGX_RX_BRINGUP` (the zero value,
so a zeroed adapter is safe) while `agx_rtkit_boot` / `agx_rtkit_gfx_init` poll in StartDevice; `AGX_RX_DPC` after the
ready word. In `AGX_RX_BRINGUP` the ISR returns FALSE before any register read (`agx_rtkit_rx_armed`) and
`agx_rtkit_dpc_drain` returns without touching the device. In `AGX_RX_DPC` the FIFO's only consumer is the ISR (and the hand-off
callback, which pops a word already pending), the ring's only consumer is the DPC. The hand-off, the one-DPC-at-a-time claim, every ring
entry the DPC takes, and its release (which re-checks the ring under the lock, so no word is left behind) are state changes made inside `agx_os.sync_isr`
(`DxgkCbSynchronizeExecution` on WDDM), so the ring needs no memory-ordering argument (`agx_os.sync_isr` returns 0 when the lock was refused and the callback skipped; the core checks it, see the 2026-11-09 bring-up-stops fold); `agx_os.queue_dpc` is called from inside the hand-off
callback when the ring is non-empty.

### Sends

Every writer of the two INBOX words (bring-up sends, DPC replies, submit-path kicks) goes through one `agx_os.tx_lock`
(a KSPIN_LOCK in `wddm/agx_os_wdm.c`, usable at PASSIVE and DISPATCH_LEVEL, held for a few register accesses, never across
a wait). Bring-up (`agx_rtkit_boot`, `agx_rtkit_gfx_init`, PASSIVE_LEVEL) polls for a free inbox slot with `agx_mbox_send`, one
lock take per poll. Nothing reachable at DISPATCH_LEVEL waits: the DPC drain (`tx_nowait`) and `agx_rtkit_send_kick`
(`DxgkDdiSubmitCommand` runs at DISPATCH_LEVEL) look at INBOX0_CTRL FULL once; a full inbox queues the word in a 16-entry ring
(`AGX_RTKIT_TXQ_LEN`), older words always go out first, and the DPC flushes the ring and queues itself again at most
`AGX_RTKIT_TX_REQUEUE_MAX` times in a row (no inbox-empty interrupt is relied on: its device-side gate is not in the observation). A full
ring returns `AGX_EAGAIN`. An interrupt before the ready word is only counted (`agx_rtkit_isr_gate`, `rtkit.early_isr`, a bounded
diagnostic) and logged by StartDevice.
`DxgkCbNotifyInterrupt(DMA_COMPLETED)` is a TODO until a submission path exists.

### Interrupt lines (requirements on the ACPI `_CRS` and the platform)

Facts from observation `the observed behaviour` section 17 (request `mcp-20261109-025210`). Every AIC
vector on T6050 is **level-triggered**. The ACPI node and the vGIC are OpenBoot's job: `SsdtAgx.c` lists the three wanted lines as vGIC SPIs 140 (AIC 2800), 141 (2463), 142 (2465) (Ruling D-7; 143 is reserved for 450), the forwarder rows are `agx_irqfwd` (SAPT as a LATCH row, D-12); neither is wired into an image yet, and the driver maps the roles by the `_CRS` interrupt index (0 outbox, 1 MCW, 2 SAPT), not by vector value, since FR2-R1 (R-1). What the driver needs from them:

| line | role | in `_CRS`? | why |
|---|---|---|---|
| 2800 | gfx-asc outbox not empty | yes | the only mailbox line the ISR claims. Derived from the FIFO count, no ack: it drops when the FIFO has been popped, which the ISR itself does (`agx_rtkit_isr_pull`, into the 64-entry receive ring; ring full: stop popping and clear OUTBOX0_CTRL (0x8114) bit 0 by RMW, the DPC sets it again once the ring is empty). Device gate: OUTBOX0_CTRL bit 0.: the RMW writes every other bit back as read and no flush/reset of the FIFO exists, so queued words survive the gate (PROVEN at kext level); bit 0 lowers the line with the FIFO non-empty and the line returns on re-enable (INFERRED, near-PROVEN; immediacy UNRESOLVED); the observation calls this back-pressure path sound |
| 2797 | gfx-asc inbox empty | **NO** | asserted whenever the inbox is idle, no host-writable gate (INBOX0_CTRL bit 0 is not one, V6 never writes it). macOS keeps it AIC-masked except while a sender is blocked. The ISR does not claim it, so a connected 2797 storms the CPU. `AGX_WDDM_IRQ_ROLES_WANTED` no longer includes it and `StartDevice` logs a warning if it is listed |
| 2798, 2799 | gfx-asc, role UNRESOLVED | **NO** | same reasoning (probably the complementary full/empty lines); nothing here uses them |
| 450 | sgx idx 4, ring drain | **only after `agx_fwring_ready`** (Ruling D-8); not in the ACPI `_CRS` / forwarder until then |: the idx-4 handler reads no status and writes no register; the one acknowledgement is the ring read-index store (header+0x00 of a shared firmware->host ring header, DMB then a u32 store, PROVEN at byte level), repeated until every ring of the role has read == write. `core/agx_fwring.c` now implements that drain (event, trace, statistics, log rings bound into the firmware tables, the store followed by a cache clean, Ruling D-3; an index outside its ring stops that ring and counts a protocol error; type-1 event entries are decoded as stamp masks, gap G-3; types 4 and 7 by AU2-3) and runs it from the poll DPC. `agx_irq_line_wanted_with(450, fwring_ready)` wants the line only once the rings are bound and none stopped; `AGX_IRQ_ROLES_WANTED` itself still excludes 450, so a plain `agx_irq_line_wanted(450)` is false and `StartDevice` warns if 450 is listed before then. What asserts the line is UNRESOLVED (INFERRED: the ring state; U-5, HWQ-A8), and a blind drain must not drop GPURestart / ChannelError events. The firmware event word (0x42<<48 on ep 0x20) still reaches the DPC through the 2800 mailbox path (`gfx_events`) |
| 2463 (MCW) | sgx idx 6 | yes, only with the ISR live | cannot assert between the init word and the ready word (macOS has it unmasked from before the init word and boots cleanly), so nothing is acked or masked before ready; the pre-ready ISR only counts |
| 2465 (SAPT) | sgx idx 7 | yes, only with the ISR live | fatal, no ack, no in-band recovery ( PROVEN: the kext handler only reads 0xd24044/48/50/54 and panics, no writer of the block exists). The ISR latches the fault block once (`agx_irq_read_status`, four reads, no write), reports `DXGK_INTERRUPT_DMA_FAULTED` / `STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE` to dxgkrnl from the ISR (`agx_wddm_report_sapt_fatal`), stops claiming the source, refuses new work (`agx_rtkit_send_kick` -> `AGX_EIO`) and refuses `DxgkDdiResetFromTimeout`; the DPC logs the block. Never clear-and-continue. Residual: the line stays up and the driver cannot lower or mask it (the AIC is the platform's), so what happens between the report and dxgkrnl's reaction rests on the platform (UNVERIFIED) |
| 2448..2451, 2806 | not created on this Mac | **NO** | |

OUTBOX0_CTRL bit 0 (`agx_asc_outbox_gate`): a read-modify-write exactly like `AppleASCWrapV6::_enableOutbox` (read, replace
bit 0, write back; no constant masks; every status bit goes back as read). macOS sets it in `startCPUWithOptions`, before the
RTKit handshake, and clears it in `stopCPU` before the AIC source is disabled. Here, in the late mode that the normal WDDM start and agxsys run since S13a (`agx_gpu_setup` sets `asc_outbox_late = 1`, the value the EL2 monitor's `agx_fwboot_boot` set on every hardware run before it; `AGX_WDDM_OUTBOX_LATE 0` is now only the AGX_INIT_PROBE build's value): the bit stays clear through bring-up and the hand-off to the DPC sets it under `agx_sync_isr`. In macOS order (`asc_outbox_late = 0`) `agx_asc_start` sets it instead, and
`agx_rtkit_rx_disarm` clears it first, in the same `agx_sync_isr` callback that returns the outbox to bring-up. The hand-off and the disarm
write only while `dev->asc_started`, the hand-off only in late mode (in macOS order it writes nothing). With `asc_outbox_late = 1` the bit stays clear through bring-up and the hand-off is the
enable. That mode is proven on hardware at EL2 (every monitor boot ran with it, the polled FIFO status works without the bit); under Windows it has not run yet (the old WDDM glue ran macOS order, 0), so it is part of what needs the maintainer's sign-off below.

Residual in macOS order: from `agx_asc_start` until the hand-off the outbox line is up whenever a firmware word is pending and
the ISR answers FALSE (counted in `rtkit.early_isr`). That is harmless only if the line cannot reach the ISR before the hand-off: dxgkrnl must connect the
interrupt after it (UNVERIFIED), or the platform must keep 2800 masked until then (AIC masks every vector at start). After the hand-off the
line no longer re-enters before the DPC: the ISR pops the FIFO itself (ISR livelock fix below); the only gate write at DIRQL is the
ring-overflow gate-off, a case that needs 64 unconsumed words.

Teardown window (disarm until `agx_power_off`): the ISR answers FALSE to everything (`rx_owner` is back to `AGX_RX_BRINGUP`), counted in
`rtkit.early_isr` and logged at teardown. The sgx lines cannot be made claimed-and-quiet by this driver and are not expected to assert there:
2463 (MCW) asserts only on a DS-ID clear completion, which this core never issues (ack is for a clear we do not start); 2465 (SAPT)
only on a real access violation, which needs GPU traffic, and StopDevice runs after dxgkrnl has stopped submitting (INFERRED); it is fatal and has no
ack, so claiming it would lower nothing (and once latched the core does not claim it again); 450 is not in `_CRS`. If one asserts anyway the count is the evidence.

## Provenance

Every hardware constant carries a trailing comment naming its source:

```c
#define X 0x1234   /* observation <page>:<line> [PROVEN|INFERRED|UNRESOLVED] */
#define Y 0x5678   /* WEB <url> [unaudited] */
```

`observation` is the driver notes (`<kb>`, read-only);
`WEB` is a value taken from the web (Asahi Linux and the like) that has not
been checked against the observation. A step whose hardware detail is UNRESOLVED returns
`AGX_EUNRESOLVED` and logs it instead of guessing. The observation's labels are kept,
never raised.

The per-module observation pages behind these labels are private notes and are not published.

## Build notes

- **Last recorded builds:** section "Build results" below (the FR2-WB build at 434c3e1 and the AU4-4 build at d76247c, with SHA-256). The build of the
  newest head is recorded by the newest WB task (A8-WB at 08e7c56; A11-WB at the A11 head) in its ledger report and in `win/gpu/agxkmd/out/SHA256SUMS`, not in this file.
- **Windows build (EWDK ARM64, `ssh build-vm`):** `bash tools/win/build-agxkmd.sh` copies `win/gpu/agxkmd` to `C:\build\agxkmd`, runs
  `vmbuild.cmd` there (`call C:\tools\ewdk-env.cmd x86_arm64`; `cl` /W4 /WX, `link`, `Inf2Cat`, an in-memory test certificate from
  `mktestcert.ps1` / `sign.ps1`, the `win/storage/obans` pattern) and fetches `agxkmd.{sys,inf,cat,cer}` and `agxdod.{sys,inf,cat}` into
  `win/gpu/agxkmd/out/` (gitignored) with `SHA256SUMS` and `vmbuild.log`. It refuses to start while `cl.exe` or `link.exe` runs on the VM
  (one build at a time) and installs nothing; no certificate goes into any store, no registry, BCD or testsigning change. The agxdod part
  is `dod/build-dod.cmd` (DriverVer stamped by `stampinf`).
- **Linux syntax check:** `bash tests/agxkmd_host/check_wdk_syntax.sh` compiles `wddm/*.c` and `dod/*.c` with clang
  (`--target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fsyntax-only -Wall -Wextra -Werror`) against the NuGet
  `Microsoft.Windows.WDK.ARM64` and `Microsoft.Windows.SDK.CPP` 10.0.28000.0 include trees (`AGX_WDK_ROOT`, `WDK`, `SDK` override the
  paths); without the headers it prints `wdk-syntax: skipped (no headers)` and exits 0.
- Target DDI policy per binary (H2-INIT3 evidence, 2026-11-16): the normal `agxkmd` keeps
  `DXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0` against the EWDK headers. The `agxkmd-init` H2-INIT
  variant targets the actual WinPE 26100: it is compiled against the matching 26100 NuGet headers
  (`tools/win/fetch-wdk26100.sh`, pinned 10.0.26100.1591, staged to `C:\build\wdk26100` by `tools/win/build-agxkmd.sh`)
  with `DXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2` and linked against the 26100 `displib.lib`.
  WDDM3_0 = 0xF003 in both header lines; WDDM3_2 is 0x11007 in 26100 and 0x11008 in WDK28000, so the numeric value
  must come from the matching header line, never be assumed. Why (proven by disassembly + the H2-INIT2 run, see
  ): the 26100 dxgkrnl rejected the DriverEntry with
  0xC0000059 on a 0xF003 claim while the inbox render-only `BasicRender.sys` on the same 26100 boot.wim stores
  0x11007 and loads; both displib builds accept the official list plus >= their own WDDM3_2, so the 28000 displib
  rejects 0x11007 and the init build fails loudly without the 26100 staging. The 26100 WDDM3_2
  `DRIVER_INITIALIZATION_DATA` layout is 0x608 bytes, the same set the inbox BasicRender fills. `sources` is the
  legacy WDK form kept for reference; the EWDK build does not use it.
- `DXGK_DRIVERCAPS`, `DXGK_QUERYSEGMENTOUT4`, `DXGK_SEGMENTDESCRIPTOR4` and the `IN_CONST_*` macros were written from `web-wddm.md`; the
  real WDK headers matched them (pass 2026-11-08 night).
- The host suites: `make -C tests/agxkmd_host test` (17 groups, 609 tests at the A11-TEXT README commit (575 at the A9-TEXT one, 571 at the A8-TEXT one, 548 at the FR3-LOWS one), per-group counts in "Build results" below; it ends with the trailing check scripts,
  in this order: `check_no_dcp.sh`, `check_no_dcp_selftest.sh`, `check_no_fw_payload.sh`, `check_no_fw_payload_selftest.sh`,
  `check_dod_present.sh`, `check_readme_ids.sh`, `check_readme_ids_selftest.sh`, `check_l4_note.sh`, `check_build_script.sh`,
  `check_init_probe_gated.sh` (+ selftest), `check_hwrun_cmd.sh`, `check_hwrun_cmd2.sh`, `check_hwrun_cmd3.sh` (the H2-INIT3 guest
  command, 21 mutants) and `check_init3_target.sh` (pins the 26100 0x11007 init target: header static asserts, the build define and the
  built DriverEntry store; rejects the old WDDM3_0 binary and the WDK28000-only 0x11008), then `agxkmd_host: ALL PASS`), `make -C tests/agx_el2_host test`, `bash uefi/tests/run_agx.sh` (host binaries only; no OpenBoot or UEFI image
  is built by any of them).
- Test signing on the target: `certutil -addstore root agxkmd.cer`,
  `bcdedit -set TESTSIGNING ON`; whether Project Mu's boot policy honours it is
  UNRESOLVED.

## What is UNRESOLVED and blocks hardware bring-up

Rewritten 2026-11-11 from design sections 9 and 14. Ids are the design's. "Code path" is what the tree does
today. The old README items 1, 6 and 9 are closed as the design says (below); items 2-5, 7 and 8 live on as the ids that follow.

**Closed by design (code exists, hardware confirmation still queued):**

- Old item 1 (ACPI node, `_HID`, `_CRS`, interrupt delivery): closed by design 5.3 / 8.1 / 8.3 and Rulings D-2, D-4, D-7. `SsdtAgx.c` builds `GPU0`
  (`_HID` EISAID("OBG0001"), one QWord window 0x2300000000/0x3fdc000, SPIs 140-142 = AIC 2800 / 2463 / 2465, `_CCA` 0, `_DSM`) and `DSP0`
  ("OBD0001"); the INF binds `ACPI\OBG0001`. Compile-only and **not hooked into the DXE**: whether Windows binds the driver is HWQ-A12.
  2448..2451, 2806, 2797, 2798, 2799 stay unlisted.
- Old item 6 (firmware VA map vs the aperture segment): closed by design 6.2 / 14 item 7, re-banded by AU4-4 (design round-4 C.1): `agx_mm`
  bands FW8 [0xfffffc2000000000, +0xc0000000), FW9 [0xfffffc20c0000000, +0xc0000000), REGWIN [0xfffffc2180000000, +0x1400000), HOSTPTR
  [0xfffffc2181400000, +0x4000000) (the kext gart records 8-11 [PROVEN], placement inside them INFERRED), segment [0x1000000000, +1 GiB); the
  firmware private VM and HOSTPTR reserved and never allocated (U-1 still limits unmapping). The caveat T14 review M-1 carried (bring-up and `agx_rtkit` mapped into the FW and RTKit bands without
  recording an extent in `agx_mm`) is closed by FR2-R1: both call `agx_mm_register` before they map (when the glue has set `agx_dev.mm` after
  `agx_mm_init`), and `agx_mm_forget` / `agx_mm_leak` follow their unmap / grow-only leak, so a later `agx_mm_map` goes around their ranges. A range that
  cannot be recorded stops the maintainer before it maps. Nothing calls `agx_mm_map` yet. A8-MM (final-review-4 L-2): `agx_fwinit_alloc` and `agx_rtkit` are bump
  allocators that do not ask `agx_mm`, so `agx_mm_map` never hands out a VA they can reach: its first fit runs only in FW8 from `AGX_MM_FW8_MAP_BASE` and in FW9
  from `AGX_MM_FW9_MAP_BASE` up to `AGX_MM_FW9_RTKIT_BASE` (fwinit's parts are the lower 1 GiB of FW8 and of FW9; rtkit's is the upper 1 GiB of FW9; placement INFERRED, driver policy);
  `agx_fwinit_alloc` refuses a base or buffer past its part; `agx_mm_register` still takes any range inside the band.
- Old item 9 (RTKit buffers VA, handoff delivery, 450 ring set, 2465 masking): range-9 base stays driver-chosen (band above, reply carries the 44-bit
  VA; the reply and request word shapes are PROVEN in design 15); the handoff region arrives through the `_DSM` table and its check is
  informational (D-10, 5.7, 8.3); the 450 ring set is the G-2/G-3 set implemented by `agx_fwring` (D-8); the SAPT line is a LATCH forwarder row (D-12).
  What stays open of it: the endpoint identity of the buffer requests (HWQ-A14 addendum 2), the magic's writer (RTB-FW:822), the AP-side segment list
  for a flush before unmap, who lowers 2465 on the platform after the fatal report.

**Open, by id (kind: S static recon, W Windows fact, HW-RO read-only hardware, HW-W needs a write or a running firmware = maintainer decision):**

| id | question | code path today | kind / queue |
|---|---|---|---|
| A-1 | M5 Pro sub-variant (CHIP_INFO_0 bits 15:8) | `agx_fwinit_select_row` -> `AGX_EUNRESOLVED` for an unknown chip, `AGX_EINVAL` for an unaccepted pair | HW-RO HWQ-A1 (the step-1 probe) |
| A-2 | FTAB row (g17s/g17c/g17d) on this Mac | row check | HW-RO HWQ-A2 (OpenBoot monitor, outside the GPU window) |
| A-3 | GFX left on by iBoot; bit 28 | `agx_power_on` decides write / no write; bit 28 with target 0xf: clear-then-set sequence, with another target `AGX_EUNRESOLVED` (AU2-4, P-05) | HW-RO HWQ-A3 (first), Q-AG5-1 of unk-Q5-r2 (the other PS-word bits) |
| A-4 | UAT path (0xd08000 guard), whether the flags-0 0xd08030 invalidate makes ctx 0 visible, iBoot's 0x3680d8 bits | `agx_uat_program` branch / `agx_uat_attach` | HW-RO HWQ-A4, Q-A3 |
| A-5 | ASC running, RVBAR bit 0 (firmware resident); the RVBAR qword's offset inside gfx-asc reg[1] is INFERRED-strong at 0 (U18-a), not proven | `agx_asc_start` precondition (RVBAR bit 0 required, a running ASC left alone); the probe reads one qword at offset 0 | HW-RO HWQ-A5, A6 |
| A-6 | runtime ADT gfx-* regions on OpenBoot's ADT | `agx_reserve` / `agx_ext` input | HW-RO HWQ-A9 |
| A-7 | AIC mask state, CONFIG ENABLE at EL2 entry | forwarder init | HW-RO HWQ-A10 |
| A-8 | outbox line is idx 2 (2800) or idx 3 (2799) | forwarder row 2800 -> 140 | HW-RO Q-A1 |
| G-1 / W-1 | how Dxgkrnl picks the POST adapter on ARM64 UEFI with no PCI display | agxdod fails closed on Width 0 | W, then HW (HWQ-A13 and its addendum) |
| G-2 | ring-table mapping and writer | **answered** (design 14 item 1, PROVEN); `AGX_CHAN_RINGTAB_MAPPING_PROVEN` = 1 | closed |
| G-3 | event type-1 layout and its link to completion | decoded as stamp masks; completion by stamps is later; stamp index = kick queue not adopted (G-3 U1, U2) | S |
| G-4 | `_DSM` input/output shapes | 144-byte buffer; the PACKAGE argument encoding is tried 4-arg then 3-arg and logged (U-G4-1, U-G4-5); any failure = regions absent | HW (HWQ-A16) |
| U-1 | TLB invalidate flags and CPU TLBI reach (K-02/K-03) | `agx_uat_tlb_invalidate`, `agx_mm_unmap` -> `AGX_EUNRESOLVED`; grow-only (D-11). The SPTM sequence (`tlbi vale1osnxs` / `rvale1osnxs`, ASID<<48, then the handoff slot step; no MMIO) is the design oracle (design S5 amendment); whether it reaches the GPU UAT cache (U-1b) is open | HW-W HWQ-A8 addendum 2 |
| U-2 | roll-call word; does the firmware wait for the reply | superseded by U-2r in the amendment table below (words PROVEN, AU3-3) | HW-W HWQ-A14 |
| U-3 | devctl kick payload 0x11 meaning, 0x83 vs 0x84 | M5 kext word `0x84000000000011` used as PROVEN; meaning open, harmless | S |
| U-4 | DataMaster work records (types 1/2/3), micro-sequences, TVB | `agx_submit_dm` -> `AGX_EUNRESOLVED` (`dm-record`); narrowed to U-4b / U-4c in the amendment table below | S on the M5 firmware |
| U-5 | AIC 450 raise source; 2448 / GPC lines | 450 wanted only after `agx_fwring_ready`; poll-mode drain | HW-W HWQ-A8 |
| U-6 | OUTBOX0_CTRL bit-0 deassert immediacy | ring-overflow gate path | HW-W HWQ-A8 |
| U-7 | DMA coherency of ASC / GPU with the CPU (X-05) | `_CCA` 0, explicit `dcache_clean`, memory allocated cached | HW-W later |
| U-8 | PMGR off-side change set; whether macOS clears the auto-min field (bits 19:16; iBoot's 0x4000f = auto-min 4) for the GFX group; (wait-bound unit closed: 8 ms, AU2-4, P-12; power-up order closed: AFR, GPX, GFX, P-08); GPX always-on; where the drain + 0-wait sit in power-off | not reached on hardware (D-6) | S |
| U-9 | DWM on a render-only adapter next to a display-only adapter | not needed for steps 0-4 | HW (full Windows later) |
| U-10 | `NUMPOWERCOMPONENTS` / `HISTORYBUFFERPRECISION` load-critical; `DXGKQAITYPE_WDDMDEVICECAPS` returns `STATUS_NOT_SUPPORTED`; kernel import list must keep hal.lib | NOT_SUPPORTED | W (EWDK headers) |
| U-11 | does WinPE load the test-signed display driver with `drvload`; test signing under Project Mu's boot policy | ladder carrier H1/H2 | HW (maintainer-attended WinPE, no M5 disk write) |
| R-1 (README-local, not a design id) | **driver role mapping vs the SSDT (T21 review): fixed in FR2-R1 (host-tested), one part INFERRED**: the glue used to map `_CRS` vectors to roles with `agx_irq_line_role` on AIC numbers 2800 / 2463 / 2465, but `SsdtAgx.c` emits 140 / 141 / 142 (D-7), so `irq_roles` would have been 0. `agx_irq_crs_classify` (core/agx_irq.c) now credits the role by the descriptor's index among the `_CRS` interrupts (0 outbox, 1 MCW, 2 SAPT, the record order `uefi/tests/test_ssdt_agx.c` pins), and reads the vector as an AIC number only to refuse a line that must not be wired (450, 2797, 2448..2451, 2806). The StartDevice log line is now `interrupt index N vector V level L role R`. UNRESOLVED (INFERRED only): that the PnP manager keeps the `_CRS` order in the translated resource list, and raw vs translated vector on ARM64 Windows; both are answered by that log line in a run on an image that carries the node (hw-queue HWQ-A12 addendum R-1) | HW (read-only log line of HWQ-A12; interrupt mode itself is H5) |
| U-12 | DataMaster descriptors at state +0x20+0x20*i (i = 3k + j) | written before the ASC starts from the bound DataMaster rings, which are reset read := cfi := write (plan AU1-1, VR 2 T-2 [PROVEN]); the DataMaster rings stay empty, no DataMaster submission | closed in code (AU1-1) |

Other open points carried from task reviews: (a) a failed armed StartDevice before `fw_live` (stop at `agx_fwinit_select_row` or `agx_fwinit_alloc`, after
`agx_uat_attach` wrote the ctx-0 record into iBoot's page) frees the UAT tables the record still points at, so a second armed StartDevice in the same
boot stops at `agx_uat_attach` (`AGX_EUNRESOLVED`, "record of ctx is not zero") until reboot (T13 review; the risk to the hardware is low, INFERRED);
**until a keep rule exists, reboot between armed attempts**. (b) `check_no_dcp.sh`'s token list is narrower than the never-send list
(`display_shutdown`, `pmgr_reset`, `set_power`, `AP_PWR_STATE` are not tokens; a leading-zero spelling of the disp0 base passes; the exemption covers
all of `core/agx_fb.h`; T11 review finding 5): the guard is a floor, not the rule; extending it is open. (c) the host suites compile with clang, which
defines `__clang__`, so the MSVC-only branches (`AGX_PACKED_BEGIN` `__pragma(pack)` in `core/agx_os.h`, `__dmb` in `core/agx_chan.c`) are covered only
by the build-vm build (T10 review). (d) `agx_fwring` labels the e18 = trace / e19 = statistics header assignment INFERRED; D 27.3
lists them in the walked validator set and the unknowns round 1 amendment (VR T-3) pairs them with e23/e24, so the label is more cautious than the
evidence. Ruling (FR2-TEXT): the label stays INFERRED, because the walked set and the pairing prove the six indices but not which header is trace and which is
statistics; raising it needs the kext's header-to-kind store, and the code comment in `agx_fwring` is unchanged.

Carried from the pre-2026-11-11 list and not covered by an id above: iBoot-owned UAT detail (hardware acceptance of block descriptors / granules other
than 16 KiB, D:1254, decides the 4 KB vs 16 KiB memory model, `web-wddm.md` §4.6); the firmware's GART walk (not in the corpus,
values settled); the accelerator-field inputs of the 0x4c0 / 0x1ca0 blocks (`agx_fwinit_params.state` / `.cfg`, all 0, the observation names no source); the
role-1 (gfx1-asc) kick; IOP-offered buffers (a nonzero address in a buffer request stays `AGX_EUNRESOLVED`, agx_rtkit.c); the IRQ source 5 ack; FeatureScore
for 2.x / 3.x (`web-wddm.md` #8). The design amendments of the unknowns rounds 1-3 (`design.md` after section 15) and their plan tasks AU1-1..AU3-6 are all in this tree; the table
"UNRESOLVED ids after the amendment tasks" below lists what they left open, one row per id with its hw-queue entry. Still open: design U-13 (the runtime fwva of region 17; code path `fw-regwin` `AGX_EUNRESOLVED`), U-15 (the leaf class of that window; blocks H3 / HWQ-A14) and U-16 (event and fault-record meanings; pure decoders, no armed caller). U-13 and U-15 keep the armed ladder from starting the firmware.

## History

The review, fold and run logs of the first bring-up passes cite private notes and are not published;
the state they led to is described above and in the sections below.

## S1-C (2026-11-16, a development stream): full KMD port onto the S1 device surface and the S1-B Windows-owned-RAM invariant

The whole stream-A driver (this directory, the 17-group `tests/agxkmd_host` suite and `tools/win/build-agxkmd.sh`) is ported verbatim from the
reviewed stream-A head (`a development stream` 7e7fe0bd, referenced via `git show` only); the nine core files H1 had already carried were byte-identical,
so the port adds the rest unchanged. On top of the port, S1-C makes three adaptations; no reviewed power/UAT/RTKit bound, the SAPT latch-and-stop or the
render-only/GOP behaviour changes, and the three armed-run stops stay exactly as stream A left them (their hw-queue answers are still absent, see
"UNRESOLVED ids" and the S1-C worker report in the sdd ledger):

- **Region fetch runs against the S1-A SSDT surface.** GPU0 (`ACPI\OBG0001`, the INF's hardware id) now exists: S1-A's `SsdtAgx.c` builds it from the
  type-18 `OPENBOOT_EXT_AGX` record with the same 9-region, 144-byte `_DSM` function-1 buffer (design 8.3 order, b954166a UUID) the KMD's
  `agx_dsm_fetch` parses, so the fetch is unchanged; `agx_wddm_fetch_regions` keeps feeding the handoff row to `agx_handoff_init` /
  `agx_handoff_verify` (S1-B2, see below) and the
  gfx-shared-l2 row to the `shared-l2` pre-check, and every row is logged (HWQ-A16 evidence).
- **The S1-B invariant is enforced host-side** (`core/agx_winram.h`, pure): `agx_dev.winram_top` (the exclusive end of Windows-owned RAM, on the glue
  the max end of `MmGetPhysicalMemoryRanges`) is installed into the UAT before `agx_uat_init`, so every page-table page (GPTBAT, both bank roots, PDEs,
  leaves, shared-L2 L3) passes `agx_winram_check`; `agx_fwinit_alloc` verifies all six firmware buffer PAs before any of them is mapped; an RTKit buffer
  request is checked after `alloc_coherent` and before the UAT map and the reply word. Anything at or above the top (a carve-out, TZ or guard band —
  never Windows-owned RAM) refuses with AGX_EPOLICY before the firmware pointer / ASC RUN; `agx_winram_top == 0` disables the checks for unarmed probes
  and host tests, and the WDDM glue refuses an armed StartDevice without the bound, so hardware always runs checked (never allow-all). New tests: uat +2,
  rtkit +1, fwinit +4, bringup +1.
- **Bounded management diagnostics for the first S1-H2 capture** (all once per boot or per request): `agx: asc RUN cpu_control ...` (or "already
  running"), `agx rtkit: roll-call done, announced endpoints 0x...`, the buffer request line (endpoint, unit, count, bytes), the buffer reply line (PA,
  length, mapped VA, class), the init word line, `gfx ready word received, 0x89 ack sent`, `AP_PWR_STATE on sent, boot handshake complete`, and the
  existing unknown-management line (`mgmt type %u word 0x%llx ignored`) now covers every unknown type with its full payload. **Heartbeat: UNKNOWN** — no
  G17X management type is identified in the observation or the local captures; nothing is counted or guessed. `agx_wddm_poll_start` prints one explicit
  `agx: heartbeat unknown` witness line per boot, and `agx_rtkit.h` carries the capture-gated TODO: identify the type from the H2 capture's unknown-type
  lines, then add a saturating counter and a two-sample report at least 2 s apart with pure tests built from the captured bytes.

Host suite at the S1-C commit (port +8 tests: uat 105 -> 107, rtkit 102 -> 103, fwinit 67 -> 71, bringup 35 -> 36): `make -C tests/agxkmd_host test`
**617 tests in 17 groups**, `agxkmd_host: ALL PASS` (fake_os 6, uat 107, rtkit 103, fwinit 71, chan 59, power 34, handoff 15, bringup 36, regs 6,
probe 12, fb 6, mm 31, fwring 34, submit 43, glue 21, dsm 18, meas 15). `check_readme_ids` checks that each dated total is the sum of its group counts,
not that it is current.

Host suite at the A11-TEXT README commit (A10-MEAS added the `meas` group (15) and the EL2 `agxpwr_meas` group (5), A10-COMPL and A11-M1 took the
`submit` group 24 -> 43; A11-TEXT adds no test, only this README): `make -C tests/agxkmd_host test` **609 tests in 17 groups**, `agxkmd_host: ALL PASS`
(fake_os 6, uat 105, rtkit 102, fwinit 67, chan 59, power 34, handoff 15, bringup 35, regs 6, probe 12, fb 6, mm 31, fwring 34, submit 43, glue 21, dsm 18,
meas 15). `make -C tests/agx_el2_host test` **41 tests in 4 groups**, `agx_el2_host: ALL PASS` (irqfwd 8, reserve 7, agxpwr 21, agxpwr_meas 5).
`check_readme_ids` checks that each dated total is the sum of its group counts, not that it is current.

Host suite at the FR3-LOWS README commit: `make -C tests/agxkmd_host test` **548 tests in 16 groups**, `agxkmd_host: ALL PASS` (fake_os 6, uat 97, rtkit 102,
fwinit 67, chan 59, power 34, handoff 15, bringup 31, regs 6, probe 12, fb 6, mm 27, fwring 34, submit 18, glue 16, dsm 18), then the seven checks. No
firmware image was built.

Host suite at the A9-TEXT README commit (A9-L1 added tests to the uat group (+2) and the glue group (+2); A9-TEXT adds no test, only a guard script): `make -C tests/agxkmd_host test` **575 tests in 16 groups**, `agxkmd_host: ALL PASS` (fake_os 6, uat 105, rtkit 102, fwinit 67, chan 59, power 34, handoff 15, bringup 35, regs 6, probe 12, fb 6, mm 31, fwring 34, submit 24, glue 21, dsm 18). `check_readme_ids` checks that this total is the sum of its group counts, not that it is current.

Host suite at the A8-TEXT README commit (A8-SWITCH, A8-MM, A8-L6 and extra assertions of A8-TEXT; A8-TEXT added assertions, no test): `make -C tests/agxkmd_host test` 571 tests in 16 groups, `agxkmd_host: ALL PASS` (fake_os 6, uat 103, rtkit 102, fwinit 67, chan 59, power 34, handoff 15, bringup 35, regs 6, probe 12, fb 6, mm 31, fwring 34, submit 24, glue 19, dsm 18). `check_readme_ids` checks that the FR3-LOWS total is consistent with its group counts, not that either is current.

## UNRESOLVED ids after the amendment tasks

Ids are the design's (`design.md` sections 9 and the amendment sections B). "Code path" is what the tree does today. A row never raises a label: PROVEN
facts are in the code comments next to the constants. Queue ids are; "no hw-queue entry" means the answer is a static
recon or a driver decision. Two entries carry the id Q-AG5-1 and two Q-AG5-2 (unk-Q5-r2 at 05:55Z and unk-Q5-r3 at 10:34Z, different questions); the
timestamp tells them apart. HWQ-A19 names two entries (unk-S1-r1, the maintainer debugger dump of the 0x2850 block, hw-queue.md:563; and unk-S3-r1, the
cookie versus e718 trace, :572, which a later note at :614 calls HWQ-A19b); rows say which one they mean.

| id | question still open | code path today | hw-queue entry that answers it |
|---|---|---|---|
| U-1a | form of the unmap invalidate | `agx_uat_tlbi_encode` (SPTM sequence, pure); `agx_uat_tlb_invalidate` stays `AGX_EUNRESOLVED` | HWQ-A8 addendum 2 |
| U-1b | does the CPU-issued TLBI reach the GPU UAT cache | unmap grow-only (D-11) | HWQ-A8 addendum 2 (not read-only, maintainer decision) |
| U-1c | firmware consumer of kick 0x85 and the MemDesc ring, who advances its read index | `agx_memdesc_*` pure, unused; unmap grow-only | HWQ-A8 addendum 3 |
| U-2r | set-0 activation bit, START_EP for ep 0, the ep-0 router | roll-call exchange pinned in `test_rtkit.c`; boot as before | HWQ-A14 addendum 4 |
| U-4b | N (header +0x60), end-index producer, record contents | `agx_chan_dm_state_init` / `agx_chan_dm_push` pure; `agx_submit_dm` `AGX_EUNRESOLVED` (`dm-record`) | Q-AG3-3, Q-AG3-1 |
| U-4c | SKSM DataMaster entry, end index and sub-ring on the barrier path | `agx_chan_barrier_build` pure; stamp base INFERRED; since AU4-5 the SKSM kick entry, doorbell words and the 0xf / 0xe records (`agx_ksm_*`) are pure code with x, dm, the mode bit and the 0xe value as inputs, no call site, `agx_submit_dm` stays `AGX_EUNRESOLVED` | Q-AG5-1 and Q-AG5-2 of unk-Q5-r3, Q-AG3-2 (not read-only) |
| U-13 | runtime fwva of region 17 (the rest is closed) | `fw-regwin` stops the armed ladder, then `shared-l2` (AU4-4); `agx_fwinit_region17` uncalled | no hw-queue entry answers the fwva (glue choice); HWQ-A14 note unk-Q1-r2 and HWQ-A18 addendum 4 (read the macOS values) |
| U-13c | whether the GPU's ctx-0 root on OpenBoot (no SPTM-created state) must or may name the shared L2 at root entry 2 (INFERRED-low), and the contents of the shared L2 page after iBoot | `agx_uat_shl2_*` pure; the `shared-l2` stop before `agx_power_on` until the maintainer sets `AgxHwqA25Shl2Write` = 1 (registry, absent by default, A8-SWITCH); `agx_uat_map` links only into zero entries and never changes a non-zero one | HWQ-A25 (2) and addenda 1 and 2 (read-only; the write itself is an maintainer decision) |
| U-15 | GPU meaning of AttrIndx / AP, nG rule, leaf of the firmware buffers | `agx_uat_pte_live`; since AU4-3 `map_fw` maps each firmware buffer with its kext class (`agx_fwinit_res_kext`, T1/E4 0x3, T2 0xb, CFG/RECORD/BLOCK 0x9; FW_MMIO 0x7 PROVEN, VR4 Q4); the RTKit buffer class is UNRESOLVED (no allocation, no reply, AU4-4) | HWQ-A21, HWQ-A22, HWQ-A23 |
| U-15a | perm / caching of each driver buffer, md direction, nG of bank 1, gart gate | `agx_uat_kext_flags`, `FWBUF_RO` / `FWBUF_RW` pure and used by `map_fw` (AU4-3: the per-buffer kext flags are PROVEN, design round-4 A.3); the RTKit endpoint buffers keep no class (`agx_rtkit.buf_flags` 0, UNRESOLVED) | HWQ-A18 addendum 5 |
| U-16 | type-0 and stale-check virtuals, type 9 reply, triggers, what vtable +0x1c8 compares | types 4 / 7 decoded; replies owed are counted, never sent | Q-AG4-1 |
| U-16f | meaning of bits 22:17 and of the select index, MMIO ordering, fault-entry retirement | `agx_mmu_fault_read` exists, no caller | Q-A3 addendum (read-only), U-16f-HW1 (not read-only, maintainer decision) |
| R-09 | offer trigger and word of the crashlog, host duty for eps 0x22 / 0x23 | offer recorded, no reply, no mapping; set 1 never started by the host | HWQ-A14 addendum 3 (offer trigger and word); host duty of 0x22 / 0x23: no hw-queue entry (addendum 3 only shows whether they send buffer requests) |
| R-VR3-1 | class (a) `0x0080000000000c0b` matched no decoded kext firmware-buffer path (flags 0x8) | closed in code by AU4-3 / AU4-4: neither `agx_bringup` map_fw nor `agx_rtkit` uses class (a) any more; what stays open is the RTKit endpoint buffer class (flags 0x3 or 0x1) | HWQ-A18 addendum 5 (shared-data leaves) |
| F-10a | accelerator-sourced fields of the 0x2850 block | PROVEN constants only; the rest 0 | HWQ-A18, HWQ-A19 of unk-S1-r1 (:563) |
| F-10b | values and firmware use of state +0x2d0..+0x304 (kext writers known) | written 0 (accelerator / object sourced) | HWQ-A18 |
| F-10a-D | runtime inputs of the gated Table D fills; D4-third and D5-computed formulas are INFERRED | `agx_fwinit_blk0_tabled` pure with explicit inputs, INFERRED formulas `AGX_EUNRESOLVED` | HWQ-A24 |
| F-10c | sources of accel+0x6b0 bits 0..1 and byte +0x6b9 bit 2 (config +0x30 / +0x34 / +0x38); the caller of the +0x1c99 cookie increment | caller-supplied, 0 = not supplied; the cookie +0x1c99 is never written | HWQ-A19 of unk-S3-r1 (cookie vs e718, :572) for the cookie; no hw-queue entry for accel+0x6b0 / +0x6b9 (a read in the maintainer's macOS debugger session, not queued) |
| P-05 | bit 28 with a target field other than 0xf; does macOS clear auto-min (bits 19:16) for the GFX group | `AGX_EUNRESOLVED`, no write | Q-AG5-1 of unk-Q5-r2 (extends HWQ-A3) |
| U-8 | PMGR off-side change set, GFX-die power groups, where the drain sits in power-off | not reached on hardware (D-6) | Q-AG5-2 of unk-Q5-r2 |

Closed by these tasks: U-12 (AU1-1), U-14 (AU2-5), P-08 and P-12 (AU2-4), the endpoint-identity half of R-09 (AU2-2), the host side of the secure-unmap
handshake (U-1c host part, AU3-2), "where the fault record is read from" (U-16f, AU3-4). The older ids of the table "Open, by id" above (A-1..A-8,
G-1..G-4, U-1..U-11, R-1) keep their rows and their HWQ ids.

## S1-B2 (2026-11-16, a development stream): driver-owned init of the zeroed firmware structures, and the AGX_INIT_PROBE H2-INIT binary

H1B-MEM2 (`gpu-s1-h1b-mem2/probe-1.txt`) proved that on this KC boot family iBoot pre-populates nothing: TTBAT ctx0..3, the whole shared-L2
page and every sampled handoff qword reach the driver ZERO. Maintainer direction 2026-11-16 (S1-INIT-RECON) therefore supersedes the 2026-11-09
"OpenBoot owns the handoff region" rule: the KMD stack constructs the state, bounded and read-back-verified before ASC RUN. Three changes,
all behind the existing builders and maintainer-consent gates:

- **Handoff: `agx_handoff_init` (new, core/agx_handoff.c).** Exactly one page mapping; the write set is exactly the two locally proven
  magic qwords at +0x00 and +0x08 (`AGX_HANDOFF_MAGIC`, D 27.4 / RTB-FW:800 [PROVEN bytes]). Before any store both qwords must read zero —
  the H1B-MEM2 state — or already hold the pair this builder writes (the documented idempotent same-value case; no store repeated). Any
  other nonzero pair is reserved: `AGX_EUNRESOLVED`, nothing written (the nonzero-TTBAT-record rule). Both stores are read back through
  the mapping, then `unmap_phys` is the visibility point. `agx_handoff_verify` is then the pre-ASC gate on the armed ladder (an
  undescribed region now stops the ladder at `agx_handoff_init`, RTB-FW:811). No other byte of the region is ever written; +0x18, the
  per-context records and the slots stay untouched; no payload restore; no EL2/OpenBoot writer.
- **The armed ladder keeps reusing the existing builders.** TTBAT: `agx_uat_attach` (the zero ctx0 record + the one invalidate; a nonzero
  record remains a refusal on every boot). Shared L2: `slot2_map` / `agx_uat_shl2_link` into zero entries only; teardown
  (`agx_uat_shl2_unlink_all`) returns the driver's entries to zero pre-live. The `fw-regwin` and `shared-l2` armed gates, the
  `AgxHwqA25Shl2Write` / `AgxHwqA18RtkitBufFlags` registry consents and the P-ARM route are unchanged; the INF names none of them.
- **`agx_bringup_init_probe` (new, core/agx_bringup.c) + the compile-time `AGX_INIT_PROBE=1` KMD variant (H2-INIT).** The dedicated init
  binary encodes only the maintainer's 2026-11-16 init-test consent: StartDevice runs the bounded init sequence (probe; shared-l2 pre-check;
  power-on; chip decode; UAT init + shared-L2 view; the TTBAT ctx-0 record + invalidate; one shared-L2 link of a driver-owned probe page
  through the existing slot-2 builder; the two handoff magic qwords) and **never** calls `agx_rtkit_init` / `agx_rtkit_boot` / `agx_asc_start` —
  no ASC register is written and `ASC CPU_CONTROL` is read before and after, any nonzero value a stop. A **successful** run then
  **holds** the state instead of reversing it: the TTBAT ctx-0 record, the bounded shared-L2 link and the two handoff magic qwords stay
  in place after StartDevice (`init_probe_va` / `init_probe_held`), so the run's external EL2 readback (monitor `hwprobe agxstat`, then
  `hwprobe agxmem`) witnesses them while the driver is loaded. The cleanup is StopDevice/unload: `agx_bringup_teardown` clears the probe
  leaf, unlinks the descriptor, reads the shared-L2 page back — all zero, or the exact foreign entry logged factually — and unmaps the
  view; the glue's pre-live free-all releases the probe page and the UAT tables. GOP/render-only behavior is unchanged (no sources, no children, no
  poll timer, no display takeover). In this binary only, `fw.params.shl2_write_ok` comes from the compile-time consent (scoped to this
  init-only sequence); `AgxArmed` and the registry switches are not read — the dedicated binary is the consent, so no registry/launcher
  bypass exists. The normal and armed binaries are built from the same sources without the define and are unchanged: they still require
  `AgxArmed` / `AgxHwqA25Shl2Write` / `AgxHwqA18RtkitBufFlags` through the approved P-ARM route. `build.cmd` emits the variant as
  `obj\init\agxkmd-init.{sys,inf,cat}` (same test certificate; the INF is the normal one with agxkmd -> agxkmd-init), and
  `tests/agxkmd_host/check_init_probe_gated.sh` (+ selftest) pins the gating: every `agx_bringup_init_probe` reference in the glue sits
  inside `#ifdef AGX_INIT_PROBE`, that block reads no registry value, and the normal ladder never calls the init probe. The guest command
  file of the H2-INIT hardware gate is `hwrun/s1-h2-init.cmd` (one drvload of the init package, driver left loaded), pinned by
  `tests/agxkmd_host/check_hwrun_cmd.sh` (+ selftest mutants).

Host suite at the S1-B2 commit: `make -C tests/agxkmd_host test` **629 tests in 17 groups**, `agxkmd_host: ALL PASS` (fake_os 6, uat 107,
rtkit 103, fwinit 71, chan 59, power 34, handoff 21, bringup 42, regs 6, probe 12, fb 6, mm 31, fwring 34, submit 43, glue 21, dsm 18,
meas 15), then the nine checks incl. the new `check_init_probe_gated` pair. New tests replay the H1B-MEM2 zero fixtures and pin the exact
write sets: handoff +6 (two-qword write set, read-back, idempotent case, foreign/zero/consent refusals) and bringup +6 (the init probe's
happy path with the byte-for-byte zero restore, foreign shared-L2 entry, no-consent/unmapped/undescribed/overflow refusals before writes,
nonzero TTBAT record, CPU_CONTROL gate).

Host suite and Windows build at the S1-H2-INIT3 commit (this fix): `make -C tests/agxkmd_host test` 629 tests in 17 groups, `agxkmd_host: ALL
PASS`, then the trailing checks incl. the new `check_hwrun_cmd3.sh` (the `hwrun/s1-h2-init3.cmd` gate, 21 mutants refused) and
`check_init3_target.sh` (header probes + built-binary DriverEntry pin). `make -C tests/agx_el2_host test` ALL PASS. EWDK ARM64 rebuild via
`tools/win/build-agxkmd.sh` (now staging the pinned 26100 NuGet headers/libs to `C:\build\wdk26100` for the init block): `agxkmd: build ok
sys=150232 cat=ok`, `agxdod: build ok sys=43736 cat=ok`, `agxkmd-init: build ok sys=148184 cat=ok`, all three infverif rc=0 (log
`win/gpu/agxkmd/out/vmbuild.log`, sums `win/gpu/agxkmd/out/SHA256SUMS`): agxkmd.sys `4fae908840f38d791a0ed02cea3f51141f59e83d053a1f08fcc9a7c055c8d8a2`,
agxkmd.inf `c915a6efb0590d54411df31c2bb42891af342711ae0486d039a55cde28bcc48a`, agxkmd.cat
`1b2b31ed3c98e0a39693b280953750c2da452b588f0ae294cc570f3efd7dcd48`, agxkmd-test.cer
`fb54cf955713bddcb80f7cc065eb408b5df70ce438f7dbc05c466c4352310ba2`, agxdod.sys
`96a7f2030921b4b9cf665192513698542bb1c4a0d9a2e9a1591b5dc9ac1b5afd`, agxdod.inf
`068a83d7d52754974884c432c14affc0c352ed6c523ad694c931176e1f1543db`, agxdod.cat
`38c7430704d18085ac565502397784d435281b185db248aaf018b638963120de`, agxkmd-init.sys
`713291faa3496a39315e3520200f4cca0983d41ca2f498ba5b405648d00148af` (DriverEntry stores init.Version = 0x11007, disassembly-checked by
`check_init3_target.sh`; the previous WDDM3_0 build was `77f05b52...`), agxkmd-init.inf
`e5b035ecfde743539390a895510bb74e62d46dc97b650d22216efbebc9fafe37` (unchanged), agxkmd-init.cat
`50f7a54b243e8f569466a5e518005e7480e6beac71e8bf4575737f15acb708fe` (changed with the new sys). The H2-INIT3 package staged for the carrier
at carries exactly these four init files. Header evidence: NuGet
Microsoft.Windows.WDK.ARM64 / SDK.CPP 10.0.26100.1591 (sha256 `9b018251...` / `dd94b09e...`, `tools/win/fetch-wdk26100.sh`):
`d3dukmdt.h` 26100 has WDDM3_2 = 0x11007 vs 0x11008 in WDK28000; 26100 WDDM3_2 `DRIVER_INITIALIZATION_DATA` = 0x608 bytes, the layout the
inbox BasicRender.sys (10.0.26100.9444 boot.wim) fills with the same sparse DDI set this driver has. KC/FD untouched: KC
`e4709fae46cf6f3c96357689ea860184648c1df13198e67ebd11bccbbaba518d`, FD `285998d04ea1651537e129962cbef4ab9bcf78429dbf0a3b7b34a6c3a53c2761`.

## agxsys (M2): the same core behind a plain WDM driver

`sys/agx_sys.c` + `sys/agxsys.inf` build `agxsys.sys`, a plain WDM function driver (System class, no graphics kernel subsystem, no
`displib`) that binds the same ACPI node as agxkmd (`ACPI\OBG0001`). It exists because loading any Display-class driver blanks the panel on
this machine. Install one of agxkmd / agxsys, never both. Build: `tools/win/build-agxkmd.sh` (same VM run, target output `agxsys.{sys,inf,cat}`
in `out/`); hardware run file: `hwrun/m2-agxsys.cmd` (guarded by `tests/agxkmd_host/check_hwrun_m2.sh`); no dxgkrnl token guard:
`check_agxsys_no_dxgk.sh`.

What it does at START_DEVICE: forwards the IRP down, takes the translated memory resources with the same window rules as
`agx_wddm_take_resources`, arms the guest-RAM P-LOG mirror (`agx_os_wdm_logbuf_arm`), computes the Windows-owned-RAM bound
(`MmGetPhysicalMemoryRanges`, required), fills the hardware-proven bring-up inputs (`shl2_write_ok = 1`, `rtkit_buf_flags = 3`,
`regwin_fwva = AGX_MM_REGWIN_BASE`, `pio_regions = 1`, `init_magic = AGXSYS_FW_INTERFACE_MAGIC` = `AGX_INIT_MAGIC_3514_60`, checked with
`agx_fwinit_magic_known`), fetches the handoff and shared-L2 regions by sending the core's `_DSM` image as `IOCTL_ACPI_EVAL_METHOD` to the
lower device, and runs `agx_bringup_run` in poll mode (`asc_outbox_late = 1`). On success a 1 ms timer DPC polls the mailbox, drains the
firmware rings and completes devctl requests (as `agx_wddm_poll_dpc`); on a ladder stop it logs the stop, tears down and fails START with
`STATUS_DEVICE_CONFIGURATION_ERROR`. STOP / REMOVE cancel the timer, flush DPCs and tear down with the WDDM glue's firmware-live rules
(coherent blocks and windows are kept once the firmware may be live). `agx_os.sync_isr` is a `KSPIN_LOCK` (DISPATCH_LEVEL) and `agx_os.queue_dpc`
a driver DPC. The agx_os implementation is `wddm/agx_os_wdm.c`, unchanged.

What it does not do: no interrupt connection (the `_CRS` interrupts are only logged), no IOCTL interface, no registry switch, no display,
no power-state handling (power IRPs are passed down), and it cannot read the firmware image: the interface magic is a named constant until EL2
publishes the value it scans (`agx_fwinit_magic_scan`). `QUERY_STOP_DEVICE` is refused (a restart would rerun the ladder on a live firmware).
Nothing here has run on hardware.

## First light on the shared core (S13a, 2026-11-22)

The WDDM glue (`wddm/agx_wddm.c`) and the plain WDM host (`sys/agx_sys.c`) no longer carry their own copy of the start sequence. Both embed `struct agx_gpu` (core/agx_gpu.h, the device state the EL2 monitor runs) and start through `core/agx_gpu_light.c`: `agx_gpu_light_start` = `agx_gpu_setup` + `agx_gpu_bringup` + `agx_gpu_after_ready` with BOTH firmware roles and the inputs of the monitor's boot word 818941774 (`AGX_GPU_START_WORD`, hardware run ruling of 2026-11-22, WORDS.md: SAFE on 321 sets and 128 repeats; word 1614 is retired because its frequency controller runs without caps, the firmware gates the GPU in 8.333 ms windows and a 3D job at a window edge hangs; the bits are decoded by `agx_gpu_in_from_word` in core/agx_gpu.c, the same function the monitor calls) (KSM queues in range 6, role-1 power control, the generated store-kernel layout, PIO regions, shared-L2 write, RTKit buffer class 0x3, init magic 3514.60), then `agx_gpu_light_queue_setup`, `agx_gpu_light_compute` (kernel table entry 240) and `agx_gpu_light_render`. The poll DPC polls and drains both roles (`agx_gpu_poll_rtkit`, `agx_gpu_drain_both`). The WDDM glue runs the jobs only with the registry value `AgxFirstLight` = 1 (maintainer switch, absent = off), at PASSIVE_LEVEL before the poll timer starts; agxsys runs them always. The registry switches `AgxHwqA25Shl2Write` and `AgxHwqA18RtkitBufFlags` are gone (the hardware answers them); `AgxArmed` stays.

Stop is refused: `agx_gpu_light_stop` logs and returns `AGX_EPOLICY`; `DxgkDdiStopDevice` returns `STATUS_UNSUCCESSFUL`, agxsys refuses `QUERY_STOP_DEVICE` (as before) and logs it. A restart within one boot does not work on hardware (#1662, #1846, #1854, #1860). (The AGX_INIT_PROBE binary keeps its old StopDevice: poll stop, then the teardown that returns the shared-L2 page to zero.)

AGX UNRESOLVED points of this path (each is an explicit error or a missing input, never a guess):
- `UNRESOLVED(restart)`: stop and restart within one boot (above).
- `UNRESOLVED(replay-source)`: where the replay set bytes of a render job come from in a driver; `agx_gpu_light_render` without bytes returns `AGX_EUNRESOLVED`, both glues pass none.
- `UNRESOLVED(adt-power-tables)`: the ADT power values of the start word (perf-states and perf-state-count, gpu-num-perf-states, gpu-perf-base-pstate, gpu-pwr-sample-period-aic-clks, gpu-power-sample-period; `struct agx_gpu_light_cfg.adt`, each with a validity flag) do not reach Windows; both glues pass none. Unless all are valid the fill and every controller bit stay off as a whole and the start logs one line saying so, so the start is word 818941774 without them, effectively the word 78/206 class, which has NOT been cleared for render on hardware.
- `UNRESOLVED(ktab-window)`: only an image that defines `AGX_KTAB_WIN` (the EL2 monitor, which restricts the kernel table to a window to keep its size down: `AGX_KTAB_WIN=240247` for kernel 240) can lack the table entry, and then `agx_gpu_light_compute` returns `AGX_EUNRESOLVED`. The kernel driver defines no `AGX_KTAB_WIN`: the whole table is compiled in and kernel 240 resolves (host test `ktab_kernel_240_resolves_with_the_kernel_drivers_own_defines`). (F11 of review 2: this line used to say the kernel driver needed the define.)
- `UNRESOLVED(tlbi_asid under Windows)`: the CPU TLB invalidate by ASID (#49, #50) is not provided; user contexts (agx_gpu_ctx_install with a CPU invalidate) are refused by the core.
- `UNRESOLVED(fault guard under Windows)`: a faulting MMIO access in the kernel is a bugcheck, there is no latch (`agx_os.faulted` is NULL); the monitor's wait loops have no stop on a fault here.
- `UNRESOLVED(interrupts)`: poll mode is the only mode run on hardware (A-7, A-8, U-5, U-6); the WDDM ISR path is unchanged and unproven.
- `UNRESOLVED(contiguous-alloc)`: whether the 160-entry contiguous-block table of `agx_os_wdm` and 4 MiB contiguous blocks (the 32-block UMA ring pool) are available on a running Windows.
- DXGK context = render instance (K1 / K2 of the fourth driver-night list; core: `agx_gpu_rctx_pool_*`, `agx_gpu_rctx_destroy` = PARK, `agx_rnd_park`; glue: `AgxDdiCreateDevice` / `CreateContext` / `DestroyContext`, built on the VM, not run). `DxgkDdiCreateContext` takes the lowest parked slot or the lowest never-made one (slot k = context id k + 1, queue pair 3 + 2k / 4 + 2k, HW-buffer ID k + 1, the pairing that ran on hardware) and makes the instance under the driver heap policy; `DxgkDdiSubmitCommandVirtual` runs in the context's own instance (`agx_gpu_submit_render_ctx`). The limit is explicit: `AGX_GPU_RCTX_PROVEN` = 2 simultaneous contexts (`AGX UNRESOLVED(more-than-two-render-contexts)`); a third `CreateContext` fails with `STATUS_INSUFFICIENT_RESOURCES` and the log line `agx: render contexts: the limit of 2 simultaneous contexts is reached ...`. `DestroyContext` is a REUSE scheme, not a release: the context record is removed and the CPU TLBI by ASID run, the user-half mappings are unmapped and the target / stream / heap / arena memory is zeroed, the slot's buffers, tables and two render channels are KEPT (no channel teardown message is known, the context-0 mappings are grow-only while the firmware is live: `AGX UNRESOLVED(render-channel-release)`), and a later create on the slot writes the record again for the new maintainer (nothing allocated). Not proven on hardware: that a parked slot's channels accept a job after the record was written again (`agxfw render 23 <slot << 8 | 1 << 16>` then a submit on the slot is the experiment). Without a `tlbi_asid` hook (this glue: `AGX UNRESOLVED(tlbi_asid under Windows)`) the core refuses the park with nothing changed, the slot is lost for the boot and the DDI still returns success: a process that creates and destroys contexts uses up the two slots. `AGX UNRESOLVED(residency)` stays: no WDDM allocation is mapped into a context yet (`GPUMMU-16K.md`), so a submission ends `AGX_EUNRESOLVED` until it is.
- Contexts task (2026-11-24): the render slot is per PROCESS (all DXGK contexts of a process share it; the last one to go parks it), 20 slots (`AGX_RND_S6_SLOTS`, windows 8..19 above the far UMA pool inside the same 2 GiB), `MaxRenderCtx` default 16 (hardware: only 2 ever ran), `TlbiMode` default 1, slots from the fifth on get a light 24 MiB heap, a slot whose last job has not stamped or whose release met a taken gate is retried (`AGX_RSLOT_DYING`, `rel_pending`) instead of lost, StopDevice parks every live slot before the detach, the descriptor carries the parked slots in a pool block (`struct agx_desc_rslots`) with their leaf-mirror pages (no new pool page per attach), the P-LOG pointer is cleared under its lock before the range is unmapped (bugcheck 0xD1), the crumb ring is freed at Unload. Host tests: `tests/agxkmd_host/test_ctxslots.c`, the pool test in `tests/agx_el2_host/test_fwboot.c` (AGX_MULTI=1).
- `AGX UNRESOLVED(fence-completion)` (F8 of review 2; M2 changed it, a development stream): `DxgkDdiSubmitCommandVirtual` (`AgxDdiSubmitCommandVirtual`, PASSIVE_LEVEL) no longer blocks. It copies the UMD's blob into the submission queue (`agx_subq`, core/agx_m2.c, 8 slots) and returns `STATUS_SUCCESS`; one system thread runs `agx_gpu_submit_render_proc` (the core's blocking submit, now over the process's mapped memory) and then tells dxgkrnl exactly once through `DxgkCbSynchronizeExecution` + `DxgkCbQueueDpc`: `DXGK_INTERRUPT_DMA_COMPLETED` for `SubmissionFenceId` on success, `DXGK_INTERRUPT_DMA_FAULTED` when the core refused or the job failed. A 100 ms timer DPC is the watchdog: a request that has run longer than `AGX_WDDM_WATCHDOG_MS` (core wait 3 s + 1 s) is reported faulted and its late result dropped. The stamps are still read by the core's own 1 ms wait loop, not by the ISR / poll DPC (`agx_compl` stays unwired), so interrupt mode and poll mode complete the same way; the poll DPC stands still while the core runs (`submit_busy`) and the open-ISR-gate caveat stays (the interrupt path also drains the rings). `AgxDdiResetFromTimeout` still fails (no GPU reset): [Microsoft: a failure return makes the OS bug check]. Not verified by anything that ran on Windows or hardware.
- `AGX UNRESOLVED(start-latency)`: first light busy-waits inside StartDevice (IRP_MN_START_DEVICE at PASSIVE_LEVEL), up to about 21 s in the worst case: `agx_gpu_wait` steps in 1 ms with `agx_udelay(1000)`, which under WDM is 20 x `KeStallExecutionProcessor(50)` (a pinned CPU), and the budget is queue setup 3000 ms + compute 3000 ms + recovery (3000 + 3000 + 50 ms) + the resend 3000 ms + a second recovery. No code change yet. Options: (a) run first light on a system worker thread (`IoQueueWorkItem` / `PsCreateSystemThread`) after StartDevice returned, with the poll timer started only when it finished (the single-consumer rule of the fwring drain stays); (b) a staged start: StartDevice returns after `agx_gpu_light_start`, each first-light job is one later step (queue setup, compute, render) from a work item; (c) make `agx_os_wdm_udelay` sleep with `KeDelayExecutionThread` for waits of 1 ms or more at PASSIVE_LEVEL (the comment there already names this place), which frees the CPU but keeps StartDevice blocked.

## What AgxArmed=1 does now (needs maintainer sign-off before the first load on hardware)

Since S13a, `AgxArmed` = 1 alone starts the whole sequence of the monitor's boot word 818941774 (with the ADT power values absent, see `UNRESOLVED(adt-power-tables)`), without any further maintainer switch (the two switches `AgxHwqA25Shl2Write` and `AgxHwqA18RtkitBufFlags` are gone; their values are fixed inputs). In order, with the log mirror armed first:
- it powers the GPU on (`agx_power_on`) and starts BOTH firmware roles: role 0 on gfx-asc and role 1 on gfx1-asc, acknowledged in the macOS order (the old start ran role 0 only), polled, with the outbox line gated until the hand-off (`asc_outbox_late = 1`, not the macOS order the old WDDM start used);
- it sets up the KSM queues in the kext's range 6 with the generated store-kernel layout (the old WDDM start had no KSM; agxsys places the buffers with its VA allocator, WDDM with the fixed `AGX_KSM_GEN_*` VAs);
- it writes to the shared-L2 page the firmware and the SPTM share (`shl2_write_ok = 1`): the TTBR1 slot-2 table views are linked into zero entries only;
- it answers RTKit endpoint buffer requests with buffer flags 0x3;
- it binds the firmware rings of both roles and starts the 1 ms poll timer; with `AgxFirstLight` = 1 (WDDM) or always (agxsys) it first runs queue setup, one compute job and one render job (the render job has no replay set: `UNRESOLVED(replay-source)`).
StopDevice is refused (`UNRESOLVED(restart)`). None of this has run under Windows on hardware: the sequence is proven at EL2 only. The maintainer must sign off on this before the driver is loaded on the machine for the first time.
