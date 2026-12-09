+++
title = "Write-gate migration"
summary = "The per-run write gate id is retired: a write-capable image is the release profile, and what it may write comes from the install slot."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Until this change a write-capable build was named by a gate id chosen for the run:
`NVME_NO_WRITE=0 NVME_WRITE_GATE=<id>`, the same id in the image banner
(`nvme: build NO_WRITE=0 gate=<id>`), in the obans package (`build.cmd write <id>`) and in the
hw-run flags. The id said nothing about which blocks of the disk the image could touch.

That is replaced by two things that do.

## The release profile

`OB_PROFILE=release` builds the one write-capable image. It is the same bytes for every machine:
no gate id, no constant of any disk. Its write latch is enforced (`NVME_WLATCH=1` follows from the
profile) and it opens only for the window the install slot names (see
[Storage](../drivers/storage.md)). The image carries a positive marker,
`ob-release-marker: profile=release v1`, exactly once, and prints

```
nvme: build WRITE-CAPABLE profile=release
nvme: build WRITE-CAPABLE profile=release lab-hold=<0|1> slot=<empty|id> window=<first>-<last>|refused <why>
```

The second line comes with the slot decision. With an empty slot it reads
`slot=empty window=refused slot-empty`.

`lab-hold=<0|1>` is the build's `OB_HOLD` (a published object says `lab-hold=0`). The boot also prints `sb: keyset <name>`, the `OB_KEYSET` build
value (the key-set id sealed in `seal.json` as `secureboot_keyset`; default `unset`).

`OB_PROFILE=gate` (the default) is the compile-time-proof class: `NVME_NO_WRITE=1`, every write and
flush path compiled out, `nvme: build NO_WRITE=1`.

## What now refuses

| Old | Now |
|---|---|
| `NVME_WRITE_GATE=<id>` in a make line or in hw-run `--flags` | build error, pointing here |
| `NVME_NO_WRITE=0` without `OB_PROFILE=release` | build error, pointing here |
| `OB_GATE_IGNORE_PARENT_SLOT=1` | build error: use `--no-parent-slot` (below) |
| obans `build.cmd write <id>`, a `WRITE <id>` package | `write` is an error; build the `release` package |
| `tools/obans_package_mode.sh` saying `write <id>` | refuses the package; only `ro` and `release` exist |
| `tools/install/build-install-object.sh write` and `WRITE_GATE` | use `release` |
| `tools/build_dual_gate_image.sh` | `tools/build_release_image.sh` |

## hw-run classes

hw-run reads the class from the flags and from the slot of the object (`obpack.py slot-digest`
says whether the slot is filled, `obslot.py parse` whether it is a valid slot and its mode).

| Class | Image | What the run needs |
|---|---|---|
| gate | `OB_PROFILE=gate`, no slot | the no-write proofs (`check_nvme_nowrite`, `nowrite_proof`) must pass; no owner flag |
| release, empty or read-only slot | `OB_PROFILE=release` | `check_nvme_slotgate.sh` must pass, `--no-parent-slot`, and the image must report `slot=empty` and `window=refused ..`; a window opening fails the run |
| release, window slot | `OB_PROFILE=release`, a slot that holds a window | `--write-image-owner-ok "<reason>"`; the launch is `uefi launch target=auto` (the ESP inside the window, no other) |

A slot that does not parse is refused in every class. An object that holds a window slot is
refused without the owner flag.

`--no-parent-slot` makes the hand-over `sideload image ... noslot`: the installed OpenBoot leaves
the new image no install slot. It can only remove authority. It needs an installed OpenBoot built
from the change that added the `noslot` word; an older one refuses the unknown word and nothing is
handed over.

## The own wireless firmware pin of a sideloaded lab image

A sideloaded image takes its install slot only from the installed OpenBoot (the parent). When the
parent's slot is version 1, it pins no wireless firmware file, and a release image then loads no Wi-Fi firmware.
On 2026-12-06 the owner decided to allow one development exception, behind a build switch that is
off by default:

| Switch | What it does | Where it is refused |
|---|---|---|
| `OB_SIDELOAD_OWN_PIN=1` (owner decision 2026-12-06; default 0) | A sideloaded release lab image whose parent's slot pins no wireless firmware file takes the wireless firmware pin (`n1_size`, `n1_sha256`, `esp_guid`, nothing else) from its own package slot. The own slot must parse (magic, version, size, trailer sha256, field rules), be version 2 with a pin, and name the same install id and volume group as the parent's. In every other case nothing changes. The window, the slot id, the mode and everything else still come from the parent, and EL2 still checks the blob against the pin. The boot prints `obslot: n1 pin src=own-slot ...` or `obslot: n1 pin own-slot not used: <reason>`, and EL2 prints `wlan: fw ok src=esp pin=own-slot` (not the installed-object gate line). | The Makefile requires `OB_PROFILE=release OB_LAB_HOLD=1 OB_HOLD=1` and refuses `RELEASE=1`, so the `OB_HOLD=0` shipping builds (`ci-build.sh`, `build-install-object.sh`) and `build_release_image.sh` cannot carry it. The image then carries `ob-sideload-own-pin: 1` (`src/obslot_boot.c`), which `mkmanifest.py`, `seal.py`, `check_release_marker.sh` and those three scripts refuse. |

In hw-run the switch goes into `--flags` with `OB_LAB_HOLD=1`, in a release window run
(`--write-image-owner-ok`). The own slot is given with `--shadow-slot <slot.bin>`, which must be a
version 2 slot with a wireless firmware pin. The run records the pin in `result.json` under `sideload_own_pin`.
Without the switch, a release write run refuses `--shadow-slot`.

Such an image is never sealed or published: `seal.py` and the build scripts are the barrier.
The 1TR install step (`tools/install/install-object.sh`) does not check the marker, but an
installed object is not sideloaded, so the switch has no effect there. With the switch, hw-run
also needs the hold (`OB_HOLD=1`, the default). The run class is the parent's window. A run that
is otherwise OK ends as EXPECT when the console has no `obslot: n1 pin src=own-slot` line, or
when EL2 refused the firmware.
