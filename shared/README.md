<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# shared: code compiled by the firmware and by the Windows drivers

A file belongs here when the boot object (`openboot/`) or the firmware (`uefi/`) and a Windows driver compile the
same source. The drivers are in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers), which pins a
commit of this repository. There is one copy, and OpenBoot owns it.

| Directory | What it is | Compiled by OpenBoot in | Windows driver |
|---|---|---|---|
| `obans/` | NVMe core for the Apple ANS controller: queues, PRP lists, the write guard, SCSI translation and the RTKit start | `uefi/OpenBootPkg/Drivers/OpenBootAnsDxe` | `obansn` |
| `obhid/` | Keyboard and trackpad: the types, the shared debug page and the touch report decoder | `openboot/src/el2_obhid.c`, `openboot/src/main.c`, `openboot/src/ui_mtp_core.c`, `openboot/src/dbg/dbg_obhid_inj.c` | `obhid` |

Rules:

- Dependencies point one way. A file here includes only its own directory, `include/` and the compiler's headers;
  it never includes from `win/`, `openboot/` or `uefi/`. `tools/hygiene/layoutcheck.py` refuses a relative include.
- No SoC-specific register sequence goes here; see `docs-src/developers/repo-layout.md`.
- The layouts are an interface between the boot object and installed drivers. Changing a structure or a number needs
  a version bump on both sides.
