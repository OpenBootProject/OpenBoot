# diskutil facts for installer partitioning (disk images, then a real 4096-byte disk)

The table below was measured with `tests/installer_mac/probe_diskutil_facts.py` and `partition_image_driver.py` on a Mac running macOS 26.5
(Apple silicon), on **hdiutil sparse images attached as virtual disks** (`BusProtocol=Disk Image`, `Virtual`,
`Internal=False`, **512-byte blocks**). The section "4096-byte real disk" below repeats the key facts on an internal 4096-byte-block disk. Host code that
depends on these facts is in `tools/obinstall/src/partition.py` (`expected_range`, `check_placement`).

| # | Fact | Evidence |
|---|---|---|
| 1 | `diskutil addPartition <slice> <fmt> <name> <n>B` carves the new partition out of the free extent that starts right after `<slice>` (`anchor.last + 1`). It never uses another extent. | 20+ adds; a request that does not fit the extent after the anchor fails (rc 1, `-5344 not enough space` or `-69519`) and leaves the table unchanged. |
| 2 | **Start rule depends on the type.** `%C12A7328-F81F-11D2-BA4B-00A0C93EC93B%` (ESP), `%E3C9E316-0B5C-4DB8-817D-F92DF00215AE%` (MSR), `%DE94BBA4-06D1-4D40-A16A-BFD50179D6AC%` (WinRE) and `APFS`: start = `anchor.last + 1` exactly (not rounded), length = `n / block size` exactly. `%EBD0A0A2-B9E5-4433-87C0-68B6B72699C7%` (Basic Data): start rounded **up** and end rounded **down** to 1 MiB inside `[anchor.last+1, anchor.last+1+n)`; so a size that is not corrected for the skipped bytes gives a shorter partition. | Anchor ends at LBA 3339327 (not MiB aligned): ESP 477 MiB -> first 3339328, 976896 blocks. Basic Data 100 MiB -> first 3340288, 202752 blocks (99 MiB). The installer sends `n = (planned end + 1 - (anchor.last + 1)) * bs` for Basic Data and gets exactly the planned range (first 8984576, 262144 blocks). |
| 3 | A request longer than the extent after the anchor is **silently shortened** to the extent (rc 0) when the disk has that much free space in total; it fails when it exceeds the total free space. | 808 MiB into a 761 MiB extent -> 761 MiB partition, rc 0. 2000 MB with 1.2 GB free in total -> rc 1. The planner therefore proves that the planned end lies before the next used LBA (`check_placement`). |
| 4 | Size syntax `<n>B` is exact bytes. A size that is not a MiB multiple is accepted (`100 MiB + 4 KiB` -> 100 MiB; end rounded down for Basic Data). | A2. |
| 5 | `%<TYPE-GUID>%` with `%noformat%` as the name works with an upper-case GUID in `addPartition`. The resulting **GPT name is empty** for every type (also `APFS OpenBoot`: the name is the APFS volume name, not the GPT name). Find a partition by GUID, never by name. | GPT dumps. |
| 6 | `addPartition ... APFS <name> <n>B` creates **one** GPT entry (type 7C3457EF), a synthesized container and one volume named `<name>`; no other entry changes. | A5. |
| 7 | MediaKit keeps the entry array sorted by LBA: after an add, entries after the new one move to a higher index. Slice numbers (`diskNsM`) are **not** LBA order and not creation order (a partition added later can get a lower number). Always resolve a device from the GUID right before the command. | Dumps and `diskutil list` after 6 adds. |
| 8 | `diskutil info -plist <GPT unique GUID>` (upper case) gives `DeviceIdentifier` (the slice), `DiskUUID` (= the GUID), `ParentWholeDisk`, `TotalSize` (= entry bytes) and `Content`. For an APFS container's GUID it is the physical store slice. | A6 for every entry; confirmed on the internal disk of the real Mac17,8 (macOS 27.3) in text and plist mode, see the real-Mac section. An APFS *volume* is a different case (fact R3 below): `devmap.resolve` stays strict for slices, `devmap.resolve_volume` handles volumes. |
| 9 | `diskutil apfs resizeContainer <store slice> <n>B` shrinks to exactly n bytes (`last = first + n/bs - 1`), keeps `first`, adds no entry. | A8: 1500000256 -> 1073741824 bytes. |
| 10 | `newfs_msdos -F 32 -v EFI /dev/r<slice>` on a planned ESP slice succeeds, `fsck_msdos -n` is clean, the GPT is unchanged. | A9, 100 MiB at 512-byte blocks. Also measured at 4096-byte blocks with 260 MiB, see the 4096-byte section below. |
| 11 | `diskutil eraseVolume free free <slice>` removes exactly that GPT entry, the others are unchanged. | A10. |
| 12 | `diskutil apfs deleteContainer <container ref>` **removes the store's GPT entry** from the map (it does not leave a `Free` partition with the same GUID). `remove` handles both ("already gone"). | A11: the entry disappeared, "Removing disk8s6 from partition map". |
| 13 | `partitionDisk ... APFS Base 1500M` makes containers whose last LBA is not MiB aligned (e.g. 3339327), so free extents start unaligned, like on a real Mac. | Layout dumps. |
| 14 | `hdiutil create`/`attach` have no block-size option (`-sectors <count>` only): **a 4096-byte-LBA image cannot be made** here. | `hdiutil create -help`, `attach -help` grep for sector/block. |

