+++
title = "Installer findings"
summary = "Why the first OpenBoot installer was removed, what was measured on an M5-generation Mac with macOS 27.3, and the direction a new installer should take."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++

OpenBoot has no installer. The first one, `tools/obinstall`, was removed on
2026-12-05 because its core design does not work on macOS 26 and later. This page
is for a contributor who wants to build the next one. It records the goal, what
was tried, what the hardware did, the facts that were measured on the way, and
the design that is expected to work. A GitHub issue titled "Installer: needs a new design for macOS 26+
(hollow stub does not boot)" tracks the work.

Labels used below: **measured** means observed on hardware or in tool output,
**read** means read in decompiled code or a public source, **inferred** means
reasoning without a direct test, **unverified** means nobody has checked it.

## Goal

- One command, run in macOS, in the style of the Asahi Linux installer.
- Windows 11 on Apple silicon through OpenBoot. The installer prepares the OpenBoot
  boot object, the EFI system partition, the partitions for Windows, and the
  Secure Boot key set. Stock Windows Setup does the rest.
- All Apple firmware the machine needs is taken from the user's own macOS at install
  time. Nothing from Apple is shipped or downloaded by the project.
- Nothing destructive happens without a typed confirmation and a verified backup of
  the partition table and boot policies. Existing macOS volumes are never changed.

## Why a separate macOS volume group at all

OpenBoot starts as a custom kernel object. On Apple silicon that is a per-volume-group
choice: each macOS volume group has its own LocalPolicy, kept by the secure enclave
(SEP), and a custom kernel needs that policy at the Permissive level. Changing the policy
of the main macOS (the one the user lives in) would put it at reduced security, so
OpenBoot keeps its own small group.

Setting the policy is "step 2": `bputil` and `kmutil configure-boot` must run in the
recoveryOS (1TR) that belongs to the target group. In any other recoveryOS the SEP answers
`pairing (17)` and refuses (read in the `bootpolicy` library: the value comes back from the SEP, not from
host code, and no tool option bypasses it). A recoveryOS can create a Full Security policy for
another group, but it cannot downgrade it. So the group must exist and its own recoveryOS must boot before step 2.

## The design that was tried: a hollow stub

The first installer followed the Asahi installer: build a small "stub" volume group that
carries only what Apple's tools check, with no real operating system inside. It had the
boot objects in Preboot, the recovery BaseSystem image in Recovery, an install-media
marker file and a renamed `SystemVersion.plist` on a System volume, an empty Data
volume with a skeleton user directory, and `bless --setBoot` to create the LocalPolicy. The
plan was then to boot that stub's recoveryOS once and run step 2 in it.

It works on older macOS and on M1 and M2. Asahi builds its stubs from old identities
(12.x to 14.x). It does not work on macOS 26 and later.

## What happened on hardware

Test machine: M5-generation Mac, macOS 27.3 (build 26C5035r). All of these are **measured**.

| Variant | Result |
|---|---|
| Hollow stub as new volumes inside the existing macOS container | Choosing its recoveryOS in the boot picker shows the Apple logo and a progress bar at a few percent, with a live cursor, and never shows a window. |
| Hollow stub in its own small container, the Asahi layout (own Preboot, Recovery, Data, System) | The same hang. The shared container was not the cause. |
| Re-bless (`--rebless`), to restore a missing `spih` field | No change. |
| Setting `SystemVolumeUUID` in NVRAM to the stub | No change. |
| Deleting the `failboot-breadcrumbs` NVRAM record | The record is only written by iBoot's "fall back to recovery" path. It stayed frozen in the macOS view; deleting it had no effect. |
| `recovery-boot-mode=sharedisk` | Not settable from macOS; no change. |
| FileVault on the stub's Data volume | `diskutil` refuses (error -69596). |
| Booting the stub as an operating system (verbose boot) | The kernel panics in `bsd_init` with "Root Volume, root hash authentication is required", then `rootvp not authenticated after mounting`. The stub's System volume has no sealed root snapshot. |

