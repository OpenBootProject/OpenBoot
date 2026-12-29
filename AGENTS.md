# OpenBoot: instructions for AI coding tools

OpenBoot is a bootloader, a UEFI firmware and Windows 11 ARM64 drivers for
Apple silicon. This is low-level code: a wrong change can corrupt a disk or
leave a Mac needing a restore. Read this file before you change anything.
It applies to every tool and every contributor who uses one. The policy for
people is in `docs-src/contributing/ai-assisted.md`.

## Where the rules live

| File | What it holds |
|---|---|
| `RULES.md` | Repository rules: content, licensing, commits, tests. CI enforces the mechanical ones. |
| `CONTRIBUTING.md` | Getting started, pull requests, keys, documentation, the DCO text. |
| `docs-src/contributing/` | The same rules as documentation pages, and the AI-assisted contribution policy. |
| `docs-src/start/build.md` | Build recipe and options. |
| `docs-src/testing/host-tests.md` | Every host test suite and what it covers. |
| `docs-src/testing/hw-run-standard.md` | How a hardware run is made and judged. |
| `docs-src/facts/policy.md` | What counts as a hardware fact and how it is recorded. |
| `tools/docs/CONTRACT.md` | Format of a documentation page and the documentation gates. |

If this file and `RULES.md` disagree, `RULES.md` wins; report the conflict.

## Repository layout

| Path | Purpose |
|---|---|
| `openboot/` | Boot object: EL2 supervisor, UI, monitor, NVMe mediation. C, assembly, Rust. |
| `efi/` | UEFI application, filesystem and USB readers, their host tests (`efi/tests`). |
| `uefi/` | EDK II based firmware (`OpenBootPkg`); `uefi/edk2` is a submodule. |
| `shared/` | Code compiled both by OpenBoot (`openboot/` or `uefi/`) and by a Windows driver; see `shared/README.md`. |
| `win/` | The Windows graphics driver and a debug transport; the other drivers are in the openboot-windows-drivers repository. Test programs in `win/apps/`; see `win/README.md`. |
| `devices/` | Device descriptors, one TOML per SoC and board, the quirks table, and the per-board fixture directory `devices/<soc>/<board>/`. |
| `tests/` | Host tests, one directory per subsystem (`*_host`). |
| `tools/` | Build, imaging, hardware-run, debug-link and documentation tools. |
| `docs-src/` | Documentation sources; `tools/docs` builds them into HTML. |
| `docs/` | Engineering notes and provenance (`docs/upstream.md`). |

Read the nearest `README`, `Makefile` and the matching page under `docs-src/`
before you edit a directory. Where per-device code goes is in
`docs-src/developers/repo-layout.md`.

## Setup

Python 3.11 or newer, Clang/LLD with AArch64 support, `make`, Cargo. The
makefiles run `python3 -I`, so the Python packages must be in the first
`python3` on `PATH`:

```sh
python3 -m venv ~/venv-openboot
~/venv-openboot/bin/pip install cairosvg pillow fonttools pytest pyserial
export PATH=~/venv-openboot/bin:$PATH
rustup target add aarch64-unknown-none-softfloat
```

## Build

```sh
make -C openboot -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 build/openboot.bin
```

`MTFW_NONE=1` builds without the trackpad firmware, which is never in the
repository. The output is `openboot/build/openboot.bin`. The build runs its
own layout and no-write checks; a failing check is a failed build, not noise.

Needs an extra toolchain (do not claim it passed unless you ran it):

```sh
git submodule update --init uefi/edk2 && ./uefi/build.sh   # EDK II toolchain
```

The Windows code under `win/` builds on a Windows machine with the driver kit;
there is no host command for them here. Their pure logic is covered by the
`tests/*_host` directory of the same name.

## Host tests

Run the suites of the directories you changed. None of these needs hardware.

