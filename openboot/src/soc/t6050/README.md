<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# SoC t6050

The T6050 is the SoC of the M5 Pro, the one supported device. The directory holds its
register maps and sequences (see `../README.md` for what `soc/<soc>/` means).

## Files

| Files | Content | Linked by |
|---|---|---|
| `apcie_t6050_params.*`, `apcie_t6050_params_adt.c` | every ADT input of the PCIe bring-up (pure reader; the ADT binding is in `_params_adt.c`) | `WLAN_BOOT=1`, `WLAN_UP=1` |
| `apcie_t6050_ps.*` | stage-1 power-manager rows of the PCIe controller | `WLAN_BOOT=1`, `WLAN_UP=1` |
| `apcie_t6050_ctrl.*` | stage-2 controller rows of the bring-up | `WLAN_BOOT=1`, `WLAN_UP=1` |
| `apcie_t6050_bringup.*` | bounded bring-up engine for the Wi-Fi/Bluetooth module's port | `WLAN_BOOT=1`, `WLAN_UP=1` |
| `cpuperf_t6050.*` | per-cluster performance state tables | `CPUPERF_GUARD=1` (with `SMC_INIT_PROBE=1`); the header is also read by memory DVFS and the launch code |
| `tsens_t6050.*` | cluster temperature sensor sites and decode | `CPUPERF_TSENS=1`, `HWPROBE=1` |
| `pmp_m5b_main.*` | main-core half of the PMP hold-state start | `PMP_M5B=1` |
| `pmp_m5c.*` | PMP endpoint protocol engine | `PMP_M5C=1` (implies `PMP_M5B=1`) |
| `tb_*.c`, `tb_*.h` | Thunderbolt SoC tables and sequences (PHY CIO sequence, PMGR power states, ACIO gates, NHI layout), used by `openboot/src/tbcore`; host-tested by `tests/tb_host` | none yet (not linked into `openboot.bin`) |

The flags are described in `openboot/Makefile`. The PMP flags are for test images and are
left out of `RELEASE` images.

## Default and release images

The default image and the release image link none of these objects.

## Names

`m5b` and `m5c` in the PMP file names may denote design stages rather than chips (see the
comment at `PMP_M5B` in `openboot/Makefile`). They are kept as they are.

## Other SoC ids

No other SoC id sharing this code has been verified. `devices/t6051/j716s.toml` is
experimental.