Not verified: `bless` formats, concurrent Disk Utility, `resizeContainer` on a 4096-byte disk (fact 9), whether an `ob-*` NVRAM
value survives a reboot (see the NVRAM entry below). The first run on the
real disk must therefore pass through `check_placement` before and the planned-LBAs check after every command, which
stop at the first deviation (the partition is then recorded and `remove --stub-only` removes it).

## Real Mac17,8, macOS 27.3: read-only probes (2026-12-04)

Measured on the internal disk of a real M5 Pro MacBook Pro (Mac17,8), booted once into macOS from OpenBoot, with read-only
commands only (image tests of this directory were also re-run on 27.3: every fact above reproduces on 512-byte images).
Host code that depends on these facts: `devmap.resolve_volume`, `bootvol.py`, `sysinfo.parse_running_group`,
`osenum.bputil_d`, `preflight.probe_pending_update`, `tools/obfwextract/obfwextract.py` (`locate`, preboot mode),
`tools/obinstall/install.sh`. All identifiers in tests are synthetic.

| # | Fact | Where the code relies on it |
|---|---|---|
| R1 | The internal disk has 4096-byte LBAs (`diskutil info -plist disk0`: `DeviceBlockSize` 4096, every slice too); `gpt -r show` and the installer's raw GPT read (`dd` from `/dev/rdisk0`, 4096-byte blocks, as root) agree. A 512 MiB FAT32 ESP on that disk is mounted and shown as `MS-DOS FAT32`, content `EFI`. | `preflight` no-4096-lba, `accept.read_gpt` |
| R2 | The free gaps of a Mac that already holds a Windows area are small (a few GB in total, in two or three pieces between the Windows entries and the Recovery container): a stub container and an ESP fit (`--stub-only`), a stub and a 64 GB Windows area do not. Making room needs the macOS container resized (the deferred G4c2 case). | `partition.plan` no-fit, `preflight.NO_FIT_HINT` |
| R3 | `diskutil info -plist <GPT GUID>` returns the slice. A lookup by an APFS volume's `VolumeUUID` also works, but the volume's `ParentWholeDisk` is the synthesized container disk (`disk3`), never `disk0`; the physical disk is reached through `APFSPhysicalStores` (`disk0s2`). | `devmap.resolve_volume` |
| R4 | `diskutil info -plist` has **no `APFSVolumeUUID` key**: the volume identity is `VolumeUUID` (= `DiskUUID`). System and Data volumes carry `APFSVolumeGroupID`, Preboot, Recovery and VM do not. The Data volume's `VolumeUUID` equals its group id. The running System volume is the snapshot slice (`disk3s1s1`), whose UUID differs from the volume's. `diskutil apfs listUsers` works per volume only. | `devmap.resolve_volume`, `diskutil.parse_containers` |
| R5 | NVRAM `boot-volume` is `EF57347C-0000-AA11-AA11-00306543ECAC:<PART>:<VG>`; `<PART>` is the container's GPT unique GUID with the first three fields byte swapped (`0A1B2C3D-4E5F-6071-...` is stored `3D2C1B0A-5F4E-7160-...`), `<VG>` is the group id as is. `nvram boot-volume` by name fails ("data was not found"); only `nvram -p` lists it. `upgrade-boot-volume` carries the same value. | `bootvol.py` |
| R6 | `bless --getBoot` prints the NVRAM default volume (OpenBoot's group on an OpenBoot Mac), **not** the running one; `bless --info` without an argument fails. The running volume group is `/chosen apfs-preboot-uuid` (equal to `boot-uuid`). | `sysinfo.parse_running_group`, `remove.booted_group`, `handoff._boot_ok` (checks the default on purpose) |
| R7 | `bputil -d` without `-v` prompts "Pick a macOS installation" on a Mac with several groups and ends on EOF; `-v <VGID>` does not prompt. `csrutil authenticated-root status` prompts the same way. `bputil` works under `sudo -n`. An OpenBoot group reports Permissive, 3rd-party kexts enabled, `Kernel CTRR Status: Enabled` and a `coih`; a stock group Full security and no `coih`. | `osenum.bputil_d` |
| R8 | An installed object is an IMG4 around an IM4P: 75 bytes of DER header, the 50331648-byte payload uncompressed, then a manifest trailer of 3002 to 3004 bytes (the file size varies per install: 50334725..50334727). The slot magic `OBSLOT01` sits at payload offset 41664512 (0x27BC000). | `verify.installed_payload_md5`, `h3-flip.sh` (size-independent) |
| R9 | Preboot group directory: `restore/Firmware/<Board>_Multitouch.im4p`; `ftab.bin` and the Centauri ticket sit together in `boot/<nsih>/usr/standalone/firmware/Centauri/`; `restore/centauri/` holds tickets only. `ftab.bin` is not under `restore/`. `boot/active` names the active `nsih`. | `obfwextract.locate` (preboot) |
| R10 | `softwareupdate -l --no-scan` answers offline from the cached catalog in about a second, as a normal user, and changes nothing. The plain `softwareupdate -l` contacts Apple and is never used. | `preflight.probe_pending_update` |
| R11 | The system Python of macOS 27.3 is 3.9.6 and has no `tomllib`: the installer runs on its bundled runtime only. `stat -f%Su /dev/console` is `root` while nobody is logged in at the screen (for example an ssh session after a cold boot with FileVault). | `install.sh`, `sysinfo.load_device`, `preflight` not-admin-console |

Not measurable read-only: `resizeContainer` exactness and its neighbours on the real disk and the hand-off `bputil` and `kmutil`
steps. The `addPartition` rule at 4096-byte LBAs, `newfs_msdos -F 32` on a 260 MiB ESP, `deleteContainer` of a throw-away stub and
the NVRAM write were measured later by write tests, see the next section.

## 4096-byte real disk (internal disk of a Mac17,8, macOS 27.3)

Measured with plain `diskutil` and the placement predicted by `partition.expected_range`, inside one free gap behind an Apple
Windows-recovery-type entry, all test partitions removed again; the raw GPT (both copies, header CRCs, disk GUID) was byte-identical
to the state before the run. Nothing else on the disk was touched. Device block size 4096.

| # | Fact | Evidence |
|---|---|---|
| W1 | Facts 1, 2 and 4 hold at 4096-byte LBAs. ESP, MSR and APFS types start exactly at `anchor.last + 1` and have exactly `n / 4096` LBAs, also for sizes that are not a MiB multiple (`n = 10 MiB + 8192` gave 2562 LBAs, `16 MiB + 4096` gave 4097). | Five adds, every start and length equal to `expected_range`. |
| W2 | Basic Data from an anchor that is **not** MiB aligned: start rounded **up** to 1 MiB (256 LBAs), end rounded **down** (`20 MiB + 12288` after an unaligned anchor gave 4864 LBAs = 19 MiB). | Predicted exactly. |
| W3 | Every new entry has an **empty GPT name**, as on images (fact 5). | GPT dump. |
| W4 | Fact 7 holds: adding an entry moves every later entry up one array index (a log entry and the Recovery container went 6 to 9 and 7 to 10 with three adds) and an erase moves them back; the entry bytes are unchanged. Compare entries by **unique GUID**, never by index. A checker that compared by index stopped with a false "entry changed". | First pass aborted by exactly that checker bug; the table was byte-identical afterwards. |
| W5 | Fact 10: 260 MiB ESP-type partition at 4096-byte sectors: exactly 66,560 LBAs; `newfs_msdos -F 32 -v EFI` rc 0; `fsck_msdos -n` clean, 66,397 clusters (>= 65,525, the FAT32 minimum); GPT unchanged by the format. | Run output. 260 MiB is the planner's minimum ESP (`ESP_MIN_BYTES`). |
| W6 | Fact 11: `diskutil eraseVolume free free <slice>` removed exactly the entry it named; erasing all added entries in reverse order restored the raw table bit for bit. | md5 of both table copies before and after. |
| W7 | Fact 12: a 1 GiB `addPartition <slice> APFS <name> <n>B` makes one entry (type 7C3457EF, empty GPT name) at the predicted LBAs, a synthesized container and one mounted volume. `diskutil apfs deleteContainer <container disk>` rc 0 ("Removing ... from partition map") **removes the entry; no Free entry is left behind**. The container reference came from `diskutil apfs list -plist` (`PhysicalStores` equal to the slice). | Table byte-identical to the baseline afterwards. |
| W8 | **NVRAM, refuted assumption:** on macOS 27.3 `nvram -p` and `nvram -xp` do **not** list a variable of a non-Apple GUID, also right after a successful write. It is read by name, `nvram <GUID>:<name>` (rc 1 and "data was not found" when absent), written with `nvram <GUID>:<name>=<value>` and deleted with `nvram -d <GUID>:<name>`. The installer, `verify`, `remove` and `obnvram` use full `GUID:name` keys. | A 108-hex-character `ob-apple-accept` value written, read back by name, deleted, twice; the `nvram -p` text was identical before and after. |

Not measured: that an `ob-*` value **survives a reboot** (the test variable was deleted before the reboot); `resizeContainer`
on this disk; the hand-off (`bless`, `bputil`, `kmutil`) on a stub group.

## Stub flow and resize on images (macOS 27.3 host, `hdiutil` images, 2026-12-04)

Measured on throw-away disk images only (512-byte blocks, no real disk). Image-only facts are marked.

| # | Fact | Evidence |
|---|---|---|
| S1 | `diskutil apfs resizeContainer <container> limits -plist` reports `CurrentSize`, `MinimumSizePreferred`, `MinimumSizeNoGuard` and `MaximumSize`; the installer uses the Preferred minimum as its floor (an empty image container reports Preferred equal to Current, so the image test uses the NoGuard one). | `partition_image_driver.py` scenario E. |
| S2 | A container made by `addPartition APFS` holds one empty role-less volume. `changeVolumeRole <dev> D` and `rename` turn it into the Data volume; the installer never adds a fifth volume. | Roles `Data, System, Preboot, Recovery` and four volumes after the build. |
| S3 | `addVolume ... -role S -groupWith <data>` works and prints a spurious error line for some roles; the volume is found again by name and role, not by exit code. | Run output. |
| S4 | A container takes one volume per 512 MiB: four volumes need a container of at least 2 GiB, else `-69493` "can't add any more APFS Volumes". | A 1000 MiB stub failed at the third volume, a 2200 MiB one passed. |
| S5 | `diskutil apfs list -plist` carries no `APFSVolumeGroupID` (probe D7): the group id comes from `diskutil info -plist` of each System or Data volume. Query only the stub container; `diskutil info` of a locked volume of another container can hang. | A hang on a real volume of the host, then a pass after the filter. |
| S6 | The VolBootable fsctl and `chflags schg` need root. The image test runs as a normal user and skips the fsctl (EPERM) and uses `uchg` for the flag; both only on a path of the image. | Test log. |

## Adopt stage 1 and volume group deletion on images (macOS 26.5 host, `hdiutil` images, 2026-12-05)

Image evidence: measured on throw-away disk images (512-byte blocks, virtual disks, a normal user, no sudo, no NVRAM, no reboot) with
`test_adopt_image.sh` and `test_group_delete_image.sh`. An image's APFS volumes are not keyed by the Secure Enclave the way the
internal SSD's are, so the rows below say what `diskutil` does with locked, encrypted volumes in an image. They are weak evidence for
the internal SSD, not a measurement of it. The adopt run uses a fake legacy install (a slot sealed from the image's own table, a
FAT ESP with the pinned N1 file); the derive model refuses 512-byte tables, so the seal's window verdict is the only stand-in.

| # | Fact | Evidence |
|---|---|---|
| G1 | A role volume (Data or System) cannot be created encrypted (`addVolume -role D -passphrase`: -69624), and `encryptVolume` on a role volume or on a group member fails (-69596, -69594). A role-less volume can be created encrypted (`addVolume ... -passphrase`); `changeVolumeRole <dev> D` then makes it the Data volume and keeps it encrypted; `addVolume ... -role S -groupWith <it>` then yields a System volume that reports `FileVault: Yes` too. This is the only way found to build an encrypted, grouped pair in an image. | `group_delete_image_driver.py`, `World`. |
| G2 | `diskutil apfs lockVolume` locks both group members ("now unmounted and locked", `FileVault: Yes (Locked)`, `diskutil info` `Locked` true). | Same run. |
| G3 | **`diskutil apfs deleteVolumeGroup <VGID>` deletes a locked, encrypted Data+System group without any unlock** (rc 0, no prompt). Afterwards no volume carries the group id, the container and a neighbouring volume are unchanged, and the raw GPT head and tail are byte-identical (the container is never touched). | Scenario A. |
| G4 | The same deletion by `diskutil apfs deleteVolume` of the System volume and then the Data volume (each by device, locked) also succeeds (rc 0, 0). | Scenario B. |
| G5 | `deleteVolumeGroup` and `deleteVolume` both remove the group's directory `<VGID>` from the container's Preboot and Recovery volumes in the same container; a directory of another id in the same volumes stays. `deleteVolumeGroup` prints "Erasing any xART session referenced by ...", "Removing any Preboot and Recovery Directories" and, once for the whole group, "Removing directory on Preboot Volume for Container disk1": that container was the host's own iSC container (`Apple_APFS_ISC`), so the command also looks in the iSC Preboot for a directory of the group, presumably the LocalPolicy of a real legacy group (inferred from the message, not observed: the synthetic group had none). On the real Mac `bputil -r` may then find nothing left to remove after the deletion; measure it, do not assume it. | Scenarios A and B, directory listings and diskutil output. |
| G6 | `remove_legacy._delete` (no `--unlock`) on the same locked group returns 0, runs only `deleteVolumeGroup`, and runs no `deleteContainer` or `eraseVolume`. The clean stop (group stays, return 3) is not reached in an image because the deletion is not refused; it is tested against a fake refusal in `tests/installer_host/test_remove_legacy.py`. | Scenario C. |
| G7 | An image adopt stage 1 (`planner.partition_opts` with `adopt`, `stage1.run_partition`, `hooks` build-stub, fill-slot, winprep, write-step2) creates exactly one entry, the stub container, in the first gap behind the first container; every other entry stays byte-identical; the adopted FAT ESP is mounted once, read-only, and is byte-identical (raw slice md5) after the run; nothing is formatted, erased, resized or deleted; `remove --stub-only` then returns the raw GPT head and tail byte for byte. | `test_adopt_image.sh`. |
| G8 | `diskutil addPartition <ESP slice> %MSR-type% %noformat% 16m` returned rc 0 and "Finished partitioning" but added **no entry** when the anchor was an ESP-type partition (macOS 26.5, image). The same call behind a Basic Data partition worked, as did Windows-recovery type behind the MSR. The adopt test therefore builds its fake area in the order ESP, Basic Data, MSR, Windows recovery. The installer's own placement of MSR (stage 1 without `--stub-only`) is verified by its plan/recheck steps, which compare the table after every command. | Observed while building `adopt_image_driver.py`; the absence was seen in both `diskutil list` and the raw GPT. |

## Real Mac17,8, macOS 27.3: bputil, build and pairing facts (C1, 2026-12-04)
Read-only, over ssh on the running macOS (group "Macintosh HD"). Ids below are synthetic stand-ins; the real values stay in the lab.

| # | Fact | Evidence |
|---|---|---|
| C1-1 | The legacy (m1n1boot) group and Macintosh HD are the **same build**: `ProductBuildVersion` 26C5035r, `ProductVersion` 27.3 (SystemVersion, preboot `restore/BuildManifest.plist`, `RestoreVersion.plist`). BuildTrain `FizzSeedUpdate`, variant "macOS Customer Software Update", `IsSeed` true. It is a seed (beta) build, **not 26.3**: the `bputil` `love` string is `26.3.35.5.18,0`, which is the RestoreVersion `26.3.35.5.18`, not the macOS version. | `sw_vers`, plists, `bputil -d -v` |
| C1-2 | `bputil -j -d -v <VGID>` prints one JSON object keyed by the VGID with: CSEC CEPO smb0..smb5 auxp_exists sip0..sip3 sip0_exists spih spih_exists SDOM CHIP CRPO coih (only on a group with an installed object) coih_exists properly_paired baa_certified lobo os_type os_paired_to_current vuid auxi_exists auxr_exists bputil_version kuid lpnh love rpnh os_lpnh stng stng_exists BORD os_ronh os_type_overriden security_mode ECID nsih. **There is no "OS Pairing Status" key.** | `bputil -j -d -v` for both groups |
| C1-3 | The pairing keys are `properly_paired` = true and `os_paired_to_current` = false for **both** groups, while the Mac is booted from Macintosh HD. | same |
| C1-4 | The plain `bputil -d -v <VGID>` text prints `OS Pairing Status : Not Paired` and `Pairing Integrity : Valid` for **both** groups, the running one included. "Not Paired" is therefore not specific to a non-running group and is **no evidence** of pairing. The installer decides from `properly_paired` (JSON); `os_paired_to_current` is recorded only, and its value inside a stub's own 1TR is not measured. The text `Pairing Integrity : Valid` is the weaker fallback. | same |
| C1-5 | The legacy group's installed object is named by its `coih` (prefix matches the installed OpenBoot object's name); Macintosh HD has no `coih` and reports Full security, the legacy group `security_mode` permissive. | same |
| C1-6 | `diskutil apfs listVolumeGroups` prints three containers as text; per group "+-> Volume Group <UUID>", a rule, then per volume the role line, name, volume UUID and capacity. A container with no groups prints "+-> No Volume Groups among N Volumes". The plist form carries the same data. | `diskutil apfs listVolumeGroups [-plist]` |