```sh
python3 -I tools/devgen/devgen.py --devices devices --check      # device descriptors
python3 -I -m unittest discover -s tools/devgen/tests -q
python3 -I -m unittest discover -s tools/adtsan/tests -q         # device-tree sanitiser
python3 -I tools/hygiene/layoutcheck.py                          # repository layout and SoC-name ratchet
make -C tests/dbg_host -j"$(nproc)" test                         # boot object logic, safety checks
python3 -m pytest -q tests/ui_host                               # boot menu and UI
python3 -m pytest -q tests/hwrun_host                            # hardware-run launcher
python3 -m pytest -q tests/oblink_host                           # debug link, host side
bash tests/install_host/run.sh                                   # 1TR install kit, release chain, firmware extractor
python3 efi/tests/test_xhci.py
python3 efi/tests/test_usb_msc.py
```

Notes:

- `make -C tests/dbg_host test` takes several minutes. Lines starting with
  `SKIP` name checks that need a finished image build or an optional tool;
  report them as skipped, not passed.
- `tests/ui_host` rebuilds shared libraries under `tests/ui_host/build`. Do
  not commit build outputs.
- Other `tests/<name>_host` directories have a `Makefile` (`make -C
  tests/<name>_host test`) or pytest files. Read the Makefile for the target
  name before you run it.
- The filesystem and boot-media tests in `efi/tests` need extra tools and,
  for one of them, a Windows ISO you supply. See `docs-src/start/build.md`.
- `tests/winetests` runs on the target machine only.

## Documentation

```sh
python3 -m venv .venv-docs
.venv-docs/bin/pip install --only-binary :all: --require-hashes -r tools/docs/requirements.txt
.venv-docs/bin/pip install pytest
.venv-docs/bin/python3 -I tools/docs/gen_ref.py --check
.venv-docs/bin/python3 -I tools/docs/build.py --src docs-src --out site
.venv-docs/bin/python3 -I tools/docs/gates.py --site site --facts-root .
.venv-docs/bin/python3 -m pytest -q tests/docs_host
```

A page needs front matter and an entry in `docs-src/nav.toml`. Some pages are
generated: change their inputs and run `gen_ref.py`, never edit the output.
`site/` is build output and is not committed.

## Engineering rules

1. **Evidence before memory.** A hardware fact (register, layout, sequence,
   constant) comes from observation of a device, with a note of how it was
   observed. Do not recall, guess or invent hardware values. If you cannot
   point to code, a descriptor, a capture or a specification, say "unknown".
2. **Hardware code runs on hardware first.** Write it minimal, with clear
   diagnostic lines; a person runs it on the machine; fix from what the
   machine shows. Regression tests come afterwards from captured behaviour.
3. **Test-first for safety rules and pure logic.** Write guards, bounds and
   window checks, partition-table and NVRAM policy, parsers, encoders and
   boot policy get host tests before or with the implementation.
4. **A host test is not a hardware result.** Never describe a green host
   suite, or a byte-exact replay of a capture, as "works on hardware". Mark
   hardware-facing changes that were not run on a machine as untested.
5. **Native first.** Hardware is handed to the operating system as it is and
   the project writes the driver. Emulate or add an EL2 shim only where the
   operating system has no model for the hardware; state the reason in the
   code and the design. Anything temporary (a held core, held memory, a shim)
   needs a stated way out.
6. **No persistent writes in test builds.** Images build no-write by default
   (`NVME_NO_WRITE=1`; the settings writer is off unless
   `OB_SETTINGS_WRITE=1`). Disk, partition table, NVRAM and other
   non-volatile state are written only by code paths designed, tested and
   reviewed for it.
7. **Never weaken a guard.** Do not remove, bypass, loosen or special-case
   the write guard, the no-write checks, the opcode allowlists, the layout
   checks, the thermal guard or a hardware-run refusal to make something
   pass. If a guard blocks a legitimate change, stop and ask.
8. **Small steps in boot-critical code.** One logical change, then build and
   test. New behaviour goes behind an opt-in switch, and the default output
   stays identical until a hardware run has confirmed the new path.
9. **React to events, do not sleep.** Never fix a race with a fixed delay, in
   firmware, drivers, tools or scripts. Wait for the real readiness signal,
   with a ceiling that is a failure bound.
