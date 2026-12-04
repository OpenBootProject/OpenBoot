# diskutil facts for installer partitioning (measured on a disk image)

Measured with `tests/installer_mac/probe_diskutil_facts.py` and `partition_image_driver.py` on a Mac running macOS 26.5
(Apple silicon), on **hdiutil sparse images attached as virtual disks** (`BusProtocol=Disk Image`, `Virtual`,
`Internal=False`, **512-byte blocks**). Nothing here was measured on an internal 4096-byte-block disk. Host code that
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
| 8 | `diskutil info -plist <GPT unique GUID>` (upper case) gives `DeviceIdentifier` (the slice), `DiskUUID` (= the GUID), `ParentWholeDisk`, `TotalSize` (= entry bytes) and `Content`. For an APFS container's GUID it is the physical store slice. | A6 for every entry. Not measured: the answer for an APFS *volume* UUID (devmap refuses anything whose `ParentWholeDisk` is not the target disk, and requires the key). |
| 9 | `diskutil apfs resizeContainer <store slice> <n>B` shrinks to exactly n bytes (`last = first + n/bs - 1`), keeps `first`, adds no entry. | A8: 1500000256 -> 1073741824 bytes. |
| 10 | `newfs_msdos -F 32 -v EFI /dev/r<slice>` on a planned ESP slice succeeds, `fsck_msdos -n` is clean, the GPT is unchanged. | A9, 100 MiB at 512-byte blocks. 4096-byte blocks and the 260 MiB minimum are not measured. |
| 11 | `diskutil eraseVolume free free <slice>` removes exactly that GPT entry, the others are unchanged. | A10. |
| 12 | `diskutil apfs deleteContainer <container ref>` **removes the store's GPT entry** from the map (it does not leave a `Free` partition with the same GUID). `remove` handles both ("already gone"). | A11: the entry disappeared, "Removing disk8s6 from partition map". |
| 13 | `partitionDisk ... APFS Base 1500M` makes containers whose last LBA is not MiB aligned (e.g. 3339327), so free extents start unaligned, like on a real Mac. | Layout dumps. |
| 14 | `hdiutil create`/`attach` have no block-size option (`-sectors <count>` only): **a 4096-byte-LBA image cannot be made** here. | `hdiutil create -help`, `attach -help` grep for sector/block. |

Not verified: everything on a 4096-byte-block disk (start rule, 1 MiB rounding of Basic Data, FAT32 size limit), behaviour
with an internal Apple disk (Recovery/ISC neighbours), `bless` formats, concurrent Disk Utility. The first run on the
real disk must therefore pass through `check_placement` before and the planned-LBAs check after every command, which
stop at the first deviation (the partition is then recorded and `remove --stub-only` removes it).
