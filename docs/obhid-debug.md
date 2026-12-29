# obhid debug test input and diagnostics (version 2)

Interface for the project's own hardware gates on the maintainer's machine: type and touch in Windows with `monitor input inject`
while nobody sits at the laptop, and read obhid's counters over the same debug cable. Debug builds only. Version 2 (plan
C7, design D§6 + D§14 A9) replaces version 1, which never ran (the EL2 side was not built, obhid never loaded); the page
and the registration accept version 2 only. Implemented by C8-C12 and the deferred P:T16 (section 8). Terms: obhid = the driver in openboot-windows-drivers (`drivers/input`), "page" = the shared page of section 3, "debug core" = the
EL2 debug core (cpu17) that serves `monitor`.

Rules that hold everywhere below: events enter obhid at the device path and nowhere else; counters only, the content of
typed keys is never stored beyond the pressed set and never printed or logged; nothing here exists in a release build.

## 1. The attached-session signal (U16)

What the debug core knows: `struct dbg_mbox` has `dbg_state` (STARTED/RUNNING: the core is up, `dbg_mbox_core_up`) and
`host_sessions`, which only counts configured sessions up; `session_reset(configured)` in dbg/dbg_core.c is the one place that
sees a session open (configured true) and close (false). Nothing exposes "attached now".

Decision: both a launch hint and a runtime query, with different jobs.

- Launch hint: `OPENBOOT_USBPT_MTP_DEBUG_LINK` (Flags bit2, P:T9) is set by P:T13 when `dbg_mbox_core_up()` at launch (the debug core
  is up). It is not "a session is open"; a developer may attach after the launch. obhid does not depend on it: a debug build of obhid always tries to register.
- Runtime query: the registration hypercall (section 2) succeeds only while a session is open. EL2 keeps that in a new
  mailbox word `host_attached` (u32, appended to `struct dbg_mbox`; `DBG_MBOX_VERSION` stays 3 like the earlier appends),
  written by `session_reset`: 1 when configured is true, 0 when false.
- obhid not registered (return -4, no session yet): it asks again once per second (every 250th poll) until it gets 0, -1 or -2,
  then stops asking. Cost: one `hvc` per second, only in debug builds without a session.
- Detach: the page stays registered and obhid keeps draining the ring. The only producer is `monitor input inject`, which
  cannot run without a session, so a detach ends the input by itself; events queued before it (at most 256 key events and 128 touch ops) are still
  delivered, key events 32 per 8 ms and touch ops one frame per 8 ms. `host_attached` goes 0, so a later attach is a fresh session writing into the same page. Every boot
  starts unregistered: `obhid_test` lives in the debug region, which dbg_prepare zeroes (there is one launch per boot).