10. **Check prior work first.** Search the code, `docs-src/` and `docs/`
    before you research or design. Read what the reference behaviour is
    before you tune a value by trial. After two refuted guesses about one
    symptom, stop guessing and make a field-by-field comparison.
11. **Parity with macOS is the bar.** The hardware works under macOS, so a
    failure under OpenBoot is a bug in OpenBoot, not a hardware limit.
12. **One supported machine, one experimental.** The MacBook Pro with M5 Pro is
    the supported device. The MacBook Pro with M5 Max has been run and is
    experimental: the GPU driver of this tree must not be installed on it.
    Other Macs enter through a descriptor in `devices/` and the analysis mode. Put per-device values in descriptors and tables,
    not in driver code, and do not claim support that was not run.
13. **No vendor material.** No vendor code, firmware, binaries, captured or
    vendor-compiled programs, or proprietary tables, in the tree or in a
    prompt. Firmware comes from the user's own machine at install time.
14. **Keys stay out.** No private keys, certificates of the project, tokens
    or passwords in the tree, in logs or in a prompt. For Secure Boot or
    driver signing work, use a development key set you generate yourself
    (see `CONTRIBUTING.md`).
15. **Keep the work narrow.** One focused change per pull request. Finish a
    stated list of items; do not widen the task. Prefer short sessions with a
    written summary over one long session that drifts.

## Never do

- Push to `main`, force-push, rewrite or delete published history, or skip
  hooks and CI checks.
- Commit, print or upload a key, certificate, token or password.
- Disable or bypass the write guard, or build a write-enabled image, unless
  the person you work for has said so in plain words for this task.
- Flash, install, sideload or change the boot configuration of a machine
  without an explicit go, for that step, from the person it belongs to.
- Run a hardware test, reboot a machine, or take the hardware lock unasked.
  One user drives a machine at a time. If the debug link is dead, stop and
  report: do not try another way to reset the machine.
- Write to a disk, a partition table or NVRAM of a real machine from a test
  or a script that was not designed for it.
- Paste vendor code or firmware, raw device-tree dumps, serial numbers,
  private paths, host names or network addresses into files, commits,
  issues or prompts. Sanitise dumps with `tools/adtsan` first.
- Add attribution trailers to commits (`Co-Authored-By:` for a tool,
  "Generated with" lines). The author is the person who signs off.
- Commit a tool's private workspace: session logs, plans, scratch and
  hand-off notes, tool configuration with local paths.
- Re-stamp the licence header of a file you did not write, or add a
  dependency without a compatible licence and a `NOTICE` entry.
- Delete or rewrite a failing test, or mark it expected-fail, to get a
  green run.

## Required habits

1. Read first: this file, `RULES.md`, the nearest `README` and the matching
   `docs-src/` page.
2. State the plan in a few lines before a change that touches boot, EL2,
   storage, signing or a guard, and wait for agreement.
3. Keep the diff small and inside the task. No drive-by refactors.
4. Run the host tests listed above for what you changed. Show the command
   and the last lines of its output before you say it passes.
5. When the specification, the code and the documentation are silent on how
   the hardware behaves, ask. Do not fill the gap with a plausible value.
6. New source files start with an SPDX header (`RULES.md`, "Licensing").
7. Collect the evidence (console log, monitor output) before a reset
   destroys it.

## How to report

End every task with a short report:

- What changed: files and the reason, in plain words.
- What was run: each command and its result. Separate "passed", "failed",
  "skipped" and "not run".
- Hardware status: "run on <machine>, result ..." or "not run on hardware".
- What you are unsure about, and every assumption you made.
- Anything you saw that looks wrong but is outside the task.

Report failures and partial work as they are. A report that hides a failed
check is worse than the failure.

## Commits and pull requests

- One logical change per commit; imperative subject line.
- The person who submits signs off (`git commit -s`). The sign-off certifies
  the Developer Certificate of Origin and is a human act: a tool never adds
  it on its own.
- The pull request says what was tested, on which hardware, and whether AI
  assistance was significant. See `docs-src/contributing/ai-assisted.md`.