The panic path is understood from the kernelcache: the APFS kext decides that a root volume
of the normal type always needs root-hash authentication; the check passes only when the System volume
is sealed (the incompatible-feature bit for sealed volumes is set) and a snapshot named
`com.apple.os.update-<root hash>` exists. A hollow stub has neither. When the root is a RAM disk
(recoveryOS boots that way) the check is skipped, so the panic does not explain the recovery hang.
The recovery hang is a stall in user space before the first window is drawn (the recovery front end holds the
screen at the logo until a key-recovery or boot-recovery assistant finishes). Both the panic and the hang
disappear in a group that is a complete, verifiable operating system. That is the only common
factor found, and it matches the public report below. The exact stalling step was not proven; no log
exists for a hung recoveryOS.

### Noise that is not the cause

These lines appear in the verbose log of the stub boot and also in the log of a healthy
boot of the main macOS on the same machine. Ignore them:

- `TXM [Error]: Errno: selector ... | 78`, `trap failed: set boot uuid`, `failed to
  set boot uuid in supervisor`, `magazine[c1bt]: failed to get nonce`, `failed to read nonce slot data`;
- `nx_get_volume_group ... volume groups tree is not setup yet`;
- `ARV disabled: 0` and `internal build: 0`.

The breadcrumb records (`failboot-breadcrumbs`) were identical before and after the stub
hangs, so they carry no information about the hang.

### Public report of the same failure

Asahi installer issue 441 (M4 MacBook Air, macOS 26.5.1) describes the same symptoms:
the yellow "needs to be reinstalled" screen, the `rootvp not authenticated` panic, and
`pairing (17)` from the main macOS recoveryOS. The reporter tried changing the install-media
version, hiding files, a separate "Finish Installation" volume, and reduced security; none
helped. The one thing that worked was a **complete second macOS volume group** (a real sealed System
volume) in free space, booting its own recoveryOS, and doing the Permissive step and `kmutil`
there. No maintainer replied and no follow-up exists. As of early December 2026 the Asahi
installer still builds stubs only from old identities.

## Why the group cannot simply be copied