- obhid unregisters in ReleaseHardware only (D0Exit stops the poll timer and keeps the page registered, so the rings are drained again after D0Entry and the probe block can count D0 transitions) (call with page address 0), zeroes the page magic first, and frees the page only
  20 ms after the call returned: a monitor command that already read the page address finishes its writes well inside that
  (a bound taken from the command's length, not a proof). A guest that dies without unregistering leaves a stale address; every monitor write is preceded by the magic check
  (section 5), so a reused page is not written unless it holds the magic.

## 2. Registration hypercall

`EL2_HVC_FID_OBHID_TEST 0xC6000003` (reserved by the plan; 0xC6000002 is the claim). Class `EL2_HVC_OB_OBHID_TEST` in
`el2_hvc_classify`. Arguments: x1 = guest physical address of the page, or 0 to unregister; x2 = size, 4096; x3 = version, 2.
Return in x0, signed:

| x0 | meaning |
|---|---|
| 0 | registered (or unregistered when x1 = 0, also when nothing was registered) |
| -1 | NOT_SUPPORTED: a release EL2 answers every unknown FID this way, so obhid stops asking |
| -2 | INVALID_PARAMETERS: x1 not 4096-aligned, x2 != 4096, x3 != 2, or the page is not in guest-usable DRAM (below) |
| -4 | NOT_ATTACHED: no debug core up or `host_attached` is 0 (-3 is the claim's "busy", kept unused here) |

Validation order: FID class, then (x1 = 0 -> clear and return 0), -4, then -2 checks. A page is accepted when it lies inside
`[EL2_S2_DRAM_BASE, EL2_S2_DRAM_END)` (el2_s2_in_dram on both ends) and does not overlap OpenBoot's image, heap or debug
region (`dbg_cfg.image_base/size`, `heap_base/size`, the debug region). The plan said "inside SystemMemoryBase/Size"; that
window is only the part UEFI was given (UEFI_WINDOW_SIZE, 1 GiB by default) and Windows' non-paged pool may lie outside it, so
the check is DRAM minus EL2's own memory. Guest and EL2 see the same address: guest RAM is mapped identity at stage 2.

State change: one aligned 8-byte store of the address (0 to clear) into a new mailbox word `obhid_test` (u64, appended to
`struct dbg_mbox` next to `host_attached`), after the checks. Stage 2 is not touched.

Quietness: the handler is `el2_obhid_test_hvc()` in el2_obhid.c, a pure function of its arguments plus the two mailbox words and
the debug config. It prints nothing, allocates nothing, takes no lock, does not wfi. P:T16 adds `.text.el2_obhid_test_hvc` as a
root of check_mtp_quiet.sh's reach-deny walk (same deny list as the claim's) with a planted-print self-test.

## 3. The shared page

4096 bytes, 4096-aligned, one physically contiguous cached page from `MmAllocateContiguousMemory` (write-back; the debug core
reads and writes it write-back through `dbg_mem_read/write`, so both sides are coherent in the inner-shareable domain, the way
the vinput page is). Little endian. Defined once, in `shared/obhid/obhid_dbg_page.h` (stdint types, which EL2's types.h also
uses; C8 extends it, C12 and P:T16 include it, `_Static_assert` on every offset and the size).

| offset | field | writer |
|---|---|---|
| 0x000 | `u64 magic` = `0x314742444448424f` ("OBHDDBG1") | obhid (cleared first at unregister) |
| 0x008 | `u32 version` = 2; 0x00C `u32 slots` = 256 | obhid |
| 0x010 | `u32 rec_flags` (the passthrough Flags value, bits 0..2) | obhid |
| 0x014 | `u32 collections` (registry `Parameters\Collections` mask in effect) | obhid |
| 0x018 | `s32 claim_rc` (return of the claim hypercall, P:T10) | obhid |
| 0x01C | `u32 start_status` (the `OBHID_START_*` value of `shared/obhid/obhid.h`: 1 started, 2 map failed, 3 claim failed, 4 no record) | obhid |
| 0x020 | `u32 start_valid` (1, written last after 0x010..0x01C and a `dmb`) | obhid |
| 0x024 | `u32 tslots` = 128 | obhid |
| 0x080 | `u64 ev_head` (events ever written) | debug core |
| 0x100 | `u64 ev_tail` (events ever consumed) | obhid |
| 0x180 | `u32 diag_seq` (seqlock, odd while the block is written, +2 per update; brackets everything from 0x188 to 0x3FF; a reader accepts a copy only when both reads are equal and even) | obhid |
| 0x188 | `u32 mbox_rx, rx_frames, rx_desync, received, submitted, dropped, last_error, inj_events` (8 x u32, in that order, unchanged from v1) | obhid |
| 0x1A8 | `u32 inj_touch` (touch frames built from the ring) | obhid |
| 0x1AC | `u32 inj_bad` (key events or touch ops refused) | obhid |
| 0x1B0 | `u32 diag[28]`: the whole `struct obhid_diag` in field order (112 B) | obhid |
| 0x220 | probe block: `u32 d0_entries, d0_first_prev, d0_last_prev, d0_exits, d0_last_target, io_n, zero[2]` (32 B) | obhid |
| 0x240 | `struct { u32 ioctl, inlen, outlen, t3, rlen, rid; s32 rbuf_delta; u32 zero; } io[14]` (448 B, ends at 0x400) | obhid |
| 0x400 | `struct { u8 usage; u8 down; u16 zero; } ev[256]` (1024 B; usage 0xFF = Fn) | debug core |
| 0x800 | `u64 tev_head` (touch ops ever written) | debug core |
| 0x880 | `u64 tev_tail` (touch ops ever consumed) | obhid |
| 0xC00 | `struct { u8 op; u8 slot; u16 x; u16 y; u8 flags; u8 zero; } tev[128]` (8 B each, 1024 B, ends at 0x1000) | debug core |

Head, tail and diag are on separate 128-byte lines on purpose (one writer per line), for both rings. Everything else is zero.

Rings (key and touch): indices only grow; slot = index mod size (256 keys, 128 touch); used = head - tail; room = size - used
(the vinput rule). The debug core writes the slots, executes `dbg_dmb()`, then stores the head. obhid loads the head with an
acquire barrier, reads the slots, then stores the tail with a release barrier. Key `usage` is a HID keyboard usage
0x04..0xE7 or 0xFF (Fn), `down` 1 or 0; any other usage is refused (`inj_bad`, event skipped, still counted in `inj_events`). A `text` command of 48
characters is at most 4 events per character with Shift, so 192: one command always fits an empty ring.

Touch ops (`tev`): `op` 1 MOVE (contact `slot` 0..4 down or moved to `x` 0..15380, `y` 0..9426, PTP logical units, origin top
left), 2 UP (`slot`), 3 BUTTON (`flags` bit0 = pressed), 4 FRAME (build one frame from the injected state). Any other op, slot
> 4, x > 15380 or y > 9426: `inj_bad++`, op skipped (the tail still moves on). Touch drain: at most 32 ops per poll and at
most one FRAME per 8 ms of driver clock; ops after a FRAME that cannot be built yet wait for the next poll.

Key drain rate: per poll obhid takes at most `min(32, 4 * elapsed_ms)` events, where `elapsed_ms` is the driver clock since the
last drain that took any (the first drain counts 8 ms): at most 32 events per 8 ms. Events left stay in the ring.

Counter meaning. C12 fills the page from `struct obhid_diag` (`obhid.h`) the start block and the 0x188 words field by field, `diag[]` as one whole copy: `rec_flags`, `collections`,
`claim_rc`, `start_status` go to the start block; `mbox_rx`, `rx_frames`, `rx_desync`, `submitted`, `dropped`, `last_error`, `inj_events`
are the same-named fields; `received` = `rep_kbd + rep_touch + rep_other`; `inj_touch` and `inj_bad` are the 0x1A8/0x1AC words (`inj_touch` is also the last
word of `struct obhid_diag`, so the copy at 0x1B0 repeats it at 0x1B0 + 108 = 0x21C). `diag[]` is one whole copy of
`struct obhid_diag` (start_status, claim_rc, rec_flags, collections, rx_frames, rx_desync, rx_badcsum, rx_max, resync_words,
mbox_rx, mbox_echo, mbox_ignored, rep_kbd, rep_touch, rep_other, if0_msgs, if0_f0, submitted, dropped, out_reports, feat_get,
feat_set, input_mode, last_error, polls, irqs, inj_events, inj_touch). `diag_seq` brackets the copy:
`mbox_rx` mailbox messages read from the device; `rx_frames` well-formed DockChannel frames; `rx_desync` resync events;
`received` reports handed to `obhid_core_route` (device and injected); `submitted` reports completed to a
`IOCTL_HID_READ_REPORT`; `dropped` reports the queue overwrote; `last_error` the last core error code or NTSTATUS (0 none);
`inj_events` key events taken from the ring; `inj_touch` touch frames built; `inj_bad` events or ops refused. Gates read `mbox_rx`/`rx_frames` as the device-originated evidence; injection raises
only `received`, `inj_events`, `inj_touch` and `inj_bad`.

Probe block (0x220..0x3FF, answers the open Windows questions without a special image; D§14 A9). `d0_entries` counts D0Entry
calls, `d0_first_prev` is the PreviousState of the first D0Entry (0xFFFFFFFF until then), `d0_last_prev` the last,
`d0_exits` the D0Exit calls, `d0_last_target` the TargetState of the last D0Exit. `io_n` is the number of valid `io[]` records
(at most 14). The first records of four IOCTLs are logged, with per-code caps: GET_STRING 4, GET_INDEXED_STRING 3,
GET_INPUT_REPORT 4, SEND_IDLE 3 (later calls of a capped code are not logged). A record holds the IOCTL code, `inlen`, `outlen`,
`t3` (Type3InputBuffer), `rlen` (the requested report length (reportBufferLen at entry)) and `rid` (the report id for GET_INPUT_REPORT, else 0); `rbuf_delta` is
the reportBuffer minus the system address of `Irp->MdlAddress` (settles whether reportBuffer is the MDL base or base+1,
U-G1-3), 0x7FFFFFFF when not measured. It stores lengths and ids only, never report content.

## 4. How test events enter obhid

`obhid_inject_drain()` (whole file under `#ifdef OBHID_TEST_INPUT`) keeps the current pressed set (modifier byte and up to
six non-modifier usages, nothing else). For each event it updates the set (down adds, up removes; usages 0xE0..0xE7 are modifier
bits; a seventh simultaneous key is ignored, the event is still counted in `inj_events`), then builds the device's interface-2
keyboard body, 10 bytes: `01, mods, 00, k0..k5, 00` (report id 1, modifier byte, reserved, six key slots in press order,
vendor byte 0) and passes it to `obhid_core_route` as interface 2, exactly where `obhid_core_poll` passes a frame from the
device. Usage 0xFF is Fn: it sets or clears an `fn` flag in the set and the body carries `0x02` in byte 9 while it is set (device
semantics, D§3.1), so `chord fn+f11` exercises the Fn layer exactly as the physical keys do. Report building, queue, counters (`rep_kbd`, `received`) and the HID completion path are the production ones. The
tap of 0x04 therefore gives `01 00 00 04 00 00 00 00 00 00` then all zero, byte-equal to the device's reports. Nothing is
logged, nothing else is retained: the event ring is read in place and `ev_tail` moves on.

### Touch (D§6.3, D§6.4)

On FRAME the drain builds a 0x75 body of 38 + 30n bytes (n <= 5) from its own injected state: +0 0x75; +1 its own frame
counter (+1 per frame); +4 u32 its own timestamp, +8 per frame; +22 n; +23 bit0 the injected button; every other byte 0. One
30-byte record per slot that is down or was lifted since the last frame: +0 contact id `0x20 + slot` (outside the device's
observed ids 0x01..0x0b); +1 state 3 on the first frame of a contact, 4 after, 7 on its lift frame; +4 s16 `x - 7456`;
+6 s16 `9283 - y` (the inverse of the PTP mapping in `obhid_ptp.c`, so the report carries exactly the injected X/Y); every
other byte 0 (axes 0, so Confidence 1). The frame is routed as interface 1 with the inner header (flags 0, len = body
length) through `obhid_core_route_inj`; `inj_touch++`. Nothing is written to any device.

Hold rule: the PTP builder lifts any held id that a frame does not list, so interleaved device and injected frames would lift
each other. While any injected contact is down or its lift frame is pending the drain sets `core->inj_touch_hold`; the
device-path route then counts a touch frame in `rep_touch` and does not build it. `obhid_core_route_inj` bypasses the hold.
When the injected sequence ends the hold clears; a still-held physical finger reappears as a new contact, and the first
injected frame lifts physical contacts once (absence rule), which Windows reads as all-up. Keyboard injection needs no hold.

## 5. Monitor

`input inject key|chord|text` keeps its grammar, limits (48 characters, 6 chord keys, 160-character line, 12 words), both parse
passes and the all-or-nothing write; `fn` is a chord key name (usage 0xFF). Routing for keys, decided per command:

1. `mbox->obhid_test != 0` and `host_attached` and the page magic reads `0x314742444448424f` (a bad magic is
   `input: inject: bad page magic 0x%lx`, error; a version other than 2 is `input: inject: bad page version V`, error):
   events go to the obhid ring (room, slots, `dbg_dmb()`, `ev_head`).
2. else `mbox->vinput != 0` (while the virtual keyboard exists, until P:T30): the vinput ring as today.
3. else error line `input: inject: no test input sink (no obhid page, no virtual keyboard)`, status error, nothing written. This
   replaces `input: inject: no virtual keyboard`; P:T16 updates the debug-channel.md row and the tests that grep it.

Success `input: inject N events queued (head H)` and `input: inject full: N events, room R (head H tail T)` are unchanged for
both sinks.

Touch (`input inject touch`, D§6.6) has no vinput fallback: it goes to the obhid page or is an error. Grammar, X/Y decimal PTP
logical units (X <= 15380, Y <= 9426, every interpolated point inside), parsed twice, all-or-nothing write like `cmd_inject`:

```
input inject touch tap <X> <Y>                        down slot0, frame, up, frame                     (4 ops)
input inject touch click <X> <Y>                      down, frame, button 1, frame, button 0, frame, up, frame (8 ops)
input inject touch move <X0> <Y0> <X1> <Y1> [steps]   down at 0, frame, steps x (move, frame), up, frame (steps 1..32, default 8)
input inject touch scroll <X> <Y> <dY> [steps]        slots 0 and 1 at X-300 and X+300, moving by dY together (steps 1..32, default 8)
```

The largest command (scroll, 32 steps) is 102 ops, below the 128-slot ring. Result lines: `input: inject touch N ops queued
(head H)`; `input: inject touch full: N ops, room R (head H tail T)`; `input: inject touch: no obhid page` (error);
`input: inject touch: bad page version V` (error). The help line loses "(touch reserved)".

New read `obhid` (debug, read-only, any stage; sends nothing to any device). Output, one copy of bytes 0x00..0x3F, `ev_head`, `ev_tail`, `tev_head`, `tev_tail`
and 0x180..0x3FF; the counters are copied twice and must agree on `diag_seq` (3 attempts):

```
obhid: not registered                                  (OK; obhid_test is 0)
obhid: bad magic 0x<value>                             (error)
obhid: start pending                                   (OK; start_valid 0, no further lines)
obhid: start 0x<start_status %08x> claim <claim_rc %d> tp_loaded <0|1> collections 0x<mask %x>
obhid: counters mbox_rx N rx_frames N rx_desync N received N submitted N dropped N last_error 0x<%08x>
obhid: inject head N tail N events N touch_frames N bad N
obhid: inject touch head N tail N
obhid: diag rep_kbd N rep_touch N rep_other N if0_msgs N if0_f0 N rx_max N rx_badcsum N resync_words N mbox_echo N mbox_ignored N out_reports N feat_get N feat_set N input_mode N polls N irqs N
obhid: probe d0 entries N first_prev N last_prev N exits N last_target N
obhid: probe io ioctl 0x%08x inlen N outlen N t3 0x%08x rlen N rid N rbuf_delta N     (one line per valid io[] record, io_n of them)
obhid: counters busy (page changing)                   (error; replaces the counters line when diag_seq never settled)
```

`tp_loaded` is bit1 of `rec_flags` (rec_flags 0x2 prints 1, 0x0 prints 0). `head`/`tail` are `ev_head`/`ev_tail`, `events` is
`inj_events`, `touch_frames` is `inj_touch`, `bad` is `inj_bad`; the touch line shows `tev_head`/`tev_tail`. The `diag`
line prints the `diag[]` copy (names of section 3). The `inject`, `inject touch`, `diag`, `probe d0` and `probe io` lines are printed
with the counters line (not when it is `busy`: the start line and the busy line are the whole answer). `rbuf_delta` prints as a signed decimal. The `input` read is unchanged (state, claim, settle, firmware load stay readable when obhid is absent); a gate
tells "obhid never started" (`obhid: not registered`, or `start pending`) from "started and failed" (`start` with a status other than 1 or a non-zero
claim) by these two reads. Gate greps: `obhid: start 0x00000001 claim 0 tp_loaded 1`, and the counters line.

## 6. Build gating

- obhid: `OBHID_TEST_INPUT` is defined only by the debug variant of the driver build. `obhid_inject.c`, the registration, the ring
  drain, the page allocation and the diag copy (C12) are inside `#ifdef OBHID_TEST_INPUT`; the page header is plain data and
  harmless. Release check: the symbol test must find none of `obhid_inject_*`, `obhid_probe_*`, `obhid_core_route_inj`,
  `obhid_dbg_*`, nor the string `OBHDDBG1` in a release `obhid.sys`; check_kmdf.sh preprocesses both configurations and greps
  the same names (the probe counters and the touch ring are inside `OBHID_TEST_INPUT` too).
- EL2: `el2_obhid_test_hvc`, the FID class (`el2_hvc_classify` and the `guest_hvc` case) and the monitor `obhid` read are under
  `#ifndef RELEASE`, so a `RELEASE=1` image answers the FID as unknown (-1) and has no `obhid` command. The two mailbox words
  (`host_attached`, `obhid_test`) are in every build, as plain data of a stable layout. `RELEASE=1` sets `#define RELEASE` only in the
  generated `build/build_cfg.h`, which the four units (el2_obhid.c, el2_guest_cfg.c, el2_guest.c, dbg/dbg_mon.c) include through
  `openboot/src/release_gate.h`; `tests/dbg_host/check_release_gate.sh` compiles them (objects only) with and without `RELEASE=1` and
  fails if `el2_obhid_test_hvc`, `cmd_obhid` or the string `obhid: start` is in a release object or missing from a default one.
  Every image built today is a debug image; the debug core is always present until the project-wide decision.

## 7. Exit path (D§10)

Removed with the debug core, by the project-wide debug-link decision and not before: `el2_obhid_test_hvc`, the FID, `host_attached`,
`obhid_test`, the `obhid` read, the inject routing to obhid, and in obhid everything under `OBHID_TEST_INPUT`. Nothing here holds
a CPU or guest memory beyond one 4 KiB page of Windows non-paged memory, freed at driver stop. Until then a release build
removes only part of it. On the EL2 side `RELEASE=1` (the release build for obhid.sys) removes the test-input FID class,
`el2_obhid_test_hvc` and the monitor `obhid` read (section 6). `host_attached`, `obhid_test` and the inert inject routing to obhid stay
in every build (`dbg_mon.c` has them outside every `#ifndef RELEASE`) until the debug core is removed. In obhid.sys a release build
excludes everything under `OBHID_TEST_INPUT`. P:T30 (vinput removal) leaves routing step 1 and 3 only.

## 8. Implementation map (version 2)

- C8: `obhid_dbg_page.h` v2 (every offset of section 3 as a `_Static_assert`), key ring Fn (0xFF) and refused usages, `inj_touch` as the last word of `struct obhid_diag`.
- C9: touch ring drain, 0x75 synthesis, hold rule, `obhid_core_route_inj` (`obhid_inject.c`, core).
- C10: EL2 pure injection writer and the touch grammar (ring writer, `dbg_dmb()`, head; host-tested).
- C11: end-to-end host test (monitor-side writer -> page -> drain -> core -> HID report).
- C12: KMDF registration with version 2, the full `diag[]` copy, the probe block (`obhid_probe_*`), all under `OBHID_TEST_INPUT`.
- P:T16 (deferred until the USB passthrough merge): `el2_obhid.c/.h`, the FID class, `host_attached`/`obhid_test`, `cmd_inject` routing and the `obhid` read wiring on top of C10; `dbg_mon.c` is not touched before that merge.

Interfaces that carry over from v1 unchanged: `obhid_inject_init`, `obhid_inject_drain(in, pg, now_ms)`,
`obhid_inject_body(in, body[10])`; the section 2 table; the start block; the launch hint and runtime query of section 1.

Decided and open:
- `OBHID_REC_FLAGS_SOURCE`: the claim hypercall (0xC6000002) returns the record `Flags` in x1 (`el2_obhid_claim_regs`), KMDF stores it as `rec_flags` and copies it to the page, so `tp_loaded` reads bit1 of that value. While x1 is 0, `tp_loaded` reads 0 and the `tp_loaded 1` HW gates wait. The injection path does not depend on it.
- Guest RAM identity (IPA = PA) is taken from edk2_handoff.c's use of the same addresses on both sides (INFERRED); the first gate that registers shows it (`obhid: start 0x00000001 ...` with counters moving on an injected key).
- UNRESOLVED: whether the injected touch scale (x - 7456, 9283 - y) matches the Windows-visible PTP range exactly; the C9 host test proves it against the core, the first hardware gate shows it in the pointer position.
