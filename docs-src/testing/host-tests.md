+++
title = "Host tests"
summary = "The test suites that run on a development machine without hardware, what each covers, and the rule for hardware-facing code."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

OpenBoot has host tests that need no board. They cover pure logic and
the tools around the firmware; they run on a Linux or macOS development
machine. They do not replace a hardware run: see
[the hardware gate rule](#the-hardware-gate-rule).

Python 3.11 or newer is assumed throughout (the device generator and the
documentation builder use `tomllib`).

## The suites

| Suite | Directory | Run with | What it covers |
|---|---|---|---|
| Debug core and firmware logic | `tests/dbg_host` | `make -C tests/dbg_host test` (no trackpad firmware and no extra flags needed; see below) | C code of OpenBoot compiled for the host with a C compiler (`clang`) and run against fake memory and fake devices: the hold decision, the OBLink engine, the monitor, USB controller logic, boot policy, the NVRAM settings and their writer, EL2 stage-2 and interrupt logic, the NVMe mediator, CPU performance logic and more. Also shell checks (`check_*.sh`) that guard build rules. |
| Hardware-run launcher | `tests/hwrun_host` | `python3 -m pytest -q tests/hwrun_host` | `tools/hw-run`: the event matcher, the screen classifier, the safety refusals, firmware identification, the chain's state machine replayed against recorded console and monitor output. No hardware, no network. |
| OBLink host side | `tests/oblink_host` | `python3 -m pytest -q tests/oblink_host` | The frame codec and decoder, the link, handshake, monitor round trips and image push with resume, against a simulated device on a pseudo-terminal. The link tests need `pyserial` and are skipped where it is not installed. |
| Device descriptors | `tools/devgen/tests` and a check | `python3 -I tools/devgen/devgen.py --devices devices --check` and `python3 -I -m unittest discover -s tools/devgen/tests -q` | The generator that turns `devices/<soc>/<board>.toml` into the compiled-in table: validation, limits, the generated output. The first command validates every descriptor in the tree. |
| ADT sanitiser | `tools/adtsan/tests` and a check | `python3 -I -m unittest discover -s tools/adtsan/tests -q` | The allowlist-based sanitiser for device-tree dumps. `tests/dbg_host/check_adtsan.sh` also checks that every device-tree fixture committed under `tests/dbg_host/fixtures` passes the allowlist. |
| Device fixtures | `tests/dbg_host/check_device_fixtures.sh` | `bash tests/dbg_host/check_device_fixtures.sh` | Every `devices/<soc>/<board>/` fixture directory has its descriptor, its `adt.bin` analysed by the host analyser equals the committed `analysis.txt`, and every supported descriptor has a fixture directory. Run without arguments it also proves that it can fail. |
| Guard depth | `tests/dbg_host/check_guard_depth.sh` | `bash tests/dbg_host/check_guard_depth.sh` | The source and object guards scan `openboot/src/soc/<soc>/` and `openboot/src/dbg/soc/<soc>/`: a violation planted there must fail each guard. |
| Repository layout | `tools/hygiene/layoutcheck.py` | `python3 -I tools/hygiene/layoutcheck.py` | The allowlists of `win/` entries and `openboot/src` sub-directories, and the ratchet on SoC names in common code (see [Repository layout](../developers/repo-layout.md)). |
| Build identity | `tools/repro/identity.sh` | `tools/repro/identity.sh build <ref> <outdir>`, then `compare <refdir> <newdir>` and `coverage <baseref> <ref> <outdir>` | Proves that a move or refactor leaves the image outputs byte-identical; CI runs it for commits whose subject starts with `layout:`. |
| Install kit and release chain | `tests/install_host` | `bash tests/install_host/run.sh` | The 1TR install kit generator and its scripts, the release ceremony and signing chain, the firmware extractor on synthetic input, the release-workflow static checks and the install-slot model, all against fake tools and synthetic fixtures. |
| Documentation | `tests/docs_host` | `python3 -m pytest -q tests/docs_host` | The documentation builder and its gates: output is deterministic, bad pages are rejected, the page sets agree. It needs the pinned dependencies of `tools/docs/requirements.txt` and `pytest`, which the pin file does not contain. |

| Wi-Fi driver | `tests/obwlan_host` | `tests/obwlan_host/run.sh` | The driver's logic, and the whole driver in a simulation: a simulated firmware, access points, Windows and clock, with fixed scenarios and random runs. It needs the Python package `cryptography`. |
| Thunderbolt | `tests/tb_host` | `tests/tb_host/run.sh` | The Thunderbolt service, the connection manager, replug and eject handling, and the drivers' pure logic. |
| Device tables | `uefi/tests` | `uefi/test.sh` | The UEFI firmware's own logic and the ACPI tables, including battery, charger and lid. Its last checks need a finished firmware build. |

Other directories under `tests/` hold the host tests of individual
drivers and tools.

## The debug-core suite in more detail

`tests/dbg_host/Makefile` builds one test binary per group from
`test_<group>.c` plus a shared runner. A group is listed in the `GROUPS`
variable; `make test` builds every group, runs each, then runs every
`check_*.sh` and the script tests.

The suite needs no firmware file. If the trackpad firmware plist (`MTFW_PLIST`)
is not present, the Makefile sets `MTFW_NONE=1` for the images the checks
build, and the checks that need a finished firmware build or a real firmware
blob report `SKIP` instead of failing. Checks that look at a finished
firmware build, such as the `librust.a` rebuild check, are skipped on a tree
where `openboot.bin` has not been built. `clang` is required; `gdb-multiarch`
and `lldb` are optional.

Groups that relate to the topics of these pages:

| Group | Covers |
|---|---|
| `hold`, `hold_ondemand` | The [hold verdict](../boot/overview.md#the-hold-window): no plug, the connect window edges, the plain-USB handshake rule, which verdicts start the debug core. |
| `oblink` | The OBLink engine against the protocol: the check value of the CRC, the HELLO reply, the receiver splitting frames any way, damaged and oversized frames, the 500 ms partial-frame timeout, console sanitising, the monitor bridge, push with resume, refusals and unknown types. |
| `oblink_usb` | The glue between the USB gadget and the engine. |
| `boot_policy`, `boot_fail`, `ob_settings`, `ob_settings_write`, `ob_menu` | The [menu and settings](../boot/menu-and-settings.md): the policy decision, the failure counter, parsing of `ob-*` variables and the writer's rules. |
| `devlayout`, `devtable`, `devident`, `devtopo`, `oblayout` | The device table and layout logic that descriptors feed. |
| `smctelem`, `power`, `floor_lease` | Reading the battery, charger, lid and temperatures, the monitor's `power` line, and the time limit on the GPU clock floor. |
| `dcpflip_irq`, `dcpx_replug` | The display code against a model of the display coprocessor: frames driven by its interrupt, and a cable that is pulled and put back. |
| `mon_readonly` | The debug monitor of an installed image (`OB_MON_WRITES=0`) refuses writes. |
| `wlan_fnrst` | The reset of the Wi-Fi function, step by step. |
| `obslot`, `fwpin`, `mtfw_src` | The measured install slot (versions 1 and 2, the pinned firmware and its ESP), the firmware pin check, and where the trackpad firmware comes from. `check_wlan_toctou.sh` and `check_wlanpt_source.sh` hold the firmware loader's ordering and lookup rules; `check_mtfw.sh` the release build's missing trackpad blob. |

The shell checks guard properties that a unit test cannot, for example
that a file never names a flash opcode other than the read ones, that a
no-write image links no write path, that built images keep their
layout, and that fixtures contain only allowlisted device-tree
properties.

## The hardware gate rule

Host tests prove logic. They do not prove that code works on the machine.
The project's policy for code that touches hardware is:

- Hardware code runs on hardware first. A register sequence or a bring-up
  path is first tried on the board, in a [hardware run](hw-run-standard.md),
  and the result is observed.
- Tests follow from what the board did: a capture of the real behaviour
  becomes a fixture or a replay, and the host test guards it from then on.
  There is no required red-first ritual for such code.
- Test-first is expected for safety rules and for pure logic: the hold
  decision, framing and CRC, the NVRAM settings writer's rules, the
  no-write proofs, parsers that read untrusted data.
- A hardware gate that has not been run is said so in the documentation of
  the feature; a green host suite is never described as a hardware result.

## Not verified

- Counts of tests change as the code does and are not stated here.
- Which suites run in the public CI is not stated here; the commands above
  were run on a development machine, not taken from a CI configuration.
