# Boot macOS from OpenBoot

OpenBoot is the machine's default boot and stays so. "Boot macOS" is a one-shot: OpenBoot writes the NVRAM
variable `alt-boot-volume` = the macOS volume and reboots; iBoot boots macOS once, consumes the variable, and the
next boot returns to OpenBoot because `boot-volume` still names OpenBoot's own volume group. Facts below are observation
answer K50 (K51 for the APFS read) unless a line says otherwise.

## Mechanism

- iBoot reads NVRAM from the SPI NOR in plain text, no SEP signature (Asahi writes it from Linux). It takes
  `alt-boot-volume` first, else `boot-volume`; `auto-boot` must be 1 or it shows the picker.
- Value of both: `EF57347C-0000-AA11-AA11-00306543ECAC:<PART>:<VG>`.
  - `<PART>`: the GPT unique GUID of the APFS container, first three fields byte swapped from the GPT text form
    (= the 16 on-disk bytes printed in order; the fixed first field is the APFS partition type GUID
    7C3457EF-0000-11AA-AA11-00306543ECAC swapped the same way).
  - `<VG>`: the APFS `volume_group_id` of the target macOS, printed in byte order. Where it lives is observation answer K51
    (see "Reading the VG from the disk"): in the volume superblock (APSB) of a volume of the group, at bytes
    1008..1024, reached from the container superblock through the container object map. The container
    superblock carries no VG. `/chosen` `apfs-preboot-uuid` is the VG iBoot booted, which is OpenBoot's own group
    (the cross-check of the reader), never macOS's.
- NVRAM lives in ADT `arm-io/qspi/spinor/anvram` (compatible `nvram,nor`; K50 calls it `nvram,nor`): `reg` = flash
  offset 0x700000, size 0xc0000. `/chosen` has `nvram-bank-size` 0x10000, `nvram-bank-count` 12 and
  `nvram-current-bank`. The flash window is CPU address 0x200000000 up, the part is 8 MiB.
- Controller `arm-io/qspi` (reg 0x505118000 "P" and 0x505118800 "C"); clocks as in uefi/notes/qspi-clocks.md.
- Banks are v3 (`3VVN`, 24 byte header, 36 byte record header, CRC32 per value) or v1/v2 CHRP. The active bank has the
  highest generation, a tie goes to the lower index.

## Phase 1 (read only; complete when the hardware run shows the macOS value)

Main core code, no write of any kind to the NOR, the NVMe or NVRAM:

- `nor_flash.c`: QSPI PIO reader ported from the read path of `OpenBootQspiLib` (transmit side changed, see the
  first hardware run below). It sends two opcodes, JEDEC ID (0x9F) and quad read (0x6B). Every read is bounded to the anvram reg range and refused outside it.
  `tests/dbg_host/check_nor_readonly.sh` fails if the file ever names another opcode. The only register writes
  are controller setup (FIFO config, the clock divider from the ADT, IRQ acknowledge).
- `nvram_parse.c`: pure C parser, host tested (`test_nvram.c`, `test_nor.c`).
- `apfs_read.c`: pure C, host tested (`test_apfs.c`). An APFS reader over a one-block read callback, K51 exactly,
  see the next section. Its only I/O is the callback; `check_nor_readonly.sh` holds it to the same no-write names.
- `bootmac.c`: the glue behind two monitor commands, `nvram` and `bootvol` (docs/debug-channel.md). `bootvol` lists
  the GPT partitions of the APFS type (7C3457EF-...) with the `<PART>` text of each, reads the volumes of every one
  of them through `apfs_read.c` (NVMe reads only), groups them by volume group and prints the macOS candidates with
  the full `boot-volume` value phase 2 would write. Today `boot-volume` names OpenBoot's own volume group.

## Reading the VG from the disk (K51, closed)