A complete group needs a volume-owner crypto user in its Data volume. Only Setup Assistant (or
Apple's installer) creates one. Crypto users cannot be copied from another group. The System
volume, by contrast, can be copied: the sealed root hash depends only on the build, not
on the machine. The System volumes of two separate real installs of the same build on the
test machine carry snapshots with the same name. The machine-specific part, the personalised
manifest signed into the boot ticket, is made by `bless` through Apple's network signing service.
That is **inferred** to be enough for a replicated System volume to pass the seal check.

## Measured facts that stay useful

All **measured** unless marked.

- **Recovery tool set.** The 1TR terminal has `md5` (use `md5 -q`) and no `sha256`
  tool. It also lacks `readlink`, `diff` and `cmp`. Scripts that run there must verify with
  `md5 -q` only and avoid those tools.
- **Boot ticket.** The global `apticket.<board>.im4m` of the running macOS (a generic ticket for the build, with no serial number or
  nonce) must be present in the restore directory of a group, because the
  security tool refuses to create a boot policy without it. It can be copied from the
  user's own Preboot.
- **Restore bundle path.** The `bootcaches.plist` of macOS 27.3 has a `bless2` dictionary but
  no `RestoreBundlePath` key. A stub must write its own `bootcaches.plist` with that key.
- **Time Machine local snapshots pin the container minimum.** `diskutil apfs resizeContainer ... limits`
  reports the minimum as the current size while local snapshots exist.
  `diskutil apfs listSnapshots` prints "This snapshot limits the minimum size of APFS Container"
  on the pinning ones. Deleting all local snapshots with `tmutil deletelocalsnapshots` lowered the
  minimum by about 4.8 GB on the test machine; auto-backup recreates them hourly, so shrink
  right after the deletion or disable it. System-volume `os.update` snapshots appear to hold a
  further part of the minimum (**inferred**).
- **`resizeContainer` is exact on 4096-byte media** (tested on a 4096-byte raw disk image, not on
  the internal SSD). The new last block is the first block plus the target divided by 4096, rounded down; the first
  block never moves; a target that is not a multiple of 4096 is rounded down. A shrink smaller than 16 MiB is refused
  (error -69742). Growing back with the original size or with `0` restores the whole 128-byte
  partition entry byte for byte.
- **`addPartition` after the container** starts at the next block and has exactly the requested length rounded down
  to 4096.
- **`diskutil apfs deleteContainer` removes its partition table entry** (no free entry is left behind).
- **`bless --setBoot` makes the target the default boot.** A hung stub set this way hangs on every
  power-on. Restore the default boot at once (the boot-volume value is checked), and make later boots one-shot picker choices.
  A stub that panics as an OS also loops. Never leave the default on a group that has not booted.
- **NVRAM.** Variables outside Apple's namespaces are not listed by `nvram -p` on macOS 27.3;
  read one by its full key. Keys of the recovery front end could not be written from macOS.
- **Recovery enumerates every container.** The recovery key assistant lists all internal APFS volumes
  of all containers and hides volumes that have no encryption users, so a separate container does not
  isolate a stub from the main macOS volumes.
- **Footprint** of a complete group, from the running 27.3 system: the sealed System snapshot is about
  14 GB; the recovery volume about 4 GB (boot objects plus the BaseSystem image); the Preboot boot
  objects about 1 GB; the cryptex minimum about 3 GB (a Rosetta cryptex adds 7 GB, avoidable). A trimmed
  group (no caches, no downloaded Apple Intelligence assets, Spotlight off, updates off) was about 20 GB.

## Proposed direction

A real, small macOS group, built from the user's own sealed System snapshot:

1. In macOS, preflight (model, build equals the firmware build, no pending update, enough free
   space in the macOS container, on AC power), a typed confirmation, a verified metadata backup,
   and extraction of the firmware from the running group's Preboot.
2. Create a new volume group inside the existing macOS container (no repartitioning). Replicate the running
   System volume's booted snapshot into it with `asr` (Volume Restore with Creation, source a
   snapshot, never `--erase`, never a target that is not the new volume). `asr` keeps the snapshot's name and
   identifier, so the seal is preserved.
3. `bless --setBoot` for the new group (Apple's own admin prompt), then restore the default boot to the main macOS
   at once and verify it. The new group is booted once through the picker.
4. Setup Assistant runs in the new group: local administrator account only, no Apple Account, FileVault off,
   updates and indexing off. That creates the volume-owner user that cannot be copied.
5. Step 2 in that group's own recoveryOS: `bputil` for the Permissive level and `kmutil configure-boot`, using a
   script that fits the 1TR tool set above, then set the group as the default boot and show the OpenBoot hold
   window.
6. Windows area (ESP, MSR, Windows, WinRE) is made as before, by shrinking the macOS container, then sealed into the
   boot object's install slot.

Removal deletes the group by its volume-group identifier only, then the Windows area by recorded identifiers.

### Open questions and the experiment for each

| Question | Experiment |
|---|---|
| Does `asr` from the running macOS fill the new group's Preboot and Recovery? On an M1 with macOS 26.5.1 it failed four times out of four ("Operation not permitted", system integrity protection) after a full System copy. | See the hardware probe below. If it fails, does `bless --setBoot` create those directories? Else run `asr` in the main macOS recoveryOS (one more visit), or use `startosinstall --volume` (Apple's installer, about a 15 GB download, fully supported flow). |
| Is the replicated snapshot accepted without the root-hash panic, and does Setup Assistant start? | Boot the new group once from the picker. |
| Does the new group's own recoveryOS come up and pair (no `pairing (17)`), and do `bputil` and `kmutil configure-boot` then succeed? This decides the whole design. | Run step 2 there. |
| Real footprint: does `asr` clone or copy the cryptex content? Can the Rosetta cryptex go? | Free-space delta before and after; delete it in a scratch group and boot. |
| Can macOS `bless` make the new group a one-shot boot, or must the user use the picker? | Try `--nextonly` with a scratch group. |
| Does an update of the main macOS keep the OpenBoot group's Permissive policy and custom kernel? | Compare `bputil -d -v` before and after an update. |
| Does `deleteVolumeGroup` from macOS remove the group's Preboot and Recovery directories and its LocalPolicy? | Create and delete a scratch group, list Preboot. |
| Does Setup Assistant need network access (activation)? | Run it with Wi-Fi off. |

