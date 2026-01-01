# Chainloading a raw OpenBoot image on the M5 (via m1n1)

> The Apple-KIS debug gadget was removed; OBLink (`tools/oblink`) is the only debug link. The old KIS code and control-host scripts were removed.

**The manual recovery path.** `hw-run` no longer chainloads: its only chain is the OBLink push through the held installed OpenBoot ([hw-runs-standard.md](hw-runs-standard.md)). This page is what remains when the M5 is at the m1n1 proxy stage (after a rollback with `tools/install/rollback-proxy.sh`) or when a run must be done by hand: `tools/host/chainload2.py` (with `chainplan.py`, `obhold.py`) is kept for that and nothing else calls it.

Recipe. Chainloads a freshly built `openboot.bin` onto the running
M5 laptop **without** touching the installed boot volume — the image lives in RAM until
reboot.

## Why via m1n1

Chainloading OpenBoot-from-OpenBoot does **not** work: the new image's heap is carved from
the same boot-args-derived region as the running one, so the loaded image collides with its
own heap. m1n1's chainload places the image at `u.base` and jumps there through a tiny copy
stub that lives in scratch memory (so m1n1 may overwrite itself during the copy).

## One-time setup on the macOS control host

- `$M1N1_DIR` — m1n1 tree with `proxyclient/`
- `$M1N1_VENV` — python venv with pyserial/construct
- `tools/host/chainload2.py` (this repo) is a copy of m1n1's
  `proxyclient/tools/chainload.py` with the assembler stub replaced by preassembled bytes
  (the control host needs no clang/ld.lld for m1n1's `asm.ARMAsm`). The stub copies the image with
  per-line `dc cvau`/`ic ivau` and jumps to `base + 0x800` (entry kept in x6).
  Copy it to `$M1N1_DIR/proxyclient/tools/chainload2.py`.

## Steps

1. Install the boot object on the M5 once, from the recovery environment, with the scripts under `tools/install/`
   (`install-object.sh`; `rollback-proxy.sh` undoes it), then reboot.
2. Build: `cd openboot && make -j$(nproc) USE_CLANG=1 build/openboot.bin`
3. Copy the image to the control host: `scp openboot/build/openboot.bin <control-host>:/tmp/`
4. Chainload (run on the control host):
   ```
   cd $M1N1_DIR/proxyclient
   M1N1DEVICE=/dev/cu.usbmodemXXXXXXXXXXX1 \
     $M1N1_VENV/bin/python3 tools/chainload2.py -c -r /tmp/openboot.bin
   ```
   (`-c` = call mode: shuts the MMU down and jumps through the stub; `-r` = raw image,
   entry 0x800 by default.) The M5 now runs the new image. `chainload2.py` no longer prints
   `Proxy is alive again`, because the new image does not speak the m1n1 proxy; a timeout
   after the jump is expected.
5. After chainload the image is reached over OBLink (`tools/oblink`, `oblinkd` on the control host; see docs/debug-channel.md), not through a `/dev/cu.kis-*` node.

## What the image lies on

iBoot loads the first stage at a base that differs on every boot (seen: 0x10004204000 to 0x1000612c000, 16 KiB steps) and
places its blobs behind it. The stub copies `openboot.bin` (0x2000000 bytes since layout 2; .bss included) and the relocated blobs over all of
that, so the offsets below are offsets into the OpenBoot image as well (first stage 0x4d0000 bytes, firmware mBoot-20457.60.65). They are the
first stage's, not the image's: a larger image does not move them.

| image offset | iBoot's content | OpenBoot's content (openboot-raw.ld, layout 2) |
|---|---|---|
| 0 .. 0x4d0000 | the first stage | .init, .text, .rodata, .rela.dyn, .data (the file-backed part, `_low_end` about 0x290000) |
| 0x4d0000 | RTBuddySeg (0x11c000) | nothing (the gap up to the pad) |
| 0x5ec000 | SEPFW (0x5bc000) | nothing |
| 0xba8000 | SEPPatches, uStuff, preoslog | nothing |
| 0xbf8000 | BootArgs (one page) | `.chainload_hole` (pad, nothing linked into it) |
| 0xbfc000..0xc08000 | three pages filled with WFI (0xd503207f) | `.chainload_hole` |
| 0xc08000 | first-stage heap | `.chainload_hole` up to 0xc0c000, then `.bss` from 0xc10000: `hosts`, `el2_vm`, `el2_state`, the 32 SMP stack slots, the small statics, the UI pools; the EL3 and the main stack at 0x1fd0000..0x2000000 |

No live data may lie on the WFI pages. An image whose debug core's reset stack reached into the first of them (stack slot 17
ending at 0xc00000 instead of 0xbfc000) never brought the debug core up: no debug link, 7 of 7 boots; the same image with that
stack 16 KiB lower booted. Why those pages behave differently is not known: they are not write-protected (CTRR region A is
0x1000000c000..0x1000030b000, a same-value write from the boot core raises nothing, and they read back as zeros later).
Layout 1 (span 0xe00000, superseded by layout 2) kept the hole free by luck of placement: it lay inside the stack slots of CPUs that do not exist, so .bss could
only grow 64 KiB at a time until a link failed. Layout 2 rules it out by construction: `openboot-raw.ld` puts a pad section on 0xbf8000..0xc0c000, ends the
file-backed part below it (ASSERT) and starts .bss above it (ASSERT), so no symbol and no stack can lie there, and the two parts grow independently (about
9.4 MiB of room below the pad, 8.7 MiB of .bss room above it in the production link). `tests/dbg_host/check_image_layout.sh` checks every link against the
measured hole, reads every other number from the ELF's symbols and from `src/fdpkg.h`, and prints both slacks (64 KiB minimum each). The MTP DART pool
(256 KiB) is not in .bss: it lies in the DBG region, and a boot without that region does not start the MTP, `MTP ... FAILED 11`. A different first stage or
firmware moves the pages: in `chainload2.py`'s log the first WFI page is the end of the `Copying preoslog` source range plus 0x4000, minus `m1n1 base`.