`apfs_read.c`, in the order of the chain (offsets are K51's; every value read is untrusted and bounded):

1. Block 0 (NXSB): `nx_magic`@0x20 `NXSB`, `nx_block_size`@0x24 must be 4096 (anything else is refused),
   `nx_xp_desc_blocks`@0x68 (top bit set = the descriptor area is a tree: refused with a message, only the
   contiguous case is read), `nx_xp_desc_base`@0x70. Block 0 only bootstraps; its omap and volume list may lag.
2. The descriptor area `[base, base + blocks)` (at most 16384 blocks, inside the partition): every block with the NXSB
   magic and object type 1 whose Fletcher-64 is valid, the highest `o_xid` wins (the checkpoint superblock, CSB). A
   block with the magic and a bad checksum is a torn checkpoint: skipped and counted (`torn=`). No valid one is an
   error. Fletcher-64 is mandatory here only.
3. From the CSB: `nx_omap_oid`@0xA0 (a physical block), `nx_max_file_systems`@0xB4, `nx_fs_oid[100]`@0xB8 (at most
   100 entries are looked at, whatever the count says).
4. `omap_phys` (object type 0xB, `om_tree_type`@0x28 a B-tree, `om_tree_oid`@0x30 the root block).
5. The omap B-tree, nodes of type 2 or 3, FIXED_KV, TOC at 0x38 + `table_space.off`, `key_base` = TOC end,
   `val_base` = B (B - 0x28 in the root, which ends with `btree_info_t`), key at `key_base + k`, value at
   `val_base - v`. A non-leaf follows the greatest key not above `(oid, xid)`; a leaf yields the entry with
   `ok_oid == oid` and the highest `ok_xid <= CSB xid`; its `ov_paddr` is the APSB block. A child must sit exactly one
   level below its parent, so a pointer cycle ends at the first repeat, and the depth is also capped at 8 levels.
   Checks on every node: object type, flags (ROOT, LEAF, FIXED_KV against the level), `nkeys` against the table
   length, table, keys and values inside the block, every block number inside the partition. A bad Fletcher-64 on
   the omap, a node or an APSB is counted and printed (`cksum=BAD(...)`), not fatal.
6. The APSB (type 0xD, magic `APSB`@0x20): role@0x3C4, `volname`@0x2C0 (printable ASCII, cut at 32), sealed
   (`incompatible_features`@0x38 & 0x20, and `integrity_meta_oid`@0x400 nonzero), `volume_group_id`@0x3F0.
   A volume that cannot be resolved or read prints an `ERR` line with the block and object type and does not fail
   the others.

Roles: NONE 0, SYSTEM 1, USER 2, RECOVERY 4, VM 8, PREBOOT 0x10, INSTALLER 0x20, DATA 0x40, BASEBAND 0x80,
UPDATE 0xC0 (an unknown value prints as `role0x..`).

Grouping and the rule: volumes with the same nonzero VG form a group. OpenBoot's group is the one whose VG equals
`/chosen` `apfs-preboot-uuid`; `bootvol` reports whether such a group is on the disk and whether the VG of
`boot-volume` agrees. A macOS candidate is a group that is not OpenBoot's, has a SYSTEM (role exactly 1) volume
that is sealed and a DATA (role exactly 0x40) volume; the name is shown (usually "Macintosh HD") but not required.
With no `apfs-preboot-uuid`, OpenBoot's group cannot be told apart and there is no candidate.

Output of `bootvol` (shapes; the values come from the disk):

```
boot-volume=EF57347C-...:<PART>:<VG>          alt-boot-volume=(unset)      apfs-preboot-uuid=<VG>
cand0: part=2 947570MiB gpt=<GPT text> part-field=<PART>
cands: 1 APFS partition(s)
apfs0: partition 2 xid=N desc=B@0xBASE nxsb=N torn=N vols=N cksum=ok
vol0: SYSTEM sealed vg=<VG> "Macintosh HD"       (index = nx_fs_oid slot; "-" = no group id)
group0: vg=<VG> vols=2 system=sealed data=yes "Macintosh HD" MACOS-CANDIDATE
group1: vg=<VG> vols=N system=... data=... "name" OPENBOOT
openboot: vg=<apfs-preboot-uuid> group-on-disk=yes(partition 2) boot-volume-vg=agrees
macos: exactly 1 candidate
macos0: partition 2 "Macintosh HD" value=EF57347C-0000-AA11-AA11-00306543ECAC:<PART>:<VG>
match: boot-volume role=ok part=cand0(partition 2) vg=openboot-group
match: alt-boot-volume unset
```

`macos: exactly 1 candidate` is printed only when all of this holds, and `bootvol` then returns 0: one macOS candidate;
every partition scanned without error; no volume `ERR`, none past the first 16 `nx_fs_oid[]` (`+more`); block 0, the omap,
every B-tree node and every volume superblock passed their Fletcher-64 (`cksum=ok`); a usable `apfs-preboot-uuid` whose group
is on the disk (`group-on-disk=yes`, the reader cross-check of K51 3); `boot-volume-vg` not `DIFFERS`. Otherwise
`macos: N candidate(s), <reasons> -- STOP for phase 2` is printed (none found, ambiguous, not read in full or failed a
checksum, no `apfs-preboot-uuid`, OpenBoot's group not on the disk, `boot-volume` VG differs) and `bootvol` returns -1:
that is a stop for phase 2, nothing is written on a guess. A volume superblock reached through the omap must also carry
the `o_oid` that was looked up and an `o_xid` not above the checkpoint's, else that volume is `ERR`. `match:` says which group the third field of each
variable is: `openboot-group`, `macosN`, `other-group`, or no group on the disk. The text must fit the 1900 byte mailbox
reply (a volume line is about 80 bytes, nine volumes come to about 1.6 KiB); if it does not, it ends in a `[cut]`
line and the lines at the end (the `macos` value and the `match:` lines) are the ones lost, so read `[cut]` as a
failed run.

Hardware run (after a chainload, see debug-channel.md for the connection):

```
(lldb) process plugin packet monitor nvram
(lldb) process plugin packet monitor bootvol
```

There is no register pre-check. `nvram` powers the controller itself (the `clock-gates` of `/arm-io/qspi`, through
OpenBoot's pmgr code) before it reads any register, and stops with `nvram: qspi power on failed` if that fails, so
a clock-gated block is reported and never touched. A `rd32` of the controller before `nvram` would only show the
state before OpenBoot's own power-on, and on a boot straight from iBoot it can fault while `nvram` works.
(The FIFO-depth register is C+0x38 = 0x505118838, with C = reg 1; 0x505118000 is P = reg 0.)

`nvram` prints `nor:` (`pmgr=ok`, JEDEC, clocks, divider before and after, `fifo-init`), `nvram:` (reg, bank geometry), one `bankN:` line per bank,
`active:` (with `adt-cur` agrees or DIFFERS), `recs:` (counts, `crc_bad`), then the four variables. A text value is
printed whole up to 127 characters (`boot-volume` is 110) and ends in `...` if it is cut. `part=none` with `role=ok` in a `match:` line means the `<PART>` byte swap is off (or the named partition is not of the APFS type).

### First hardware run (2026-11-07, image 3ca8832) and the fix

`nor: pmgr=ok jedec=c88317 clk=adt nclk=405000000 period=25ns div=0xa>0x8` (the divider under the chainload was
0xa, now 0x8), then `nvram: read of bank 1 failed`, and a following `bootvol` failed at bank 0. JEDEC worked, the
reads did not, the machine stayed up.

Cause (from the code, the observation and a fake controller; the next hardware run confirms it): the transmit side. `qspi_xfer` queued the command bytes and then one zero byte for every byte coming back
(a 32 byte header read: 4 + 32 bytes = 9 words). The controller takes from the TX FIFO only the header word, the
count word and the command bytes (AppleQSPIMC's driver queues `txCount` = the 4 command bytes for the same
read of the observation, section 5 and `_readBufferQuad`). The 8 filler words of the first read stayed in the
FIFO, ahead of the next header: JEDEC (1 word either way) and the first bank header passed, the second
transfer started from a zero word that is not a header and returned nothing or hung (rc -5 or -110, the run did
not print it). `bootvol` ran with the FIFO still dirty from `nvram` and failed at bank 0 at once, as seen. OpenBootQspiLib has the same filler and was only
ever run against a mock that drained the FIFO itself: its read path is not hardware proven (it is not changed
here; fix it before any UEFI NvStore write).

Fix: the transmit side is the command bytes only; the test fake (`test_nor.c`) now takes from its TX FIFO exactly
what the controller takes and reproduces the failure on the old code (bank 0 reads, bank 1 fails). The opcode,
the quad wire, the 8 turnaround clocks and the 4 KiB chunk are the AppleQSPIMC values and unchanged.

Diagnostics: a failed read prints `nvram: read of bank N failed rc=-5` and a `nor-diag:` line with the stage it
stopped at (`tx-header`, `tx-length`, `tx-command`, `wait`), the flash offset and size of the chunk, command bytes
written and bytes drained (`tx=`, `rx=` as done/total), the polls of the wait loop, `fifo0` (P+0x20 before the first
word, a TX fill in bits 15:8 other than 0 is a leftover from an earlier transfer), `fifo` (P+0x20 at the end),
`cirq` (C+0x2C, bit 0 complete) and `pirq` (P+0x30). `fifo-init` on the `nor:` line is P+0x20 before the first
transfer. The controller keeps leftover TX words until the SoC is reset (`monitor reboot`): after the broken
image, reboot once before the next run.

## Phase 2 (maintainer OK 2026-11-07; host tested, brick-safety review fixes M1 to M4 in, K52 compact bank method, run on hardware 2026-11-07)

One-shot write of `alt-boot-volume` only. `boot-volume` names OpenBoot and is never written: OpenBoot stays the
machine's default, iBoot boots macOS once and consumes the variable. v3 inactive-bank method, power-cut safe.

Code (main core): `nvram_build.c` (pure C, `test_nvbuild.c`) builds the new bank image; `nor_write.c` (the one
write module, `test_nor.c` against a fake chip) erases, programs and verifies it; `bootmac.c` `bootmac_cmd_altboot`
is the glue behind the monitor command `altboot [token]`.

1. `altboot` with no argument plans and writes nothing. It runs the whole `bootvol` scan and then checks, each a STOP
   with the reason printed: exactly one verified macOS candidate with OpenBoot's group agreeing (the `bootvol` rule),
   flash jedec c88317, the active bank (highest generation) equals `/chosen` `nvram-current-bank`, the active bank
   parses to its end with no CRC error and has a `boot-volume`, the target bank is the next one in the ring
   (`(active + 1) mod count`) and holds the oldest generation or is blank (on the M5: bank7 gen 188 active, target
   bank8 gen 177), and the builder accepts the bank. It prints the plan, both variables and a token: a CRC32 over
   the two bank numbers, both generations and every byte of the new bank image.
2. `altboot 0x<token>` recomputes the plan from what is on the flash and the disk now and writes only if the token
   is the plan's. A changed NVRAM, disk or value gives another token and nothing is written. A second run in the
   same boot after a good write writes nothing: it stops at the active-bank check (the new bank 8 is active, the ADT
   still says 7 until the next boot).
3. The new bank is a COMPACT copy of the active bank (K52, below), built by `nvram_build.c` in this order:
   - the 24 byte header of the active bank as it is (signature, `size`, state, flags, version 0x01, reserved,
     `system_size`, `common_size`); only the generation becomes active + 1;
   - every record in state 0x7F, in file order, byte for byte (36 byte header, name, value). Records in any other
     state (0x7C, 0xFD, ...) are left behind and counted as `dropped`, and so is a 0x7E record (EDK2: added, in
     deleted transition) that has a 0x7F twin of the same name and GUID. A 0x7E with no such twin may hold the live
     value of an update that was cut before the new record was committed (EDK2's Reclaim keeps it): STOP
     (`NVB_E_STATE`), nothing is dropped silently. An old `alt-boot-volume` (System GUID) is
     left out too and counted as `replaced`; the same value already there is a no-op, a present record of that name
     with another GUID is a STOP;
   - the new `alt-boot-volume` record, exactly the K52 template: `AA 55`, state `7F`, reserved `00`, attrs 0,
     `name_size` 16, `data_size`, the System GUID, CRC32 (IEEE) over the value, `alt-boot-volume\0`, the value. The
     System GUID bytes are read from the present `boot-volume` record and must equal the K52 constant
     (`40 A0 DD D2 77 F8 43 92 B4 A3 1E 73 04 20 65 16`), else STOP. The value has a trailing NUL only when the
     `boot-volume` value has one;
   - 0xFF to the end of the bank.

   Caps: the present System bytes (36 + name + data over the 0x7F System records, the new one included) must be at
   most `system_size`, the present Common bytes (every other GUID) at most `common_size`; else STOP with the
   numbers. STOP also for: a present record with a bad CRC, a record header that does not parse before the empty
   region, a version other than 1, bytes after the empty region that are not 0xFF, the compact bank not fitting the
   header `size`, generation 0xFFFFFFFF. Before it returns, the builder re-parses its own image and requires: v3,
   version 1, generation + 1 (the target is the next bank and the active one has the highest generation, so it
   would be the active bank), exactly the present records of the active bank in order and byte for byte except the
   old `alt-boot-volume`, then the new record and nothing after it, every CRC good, the rest 0xFF, the first
   present `alt-boot-volume` reads as the value and the first present `boot-volume` is unchanged. A failed re-parse
   is a STOP and nothing is written. `altboot` never rewrites `boot-volume`.
4. `nor_write_span` writes whole 4 KiB sectors inside the anvram reg only, each erase and each program after a WREN
   (0x06) and a status poll for WEL (0x05), in this order:
   1. sector erase (0x20) of all 16 sectors of the bank, first sector first, so the old header of the target is gone
      before anything else changes;
   2. the non-blank 256 byte pages with page program (0x02) from the last page down to the first, the first page
      with its four magic bytes (`3VVN`) held at 0xFF;
   3. the whole bank is read back and compared with the image, the magic bytes expected at 0xFF;
   4. only then the magic is programmed (a page program that is 0xFF except those four bytes) and sector 0 is read
      back and compared with the image.

   The bank is not a bank to any reader until everything else in it is programmed and verified: a power cut, or a
   program that reported success and left wrong bits, cannot leave a bank that carries the magic and the highest
   generation over records nobody checked (a torn page program can only clear bits, and the magic is the last one).
   Failure handling, in order of precedence:
   - A transfer never starts while the TX or RX FIFO holds a word (`rc=-16`, nothing sent; `nor-diag` shows `fifo0`),
     and the write module treats a word in either FIFO after a completed transfer as an error.
   - A controller error (a transfer that times out, answers short, or leaves a word in a FIFO) ends the write on the
     spot: no re-erase, no further command, and the controller refuses every later transfer (`rc=-108`) until
     `monitor reboot`. The report says `controller state unknown: monitor reboot, run no NOR command`.
   - Any other failure (the chip does not set WEL, stays busy, a verify differs): only RDSR goes out until the chip
     shows WIP clear. Sector 0 of the bank is erased again only after a verify mismatch or a busy timeout of the
     magic program, and only with the chip idle. Then the first 32 bytes of the bank are read back and the report
     follows that reading: `bank reads blank`, `bank has no magic` (the magic bytes are erased, the head is not), or
     `bank state unknown` (the chip is still busy, the read back differs or fails). "Blank" is never taken from the
     return value of an erase.
   The old active bank is never touched: it stays valid, a power cut rolls back to it.
5. After the write the glue reads every bank again and requires: the target is now the active bank with the new
   generation, parses with no error or CRC error, `alt-boot-volume` equals the macOS value, `boot-volume` is the
   text it was. Then `monitor reboot` (WDT): iBoot reads the new bank, boots macOS once, consumes the variable.

TX-only transfers (observation com.apple.driver.AppleQSPIMC and 13.4): header word as for a read but
without the RX bit (bit 3), count word = the payload bytes (`txCount - Sh`; 0 for WREN and erase), then the command
bytes, then the payload, packed LSB first, fed while the FIFO has room; bits 4 and 5 stay set as in the driver's
PIO path (meaning UNRESOLVED in the observation). RDSR is the opcode alone with one byte back, like the JEDEC read.
Timeouts are 3x the driver's (WEL 50 ms, page program 3 ms, sector erase 400 ms). Whether the controller accepts
this exact TX-only form is not proven on hardware (the count convention, `txCount - Sh`, is medium confidence in the
observation); the first run is the proof. A controller that takes one word fewer or more than the code queues is caught by the
FIFO check after the first program, before the magic is written, and stops the write with the controller wedged. The
worst a wrong form can do is leave bank8 blank, magic-less or unwritten (it is not the active bank and nothing outside
it is addressed).

Hardware gates, in order (the M5 is chainloaded from a second computer, see chainload.md and debug-channel.md):
1. Fresh boot (`monitor reboot`, then chainload). `nvram` and `bootvol` agree with the 2026-11-07 reads below: jedec
   c88317, reg 0x700000+0xc0000, bank 0x10000, count 12 from the ADT, bank7 gen 188 active and agreeing with the ADT,
   bank8 gen 177, every header state 0xfe, `crc_bad=0`, no parse error, `alt-boot-volume` unset, `boot-volume` as
   recorded, `fifo-init` with TX fill (bits 15:8) and RX fill (bits 31:24) both 0, and `bootvol` with exactly one
   candidate whose value is the one under "Hardware read of the APFS chain".
   `nvram` also prints `states: 0x7f=N 0x7e=N 0x7c=N other=N`, the histogram of the record state bytes of the active
   bank (read only): K52 wants it to tell a superseded 0x7C from a two-step 0x7E.
2. Revive is ready: Apple Configurator on a second Mac, a cable to the M5.
3. `altboot` (plan). Expected on the 2026-11-07 bank (361 records, 43 present, records end 0xd4fc):
   ```
   altboot: states: 0x7f=43 0x7e=N 0x7c=N other=N
   altboot: plan bank7 gen=188 -> bank8 gen=189, compact copy
   altboot: kept=43 present records, dropped=318 superseded, replaced=0 old alt-boot-volume
   altboot: new record at 0x<24 + present bytes> len=162, records end 0x<+162> (was 0xd4fc) of 0x10000
   altboot: present system=0x<n> of system_size=0x4000, common=0x<n> of common_size=0xc000
   altboot: alt-boot-volume=EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:6E3CF178-F642-402F-A0FF-970B977912C5
   altboot: boot-volume=EF57347C-...:<volume-group-uuid> (not touched, OpenBoot stays the default)
   altboot: nothing written. To write it: altboot 0x<token>
   ```
   `len` is 163 when the `boot-volume` value ends in a NUL. The two present sizes are not known before the run (the
   earlier read counted every state: system 0x9a6c, common-by-GUID-prefix 0x2212, the rest in other GUIDs); they
   must not exceed the caps. Read the plan: target bank8, new gen 189, kept 43, the macOS value, `boot-volume`
   unchanged. A STOP here is the answer, not a fault: take its numbers to the observation, never patch around it.
4. `altboot -t 30000 0x<token>`: the monitor's default timeout of 5000 ms is less than the worst-case erase time
   (16 sectors x 400 ms). If the monitor times out anyway, do not reboot: wait, then run `nvram`. Expect `written
   and verified`. Then `nvram`: bank8 gen=189 ACTIVE, `adt-cur` DIFFERS (expected until the next boot),
   `alt-boot-volume` set, `boot-volume` unchanged, `crc_bad=0`.
5. `monitor reboot`: macOS boots once; the next boot is OpenBoot again (`boot-volume` untouched), and `nvram` shows
   `alt-boot-volume` consumed. If it is not consumed, pick OpenBoot in the boot picker; that is not a brick.

If the write fails: after a controller error run no NOR command, `monitor reboot` first. If bank8 reads blank (or has
no magic) the next boot uses bank7. If bank8 is visible with gen 189 but did not verify, do not boot casually: report
the state first, with Revive ready.

### Hardware write (2026-11-07, image a52856c)

Gate 1 and 3 in one session after a fresh boot: `nvram` as expected (bank7 gen 188 ACTIVE, `adt-cur` agrees, bank8
gen 177, `crc_bad=0`, `fifo-init=0x00100000`), `bootvol` exactly one candidate ("Macintosh HD", vg 6E3CF178). The
histogram answers the open K52 point: `states: 0x7f=43 0x7e=0 0x7c=321 other=0`, superseded records are 0x7C, no
two-step 0x7E. The bank had grown since the earlier read in the same generation (361 to 364 records, records end
0xd4fc to 0xd5c2): iBoot appends records to the active bank at each boot and marks the old copy 0x7C, so a plan
token is only good until the next boot. The plan:

```
altboot: plan bank7 gen=188 -> bank8 gen=189, compact copy
altboot: kept=43 present records, dropped=321 superseded, replaced=0 old alt-boot-volume
altboot: new record at 0x2631 len=162, records end 0x26d3 (was 0xd5c2) of 0x10000
altboot: present system=0x1059 of system_size=0x4000, common=0x1662 of common_size=0xc000
altboot: nothing written. To write it: altboot 0xd4285b9a
```

Maintainer OK on the plan, then in the same boot `altboot -t 30000 0xd4285b9a`: `written and verified: bank8 gen=189 holds
alt-boot-volume, boot-volume unchanged`. `nvram` after it: bank8 gen 189 ACTIVE, `adt-cur=7 DIFFERS`, 44 records all
0x7F, `crc_bad=0`, `alt-boot-volume` = the macOS value, `boot-volume` unchanged. `monitor reboot`: macOS booted (maintainer,
on the screen).

Gate 5, after a normal restart from macOS: the default boot came back (the dev stage, then OpenBoot chainloaded).
`nvram`: bank8 gen 189 ACTIVE, `adt-cur=8 agrees` (iBoot took our bank), 57 records (41 0x7F, 16 0x7C, nothing
else), `crc_bad=0`, `alt-boot-volume` unset (consumed), `boot-volume` unchanged. iBoot and macOS appended to bank8 in
place, no new generation. `bootvol` the same as before. Phase 2 is done on hardware: one write, macOS once, OpenBoot
again.

### K52 (answered by the observation 2026-11-07; the first layout check was wrong)

The first builder required `system_size` and `common_size` to equal the bytes of all records of each class in every
state. On the real bank that stopped the plan: `layout size=0x10000 used_end=0xd4fc system_size=0x4000
records=0x9a6c common_size=0xc000 records=0x2212`. K52 (from apple-nvram 0.3.2;
iBoot's own behaviour is INFERRED where it says so) gives the real layout:

- `system_size`@16 and `common_size`@20 are advisory CAPS on the combined size of the PRESENT (state 0x7F)
  variables of each class, not offsets, partitions or used bytes. The crate sums `36 + name + data` over the 0x7F
  records with the exact System GUID and refuses a bank above `system_size`; every other GUID is Common. Superseded
  records do not count: 0x9a6c is larger than 0x4000 only because it counts them.
- `size`@4 is the scan limit (the serialisation pads with 0xFF to it). The header state byte (0xFE in every bank) is
  not interpreted. The active bank is the highest generation, a tie goes to the lower index.
- There is no stored used end and no bank checksum. The only CRC is per record, over the value only. Records are
  packed with no padding and no alignment. A walk ends at the empty region or at a header that does not parse.
- A record header is 36 bytes; bytes 3..7 are the reserved byte 0 and the attrs word 0 (not interpreted). The System
  GUID is `40 A0 DD D2 77 F8 43 92 B4 A3 1E 73 04 20 65 16`, the Common one `7C 43 61 10 AB 2A 4B BB A8 80 FE 41 99
  5C 9F 82`.
- States: 0x7F live (the only one a reader sees), 0xFE and 0xFD are the transition and deleted states, and the
  crate supersedes by clearing bits, so a replaced record is 0x7C on disk (maybe a two-step 0x7F, 0x7E, 0x7C in
  iBoot, INFERRED). `get_variable` returns the FIRST 0x7F record in file order with that key.
- iBoot adds a variable in place (observed 347 to 361 records): program the body into the 0xFF space at the used end,
  the start id last, then clear the state of the old record of that name. When the space or a cap runs out it writes
  a compact copy of the 0x7F records into the next bank with generation + 1. That copy is also the safest write from
  EL2: a torn new bank loses to the untouched active bank by generation. In place, a torn record with a valid-looking
  header and a partial value could make the whole bank fail the crate's strict CRC rule (iBoot's strictness is
  UNRESOLVED).
- Nothing else needs updating for iBoot to honour a new `alt-boot-volume`.

Hence the compact method of item 3. Left open: whether the superseded records are 0x7C or two-step 0x7E (the
`states:` line of `nvram` shows it) and who updates `nvram-current-bank`.

## Phase 3: the boot-menu entry

"Restart into macOS" (the macOS entry kind, `OBE_MACOS`) in the OpenBoot boot menu does what `altboot` does and then reboots.
`ui_boot_hook` (uefi_launch.c) asks `ob_menu_start()` (ob_menu.c) what the entry kind starts; `OBS_MACOS` goes to
`bootmac_ui_restart()` (bootmac_ui.c), which calls `bootmac_restart_macos()`: the plan and the write in one call, with that
plan's own token, the same code as `altboot` (one `nor_write_span()` call site). `boot-volume` is never written, OpenBoot stays the
default. A stored default of `macos` with autoboot on reaches the same function from `uefi_autoboot_poll`, so an autoboot into macOS
is this one-shot and nothing more (docs-src/boot/menu-and-settings.md). Nothing reads the NOR or the NVMe at boot to fill the entry.

Writers of NVRAM, all through the one commit (`nvram_commit` in bootmac.c, the only caller of `nor_write_span`; `check_nor_readonly.sh`
keeps it so): `altboot` and this entry write `alt-boot-volume` of the System GUID; `ob_settings_commit` (ob_settings_write.c) writes
`ob-*` variables of OpenBoot's GUID for `monitor obset`, the menu's D, A and Save, and the failure counter, and only in an image built
with `OB_SETTINGS_WRITE=1`. `ab_vars_ok` is the gate: it allows ours only with the flag and `alt-boot-volume` alone without it.

What the maintainer sees (boot page, latest events), in order:

- `Restart into macOS: NVRAM is being written, do not power off`, painted (`ui_flush_all`) before the plan and the write
  start, which block the UI.
- Written: `alt-boot-volume written to NVRAM bank8 gen 189, restarting into macOS`, then the WDT reboot (the recipe of
  `monitor reboot`, `wdt_reboot()`). Already set to the macOS value: `alt-boot-volume already set for macOS, nothing
  written, restarting`, then the same reboot.
- A STOP (no or several macOS candidates, CRC, state, layout, any plan refusal), ERROR: `Restart into macOS stopped,
  nothing written: <the plan's reason line>`. No write, no reboot, OpenBoot stays.
- A failed write or read back, ERROR: `NVRAM write failed, not restarting into macOS: <what is known of the bank>`. No
  reboot. Like the unknown controller state below, it is latched until the SoC is reset: a later press makes no NOR call
  and logs `An NVRAM write failed earlier in this boot: restart the machine before any other NVRAM action`. A STOP is
  not latched (nothing was written).
- A NOR transfer that failed (the controller state is unknown, `nor.wedged`), ERROR: `NVRAM access failed, controller
  state unknown: restart the machine before any other NVRAM action`. The press and the monitor commands send no NOR
  transfer after it (`nor_xfer()` refuses), and the entry does not call the NOR code again: a second press only repeats
  the message.

After `wdt_reboot()` the entry waits 1 s (the reset follows within tens of milliseconds). If the code still runs
(no WDT bank in the ADT, or the reset did not come), ERROR: `The reboot did not happen: alt-boot-volume is set, the next
restart boots macOS once`, and the screen is flushed.

The full `altboot` lines of each press go to the console log, line by line (`debug_printf` cuts a call at 511 bytes).

Hardware gate (a second computer over ssh, chainload per docs/chainload.md): chainload the image, `nvram` (alt-boot-volume unset,
`boot-volume` OpenBoot's), press the entry. Expect the notice, then the "written" line with the bank after the active
one and generation + 1, the reboot, and macOS on the screen. Restart from macOS: OpenBoot again (default boot), `nvram`
with `alt-boot-volume` unset (consumed) and `boot-volume` unchanged.

Hardware run (2026-11-07, image 6214607): fresh boot, chainload, the maintainer pressed the entry at uptime 279 s. Console:
`plan bank8 gen=189 -> bank9 gen=190, compact copy`, `kept=41 present records, dropped=18 superseded`, `written and
verified: bank9 gen=190 holds alt-boot-volume, boot-volume unchanged`, then the reboot (the KIS node went away). After
the restart from macOS: the default boot came back, `nvram` bank9 gen 190 ACTIVE with `adt-cur=9 agrees`, 57 records
(41 0x7F, 16 0x7C), `crc_bad=0`, `alt-boot-volume` unset, `boot-volume` unchanged. Phase 3 holds on hardware.

## Risks

- A write at the wrong flash offset (llb, iboot, firmware instead of anvram) is a real brick: DFU. Hence the bound to
  the ADT reg, in the reader now and in the writer later.
- A bad `boot-volume` or `alt-boot-volume` value: iBoot does not find the volume and shows the picker or
  recoveryOS. Not a brick; reselect or rewrite. A bad NVRAM store (CRC, generation, torn record): iBoot takes the
  other valid bank by generation, full garbage regenerates the defaults.
- `uefi/` NvStore (`produce_nvstore` in edk2_handoff.c) places its variable store, FTW working and spare areas at
  the anvram base: 0x700000..0x721000, which is banks 0 to 2 of the macOS NVRAM. Its writes are off today (no
  `OPENBOOT_NVSTORE_WRITE_ENABLE`); they must stay off, or move, before NVRAM is written.

## Revive path

No Intel-style NVRAM reset exists. Revive (Apple Configurator on a second Mac over USB-C, DFU) reinstalls
firmware and recoveryOS without erasing data. Restore erases the SSD and LocalPolicy: last resort. Have a second Mac
and cable ready before any write experiment.

## Open questions (not in K50; the parser assumes, the hardware run checks)

- v3 header `state` byte values; record packing and padding; CRC32 variant and extent (IEEE over the value
  assumed); full system and common GUIDs and their byte order in a record (only the first four bytes are matched).
- CHRP: section start offset, signatures, Adler32 byte order (sections are found by name from offset 16, LE
  assumed).
- Which of the 12 banks a write goes to, and who maintains `nvram-current-bank`.
- Whether `auto-boot` and `bootdelay` live in the system or the common partition (`nvram` prints the partition).

## Hardware read (2026-11-07, 0c1b50c, read only)
- `nor: pmgr=ok jedec=c88317 ... div=0xa>0x8`; `anvram` reg 0x700000+0xc0000, 12 banks of 0x10000, `/chosen`
  nvram-current-bank 7.
- All 12 banks are v3, generations 177..188 (bank8 = 177 ... bank7 = 188). The active bank is bank7 (gen 188) and
  agrees with the ADT. Every bank header has state 0xfe.
- 347 records, 43 present, 0 deleted, 0 in transit, 0 CRC errors.
- `boot-volume=EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:<volume-group-uuid>`
  [system] crc ok. Its PART field is the only APFS partition (part 2, 947570 MiB). Its VG equals `/chosen`
  apfs-preboot-uuid, which is OpenBoot's own volume group (the default boot).
- `alt-boot-volume` is unset, `auto-boot=true` and `bootdelay=0`, all [system].
- Still open for phase 2: the macOS volume group id is now read from the disk by `bootvol` (K51 closed, see above;
  the hardware run of that read is the next entry). Also the meaning of the v3 bank state 0xfe
  and the record padding between records.

## Hardware read of the APFS chain (not done yet)

Next hardware run, same recipe as above (`monitor bootvol` after a chainload, reads only). It closes phase 1 when it
shows: `apfs0` without a `FAILED`, `cksum=ok` or the BAD items explained, `openboot: ... group-on-disk=yes ...
boot-volume-vg=agrees`, and `macos: exactly 1 candidate` with the `macos0:` value line. Record that line here. Any
other result (no candidate, two candidates, an `ERR` volume, a checksum mismatch, a refused descriptor area) is a
stop for phase 2 until it is understood.

## Hardware read of the APFS chain (2026-11-07, 8ff0c31, read only)
- Container on partition 2: checkpoint xid 7710882, descriptor area 280 blocks at 0x43b0021, 140 NXSB copies, 0 torn,
  8 volumes, every checksum ok.
- Volumes: SYSTEM sealed "Macintosh HD" and DATA "Data" share VG 6E3CF178-F642-402F-A0FF-970B977912C5 (the macOS group).
  SYSTEM sealed "m1n1boot" and DATA "m1n1boot - Data" share VG <volume-group-uuid>: OpenBoot's boot
  group (named "m1n1boot" on disk by its installer). That VG equals `/chosen` apfs-preboot-uuid and the current
  boot-volume. Also present without a group id: Preboot, Recovery, Update, VM.
- Verdict: exactly 1 macOS candidate. Value for the one-shot alt-boot-volume:
  `EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:6E3CF178-F642-402F-A0FF-970B977912C5`.
- Phase 1 is complete. Phase 2 (the NVRAM write) ran on hardware 2026-11-07, see "Hardware write" above.
