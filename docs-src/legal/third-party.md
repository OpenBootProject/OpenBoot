+++
title = "Legal and licences"
summary = "Licences of code and documentation, third-party works, trademarks and how OpenBoot is attributed."
facts_source = "own-code"
status = "draft"
last_verified = "n/a"
+++

This page summarises how the repository is licensed. The files
`LICENSE`, `NOTICE`, `AUTHORS`, `THIRD_PARTY.md` and the directory
`LICENSES/` in the repository root are authoritative; where this page
and a file header differ, the file header governs.

## Code

OpenBoot is licensed under the GNU General Public License, version 2 or,
at your option, any later version (SPDX identifier `GPL-2.0-or-later`),
unless a file states otherwise. Every source file starts with an SPDX
licence tag and a copyright line, and the tag in the file governs.

Copyright of the project's own code is held by Sasha Kot, the author and
maintainer, and by each contributor for their contributions.

## Documentation

These pages are licensed CC-BY-4.0. The licence requires attribution when
the text or tables are reused: credit Sasha Kot and OpenBoot contributors.
Code snippets inside the documentation remain GPL-2.0-or-later.

## Files with a different licence

Some directories and files carry another licence. The main groups are:

| Group | Licence |
|---|---|
| Files taken from the Asahi Linux m1n1 project, unmodified or modified only slightly | MIT, with the Asahi notice |
| m1n1-derived files that were substantially modified or extended | GPL-2.0-or-later, keeping the Asahi copyright line and a note about the MIT origin |
| EDK II and files in `uefi/OpenBootPkg` derived from it | BSD-2-Clause-Patent |
| libfdt, including the m1n1 device tree files built on it | GPL-2.0-or-later or BSD-2-Clause |
| GPU structures under `openboot/rust/src/gpu` | GPL-2.0-only or MIT |
| GPU compiler and texture layout code that follows Mesa | MIT |
| Bundled fonts | SIL Open Font License 1.1 |
| One patch of the Wine d3d11 tests | LGPL-2.1-or-later |

This is a summary. The complete list, with copyright holders, is in
`NOTICE`, and the files of `uefi/OpenBootPkg` that derive from EDK II are
mapped to their originals in `THIRD_PARTY.md`.

## What is not included

- No Apple code, firmware or binaries are included.
- No Microsoft binaries or driver samples are included. The only
  Microsoft-copyrighted material is a few MIT-licensed files and public
  Secure Boot trust data, all listed in `NOTICE`.
- No whole captured or vendor-compiled program, shader library or capture
  file is shipped, and the vendor's shader compiler, which was used as a
  reference oracle, is not distributed. See "Provenance of hardware
  knowledge" below.
- Firmware that a device needs, such as the trackpad firmware, is never
  shipped; a build takes it from the machine's own installation, or the
  feature is left out.

## Provenance of hardware knowledge

Interface and instruction-set facts used by this project were derived from
observation of the hardware, from captured driver behaviour and, in part, by
comparing against the output of the vendor's own shader compiler, run on the
maintainer's machine as a reference oracle. The harness for that comparison,
`tools/agxoracle`, is part of this tree; the vendor compiler itself is not
distributed. Some facts were also derived by static analysis (disassembly and decompilation) of vendor binaries, and by
running individual vendor functions, for example an instruction-immediate encoder, in an emulator on the maintainer's machine
to learn what they compute. The outputs of those analyses (decompiler listings, disassembly, emulator traces) are not shipped;
only the derived facts are. No vendor code, firmware or binaries are included, and no captured or vendor-compiled instruction data (shader or kernel programs, state-loader programs, captured memory images) is shipped. Facts observed on the hardware are included as facts: register offsets, command-word and descriptor layouts, field encodings and constants. The places that need vendor-compiled or captured data are built against stub files and report "vendor data not supplied"; the list is in win/gpu/agxkmd/README.md. Contributors supply their own data or regenerate it with their own tooling. The host tests whose reference values are such data are compiled out or skip with a message, and the suites that include held-back headers build only when those headers are supplied. What does stay are short instruction encodings produced by the project's own assembler and emitters, the addk and mulk kernels assembled from the project's own listings, hardware-reported tag payloads, descriptor states observed on the hardware, and DXIL/DXBC containers compiled from the project's own HLSL. The rules
for facts on these pages are in the [Hardware facts policy](../facts/policy.md).

## Microsoft Secure Boot trust data