Not measured: `properly_paired` / `os_paired_to_current` for a freshly created stub group, and inside its own recoveryOS (the "one true recoveryOS" line was not part of this macOS-side probe).

## Real Mac17,8, macOS 27.3: the C9 accept rehearsal (2026-12-04)

| # | Fact | Evidence |
|---|---|---|
| C9-1 | A **bare** partition made by `diskutil addPartition <slice> %7C3457EF-0000-11AA-AA11-00306543ECAC% %noformat% <n>B` (Apple APFS type, no container on it) can **not be removed by any macOS tool tried**: `diskutil eraseVolume free free <slice>` answers that the partition is "in use by APFS as a Physical Store"; `diskutil apfs deleteContainer`, `diskutil eraseVolume ExFAT ...` and `gpt remove -i <n>` are all refused. A *real* APFS container made by `addPartition ... APFS <name> <n>B` is removed by `diskutil apfs deleteContainer` (fact W7). The rehearsal partition must therefore not carry the APFS type; a 1 MiB Microsoft Basic Data partition is used instead (not yet run on the Mac with that type). | The first C9 run on the Mac; the partition had to be left in the gap. |
| C9-2 | The accept (`ob-apple-accept`) was deleted **before** the erase of the rehearsal partition succeeded. After the failed erase the table still differed from the baseline and the accept was gone, so the installed Windows could not boot. The gate now erases, verifies the raw GPT, and only then deletes the accept; a failed erase keeps it. | Same run. |
