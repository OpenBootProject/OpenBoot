+++
title = "External displays on the M5 Series"
summary = "Two Studio Display XDR panels through a Thunderbolt 5 dock on the M5 Pro: the dcpx EL2 service, zero-copy flip, the DART range invalidate that fixed the DCP crash, the EDID, and what is not built."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [External displays driver](../../drivers/display-external.md).

## Hardware on this generation

The machine behind the observations below is one MacBook Pro with M5 Pro
(T6050). Two Studio Display XDR panels (5120x2880) are attached through a
Thunderbolt 5 dock (CalDigit TS5 Plus). The internal panel is driven as
described on [Display on the M5 Series](display.md).

External displays are scanned out by display coprocessor external pipes
(`dcpext0` to `dcpext3`) behind a display crossbar, with their own IOMMU
(`dart-dispext`); the internal panel uses `dart-disp0`. Which pipe serves
which display is decided by the crossbar and is not described further here.

A monitor on a Type-C port without a dock is a different path, designed in
`docs/tb5-dp-alt-design.md`; it was not executed on a monitor.

## How the code reaches it

- **EL2 service.** `openboot/src/dcpx/` (`dcpx.c`, `dcpx_el2.c`, `dcpx_hide.c`)
  runs a mode machine per display, a per-display flip core, map and unmap
  jobs executed in the tick, show, gate and status requests on displays 1 to
  4, a display event interrupt for the guest, and a hot-first scheduler.
  The internal panel's flip service (`dcp_zc.c`) shares the DART code.
- **Zero-copy flip.** The guest maps its buffer into the display's IOMMU
  through a checked map request and flips between slots; the display scans
  the buffer Windows drew into.
- **Guest driver.** `win/gpu/agxkmd/wddm/agx_wext.c` exposes up to four
  external sources. `DisplayExtCopy` 1 forces every frame through a copy into
  the home buffer; `DisplayExtHzMax` (default 60) caps the offered refresh
  rate.
- **Real EDID.** The service reads the sink's EDID from the display
  coprocessor with its `CopyEDID` call, through the read-only hypercall
  `DCPX_OP_EDID_CHUNK`, and gives it to Windows with the tiled-topology block
  dropped and the serial number replaced.

### DART range invalidate

The DCP crash seen earlier was caused by a whole-stream TLB flush of the
display DARTs (`dart-dispext`, `dart-disp0`) while a display was scanning.
Map and unmap now use the T8110 range invalidate (`openboot/src/dart_range.h`):

| Step | Register or word |
|---|---|
| range start | `TLB_START` at offset `0x98`: (first page iova >> 14) << 2 |
| range end | `TLB_END` at offset `0xa0`: (last page iova >> 14) << 2, last page inclusive |
| command | `TLB_CMD` at offset `0x80` = `0xe100` or the stream id |

The end being inclusive is taken from a third-party reference only; it was not
confirmed by a project observation of its own. The DART version gate is not
proven: the version id words are logged and not used to decide. The guard
allow table has write rows for offsets `0x98` and `0xa0` of `dispext0` to
`dispext3` and of the `tbdp` `dispext0` (host test `test_dcpx_allow`).

## Firmware and tunables

The display coprocessor runs the machine's own firmware; no firmware file is
supplied by the repository. Build and registry switches:

| Switch | Where | Default |
|---|---|---|
| `OB_DCPX` | build (`openboot/Makefile`) | 0; needs `DCP_ZC=1` and `OB_DCP_FLIP=1`; refused in a release image |
| `OB_DCPX_EDID` | build | 1 when `OB_DCPX=1`; 0 switches the real EDID off |
| `DisplayExt` | guest registry | 0 |
| `DisplayExtCopy` | guest registry | 0 |
| `DisplayExtHzMax` | guest registry | 60 |

The earlier lab switches `NOFLUSH`, `NOFLUSH_MAP`, `MAP_S2`, `RANGE_FLUSH` and
`LAB_EDID` were removed.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| External displays (two Studio Display XDR through a dock) | experimental | 5K at 60 Hz, 8 bpc RGB SDR, one machine, one run; needs OB_DCPX=1 (not in the default release image). 5K120, 10 bpc, HDR, hot-plug and sleep are not done. |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| External displays (two Studio Display XDR through a dock) | - | Needs the GPU driver, which does not support this machine yet. |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| External displays (two Studio Display XDR through a dock) | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

Observation record (hardware facts, per the
[facts policy](../../facts/policy.md)):

| Field | Value |
|---|---|
| Value | Windows shows the internal panel and two Studio Display XDR (5120x2880) panels behind the dock; with a default image both XDR run zero-copy and the DCP does not crash |
| How measured | A run on the machine; the project's own build, the guest driver built on the build VM |
| Device | MacBook Pro with M5 Pro, two Studio Display XDR, one Thunderbolt 5 dock |
| Date | 2026-12-09 (commit date; the run date is not recorded separately) |
| Reproduction | Build with `OB_DCPX=1` (plus `DCP_ZC=1`, `OB_DCP_FLIP=1`), set the guest value `DisplayExt` to 1, boot with both panels attached. No scripted procedure is published; the raw log is not in this repository. |

Supported mode: 5120x2880 at 60 Hz, 8 bits per channel, RGB, SDR. It was seen
on one machine only.

Host tests run for this stream: `dcpx`, `dcpflip`, `dcpx_svc`, `dcpx_hide` and
`tb_host` (52 of 52 passed in the commit). A host test is not a hardware
result.

## Not verified or unknown

- 5120x2880 at 120 Hz is not built. macOS drives it as two pipes of
  2560x2880 at 120 Hz with DSC on `dcpext0` and `dcpext1`; one pipe leaves the
  panel dark. The two-pipe route is not implemented.
- 10 bits per channel and HDR are not done.
- Hot-plug, sleep and resume, and a second host port are untested.
- No boot series was run; the stream was run on one machine only.
- The DART version gate is not proven, and the inclusive end of the range
  invalidate comes from a third-party reference only.
- The default release image does not include this stream.
- Pre-existing failures noted in the commit (`check_mtp_quiet`,
  `check_ob_dcpx`, `check_wlan_toctou`, `layoutcheck`) were not investigated
  here.