`uefi/OpenBootPkg/Tools/secure_boot_ms_trust.json` holds public data taken from
Microsoft's published Secure Boot objects
(<https://github.com/microsoft/secureboot_objects>, licence BSD-2-Clause-Patent,
Copyright Microsoft Corporation), checked against repository commit
`81b51ff1a4bcbba9f61464df6c2d9413b86f687d` on 2026-12-03:

| Item | SHA-256 of the DER | Source file in that repository |
|---|---|---|
| Microsoft Corporation KEK CA 2011 | `a1117f516a32cefcba3f2d1ace10a87972fd6bbe8fe0d0b996e09e65d802a503` | `PreSignedObjects/KEK/Certificates/MicCorKEKCA2011_2011-06-24.der` |
| Microsoft Corporation KEK 2K CA 2023 | `3cd3f0309edae228767a976dd40d9f4affc4fbd5218f2e8cc3c9dd97e8ac6f9d` | `PreSignedObjects/KEK/Certificates/microsoft corporation kek 2k ca 2023.der` |
| Microsoft Windows Production PCA 2011 | `e8e95f0733a55e8bad7be0a1413ee23c51fcea64b3c8fa6a786935fddcc71961` | `PreSignedObjects/DB/Certificates/MicWinProPCA2011_2011-10-19.der` |
| Windows UEFI CA 2023 | `076f1fea90ac29155ebf77c17682f75f1fdd1be196da302dc8461e350a9ae330` | `PreSignedObjects/DB/Certificates/windows uefi ca 2023.der` |

The dbx list in the file has 22 SHA-256 image hashes; each of them is listed in
`PreSignedObjects/DBX/dbx_info_msft_latest.json` of the same repository. Only
public certificates and hashes are included, no keys. The file carries that
repository's licence, BSD-2-Clause-Patent. The same four certificates are also
part of edk2 (`OvmfPkg/EnrollDefaultKeys/AuthData.c`).

## Keys and certificates

The project's own Secure Boot and driver-signing keys and certificates are never
shipped in the repository, and contributors do not receive them. A developer
generates a personal development set when one is needed (see the
[Secure Boot](../drivers/secure-boot.md) page). Public releases are built by the
[release workflow](../release/release-workflow.md) from protected tags and signed offline with keys created in the
[key ceremony](../release/key-ceremony.md); those keys are held outside the repository by the maintainer, and the maintainer's own
development key set is never part of a public release. The workflow has not run yet.

## Installer: what it downloads and what it ships

- The installer never ships Apple firmware or software. Firmware the machine needs is taken at install time from the user's
  own macOS, or, by design, from the Apple restore image that the installer downloads from Apple's servers onto the user's machine; the
  download is made by the user's computer, not by the project, and the data stays on that computer. This design is not yet
  confirmed as the final one.
- The release tarball bundles the pinned Python runtime from python.org (Python Software Foundation licence, version 2). The
  pin and the sha256 are in `tools/obinstall/python.lock`; the licence text travels with the runtime.
- The installer follows the approach of the Asahi Linux installer (MIT, Asahi Linux Contributors). A file taken from it keeps
  its notice and is listed in `NOTICE`.
- The Microsoft certificates in the firmware's trust database and their provenance are listed in
  [Microsoft certificate provenance](../release/ms-cert-provenance.md). Windows Setup itself is Microsoft's and is run by the
  user from the user's own installation medium; it is not distributed.

## Binary distributions

A binary distribution of the firmware image links EDK II code. It must
reproduce the EDK II copyright notices and licence text, as the
BSD-2-Clause-Patent licence requires. The texts are in `THIRD_PARTY/` and
`LICENSES/`.

## Trademarks

Apple, macOS, MacBook Pro, Apple silicon, M1, M5, M5 Pro, Windows, Direct3D and Microsoft are trademarks
of their respective holders. OpenBoot is independent and is not affiliated with or
endorsed by them.

## Attribution

OpenBoot was created by Sasha Kot, who started it in November 2026. Work derived from other projects keeps the credit of
their authors: the Asahi Linux Contributors for m1n1, and the other holders
named in `AUTHORS` and `NOTICE`. The GPL requires copyright notices to be
kept in every copy and derived file, and CC-BY-4.0 requires credit when
the documentation is reused.

## Reporting a licence problem

If you find a file whose origin or tag looks wrong, open an issue in the
project's repository with the path and the reason.
