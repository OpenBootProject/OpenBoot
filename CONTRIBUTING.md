# Contributing to OpenBoot

Thanks for helping. Read `RULES.md` first; it is short and the CI enforces part of it.

Contributions written with AI coding tools are welcome. Read `docs-src/contributing/ai-assisted.md` first: you must
understand, review and be able to explain every line, and test it. The tools read `AGENTS.md`.

## Getting started

1. Fork and clone the repository, then initialise the EDK2 submodule if you need the UEFI
   part: `git submodule update --init uefi/edk2` (nested submodules are not needed).
2. Build instructions are in `README.md` and the per-directory `README`/`Makefile` files.
   Apple firmware files are never distributed here; supply your own where a build asks
   for a firmware path.
3. Host tests: run the test targets in the directory you changed (for example
   `tests/`, `efi/tests/`) before opening a pull request.
   Prerequisite: the Makefiles run `python3 -I` (isolated mode ignores `~/.local`), so
   CairoSVG, Pillow, fonttools and pytest must be installed in the first `python3` on PATH:

       python3 -m venv ~/venv-openboot && ~/venv-openboot/bin/pip install cairosvg pillow fonttools pytest
       export PATH=~/venv-openboot/bin:$PATH


## Pull requests

- Keep them focused; describe what changed, how you tested it and on which hardware.
- Every commit carries a `Signed-off-by:` line (`git commit -s`).
- Say when AI assistance was significant. Do not add attribution trailers for a tool to commits. Do not paste vendor
  code, firmware, keys or raw device dumps into a prompt.
- Maintainers may close low-effort generated pull requests without a detailed review.
- Do not include private paths, addresses, credentials or firmware dumps in code, logs,
  screenshots or commit messages.
- By contributing you agree that your work is released under the licence of the files you
  touch (GPL-2.0-or-later unless the file says otherwise).

## Keys and certificates

The project's signing keys are not in the repository and are not shared with contributors. If your work needs Secure Boot
or driver signing, generate your own development set (`uefi/OpenBootPkg/Tools/make_dev_secure_boot_certs.sh`, then
`OB_SECUREBOOT_CERT_DIR`; see `docs/secure-boot-certs.md`) and keep the private keys out of git. Release images and
drivers will be built and signed only by the project's GitHub Actions on protected tags (those workflows are not written yet).

`./scratch/` named in scripts and notes is the local, untracked work directory for bulk inputs and build outputs; it is not
part of the repository.

## Documentation

The documentation is HTML built from `docs-src/` (start at `docs-src/index.md`; the build commands are in the README under "Documentation"). A page
needs the front matter described in `tools/docs/CONTRACT.md`, goes into `docs-src/nav.toml`, and may contain a hex constant
only if it occurs in the code, a device descriptor or `docs-src/m5/hardware-results.md`. Run `python3 -I tools/docs/gates.py --site site --facts-root .` on the built site before sending a change.
The documentation tests (`tests/docs_host`) need `pytest` in the documentation virtual environment (`.venv-docs/bin/pip install pytest`); run them with `.venv-docs/bin/python -m pytest tests/docs_host`.

## Community

Questions and chat: [Discord](https://discord.gg/UFf2WC3HTv). Report security problems privately as described in [SECURITY.md](SECURITY.md). Everyone taking part follows the [Code of Conduct](CODE_OF_CONDUCT.md). Do not share firmware, keys or other vendor files there or in issues and pull requests.

## Developer Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I have the right to submit
    it under the open source licence indicated in the file; or
(b) The contribution is based upon previous work that, to the best of my knowledge, is
    covered under an appropriate open source licence and I have the right under that
    licence to submit that work with modifications, whether created in whole or in part by
    me, under the same open source licence (unless I am permitted to submit under a
    different licence), as indicated in the file; or
(c) The contribution was provided directly to me by some other person who certified (a),
    (b) or (c) and I have not modified it; and
(d) I understand and agree that this project and the contribution are public and that a
    record of the contribution (including all personal information I submit with it,
    including my sign-off) is maintained indefinitely and may be redistributed consistent
    with this project or the open source licence(s) involved.
