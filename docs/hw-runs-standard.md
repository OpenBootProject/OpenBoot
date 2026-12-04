# Hardware test runs: the standard

How a test boot of the M5 Pro is run from the build server: `tools/hw-run/hw-run`. One launcher, four profiles, every wait
ends on an event. The maintainer's installed Windows and the write image are not part of this: they stay with `install-run.sh`
and its gates (one opt-in of the maintainer's, `--write-image-maintainer-ok`, is described at the end of the rules table). Results of hardware gates are in [hardware-results.md](../docs-src/m5/hardware-results.md); the cables and the manual recovery path in [chainload.md](chainload.md)
and [debug-channel.md](debug-channel.md) (OBLink and the monitor); the file carrier is not part of this tree.

## What a run is

A run is a declared list of steps. Each step has one event that completes it and a ceiling. The ceiling is a failure bound:
when it is reached the run fails with what it was waiting for. No step is a sleep, and no step is in a profile that does not
need it. A run boots the target machine once; it does not retry by itself.

| Profile | Steps | Ends on |
|---|---|---|
| `probe` | image up, the named monitor commands, optionally a console line (`--until`), health | the last reply |
| `boot` | image up, launch, a milestone (`kernel`, `kbd` (default) or `setup`), health | the milestone |
| `guest-cmd` | boot to Setup, Shift+F10, one typed line that runs the caller's command file from the carrier, health, result file back | the done marker |
| `bench` | `guest-cmd` with a generated command file: drvload, find the disk, `rdbench` | the done marker |

Never by default, in any profile: a disk benchmark (only `bench`), a write to the carrier when it already holds the run's
files, a rebuild of an image that is cached with its proofs, an upload of a file the debug host already has, a full-size screenshot (`--shot`), a monitor dump beyond the three health reads
(`--health-extra`), an idle period (`--hold S`).

```
hw-run probe     --ref REF --label NAME [--mon "info; nvme"] [--until REGEX [--until-timeout S] [--mon-after "..."]]
hw-run boot      --ref REF --label NAME [--milestone kernel|kbd|setup] [--hold S]
hw-run guest-cmd --ref REF --label NAME --cmd FILE.cmd [--pkg DIR] [--cmd-timeout S]
hw-run bench     --ref REF --label NAME --pkg DIR --bench "<rdbench args>; ..." [--disk-size "931 GB"]
hw-run wait LABEL [--timeout S]
common: --flags "MAKEVAR=1 ..."  --fd PATH [--fd-ok "reason"]  --persistent-ok "reason"  --dry-run  --detach  --lock-wait S  --boot-timeout S
        --launch auto|explicit  --shot
link:   --link oblink  --chain auto|tadfu  (see "Link, chain and firmware")
```

## The installed OpenBoot (the OBLink chain)

OpenBoot is installed in the target machine's 1TR as the boot object. With the debug cable attached it holds in a debug loop at power-on and serves a plain-USB CDC-ACM link
([PROTOCOL.md](../tools/oblink/PROTOCOL.md); [debug-channel.md](debug-channel.md), "Sideloading"): `oblinkd` on the debug host (`tools/oblink`) owns the device, the monitor answers `ms` with `stage=MAINLOOP` and
no guest, and once its main loop is idle the sideload window is ready. There is no VDM, no `macvdmtool`, no native-KIS switch and no m1n1 proxy stage in a run: the one link is
OBLink, the one chain is the push through the held OpenBoot. `hw-run` reaches `oblinkd` through the debug host agent (`tools/hw-run/m1/oblink_agent.py`); `OBLINK_CTL=host:port` names the
daemon's control port as seen from the debug host (default `127.0.0.1:7766`).

A run finds out what the machine is (`classify_machine()`, `decide_chain()`; the agent's `state` reply carries `link` (the daemon sees the device), `ms` and `info`) and either drives
the chain or stops:

| The machine | What the run does |
|---|---|
| link up, `ms`: MAINLOOP (or BOOT), no guest (`el2=0 kernel=0 cpus_on=0`): held-idle | the steps below |
| link up, `ms` `off=1` (the guest shut itself down): guest-off | a monitor `reboot` to the held state first, then the steps below |
| link up, a guest running or launched (guest-running, unknown, wedged) | BUSY, exit 9, nothing touched (the maintainer's Windows may be up) |
| link up, the monitor says nothing (silent) | exit 5, nothing touched: the monitor is asked again twice, never reset by anything else |
| no link (absent: macOS? off? the cable? `oblinkd` not running?) | exit 5, nothing touched |

**A dead link is a stop.** hw-run has no second way to reset the target machine. When the link is gone or the monitor is silent at the start or at the teardown, the run stops and says
`NOT rebooted: no reboot can be sent (...); the maintainer reboots by hand`; the reboot is done by hand (power, or whatever the maintainer uses), then the next run starts. Nothing in hw-run
sends a VDM, retries a reset or power-cycles the machine. A crashed hw-run leaves the lock and the record in `machine-state.json` as the next run finds them.

## Link, chain and firmware

- `--link oblink` is the default and the only link. `--link kis` is refused (the KIS code was removed on 2026-12-03).
- `--chain auto|tadfu` (default `auto`): both mean the push through the held installed OpenBoot. `--chain gadget` is an alias kept for old command lines. `native` and `proxy` do not exist any more
  (exit 2). The flags of those chains (`--held`, `--resume-args`, `--expect`, `--hold-tool-ok`, `--native-kis-*`, `--installed`, `--teardown-wait`, `--resume-on-silence`, `--autopsy-on-silence`) are gone.
- **The firmware travels inside the boot object**: the packed object is the proved image plus the cleared firmware (FD). The FD rule is required, not a convenience:
  - without `--fd` the default firmware is `OPENBOOT.16cpu.teststick.fd` (`DEFAULT_FD`), but for a flag set with `ANS_NATIVE=1` the default is `./scratch/obans/fd-native-prod-a48568f8/OPENBOOT.fd` (`FD_ANS`, in
    `SAFE_FDS`, sha256 985a6eb9...51ba): the older teststick firmwares do not know the handoff record of an `ANS_NATIVE=1` image and stop at `invalid handoff`, so such a combination is REFUSED (exit 3) before anything is pushed;
  - any firmware must be in `SAFE_FDS` by sha256, or be named with `--fd PATH --fd-ok "<reason>"` (recorded in `result.json`);
  - the handoff json (`OpenBootHandoff.16cpu.json` or `OpenBootHandoff.json`) must sit next to the firmware.
- Example command file: `tools/hw-run/examples/min.cmd` (`echo` the CPU count, `ver`, `exit /b 0`) is the smallest guest command; it proves the guest reached its command path.

```
# probe against the held installed OpenBoot: push, check, hand over, the named commands, health, reboot
hw-run probe --ref REF --label NAME --mon "info; fd; nvme"
# the same, stated explicitly, with an ANS_NATIVE image (the firmware defaults to FD_ANS)
hw-run probe --ref REF --label NAME --link oblink --chain tadfu --flags "ANS_NATIVE=1" --mon "info"
# boot to Setup, run the minimal guest command from the carrier, health (run it under the hwlock wrapper if the machine is shared)
OBLINK_CTL=127.0.0.1:7767 hw-run guest-cmd --ref REF --label NAME --kc-image --chain tadfu --cmd tools/hw-run/examples/min.cmd
# boot to the keyboard
hw-run boot  --ref REF --label NAME --milestone kbd
```

The steps of the chain, each ending on an event:

0. **The receiver.** The built image must contain the sideload receiver (`RECEIVER_MARKERS`, strings of its rodata: `handover: this image was sideloaded`, `verdict=debug (inherited`,
   `sideload: TADFU ready`), else the run is REFUSED before the object is made or anything is pushed: a ref without it would be handed the machine and never come back under the host.
1. **The object.** The proved image and the cleared firmware are packed by the ref's own `tools/obpack.py` into the FULL boot object (0x2804000 bytes, layout 2, the installed object's size class). `object_problems()`
   compares the bytes itself: the first 0x2000000 are the proved image, the FD slot is the cleared firmware, the header is `OBFDPKG1`. A firmware whose handoff json is not for the package's place
   (`fd_fits_package()`) is refused. The object goes to the debug host by hash like the image.
2. **Attach and window.** The agent attaches to the daemon's console ring of the held OpenBoot (its session is logged to `console-old.log`) and the run waits for the monitor's `kis tadfu` to show the device's
   sideload window (empty until the main loop has scanned its candidate block). The window must hold the object (`window_fits()`: below its last 16 KiB, the relocation stub's).
3. **Push.** `push-image` through the daemon (hash-named blob, verified again by the agent). There is no push tool to build and no TADFU counters on this link: the verdict of the push is the daemon's reply plus the
   device's own CRC.
4. **Check.** `crc32 win 0x<len>` must be the object's CRC-32, then `sideload image win 0x<len> full check crc=0x<crc> -t 30000` must say `check ok`. Anything else is exit 5 and nothing is handed over.
5. **Handover.** `sideload image win 0x<len> full crc=0x<crc> -t 30000`; the run returns when the daemon has lost the device and found it again. From here the machine may be restarting, so a teardown reboots it.
6. **The new image.** The events of the old image are forgotten (`Events.rearm()`); its console is logged to `console-old.log` and never judged. `console.log` is the console of the image that ran last,
   `console-old.log` the held OpenBoot's, `console-m1.log` the debug host agent's own copy of every byte (fetched at the end, whatever the verdict). The run waits for the new image's own idle event (its main loop
   idle on the new link); then `info` `build` is the ref's, its banner is `openboot <tag>`, `nvme` says `NO_WRITE=1`, and `fd` says `source=embedded rc=ok` with the packed firmware's CRC and tag: only then is the image
   this run's own (`image_verified`) and anything launched. The TZ gate reads the new session's console plus the lifeline ring (`log 65536`, `ring-boot.txt`).
7. **The profile** (probe commands, boot milestones, guest command, health) runs against the new image; `launch` waits for the idle event.
8. **Teardown: `reboot`.** The way back to a clean held state is the monitor `reboot` over the link (a WDT reset; the installed object comes back holding and the link comes back). `reboot_verdict()`:
   allowed for this run's own verified no-write image, for a held machine with no guest, and over a guest that shut itself down (`off=1`); REFUSED over a running guest of an image this run did not verify
   (it could be the write object's Windows: a reboot is a power cut for its disk). A refused reboot, a missing link or a silent monitor is said in `left.m5` (`NOT rebooted ... the maintainer reboots by hand`) and
   fails an otherwise OK run. If the host dies after a handover, the debug host agent has the monitor reboot the machine.

`sideload fd` is not used: the installed object is a write object, so a guest may only start under an image this run proved no-write, and the FD is part of that image's boot object; there is no
firmware-only run. `boot auto` is never sent by the launcher. The file carrier is written before the push, with the old image holding.

The chain's evidence of the last known state is `HWDIR/machine-state.json` (`HWRUN_STATE_FILE` overrides the path), written under the lock by every run: held-idle, loading (a push or handover going, nothing
launched), guest-off, guest-running (with `image: nowrite|write|unknown`) or unknown (a teardown could not return the machine). It is read as evidence only, and only while it is at most 30 minutes old.

## Events

| Step | Event it ends on | Source | Ceiling |
|---|---|---|---|
| lock | `flock` on returns | kernel | `--lock-wait` (600 s) |
| tadfu ready, push, handover, new image (OBLink chain) | the sideload window shows; the push's reply and the device's CRC; the daemon loses the device and finds it again; the new image's idle event | daemon, monitor, console | 180 s, 120 s, 60 + 180 s, 120 s |
| image up | `main: MAINLOOP` | monitor `info` | 60 s |
| usb ready | `usb-drd2: auto bring-up: done` (a launch before it hands a half-started port to the guest) | console | 12 s, then it launches as `perf-run.sh` did |
| launch | `launching entry=` | monitor reply | 150 s |
| boot device | `3rd party image[0] can be loaded after EndOfDxe: <device path>` | console | none: it is checked when it comes |
| kernel | `ExitBootServices -> Success`, confirmed by `vbar_tracked` in kernel space (`kernel=1`); a `boot: FAIL E<n>` line ends the wait at once (the firmware reported that nothing started) | console, monitor | `--boot-timeout` (180 s) |
| keyboard | `vxhci: milestone configured` (`kbd=1`; `wait kbd` on images that have it) | monitor | 60 s |
| Setup, prompt | the screen's colours: purple desktop with a white dialog; a black console window | monitor `fbshot gop 16` (2 to 3 KB, about 2 s a look) | 180 s, 30 s |
| guest command | the console window turns yellow (started), then green (rc 0) or red | the same | 30 s, `--cmd-timeout` (120 s) |
| reboot (teardown) | the link goes away and comes back after the monitor `reboot` | daemon, monitor | 240 s |
| ssh ready (`boot --wait-ssh`) | sshd of the internal Windows accepts a TCP connection and says `SSH-` | a connect every second from this host | `--ssh-timeout` (300 s) |

What ends a run at once, whatever it waits for: a `boot: FAIL E<n>` line after the launch;
the boot-device line names the internal ESP; the internal disk has been
read for more than 32 MiB before the run's own command (monitor `nvme`; the firmware reads about 0.5 MiB); a `FATAL` line;
`main: PARKED` or `ctx: fault` after the launch; a boot device that is neither the stick nor unknown.

The console is not trusted to be complete. It stalls in the firmware's trace burst in most boots (a host-side fault, see
[debug-channel.md](debug-channel.md)); the run then reopens the monitor tty, which usually restarts it, at most three
times and only while the boot-device line is missing (and whenever the monitor gives no reply twice in a row). Milestones
and health come from the monitor. A FATAL dump and the
ExitBootServices line are also read from the ring in RAM (`monitor log`). `console.stall` in the result says the console
never showed ExitBootServices; `boot_device` says `unknown` when its line was lost.

Images built from a ref that has them use `monitor ms` (the state words of a poll in one 130-byte line) and
`monitor wait <milestone> -t ms` (the debug core holds the reply until the milestone is there). Other refs are polled with
`info`, `el2`, `vxhci`; in the first 30 s after a launch only `info` and `nvme` are read, both small.

### Event-driven waits

Every wait ends on an event; a ceiling is the failure bound and its reason says what was seen last.

- **Readers.** Console: the debug host agent's reader of the daemon's console ring sends whole lines to the host, where `Events` names them. Monitor: `ms`/`info`/`wait kbd` reads over the same link.
  sshd of the internal Windows and of the carrier: a TCP connect and the `SSH-` banner every second from this host.
- **A failure the target machine reports ends the wait.** `boot: FAIL E<n>` (the firmware's BOOT_FAIL reaching EL2) after a launch stops the run with the line in the reason, exit 5; the replayed log tail of an
  earlier boot is never taken for it.
- **A ceiling says what the target machine last did**: `... not reached within 180 s (ceiling); console: 1052 lines, last 163 s ago ('...'); last event ... at +38.2 s; last monitor reply 2 s ago`.
- **Silence.** A monitor that does not answer is not waited out at a flat 20 s: after `SILENT_K` commands in a row without a reply within their own budget the run ends with exit 16, and a hand-over
  that shows no banner, readiness line or first reply within its deadline ends with exit 15. `--no-watchdog` gives the old flat waits back.
- **`boot --wait-ssh [HOST]`**: after the health reads, wait for sshd (`ssh-up` milestone, `ssh` in `result.json`); the console is followed meanwhile and the aborts apply.
  **`hw-run wait-ssh [--host targethost] [--down] [--timeout S] [--settle S]`**: sshd of the internal Windows accepts (or stops: the shutdown began); `--settle` is the one named wait without an event
  (seconds after the network went down, for what the network cannot show).
- **The carrier.** `carrier_wait` tries `file-carrier status` only when the carrier's sshd accepts (every second, instead of a sleep and a long ssh timeout a try).


### Commands and one example for each profile

```
# probe: the image up, the named monitor commands, health (nothing launched)
hw-run probe     --ref REF --label NAME --mon "info; fd; nvram"
# boot to the keyboard from the stick: the policy gets a REMOVABLE record, the launcher starts the packed firmware
hw-run boot      --ref REF --label NAME --milestone kbd
# guest-cmd and bench: boot, Setup, Shift+F10, the command file
hw-run guest-cmd --ref REF --label NAME --cmd tools/hw-run/examples/min.cmd
hw-run bench     --ref REF --label NAME --pkg DIR --bench "<rdbench args>"
```

`--dry-run` shows the plan (the build, the proofs, the object, the firmware choice) without touching anything. The boot device: the console's `3rd party image[0] can be loaded after EndOfDxe` line is the
evidence; if the console lost it the ring tail is read (`boot_device_evidence.source: ring`). No other channel exists on the image today (no monitor
command names the firmware's chosen device), so when both miss, `boot_device` is `unknown`, `boot_device_evidence` lists what was tried with the
disk-read inference (not proof), and `warnings` says so. An unknown boot device is not a pass by itself: the run needs a reading of the internal disk's read
count (`nvme-med rd bytes`) under the tripwire, else it fails (exit 5) at the milestone; and a count over the tripwire at any read, the last health read included,
is the abort (exit 11).


## The all-cores gates (`tools/hw-run/allcores-test.sh`)

A historical plan script ("nothing in the repository runs it"): it was written for the removed native-KIS chain (`--installed native-only`,
`--first-contact-at`, a VDM teardown) and its flags no longer exist in `hw-run`. The judge it hands the run directory to, `cpu-native-check.py` (idle, load, claim, lat, give), reads `console.log` and the
health files of any run and still works on them; run the profile with `hw-run boot|guest-cmd` over OBLink and name the health reads with `--health-extra`.
## Guest command files

`guest-cmd` puts three things on the carrier: `\hw.cmd` (the wrapper, the same for every run), `\hwrun\cmd.cmd` (the caller's
file, called with the carrier's drive, `C:`, as `%1`) and, with `--pkg`, the read-only driver package as `\obans\`. The typed
line is `for %d in (C D E F) do %d:\hw <nonce>`. The wrapper sends everything the command prints to `\hwrun\out.txt`
between `HWRUN-START <nonce>` and `HWRUN-DONE <nonce> rc=<errorlevel>` and paints the window. The colour is the event; the
verdict is the `HWRUN-DONE` line of this run's nonce in the file read back after the guest is stopped. End the command
file with `exit /b 0` (or another code). The command file is not scanned: any command may be in it (`reg`, `format`, `diskpart`).
Disk safety is not in the text: the no-write image refuses every disk write at EL2, and the verdict fails on a refused or written block.

## Safety rules, every profile

| Rule | In `hw-run` | In `perf-run.sh` (2026-11-11) |
|---|---|---|
| No-write images only, by proof and not by flag name. `--flags` takes plain `NAME=VALUE` tokens (no shell), any name. The build and the proofs run in an environment of `ENV_KEEP` only (`MAKEFLAGS` reaches no make), and an `NVME_*` variable in the caller's environment is refused (`check_caller_env()`). A flag that makes a write image or a rehearsal image (its `med_reh_*` symbols) is refused by the proofs below, with their message | `parse_flags()`, `check_caller_env()`, `build_env()`, `build_miss()` | line 212 |
| `check_nvme_nowrite.sh`, `nowrite_proof.sh` and `check_image_layout.sh` pass on the exact ELF and image: they run on the copies that go into the cache, hashed before and after. The cache is trusted only when `proofs.json` has this sha, these flags, the hashes of the files as they are now, the three PASS lines, the rehearsal check, and (for a ref older than the layout check) the hash of the layout script that judged it; links in an entry are not followed | `build()`, `cached()`, `build_miss()` | 217-223; the layout check ran in the Makefile only |
| The image and firmware are hashed again where they are uploaded (image = the proved hash, firmware in `SAFE_FDS`), the debug host holds that sha256 before the push, and the debug host agent verifies each file against its name (its sha256) immediately before it pushes it | `m1_prepare()`, `oblink_agent.py` | 289-290 |
| The running image says `build: <ref>` and `nvme: build NO_WRITE=1`; at the end `wr`, `refused`, `bad_dma`, `bad_op`, `late`, `ignored` are all on the `nvme-med:` line and 0 after a guest ran (a missing line fails), `nvme-dxe`/`nvme-hw` `refused=0` | `chainload()`, `read_health()` | 440 (the NO_WRITE line) |
| TZ gate (`tz-gate.sh`) for a ref that contains 97faf88; `--no-launch` for a probe; a ref that contains the XN merge b21d454 also owes the region-id-15 unmap (`--xn`) and, unless a bisect flag (`EL2_DRAM_XN=0`, `EL2_DRAM_DENY=0`, `EL2_TZ_BANDS=0`, `EL2_EXEC_POOL=0`) is given, the exec pool line, the three guard bands and the deny summary (`--xn-default`) | `teardown()` | 160-167, 208-210 |
| The hardware lock for everything that touches the debug host, the target machine or the carrier | `take_lock()` | 195-198 |
| The monitor's `ms` tells the installed OpenBoot holding with no guest (the sideload target, see "The installed OpenBoot") from a running guest, which is BUSY, exit 9, nothing touched (the maintainer's Windows may be up). A link with a silent monitor, or no link, is exit 5 and a stop: nothing is reset, the maintainer reboots by hand. A run reboots only a machine it started or one that holds with no guest | `classify_machine()`, `decide_chain()`, `machine_state()`, `load_oblink()`, `oblink_agent.py op_state()` | none |
| The monitor `reboot` (a power cut for a running guest) only over this run's own verified no-write image, a machine with no guest, or a guest that shut itself down (`off=1`); no VDM, no other reset: a dead link is a stop ("reboot by hand") | `reboot_verdict()`, `reboot()` | none (new) |
| What is pushed into the installed OpenBoot is the proved image and the cleared firmware, checked in the bytes of the packed object; the device's CRC and its own `check` precede the handover; the new image's build, banner, `NO_WRITE=1` and firmware are proved before anything is launched | `plan_object()`, `object_problems()`, `load_oblink()`, `wait_new_image()`, `fd_problem()` | none (new) |
| A launch only with a firmware whose sha256 is in `SAFE_FDS` (today `OPENBOOT.16cpu.teststick.fd`, 6598d763...c9c7, and `OPENBOOT.16cpu.cpuspeed-teststick.fd`, a8419420...1536) or that `--fd PATH --fd-ok "<reason>"` names (recorded in `result.json`: path, sha256, reason). The first is the default; the name of a file means nothing; the file is copied into the run directory before it is hashed and the copy is what is sent | `resolve()`, `SAFE_FDS` | default was the stock firmware (line 45) |
| Internal ESP (the GUID learned from the image's `boot: internal esp=` line; fail closed while none is known: any GPT hard-drive node not behind USB) in the boot-device line, or `GPT,<its first 8 digits>` in any console line (a console that lost bytes cuts a line anywhere): abort, reset, nothing typed; and the disk-read tripwire when the line is lost | `Events.console()`, `check_abort()` | 360, 386-388 |
| The file carrier (a small USB carrier device, selected with `--carrier`) is written before the push, with the old image holding; the USB window is always closed; nothing is deleted on the carrier. The skip needs the same manifest, the same image mtime and size on the carrier and a closed window; after the run the files are compared by checksum, and a carrier that differs from the package fails the run. The manifest is in `result.json` (`package`) | the carrier send and pull helpers of `tools/hw-run/hw-run` | |
| Driver package: `stick_driver_files.sh` (read-only package, exactly five files), `check_stick_files.sh`, `check_obans_inf.sh` | `package()`, `build()` | 227-229 |
| `bench` arguments are plain words (no separator, redirection or `%`: they are pasted into a generated command file); a caller's command file is not scanned | `bench_cmd()` | 76-99 |
| A monitor command is one line of printable ASCII words (single spaces, no `;`, no control character); the ones that write persistent state need `--persistent-ok`. Every other command is accepted | `mon_syntax()`, `persistent_reason()`, `Run.check_monitor()` | 57-69 |
| The M5 is left at the stage the next run starts from (installed OpenBoot holding, after the monitor `reboot`) and the lock released, also on an error, SIGINT, SIGTERM, SIGHUP; when the host process dies the debug host agent has the monitor reboot the target machine; a running guest of an image this run did not verify is not rebooted | `teardown()`, `hwrun_m1.py serve()` | trap, 151-192 |

Run classes (`classify_run()`): `gate` (a compile-time-proof image: the no-write proofs are required, no owner flag); `release-readonly` (`OB_PROFILE=release` with an empty or read-only slot: a read-only
hardware gate, needs `--no-parent-slot` so that the installed OpenBoot's slot cannot reach the image, `check_nvme_slotgate.sh` must pass, and the image must report `slot=empty window=refused ..`);
`release-window` (a release image whose slot holds a window: needs `--write-image-owner-ok`, launches `target=auto`, the slot's ESP only). A slot that does not parse is refused in every class.

Not here on purpose: the write image, the REHEARSAL image and the installed Windows, except the maintainer's one opt-in of 2026-11-16 ("write-image opt-in authorised"):
`boot --kc-image --write-image-maintainer-ok "<reason>"` with `--flags` carrying exactly one `OB_PROFILE=release` (`write_owner_check()`; the gate ids `NVME_WRITE_GATE` and `NVME_NO_WRITE=0` are retired, see `docs-src/developers/nvme-write-gate-migration.md`). It waives only the no-write proofs (their verdict is
recorded in result.json, not required), the internal-ESP and disk-tripwire aborts (recorded, not raised) and `target=removable` on the launch, which becomes `target=auto` (a launch with no boot-policy record makes the firmware offer removable media only, so the internal Windows would not be offered: run bt7-wr-run2 ended in the Boot Manager Menu; a `--launch-extra target=...` of the caller is kept, an image that cannot carry the record is refused); `--launch-via-menu` (boot profile) replaces hw-run's own `uefi launch` by the monitor's `boot auto`: the image's own autoboot path starts the guest from the stored
settings (`ob-autoboot`, the `ob-default` entry and its ESP, target INTERNAL, as Enter on the menu's Windows entry does) and a `boot: policy menu` line ends the run with nothing started; the image must report
`nvme: build WRITE-CAPABLE profile=release` (then, with its slot decision, `slot=<id> window=<f>-<l>`), is never counted as verified no-write (the teardown never reboots its guest, the machine is left running Windows and recorded `guest-running` image `write`), and its cache
entry has the `-wr` suffix. Still required: image layout, no rehearsal overlay, the KC link and EL2 XN check, the pack-kc/verify-kc byte check, SAFE_FDS / `--fd-ok`, the
hardware lock and the debug host fitness check. The reason, profile and authorisation are in result.json and the lock as `write_image_owner_ok`. A volatile hardware write (registers, a frequency request, a mailbox) is allowed; NVRAM, NOR, PMU non-volatile and disk writes need `--persistent-ok`.

The one persistent write an image makes by itself, and no `--persistent-ok` covers: the boot-error ("panic") counter of iBoot in the primary PMU's scratchpad (SPMI slave
0xe, register 0xf802 on the M5 Pro), reset to 0 once per boot at the first stable point (the debug hold up with the link running, or the guest kernel running), in every build
including the no-write ones. The maintainer approved it on 2026-11-13 (it is what m1n1's proxyclient did at every session); the console line is
`pmu: boot error counter was <n>, reset to 0 (spmi spmi-abbeyL1 reg 0xe off 0xf802)`, the `pmu errcount` monitor command reads it and never writes
([debug-channel.md](debug-channel.md), "The boot-error counter"). Any other `pmu` command is a persistent write as before.


## What is refused, what is recorded

Rule set of 2026-11-12. The launcher forbids what can damage persistent state (the installed Windows and macOS on the internal
disk, NVRAM, NOR, PMU non-volatile bytes) or boot the installed Windows, and records everything else. Volatile hardware writes
(registers, MMIO, a CPU-frequency or p-state request, a coprocessor mailbox, a power domain) are allowed: the worst outcome is a crash.

Still refused, and why:

| What | Why | Way through |
|---|---|---|
| An image that fails `check_nvme_nowrite`, `nowrite_proof`, `check_image_layout`, or links the rehearsal overlay (`med_reh_*`), judged on the exact image hash before upload | the disk stays unwritten by proof, whatever flags built the image (`NVME_NO_WRITE=0` is refused by the Makefile without a gate and by the proofs with one) | none here: `install-run.sh` |
| `NVME_*` in the caller's environment | the build ignores the environment, so the caller would think it built what it did not | the same name in `--flags` |
| A flag or monitor line that is not well formed (flag: `NAME=VALUE`, upper case name, value of `[A-Za-z0-9_.,+-]`; monitor: printable ASCII words, single spaces, no `;`, no newline, tab or NUL, at most 159 bytes) | no shell, and no second command rides inside one | none needed |
| A monitor command that writes persistent state: `log sync` (lifeline ring to disk; compiled out of no-write images) and, on branches that have them, `altboot <token>` (NVRAM alt-boot-volume), any `nvram`, `bootvol`, `settings`, `nor`, `spi`, `qspi`, `flash`, `pmu` (except the plain read `pmu errcount`), `rtc`, `scratch`, `lifeline`, `gpt`, `disk`, `anvram`, `eeprom`, `efuse`, `fuse`, `otp`, `nvmem` command whose first argument is not `show/list/get/read/dump/info/status/print/help` | NVRAM, NOR, PMU non-volatile and disk are not waived | `--persistent-ok "<reason>"` |
| A firmware whose sha256 is not in `SAFE_FDS` | the stock firmware booted the installed Windows (run usb-1) | `--fd PATH --fd-ok "<reason>"` |
| A boot of the internal ESP, or heavy reads of the internal disk before the run's own command | the test must not boot the installed Windows | none: the run aborts and resets, also with `--fd-ok` |
| A health counter: `wr`, `refused`, `bad_dma`, `bad_op`, `late`, `ignored` not 0 after a guest ran; the image not reporting `nvme: build NO_WRITE=1` | the guest tried a disk write | none |

Merely recorded (`result.json`, and the lock file while the run holds it): the launcher's real path and sha256, the full flag list,
every monitor command named and every one sent, `--persistent-ok` and `--fd-ok` (reason, commands, firmware sha256), the image and
firmware hashes. The debug host agent still checks each blob against the sha256 it is named by before it pushes it.

Not judged any more: build flag names, the monitor command a caller names (`wr*`, `rd*`, `call`, `payload run`, `alloc`, `reboot`,
`usb reset`, a driver stream's own command such as `cpuperf`), and the text of a guest command file. A raw `wr*`/`call` can reach any
address, so the launcher cannot tell a register write from a write to the SPI or PMU controller; the maintainer's waiver covers it, and
the record shows it. (On main, `wr8..64` still refuses an address outside the EL2 exec pool in the image itself; a stream that needs a
register write runs an image whose monitor allows it.)

### A register-write step for a driver stream

```
hw-run probe --ref REF --label NAME --flags "<the stream's make variables>" --mon "info; <read>; wr32 <addr> <val>; <read>"
```

No switch is needed for a volatile register write, a frequency request or a mailbox: name the commands in `--mon` / `--mon-after`
and read `probe-N.txt` and `result.json`. The health reads at the end still decide the run: a crash fails it (`crashes: 0`,
`serror: clear`) and the teardown reboots the target machine to the held OpenBoot. Needs `--persistent-ok` only for the commands in the table above
(and for a firmware off the list, `--fd-ok`). `CPUSPEED_EXT=1` is not in the standard flags: the default firmware (`teststick`) refuses a type-19 record (earlier review: the image then does not boot) and `cpuspeed-teststick` was built before the validator skips a CPUSPEED record of another version (main 266b4e6), so it can refuse main's v2 record; a stream that wants it passes `--flags CPUSPEED_EXT=1` with a firmware built from main (`--fd-ok`). A boot with a guest (`boot`, `guest-cmd`) takes the same flags and commands; the
no-write proofs and the internal-ESP abort apply to it as always.

A register write the guest must find in place before it starts goes in `--mon-prelaunch "cmd; cmd"` of `boot`, `guest-cmd` and `bench` (alias `--mon-pre-launch`; the probe profile refuses it, use `--mon`; plain commands only, no poll steps). The commands run once, in order, with the image up and right before `uefi launch`; each reply is `pre-launch-N.txt` and a row of `result.json` `mon_prelaunch`. No reply, a monitor error reply (`unknown command`, `bad arguments`, `main core stage ... cannot serve`, `... refused`) or a FATAL fails the run before the launch: nothing is launched, the teardown is the normal one. `--dry-run` shows the step.

## The result

`<hw dir>/runs/<label>/result.json` is written once, when the run is over. A script reads this file, not the logs.

| Field | Content |
|---|---|
| `verdict`, `exit_code`, `reason` | `OK`, `FAILED`, `REFUSED`, `BUSY`, `ABORTED`, `INTERRUPTED`, `DRY-RUN`; the exit status; one sentence |
| `phases[]` | `name`, `start`, `s`, `waits_on`, or `skipped` with the reason |
| `milestones{}`, `events[]` | run time of each event; every event with its source (`console`, `monitor`, `screen`, `ring`, `m1`) |
| `boot_device`, `tz_gate`, `health.checks[]`, `health.state` | what booted, the gate, the health reads decided |
| `console` | `lines`, `lost_bytes`, `stall`, `kicks`, `fatal_block` |
| `guest` | `rc`, `nonce`, `screen`, `out` (guest-cmd, bench) |
| `package` | `manifest` (hash of the carrier tree), `files` (sha256 of each), `verified_after_run` (guest-cmd, bench) |
| `fd`, `fd_sha256`, `handoff_sha256`, `image_sha256`, `sha`, `flags` | exactly what was built and sent |
| `boot_device`, `boot_device_evidence`, `warnings` | where the boot device came from (`console` or `ring`, with the line), or `unknown` with what was tried and the disk-read inference; `warnings` repeats an unknown boot device |
| `launcher` | `realpath` and `sha256` of the `hw-run` that ran (a copy from a branch says so here) |
| `site` | `hwdir` and `build`: the runs/cache directory and the build worktree it used (`HWRUN_DIR`, `HWRUN_BUILD`) |
| `flag_list`, `caller_flags` | every make variable of the build, and the ones the caller added |
| `monitor_commands` | `caller`: each command the caller named (`phase`, `cmd`, `persistent`: why, or null); `launcher`: every monitor command the run sent, with its count |
| `persistent_ok`, `fd_ok` | null, or the switch's reason (and the persistent commands that used it) / the unlisted firmware's path, sha256, reason |
| `left` | where the target machine, the lock and the carrier were left |
| `logs` | the run directory: `hw-run.log`, `console.log`, `console.times`, `monitor.log`, `health-*.txt`, `screen-*.png`, `out.txt` |

Exit status: 0 ok, 2 usage, 3 refused by a safety rule, 4 build or proof failed, 5 a hardware step failed or a milestone
hit its ceiling, 6 the guest command returned non-zero, 7 the guest command did not finish, 8 TZ gate, 9 busy (the lock,
or an image this run did not start; a dead link is exit 5, see below), 10 guest FATAL, 11 aborted (internal disk), 12 interrupted, 13 reserved (the `--expect` gates were removed), 14 the debug host is not fit, 15 silent after the hand-over, 16 the monitor went silent, 17 reserved.

### A dead link (no `link-wedged.json` any more)

There is no VDM in hw-run, so the old wedge marker, `hw-run link-ok`, `hw-run vdm-guard` and `hw-run vdm-reboot` are gone. A link that is gone, or a monitor that stays silent, is a stop: the run says
`NOT rebooted: no reboot can be sent (<why>); the maintainer reboots by hand`, leaves the target machine and the lock record as they are and ends (exit 5 for a missing link or silent monitor at the start, `left.m5` and a failed
verdict for a teardown that could not reboot). Do not retry in a loop and do not send anything to the port by hand: reboot the target machine by hand, wait for the held OpenBoot (the daemon sees the device and `ms` answers
MAINLOOP), then start the next run. From inside a running Windows the reboot is `shutdown /r` (never `/s`).


## How a script waits

One call. `hw-run <profile> ...` blocks until the terminal event and exits with the verdict; a probe is about 20 s, a boot
about 70 s, a guest command about 3 min. For a call that must return at once: `hw-run ... --detach`, then
`hw-run wait <label> [--timeout S]`, which blocks on the run's own lock and returns the moment the run ends, with its
verdict line and exit status. No sleep loop, no tail of a log. A second run started while one holds the hardware waits on
the lock the same way.

Between runs the same rule: no `sleep N`. After a Windows shutdown (`ssh targethost 'shutdown /s /t 0'`): `hw-run wait-ssh --down`; after a reboot start the next hw-run at once (its state check waits for the held OpenBoot); before using Windows: `hw-run wait-ssh` (or `boot --wait-ssh`).

### Holding the lock, and waiting

- **`hw-run hold-lock --label NAME --reason TEXT [--max S] [--detach]`** takes the hardware lock exactly as a run does (same file, same JSON record: label, pid, started_utc, plus `"kind": "hold"`, `reason`,
  `max_s`, `expires_utc`) and keeps it: no run starts meanwhile. Use it instead of `flock ... sleep 7200`. It stays in the foreground, or with `--detach` runs in the background and leaves
  `--max` (default 3600 s) bounds it: a forgotten hold ends by itself and leaves the lock file empty. Busy: it prints who holds the lock and why, exit 9.
- **`hw-run release-lock --label NAME`** ends the hold: it checks that the lock record is a hold of that label and that the recorded pid is a live `hold-lock` process, kills only that pid, and returns when it is gone.
- A run started while a hold is active stops at once (BUSY, exit 9) with `the hardware lock is held by a hold-lock: NAME (pid, since, reason, expires)`; it does not wait out the hold. A hold whose process died
  without releasing is stale: the lock is free, the next run or hold logs `stale hold taken over` and takes it.

### Waiting

A script waits for an event, never for N seconds: `hw-run wait LABEL` (a run ends), `hw-run wait-ssh [--down]`
(Windows), `hw-run hold-lock` / `release-lock` (reserving the hardware). A brief gives no fixed pause: if something has to be waited for, name the event; if no event exists, say so and ask for one.

`--dry-run` does everything that does not touch hardware: the build, the proofs, the package checks and the carrier tree. It
takes no lock and connects nowhere.

## Where things are

- Call it as (a link to `tools/hw-run/hw-run` of the main checkout,
  `<repo>`).
- `tools/hw-run/hw-run` (the launcher), `tools/hw-run/m1/hwrun_m1.py` (the debug host side: one process a run holds the monitor
  tty, follows the console and answers requests), `tools/hw-run/tz-gate.sh`; tests in `tests/hwrun_host`.
- Runs and caches are outside git<label>/` and `.../hw/cache/` (images by commit and
  flags with `proofs.json`; the carrier state file). On the debug host: `/tmp/hwrun/` (files by sha256, the kit by its hash).
- `carveout-probe [first [count]]` is in the read-only list: it makes guarded 8-byte reads of the DRAM carve-outs on the debug core and
  writes nothing (no memory, disk, NVRAM or PMU). The firmware runs it only in MAINLOOP before a guest, the `probe` profile never
  launches one, and the one effect of a read the memory controller refuses is a volatile error latch that the reset at the end of the
  run clears. A window per fresh boot (`carveout-probe 0 68`, then the entry the summary names), because the latch stays set.
- A firmware that is used often goes into `SAFE_FDS` by its sha256 (never by name), with evidence that it does not boot a
  generic boot option from the internal disk; the commit says what the evidence is. A new monitor command that writes
  persistent state is added to `persistent_reason()` (or its namespace to `PERSISTENT_SPACES`), reviewed like code.
- Only the launcher on main (the `hw-run` link above) runs against the shared hardware dir and lock. A copy of `hw-run` from a
  branch or worktree, or a private `SAFE_FDS`, is not allowed to: the lists live in that one file, and nothing else (the lock,
  the debug host agent) checks a firmware against it. The result and the lock record the launcher's real path and sha256, so a copy shows.
- `HWRUN_DIR` and `HWRUN_BUILD` move the runs/cache directory and the build worktree: for `--dry-run` from a branch, which must not
  share the main launcher's cache or build tree.
- The build deletes the previous `build/openboot-raw.elf` and `build/openboot.bin` before `make` runs, so a flag that stops make building
  (`SHELL=true`, `NAME=x`, `MAKEFLAGS=-n`) ends in a build failure and never in an old image copied, proved and cached under this ref and flags.
  `HWRUN_BUILD` may not name the source repository or the launcher's own checkout (it is force-checked-out and cleaned).
- The health verdict is decided by the three fixed reads (`info`, `nvme`, `el2cpus`); the reply of a `--health-extra` command is saved
  but never merged into the state (a `log` reply is console text and can carry any line).
  Each is saved as `health-<command, spaces as ->.txt`; a command named again gets `-2`, `-3`, ... (`cpuperf; cpuperf cppc; cpuperf` gives `health-cpuperf.txt`, `health-cpuperf-cppc.txt`, `health-cpuperf-2.txt`).