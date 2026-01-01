# ANS (ANS3CGv2) cold start — sequence and open questions

Date: 2026-11-05. Evidence: static analysis of the macOS IONVMeFamily, AppleA7IOP-ASCWrap-v6
and RTBuddy drivers and of the boot chain.

## 1. Who boots the ANS coprocessor today

The macOS NVMe kext does **not** load ANS firmware and does **not** start the ASC.
Its start body only:

1. Maps the ADT windows of `arm-io/ans` (index 3 base first, then 4..8 on the
   `ANS2Endpoint1` attach branch; indices 9 and 0xe are gated off on Mac17,8).
2. Attaches the RTBuddy endpoint `ANS2Endpoint1`
   (`waitForMatchingService` + `RTBuddyEndpoint::initForOwner`). The kext sends
   and receives **no** RTKit message on it.
3. Polls register **0x1300 (DEVICE_ACTIVE) for 0xDE71CE55**, at most 100000
   iterations, one `PollWait(1)` per miss; timeout returns 0xe00002d6
   ("Timed out on device active magic"). [IONVMeFamily §3a pass 5]
4. `SetupANS2Registers` — the only net MMIO write on the Mac17,8 branch is
   **0x13c8 = 1** (AUTO_QUEUE_CFG; written because controller flag 0x910 bit 0
   is set). 0x24908/0x2813c (LSQ), 0x24004/0x2812c, 0x24100..0x24524 are NOT
   written on this class.

So by the time any OS driver runs, the ASC core is already running, the ANS
firmware is already up, RTKit management (HELLO/EPMAP/START_EP, power states)
already happened, and 0x1300 already reads 0xDE71CE55. The party that does all
of this is **iBoot** (and SPTM-mediated bring-up on the M5 boot chain), not the OS:

- ASCWrap-v6 `_mapFirmware`: if iBoot preloaded firmware exists
  (`segment-ranges` OSData present on the node) the image is DART/SART-mapped;
  **otherwise the kext panics "ASC firmware must be loaded by iBoot"**. The kext
  never loads firmware itself.
- iBoot pass C: PMGR init runs ANS2 tunables
  (vendor function) before the handoff; iBoot's generic segment loader
  (vendor function) loads coprocessor images from named img4 paths. ANS image
  loading is implied but the ANS-specific loader entry was not isolated
  (UNRESOLVED in the boot-chain campaign).
- the project notes item 17: "Live state iBoot leaves each
  coprocessor in" is UNANSWERABLE-STATICALLY; only ADT flags are readable.

## 2. Cold-start sequence (host-model), as reconstructed from that analysis

For the UEFI driver the cold start must reproduce, from a halted ASC, what
iBoot+RTBuddy normally do. The steps below are each cited; anything not cited
is an explicit input to the state machine, not an invention.

### Step 0 — inputs (fail-closed)

- ASC core block (ADT `arm-io/ans` reg[0]: 0x419600000, size 0x88000) and the
  RVBAR block (reg[1]: 0x419050000, size 0x4000). [ASCWrap-v6 §1]
- NVMe BAR base (reg[3]: 0x41dcc0000) for the DEVICE_ACTIVE poll.
- The **ANS firmware image** (physical base + size, entry point). Source is an
  open question (§4); without it every path returns EFI_UNSUPPORTED.
- RVBAR register offset inside the reg[1] block. The observation has **no non-zero
  writer** for the macOS object field (this+0x188 stays 0) and no caller of
  `_setIORVBAR` in any dump; the offset is an explicit input, and a zero/unknown
  offset fails closed.

### Step 1 — preflight state check

- Read CPU_CONTROL (core +0x44). If RUN bit4 is already set while 0x1300 does
  not read the magic, the ASC is in an inconsistent state → EFI_DEVICE_ERROR
  (do not try to "fix" it). [ASCWrap-v6 §4; run bit PROVEN]
- Read INBOX0_CTRL (+0x8110) / OUTBOX0_CTRL (+0x8114) for the mailbox state.

### Step 2 — make the firmware image DMA-visible