**An installed object and a sideloaded image lie on no hole.** iBoot loads an installed object (the KC, 0x3000000 bytes in layout 2, or a raw full object,
0x2804000) itself and places RTBuddySeg, SEPFW, the boot args and the WFI pages behind its end; a sideloaded image is copied over the running object and is
never longer than it (`sideload.c`: `len <= running_size`, which is the distance to RTBuddySeg). The hole above only exists for m1n1's chainload over the
0x4d0000 first stage, a path no current workflow uses.

**The pages the debug core can use.** The three WFI pages are a CTRR instance that stays enabled on the secondary cores only ("M4+ SMP-RO", `kboot.c`): the boot core can write them, the debug core (cpu17) cannot, and a 32 MiB block mapping of DRAM that holds them is no use to a secondary core at all, not one page in it. `mmu_pt.c` therefore maps DRAM from its base up to the end of the block that holds the image's base, the BootArgs page with the three WFI pages behind it, or `top_of_kernel_data`, whichever is the highest, by 16 KiB pages (`mmu_pt_l3_zone_end`, `MMU: DRAM below 0x.. is mapped by 16 KiB pages` in the boot log). It used to stop at the image's own block, which was enough for the chainloaded image (it covers the pages) and not for the installed object: 22 MiB of object and 7.6 MiB of iBoot's blobs lie in front of the pages, so they are usually in the next block, and there the debug core could write nothing of the sideload window (hardware run tadfu-p1). `tests/dbg_host/test_mmu_xn.c` holds the numbers of those boots.

RAM does not survive the reboot that follows a failed chainload: the lifeline ring and the debug region read as zeros
from the first stage afterwards.

## Hardware map (M5 laptop)

- USB0 (usb-drd0): the control host, the debug link (OBLink). The debug core owns it; the USB host stack never touches it
- USB1 (usb-drd1), lower-left — a USB mass-storage gadget carrying the install files (FAT32, exFAT, NTFS or a
  Windows ARM64 UDF image)
- USB3 (probably usb-drd2), right — empty; the USB host stack does not touch it at boot, `monitor usb2 start` brings it up step by step (the USB host notes (not published), K49)

## Notes

- Rebooting the M5 returns to the *installed* image (chainload is RAM-only). Install through
  Recovery (`kmutil configure-boot --raw`) when a build is proven.
- A USB mass-storage device on the bus drops off for about 20 s during an M5 reboot; that is normal.

## See also

- the USB host notes (not published): the two USB host ports (usb-drd1, usb-drd2), their bring-up steps and the boot log lines.
- [debug-channel.md](debug-channel.md): the OBLink debug link, the monitor commands, and "Sideloading": a held image takes the next image or firmware over OBLink and starts it through the same relocation stub, with no m1n1 proxy.
- [hw-runs-standard.md](hw-runs-standard.md): how a hardware run is driven; a dead link is rebooted by hand.
