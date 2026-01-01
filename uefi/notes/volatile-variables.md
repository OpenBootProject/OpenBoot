# UEFI variables are volatile; UEFI does not touch the SPI NOR

Decision taken on 2026-11-07. It can be revisited.

## Why

- Stage 1 hands over an NV store region in its NVSTORE record (`produce_nvstore`). According to the ruling,
  that region sits on banks 0-2 of the macOS/iBoot NVRAM (anvram), which holds boot-volume and the other boot
  settings. A UEFI write there could corrupt the macOS boot selection.
- So nothing in UEFI consumes the NVSTORE record:
  - `OpenBootNvStoreDxe` (the QSPI FVB) and `FaultTolerantWriteDxe` are not in FVMAIN. Their sources stay, and
    the DSC still builds them.
  - SEC does not map the QSPI P/C windows. An access faults instead of reaching the NOR.
  - Stage 1 still produces the record.
- `VariableRuntimeDxe` runs with `PcdEmuVariableNvModeEnable|TRUE`. It keeps the "non-volatile" store in
  runtime pool memory (`PcdEmuVariableNvStoreReserved|0`), produces both variable arch protocols, and needs no
  FVB or FTW. Every variable, BootOrder and Boot#### included, is lost at reset. BDS rebuilds its boot options
  on every boot.

Host checks in `uefi/tests/test_firmware.py`:
- `test_fv_has_no_nor_writer_and_variables_are_volatile`: the NvStore and FTW FILE_GUIDs are absent from
  FVMAIN.Fv, and VariableRuntimeDxe is built with the emulation PCD TRUE.
- `uefi/tests/test_mmio_map.c`: the QSPI is not in the SEC map.

## What a persistent store needs later

- A region that is not the macOS NVRAM banks and not any other region iBoot or macOS reads or writes. The NOR
  layout must come from the observation, not from guesses. Alternatives that avoid the NOR: a file on the EFI system
  partition, or a dedicated APFS/GPT partition through a block-device FVB.
- Stage 1 then describes that region in the NVSTORE record, HandoffValidate rejects any overlap with the NVRAM
  banks, and the persistent path comes back together:
  - OpenBootNvStoreDxe and FaultTolerantWriteDxe in the FDF;
  - `PcdEmuVariableNvModeEnable|FALSE`;
  - the QSPI windows in the SEC map (`OPENBOOT_QSPI_*_WINDOW_SIZE` in OpenBootQspiLib.h);
  - an EXT_RUNTIME MMIO descriptor for the QSPI, for runtime SetVariable.
- Write enable still also requires `OPENBOOT_NVSTORE_CLOCK_CONFIGURED` (see qspi-clocks.md).
