# Repository rules

These rules apply to every change, from every contributor. The hygiene workflow
(`.github/workflows/hygiene.yml`) enforces the mechanical ones on each pull request.

## Content

- Everything in the tree must be reproducible from the repository and public sources.
  No private data: no home-directory paths, host names, LAN addresses, account names,
  e-mail addresses (other than project addresses), tokens, private keys or project certificates.
  Public third-party trust data (Microsoft's Secure Boot certificates and dbx hashes) is the one
  exception; it is shipped with its provenance in `NOTICE`.
- No vendor firmware, vendor binaries, captured or vendor-compiled instruction data (shader or kernel
  programs, state-loader programs, captured memory images) or proprietary tables. Hardware behaviour is
  documented from observation of devices you own; say how it was observed. Facts observed on hardware
  (register offsets, command-word and descriptor layouts, field encodings, constants) are fine. Code that
  needs such data builds against a stub header and reports "vendor data not supplied".
- AI-assisted contributions are welcome; the policy is in `docs-src/contributing/ai-assisted.md` and the
  instructions the tools read are in `AGENTS.md`. What stays out of the tree: a tool's private workspace
  (session logs, plans, scratch and hand-off notes, tool settings with local paths), and attribution trailers for a
  tool in commit messages (`Co-Authored-By:` for a tool, "Generated with" lines). Write the document or message as
  the author who stands behind it.
- Large generated or binary artefacts (more than 2 MB, or `.efi`, `.o`, `.whl`, images of
  disks) do not belong in the tree. The generated boot-logo payload
  (`uefi/OpenBootPkg/Drivers/OpenBootBootLogoDxe/BootLogoData.c`, 2.9 MB) is the one size exemption.

## Licensing

- Every source file (C, headers, assembly, Rust, Python, shell, linker scripts, makefiles)
  starts with an SPDX header:

      SPDX-License-Identifier: GPL-2.0-or-later
      SPDX-FileCopyrightText: <year> <name>

- Files derived from other projects keep their original licence tag and copyright lines.
  EDK2-derived files stay `BSD-2-Clause-Patent`. Never re-stamp a file you did not write.
- New third-party code needs a compatible licence, an entry in `NOTICE` and the licence
  text in `LICENSES/`.

## Commits

- Sign off every commit (`git commit -s`), certifying the Developer Certificate of Origin
  (see `CONTRIBUTING.md`).
- The sign-off is made by a person who has read and tested the change and takes responsibility for it, including
  the parts a tool wrote. Say in the pull request when AI assistance was significant.
- One logical change per commit; the subject line states what changes, in the imperative.

## Hardware and tests

- A change that touches hardware and was not run on hardware says so in the pull request ("not tested on hardware").
- Code that drives hardware is validated on the hardware; record what was run and the
  result in the pull request.
- Pure-logic code (parsers, encoders, checkers, transforms) comes with host tests, written
  before or together with the implementation.
