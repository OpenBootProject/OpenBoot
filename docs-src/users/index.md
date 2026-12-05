+++
title = "For Users"
summary = "What a user of OpenBoot needs today: the status of installation, and where the information lives."
status = "draft"
facts_source = "own-code"
last_verified = "n/a"
+++

OpenBoot is not released and has no released installer; an installer is
in development. This section is a stub: a
user guide has not been written yet.

## What exists today

- [Prerequisites](../start/prerequisites.md): the hardware and software
  needed to build the image and to run it on a machine.
- [Boot menu and settings](../boot/menu-and-settings.md): what the boot menu
  offers and which settings persist.
- [Supported hardware](../hardware/index.md): what works on which
  device, so you can judge whether your machine is covered.
- [Device List](../hardware/device-list.md): the machines that have a
  descriptor.

## Installer stage 1 (in development)

The installer (`tools/obinstall`) is not released. Its stage 1 runs only on a Mac after you type the word `install`; it shows the
exact plan first and writes nothing before that. It then makes room (optionally), builds a small stub macOS volume group,
seals the OpenBoot object into it, prepares the EFI system partition and stages the second step. The options that matter:

- `--local <dir>` (or `OB_RELEASE_DIR`): the verified release directory with `openboot.bin` and `manifest.json`.
- `--bundle <dir>`: a macOS recovery bundle you already have; without it the installer fetches the pieces it needs.
- `--adopt <group>` with `--placement container` and `--bundle <dir>`: the stub is added as a volume group inside the macOS
  container that is running, not as a new partition. The installer creates no partition and changes no partition table entry, it
  checks that the table is still byte for byte the one it recorded, and it asks for free space in that container (the stub's
  share plus a 15 GiB reserve for macOS updates). The bundle is the member list that `tools/obinstall/src/local_source.py
  --member-list` writes from the running system: digests of the files, not copies. Nothing is written into the shared boot or
  recovery volumes from macOS; a kit on the stub volume does that from the recovery environment. That kit also copies your Mac's own `apticket.<board>.im4m` (the generic ticket of your macOS build, no serial number or nonce in it) from your Preboot into the stub's, because the security tool refuses to create the stub's boot policy without it. The copy stays on your machine; nothing is uploaded and no release carries it. No accept and no hand-off
  step is needed. Without `--placement` the stub is a new partition, as before.
- `--keyset <id>`: the Secure Boot key set, only when the manifest does not name one.
- `--shrink-to <size>`: shrink the macOS container to exactly this size (for example `400GB`, or `min`). The installer reads the
  limits macOS reports, refuses a size below the minimum or one that does not shrink, and stores the plan before the first command.
- `--no-backup`: skip the installer's own verified backup of the partition table, boot policies and settings. The installer asks you
  to type `I HAVE NO BACKUP` first. Without that backup nothing can show what changed, and the only way back from a mistake is a
  DFU revive or a restore, which erases the Mac. Keep your own copy of your data.
- `--lab-console-user <name>`: for lab sessions only. A real install refuses unless an administrator is logged in at the Mac's own
  screen and runs the installer from that account. Over ssh as root (nobody at the screen) this flag names an existing
  administrator account other than root to stand in for the console user: the installer checks that the account is an
  administrator, and it must be the one that runs the installer or root. The commands still run as the account that started the
  installer. A stub built this way records that administrator as its owner. Do not use it on a Mac you use day to day.
- An update that macOS has only downloaded (staged, not applied) does not stop the installer: it stays staged, and the installer
  says so. An update that is applied and waits for a restart still stops it (`pending-macos-update`).

`update`, `rollback`, firmware refresh and capture are not wired yet and refuse.

## What is not documented yet

- Installing OpenBoot as the boot object of a machine. Installing a custom
  boot object changes the boot configuration of the machine; do not do it
  on a machine whose data you cannot lose.
- Installing Windows on a machine with OpenBoot.
- Installing the Windows drivers. The [Drivers](../drivers/index.md) pages
  describe the test-signed contributor path only.
- Updating and removing OpenBoot.

If you need one of these, the [FAQ](../project/faq.md) says where the
project stands, and [Help wanted](../developers/help-wanted.md) lists the
open work.
