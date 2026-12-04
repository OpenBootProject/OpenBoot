# Site configuration of the hardware-run tools

`tools/hw-run`, `tools/hwlock`, `tools/hwwatch`, `tools/kdbridge`, `tools/oblink`, `tools/hwvdmd.py` and
`tools/target-boot.sh` contain no machine-specific values. Everything that depends on your lab comes from
environment variables, ssh aliases or a config file.

## Config file

`hw-run` reads `KEY=VALUE` lines from `$HWRUN_CONFIG`, else `~/.config/openboot/hwrun.env` (a variable already
set in the environment wins). The file is also valid shell: `set -a; . ~/.config/openboot/hwrun.env; set +a`
exports it for the shell scripts (`tools/hw-run/*.sh`, `tools/hwwatch`, `tools/kdbridge`). Sample:

    # ~/.config/openboot/hwrun.env
    OB_REPO=/path/to/your/checkout        # default: the checkout the tool lives in
    OB_M1=m1                              # ssh destination of the macOS control host (alias in ~/.ssh/config)
    OB_M5WIN_HOST=targethost                  # ssh destination or address of the Windows installed on the target
    HWRUN_DIR=/path/to/run-state          # run directories and caches (default: $OB_REPO/.hwrun)
    HWRUN_LOCK=/path/to/dut-hw.lock        # the one hardware lock (default: $OB_REPO/.hwrun/dut-hw.lock)
    M1N1_DIR=/path/to/m1n1                # m1n1 checkout on the control host (proxyclient)
    MACVDMTOOL=/path/to/macvdmtool        # on the control host
    OBHID_LOAD_CMD=/path/to/load.cmd      # only the *-test.sh plans
    RPI_HOST=carrier                      # file-carrier host alias, if you use one
    KD_BRIDGE_HOST=192.0.2.10             # address of this host as seen by the debugger VM (tools/kdbridge)

## ssh aliases the tools expect

| Alias | Meaning |
|---|---|
| `m1` (or `OB_M1`) | macOS control host with the debug USB cable: runs `oblinkd` (and `macvdmtool` where a VDM reboot is used) |
| `targethost` | the Windows installed on the target machine (OpenSSH); `hw-run wait-ssh --host` takes any destination |
| `build-vm` | a Windows build VM with the WDK, used by `tools/kdbridge` |
| `carrier` | optional file-carrier host |

## Not configuration, never published

Vendor firmware images, their hashes (the `SAFE_FDS` allow-list of known-good firmware builds is yours to fill in
`hw-run`'s site section), signing material and machine identifiers stay out of this repository. The tools never
write to a disk unless you pass the explicit `--*-ok` flags documented in `docs/hw-runs-standard.md`.

## Firmware allow-list (SAFE_FDS)

`hw-run` refuses to launch a firmware whose sha256 is not on a list of builds known not to boot the internal
disk from a generic boot option (`--fd-ok "<reason>"` overrides once, recorded). The list is yours:

    # ~/.config/openboot/safe-fds.txt   (HWRUN_SAFE_FDS=~/.config/openboot/safe-fds.txt)
    <sha256-of-your-firmware-build>  OPENBOOT.teststick.fd

`HWRUN_DEFAULT_FD` names the firmware used when `--fd` is not given. No firmware hash of any vendor image is
part of this repository.

## Building the release-profile image

`tools/build_release_image.sh` (OB_PROFILE=release) needs a build environment with cairosvg, pillow and fonttools (`OB_BUILD_VENV=<venv dir>`, recipe in AGENTS.md). No disk constants are compiled in: the window is derived from the install slot alone. The image is built from a scratch copy of the committed HEAD.

## The installed Windows' ESP

`hw-run` carries no ESP GUID. It learns it from the image's `boot: internal esp=<GUID> part=<n>` console line (the ESP found inside the install slot's window) or, with `--shadow-slot`, from an ESP-type `gpt: part` line inside the slot's area. `HWRUN_ESP_PREFIX` (the first hex digits of the GUID) is an optional extra hint. While no ESP is known, a boot device with a GPT hard-drive node that is not behind a USB node counts as the internal disk and the run aborts (fail closed).