- The ASC fetches its image through the SART (the only IOMMU on the ANS path on
  Mac17,8; no DART). SART is the DMA-address filter between ANS and memory;
  `GetIOMappers` returns only fSARTMapper on this path. Whether the kext calls
  setActive on it, and whether the firmware image needs an explicit SART entry,
  is UNRESOLVED (storage README G26) — the map step is therefore an injected
  backend, and in DXE it is performed with OpenBootSartMap.

### Step 3 — reset vector and run

- `_setIORVBAR(entry)` = 64-bit store `entry | 1` at the RVBAR offset; bit0
  locks it. [ASCWrap-v6 §3.4, audit C13 CONFIRMED]
- `_runCPU(true)`: CPU_CONTROL(+0x44) |= 0x10, **the last device write** of the
  start sequence (mailbox/outbox enable 0x8114 bit0 precedes it). [ASCWrap-v6
  §15.3 PROVEN]

### Step 4 — RTKit management handshake over the 16-byte mailbox

Wire format (16-byte item: msg0 = payload u64, msg1 = endpoint u64 low byte;
management message type = msg0 bits [55:52]; versions 11..12 accepted, host
acks 12):
send via 0x8800/0x8808 (word0 then word1), poll INBOX0_CTRL bit17 (empty) as
the send credit, doorbell = NMI kick 0x1004 = 0x10 then 0x1014 = 1; receive by
polling OUTBOX0_CTRL bits [23:20] (nonzero = pending), read 0x8838 **before**
0x8830 (macOS order; the m1n1 order is a recorded CONFLICT). [ASCWrap-v6 §5,
§15.5; firmware-RTKit-IOP round-1 PROVEN-on-hardware via rtkit.c]

Sequence (rtkit.c-proven management protocol):
1. AP_PWR_STATE (type 0xb) = 0x20 (ON).
2. HELLO (type 1), min/max version 11/12; expect HELLO_ACK (type 2).
3. Drain boot messages: the firmware posts IOP_PWR_STATE (type 6, state 0x220
   init); host replies IOP_PWR_STATE_ACK (type 7). EPMAP (type 8) requests until
   the reply has DONE (bit 51); base [34:32], bitmap [31:0].
4. START_EP (type 5), endpoint index [39:32], op 2 (enable) for the NVMe
   management endpoint ("ANS2Endpoint1" in the RTBuddy naming).

Drain timeout on any of these waits is a hard error (EFI_TIMEOUT) — the state
machine never re-kicks or invents messages.

### Step 5 — boot-ready gate and post-boot setup

1. Poll DEVICE_ACTIVE 0x1300 == 0xDE71CE55, bounded (macOS bound: 100000 polls;
   the per-poll delay is an injected backend). Timeout → EFI_TIMEOUT.
2. Write 0x13c8 = 1 (AUTO_QUEUE_CFG; the Mac17,8-flag write). Meaning of the
   register is UNRESOLVED (G3) — copied only because the kext writes it on this
   branch. [IONVMeFamily §10 step 4]
3. Do **not** write 0x1304/0x1318 (MODESEL/PPM: callers unresolved / ApplePPM
   only), 0x24908, 0x24004/0x2812c, 0x24100..0x24524 on this class. [§10 step 4]

After this the existing OpenBootNvmeDxe bring-up (CC/CSTS, SART mappings for
queues, NVMMU TCBs, linear-SQ doorbells) applies unchanged.

### SART role summary

SART (`sart,coastguard`, 0x41dc50000) is the DMA filter the ANS uses instead of
a DART on this machine. Its reg idx 2 window aliases the ANS BAR base
(0x41dcc0000). For cold start it must allow the ASC to fetch the firmware
image; for NVMe I/O it must allow queue/PRP buffers (already handled by
OpenBootSartMap in the DXE driver). Whether SART needs an explicit "enable"
(setActive) on this path is UNRESOLVED (G26) — the library takes it as an
injected callback so the DXE can supply the SART-map operation and a future
discovery can supply activation without changing the state machine.

## 3. What this repository implements

