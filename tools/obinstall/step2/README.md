<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# 1TR step 2

`step2.sh.in` is the template of the script the user (or the stub's `Finish Installation.app`) runs in the stub's
recoveryOS. `src/step2gen.py` fills in the baked values (volume group id, object digests, rollback object) and returns the
files for `Finish Installation.app` (the stub builder writes them) plus the objects for `<System volume>/OpenBoot/`.
Digests: `md5 -q` always, `openssl dgst -sha256` as well when recoveryOS has it. Tests: `tests/installer_host/test_step2.sh`.

Remount and policy: the script runs `mount -u -w` on the stub System volume right after it finds it and refuses if that fails; nothing
is written before it (results stay in `/tmp` until then). The generator bakes the policy: `-n` for a plain install, `-n -k` for an
adopt install (`--adopt`), which has no typed `retry-with-kexts` branch. Pairing and "one true recoveryOS" are read from
`bputil -j -d -v`, with the text form as the fallback. Test knobs (`OB_VOLROOT`, `OB_NO_OPENSSL`, `OB_KCDIR_GLOB`, `OB_REBOOT`) are
honoured only when the script was generated with `--test-knobs`.

Stub layout and choreography (`src/stub.py`, `src/handoff.py`): the stub carries the bundle's real `SystemVersion.plist` (" (stub)" added to
`ProductUserVisibleVersion` only), the bundle's `bootcaches.plist` with `bless2.RestoreBundlePath` set to the stub group's own `/System/Volumes/Preboot/<stub VGID>/restore` (absolute, dangling in 1TR as in Asahi; the running macOS's key is absent on 26 and only a cross-check when present), the restore bundle at `Preboot/<VGID>/restore` with a
one-identity `BuildManifest.plist` and a symlink to it on the System volume, and `.IAPhysicalMedia` naming `Finish Installation.app`.
The hand-off keeps `SystemVersion.plist` in place for `bless`, then (after the boot-volume check and the typed Enter) renames it to
`SystemVersion-disabled.plist`, makes sure the marker is enabled and shuts down. `step2.sh` ends by renaming the marker to
`IAPhysicalMedia-disabled.plist` and the disabled `SystemVersion` back. `update` enables the marker again.

## 1TR fill (in-container stub)

A stub group made inside the running macOS container keeps its `Preboot/<VGID>` and `Recovery/<VGID>` directories in the shared Preboot
and Recovery volumes, which macOS cannot write (SIP). `fill.sh.in` is written from a 1TR instead: `src/fillgen.py` bakes every id, md5
and path into it (stub, source and legacy group ids, the VolumeUUIDs of Preboot, Recovery and the stub volumes, the md5 list `fill.list`)
and returns the kit files (`fill.sh`, `fill.list`, the reduced `BuildManifest.plist`, `stub-bundle.json`, `kit.md5`). The script finds the
volumes by `diskutil info -plist <VolumeUUID>` and takes every path from the mount point that call reports (`/System/Volumes/Preboot` does
not resolve in 1TR). It clones the files with `cp -c` (plain `cp` only when the clone fails and space allows), checks each by `md5 -q`,
creates files before symlinks, writes `.obfill` first, never sets `schg` (a Preboot directory with an `schg` file blocks
`deleteVolumeGroup`), resumes by md5, and checks that the running group's and the legacy group's trees have the same digest afterwards.
`--undo` empties exactly the two stub directories.

The fill list carries exactly one apticket: the board's own global `apticket.<DeviceClass>.im4m` of the source group's `restore/` (no
ECID, no nonce; the same file in every group of the build). `bputil -n -k` opens it at `/Volumes/Preboot/<stub VGID>/restore/` to verify
the manifest and fails with "Failed to initialize manifest for verification" without it. `local_source.py --member-list` refuses a source
whose ticket is missing, is not an IM4M, or carries fewer than 90 % of the build identity's trusted application-processor digests (another
build's ticket). The per-install ticket (`apticket.<board>.<ECID>.im4m`) and the tickets of other boards are never copied. The copy is
made by the fill on the user's own machine, from the user's own Preboot to the user's own Preboot; the ticket is never part of a release
or an upload.

A kit can name the earlier fill lists it extends (`prev_kit_ids`, baked as `PREV_KITS`): a stub whose `.obfill` holds one of those ids is resumed
by md5 with the new list (only the missing members are copied), and a carrier kit runs in place over the kit that stage 1 left on the stub
volume. Any other `.obfill` is still refused. Tests: `tests/installer_host/test_fill_sh.py` (fake 1TR tools), `test_fillgen.py`.
Hardware status: the clone, mount and write steps follow a 1TR probe that ran on the supported Mac; this script itself has not run on hardware.

## 1TR visit of an in-container stub

The kit (`fill.sh`, `ob1tr.sh`, `fill.list`, the reduced `BuildManifest.plist`, `stub-bundle.json`, `kit.md5`) is written by stage 1 to
`<stub System>/OpenBoot/1tr/` (`ob:write-1tr-kit`, `src/hooks.py`). The 1TR the power-hold boots belongs to the group that is the
default boot (the legacy group), not to the new group. Measured (ICPR): there the stub is `properly_paired=true` but
`os_paired_to_current=false`, and `bputil` still prints "one true recoveryOS". Visit 2 (the stub's own recoveryOS, picked as install media)
hung on its first lab run, so visit 1 now tries step 2 right there:

`sh /Volumes/OpenBoot/OpenBoot/1tr/ob1tr.sh` (or the copy on the carrier; it runs in place or hands over to the kit on the volume):

1. **F** `fill.sh` fills `Preboot/<stub>` and `Recovery/<stub>` (md5-verified, resumes by md5).
2. **B** `bless --setBoot --mount <stub System volume>` (Apple's tool asks for the user and password; the script never reads one), then
   the boot check. Skipped when `state.txt` already holds `bless=ok` and `boot-check=ok`.
3. **S** the unchanged `step2.sh` from the stub volume runs in this 1TR (`bputil -n -k`, `kmutil configure-boot`, the post-check). Its
   questions need the owner's Enter. `SystemVersion.plist` is put back first if an earlier visit had hidden it. A `reboot` shim is first on
   `PATH`, so the script gets control back after step2.sh's own "Press Enter to reboot".
   - exit 0: `step2=done` in `state.txt`, no install-media state, **no visit 2**.
   - anything else: `step2=refused` and `step2-rc=N` in `state.txt`; the policy (`bputil -j -d -v`, `bputil -d -v`), the whole step2.sh output
     (the exact bputil/kmutil error) and `OpenBoot/step2-result.txt` are written to `OpenBoot/1tr/step2-refusal.txt` on the stub volume and
     appended to `ob1tr-step2.log` next to the kit copy that was started, so the owner's carrier brings it back.
4. **M** (refusal only) the install-media state (`SystemVersion.plist` renamed away, `.IAPhysicalMedia` enabled): visit 2 stays possible
   (power-hold, pick the stub, Terminal, `step2.sh`).
5. **D** the default boot goes back to the legacy group: `bless --setBoot --mount <legacy System volume>` (found among the mounted volumes by
   group id; bless asks for the credentials again). `bless --setBoot --nextonly` is not used: no measurement in this repository shows that the
   1TR bless supports it. The stub has never booted and its recoveryOS can hang, so the default boot must not stay on it; the owner picks the
   stub in the startup options until it is proven. If D fails the script prints `DEFAULT BOOT NOT RESTORED`, the manual command and exits 6.

What the owner sees. Success: `STEP 2 DONE FROM THIS 1TR ... no visit 2 is needed`, then the default boot is the legacy group; type `reboot`
(the machine starts as before) and pick `OpenBoot` in the startup options to try the stub. Refusal: `STEP 2 REFUSED from this 1TR (rc N)`,
the saved log names, then the usual `VISIT 1 DONE` text with the visit 2 commands; bring `ob1tr-step2.log` back. A rerun is safe (F by md5, B
skipped, S tried again unless `step2=done`, M idempotent, D skipped when the legacy group is already the boot volume); after `step2=done`
the script refuses to run.

Unverified (no hardware run): whether `kmutil configure-boot` accepts a target that is not the booted group (that is exactly what a
refusal records); whether `step2.sh` finds the stub System volume under `/Volumes` in that 1TR (it looks there by volume group id, as it does
in the stub's own recoveryOS; the mount point `diskutil` reports is used by `ob1tr.sh` itself); `/System/Volumes/Preboot` does not resolve in
a 1TR (ICPR), which matters only if `kmutil` reads it by that absolute path.

Tests: `tests/installer_host/test_ob1tr.py` (fake `bless`, `diskutil`, `mount`, `bputil` and a fake `step2.sh` with a chosen exit code, with the
real `fill.sh`), `test_1tr_path_sandbox.py` (only the tools the 1TR is proven to have). Hardware status: not run on hardware.
