# obans: Storport miniport for the vANS NVMe window

`obans.sys` is the guest's disk driver on the M5 Pro: a boot-start physical Storport miniport for `ACPI\OBNV0001` (the vANS register
window EL2 shows in place of the Apple ANS controller, `include/vans_regs.h`).
section 6, .

- `core/` SCSI to NVMe, PRPs, tags, LBA guard; no WDK header, host-tested by `tests/obans_host` (`make -C tests/obans_host test`).
- `storport/obans_storport.c` the glue, the only file that includes `storport.h`: DriverEntry, HwFindAdapter (maps the one `_CRS` memory
  range, checks the info page, carves the uncached extension), HwInitialize (polled `obans_start` at PASSIVE_LEVEL), HwBuildIo (SG list,
  mapped address for a possible bounce), HwStartIo, HwInterrupt + DPC, HwResetBus (`obans_reset`, `obans_bounce_release` after CAP.TO),
  HwAdapterControl (Stop: CC.SHN, wait SHST). `obans_kernel.h` is force-included and gives the core its barriers.
- `obans.inf` binds `ACPI\OBNV0001` by hardware ID only, `Class=SCSIAdapter`, `StartType=0`, `LoadOrderGroup "SCSI miniport"`.
- `build.cmd`, `vmbuild.cmd`, `mktestcert.ps1`, `sign.ps1`: EWDK build, `Inf2Cat /os:10_NI_ARM64`, test signing with an in-memory
  certificate (`CN=obans-test`). `tools/win/build-obans.sh` runs them on the build VM (`ssh build-vm`, `C:\build\obans`).

The build is read-only: `build.cmd` pins `/DNVME_NO_WRITE=1` and there is no switch for a write build. Output is test-signed and is for
a machine with testsigning on; it is not for distribution. `tests/dbg_host/check_obans_inf.sh` pins the INF values, the single
`storport.h` includer and the read-only pin.