`OpenBootAnsStartLib` (OpenBootPkg/Library/OpenBootAnsStartLib) is a host-
testable state machine with an injected MMIO/mailbox/SART backend that executes
exactly the steps above. It is fail-closed:

- magic already present → report "already started" (caller skips cold start);
- any missing input (firmware image, RVBAR offset, bases) → EFI_UNSUPPORTED;
- inconsistent preflight state → EFI_DEVICE_ERROR;
- any mailbox/drain/DEVICE_ACTIVE timeout → EFI_TIMEOUT.

`OpenBootNvmeDxe` calls it only when 0x1300 does not read the magic; on
EFI_UNSUPPORTED the driver does not start (unchanged from today's behaviour).
Host tests: `uefi/tests/test_ans_start.c`.

## 4. Open questions (hardware follow-ups)

1. **Firmware image provenance.** The macOS kext requires iBoot to have
   preloaded the ANS image (`segment-ranges`) and panics otherwise. Where the
   ANS image comes from for a non-Apple boot chain is UNRESOLVED: candidates
   are (a) left in DRAM by stage-1/iBoot (needs a runtime check of the
   `segment-ranges` / `pre-loaded` ADT properties and the physical extent),
   (b) an RTBuddy-managed Image4/img4 payload on the NOR `firmware` partition
   (observation has no ANS img4 path proven), (c) a Firmware Volume section. Until one
   of these is proven, the DXE path returns EFI_UNSUPPORTED by construction.
   The `OPENBOOT_NVME_EXTENSION.FirmwarePairs[]` ABI field exists exactly for
   stage 1 to hand a discovered image to DXE.
2. **RVBAR offset** inside the 0x419050000 block (observation: no non-zero writer found;
   offset UNRESOLVED, ASCWrap-v6 §11). Needs one read-only probe on a halted
   ASC or an iBoot/ASCROM reference. The library requires it as an input.
3. **SART activation** for the ASC DMA path (G26): does the ASC-side fetch need
   an explicit SART entry/activation, or does iBoot leave the SART programmed?
   Read-only probe of the SART windows after an iBoot boot.
4. **Real timeouts.** macOS polls DEVICE_ACTIVE 100000 times with an
   IOSleep-based PollWait(1) (unit not proven, likely 1 ms); the RTKit side has
   a 20 s default watchdog ping. UEFI uses injected bounded loops; per-step
   millisecond budgets need hardware measurement.
5. **Mailbox read order** (0x8838-before-0x8830 macOS vs m1n1 CONFLICT) and
   OUTBOX0_CTRL bits[23:20] semantics (count vs flag) — settle with one read
   on a live IOP before trusting the doorbell side effects.
6. **IOP_PWR_STATE during cold boot**: which init/power payloads ANS firmware
   posts before/after HELLO_ACK on a cold ASC start is firmware-side and not
   decoded (firmware-RTKit-IOP items 8/9). The state machine ACKs any
   IOP_PWR_STATE it receives and fails closed on anything unexpected.
7. **Whether 0x13c8 = 1 is required** for a host that is not SPTM-mediated, and
   its bit meaning (G3). Copied only because the vendor driver writes it.
8. **ANS2Endpoint1 endpoint index**: the RTBuddy service name is proven, the
   numeric endpoint id for START_EP is not in the observation. The library takes the
   index as an input (fail-closed if unset).


## MEASURED ANS state (2026-11-05, m1n1 proxy, read-only)

- **Boot magic present:** read32(0x45dcc1300) = **0xde71ce55**. iBoot
  preloaded the ANS firmware in this boot; the DXE cold-start path will see
  the magic and skip (ALREADY_STARTED semantics). Cold-start development
  still needs the image source for cold boots.
- ASC region @0x419600000 first words: 0x1, 0x0, 0x12345678, 0x0... (alive).
- ASC 2nd block @0x419050000 first words: 0x28001, 0x100, 0x0... (RVBAR
  candidate area; no boot-vector-looking value in the first 0x20 bytes).
- SART @0x41dc50000 first words: ff ff ff ff ea ff 00 ea (mapped entries).
