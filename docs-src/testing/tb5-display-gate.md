+++
title = "TB5 display gate"
summary = "The standard dev image and firmware of the Thunderbolt 5 external display path and the hardware gate G1 to G6 that must pass before the path becomes the default."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The external displays of a Thunderbolt 5 dock (two Studio Display XDR through one dock) are carried by a set of build switches, one firmware option and
two guest driver settings. Until a run on hardware has confirmed the whole set, it is **not** the default of any image: it is one profile switch,
`OB_TB_DISPLAY=1`, and the published release image does not contain it. This page names the set, the commands that build it and the gate that decides
the flip. A machine has run the set (see [External displays on the M5 Series](../m5/drivers/display-external.md)), but the gate below has not been completed. A green
host test is not a hardware result.

## What the profile sets

`OB_TB_DISPLAY=1` (`openboot/Makefile`) sets the defaults of these switches; a value on the command line still wins:

| Switch | Meaning |
|---|---|
| `DCP_ZC=1`, `OB_DCP_FLIP=1` | zero-copy GOP and the flip service, the route of the internal panel and the base of the display sessions |
| `OB_DCPX=1` | the `dcpext0..3` sessions under Windows |
| `OB_DCPX_AUTOMODE=1` | the mode machine runs in the tick: native pick at 60 Hz, one machine at a time |
| `OB_DCPX_DISP_XDR2=1` | guest display map 1 = `dcpext0`, 2 = `dcpext2` |
| `OB_DCPX_LATCH=1`, `OB_DCPX_LATCH_DONE=1` | a frame counts as shown when the display coprocessor says so; 120 Hz needs it |
| `OB_DCPX_IRQ=1`, `OB_DCP_FLIP_IRQ=1` | only with `WLAN_BOOT=1`: the coprocessor's interrupt drives the next step instead of the 10 ms tick |
| `USBPT=1`, `TB_SVC_PWR=1`, `TB_EDGE_P3=1`, `USBPT_PHY_KICK=0` | the Thunderbolt power and DP clock services of the `obtb` and `obatc` drivers |
| `AGX_EXT=1`, `AGX_GUEST=1` | the GPU surface of the guest; the display service capability rides on it |

Lab switches stay out of it: `OB_DCPX_LAB_*`, `TB_MON` (only the dev image script adds it), `TB_DP_VIDEO`, `OB_SIDELOAD_OWN_PIN` (only the sideload flavour).
With `OB_TB_DISPLAY=0`, the default, the image is byte-identical to the image without the profile.

Two guest settings go with it: `obtb` binds two DP tunnels by default (`DpMaxTunnels` 2) and `agxkmd` has `DisplayExt` 1. `DisplayExt` is inert unless
`DisplayMode` is 3, the flip service is live and the image reports the display capability, so a machine without the display path runs as with `DisplayExt` 0.

## Build

```sh
export PATH=~/venv-openboot/bin:$PATH
bash tools/hw-run/build-tb-display-image.sh sideload OUT_DIR     # image of the runs that boot the installed Windows through the hold window
bash tools/hw-run/build-tb-display-image.sh nowrite  OUT_DIR     # no disk write path at all
OB_SECUREBOOT_CERT_DIR=PUBLIC_CERTS bash uefi/build-tb-display-fd.sh   # firmware with the TB SSDT and the DP event line (OPENBOOT_ACPI_TB=1 OPENBOOT_ACPI_TB_DP=1)
```

Plain `make -C openboot -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 OB_TB_DISPLAY=1 build/openboot.bin` builds the display image without the lab flags; its layout, no-write
and execute-never checks run as for any image. The firmware with the DP event line has 32 interrupts in each Thunderbolt node: install `obtb` 1.2.21.0 or later
and `obatc` before booting it, an `obtb` that expects 31 refuses it.

## The gate

One person drives the machine at a time; take the hardware lock. Collect the console and monitor output before a reset. After every run check for a bugcheck
(`tools/el2crash/bsod-check.sh`). Boot with `hw-run boot ... --launch-timeout 60`; wait for the guest with `--wait-ssh`, first the address the guest has on its
internal network, then, for a boot with the dock, the address of the dock's network adapter.

| Gate | Boot | Passes when |
|---|---|---|
| G1 | no dock | the internal panel looks and behaves as before; `dispcfg list` shows one active path; the monitor `dcpx` shows no attached session with a linked display; GPU counters are zero (tdr, fault, refused, latched, hangs, gpu_lost, eng_hung); the GPU hash set is identical; the agxkmd log has no `xdisp:` error; idle CPU and DPC cost equal the run without the profile |
| G2 | dock with both XDR | both XDR show the desktop with correct colours (judged by eye; a pink picture is a wrong colour encoding); `dispcfg list` shows three paths; `dcpx` shows `dcpext0` and `dcpext2` in `state=modeset crashed=0 dead=0`, swaps ok, fail 0; the mode is 5120x2880 at 60 Hz; the dock's USB, camera, audio and network work |
| G3 | the same boot | the GPU package gate (hash set, counters, drag, fight trace) passes on the internal panel and on the XDR, with all three monitors active (pacing and display tests are only comparable with all monitors active) |
| G4 | ten cold boots with the dock, then three without | zero DCP crashes in the ten; the three without behave as G1; a scale change and sleep and resume are tried, and a failure is recorded, not hidden |
| G5 | unplug and hot-plug | (a) unplug the dock while the displays are bound: no hang, `pnputil` and `shutdown /r` return within their bounds, the monitor shows `dpx unbound stage=idle`; (b) plug the dock into the running system: record whether the XDR come up without a reboot; (c) plug it again after (a). If (b) does not work, the default is accepted only with the statement "XDR only when booted with the dock" in the docs |
| G6 | regression | Wi-Fi and Bluetooth, input, trackpad, NVMe, no bugcheck |

Only after G1 to G6 are recorded as run on the machine, with the result, does the follow-up commit lift the release errors of the set and set
`OB_TB_DISPLAY ?= 1`. Until then the profile is opt-in.