The main risks: `asr` copying more than the System volume (fills the disk or copies private data;
mitigate with the System snapshot as the only source, a free-space floor, and a watchdog), a wrong
target or an `--erase` destroying the main volume (a pinned argument builder and a re-check of the container
identifier right before execution), and a default boot left on an unbooted group.

### Hardware probe: asr from the running macOS

Replicating the running System snapshot with `asr` on the M5 is **unverified**: the hardware probe never ran
(the link to the machine was down). The only data is from an M1 with macOS 26.5.1 (four attempts): `asr`
replicated the System volume completely, then failed copying the Preboot contents with "Operation not
permitted" (system integrity protection), and the target System volume showed `Sealed: Broken`. So whether the
seal survives a replication from a running system is also open; check `diskutil info` on a scratch
volume first.

## What the removed code did, and where it is

The code is in the git history. Check out commit `0cccbc1` (`tools/obinstall`, `tests/installer_host`,
`tests/installer_mac`) to see all of it. The branch `feature/own-container-stub` (last commit `844f471`,
now deleted from the remote; the commit is still reachable if you fetch it by hash or recover it from a
fork) holds the own-container variant.

What is worth salvaging:

- **The partition and sealing path for the Windows area.** Shrink of the macOS container, adding the Windows
  partitions, a prediction gate ("is the partition table the one the install recorded"), the verified metadata
  backup, and sealing the Apple partition set into the boot object's install slot. In the branch, the seal has a strict
  mode: `build_adopt` with `expect_changed={guid: planned last block}` and `expect_added={guid: recorded raw bytes}`
  refuses any drift of an existing entry between the shrink and the sealing, and a test suite covers the refusals.
- **Rollback discipline** (from the branch's review): grow-back targets the recorded original partition entry
  and accepts any end from its first block to the old end if the range is free; a retry after a failed grow-back
  grows back instead of reporting success; any stop after a write prints "do not reboot" and offers the accept step
  for the table as it is; resume uses the stored plan rather than command-line options; the shrink floor
  (16 MiB) is checked at plan time.
- **Shell patterns that survive the 1TR tool set.** The step 2 script and the 1TR kit: `md5 -q` checks only,
  remount, reading the pairing state with `bputil -j` before acting, and a post-check.
- **Secure Boot onboarding checker** (`sbonboard.py`): prints the phase from six exported lines; see
  [Secure Boot after a fresh install](../users/secure-boot.md).
- **Setup kit writer** (`setupkit.py`) for the Windows Setup stick: driver package, signed policy, README.
- **Firmware extraction** is not removed: `tools/obfwextract` still reads the trackpad and Wi-Fi firmware from a
  macOS Preboot directory.

Not worth keeping: the hollow stub builder, the install-media marker handling, the 1TR fill kit that copied
restore files into a stub, the pinned-IPSW restore bundle fetcher and the container-placement planner for a stub.

## What stayed in the repository

`tools/install` (the 1TR kit that installs the boot object into an existing group), `tools/slot`
(the install slot and its sealing format used by the boot path), `tools/obfwextract`, `tools/release`, and the host
tests of those in `tests/install_host`. The boot object still reads the slot, so anything that fills the slot
must follow `tools/slot`.
