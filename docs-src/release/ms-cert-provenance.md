+++
title = "Microsoft certificate provenance"
summary = "Which Microsoft Secure Boot certificates and revocation hashes the firmware trusts, where each one comes from, and how to check it."
status = "draft"
facts_source = "spec"
last_verified = "not verified"
+++

The firmware's Secure Boot database has two parts: the project's own certificates, created in the
[key ceremony](key-ceremony.md), and a small set of public Microsoft certificates that stock Windows media need. This page
records where the Microsoft part comes from. Only public certificates and hashes are included; no Microsoft private key,
binary or driver is.

## Source

All Microsoft objects come from Microsoft's published Secure Boot objects repository
(<https://github.com/microsoft/secureboot_objects>, BSD-2-Clause-Patent, Copyright Microsoft Corporation), checked against
repository commit `81b51ff1a4bcbba9f61464df6c2d9413b86f687d` on 2026-12-03. The same four certificates also ship in edk2
(`OvmfPkg/EnrollDefaultKeys/AuthData.c`). The data is kept in `uefi/OpenBootPkg/Tools/secure_boot_ms_trust.json`; the
licence text is in `LICENSES/` and the attribution in `NOTICE`.

| Item | Database | SHA-256 of the DER file |
|---|---|---|
| Microsoft Corporation KEK CA 2011 | KEK | `a1117f516a32cefcba3f2d1ace10a87972fd6bbe8fe0d0b996e09e65d802a503` |
| Microsoft Corporation KEK 2K CA 2023 | KEK | `3cd3f0309edae228767a976dd40d9f4affc4fbd5218f2e8cc3c9dd97e8ac6f9d` |
| Microsoft Windows Production PCA 2011 | db | `e8e95f0733a55e8bad7be0a1413ee23c51fcea64b3c8fa6a786935fddcc71961` |
| Windows UEFI CA 2023 | db | `076f1fea90ac29155ebf77c17682f75f1fdd1be196da302dc8461e350a9ae330` |

The dbx part is a 22-hash subset of SHA-256 image hashes. Each hash is listed in `PreSignedObjects/DBX/dbx_info_msft_latest.json`
of the same repository.

## Why these four

Microsoft's guidance (support article KB5132953, published 2026-10-22) says the 2011 production signing certificate expired on
2026-10-19 and is no longer used for signing. Current install media carries boot binaries signed with the 2011 and with the
2023 certificate; update media default to 2023, and later major releases use 2023 only. An in-place Setup installs the 2023 boot
manager only when the firmware database trusts the 2023 certificate. So the database keeps both the 2011 production certificate
and the 2023 certificate until the boot manager chain of a current ARM64 install image has been inspected. That inspection is
not done: which certificate signs the boot manager of current ARM64 media is unverified.

The third-party UEFI certificate is not included. It is added only when a shown need exists, with its own entry in this table.

## How to check

1. Fetch the four files from the repository at the commit above and compute `sha256sum` on each; the digests must equal the
   table.
2. Run the host test of the trust data generator (`uefi/test.sh`); it fails if a certificate in the JSON does not decode or the
   dbx list is malformed.
3. Compare the dbx hashes against `dbx_info_msft_latest.json` at the commit above.

A tool that fetches the files and writes a lock file with these digests, so that a build refuses a missing or changed
certificate, is planned and not written yet.

## What this page does not claim

- That Microsoft's repository is still at this commit: updating the set is a reviewed change that edits this table.
- That a Mac with this database boots every Windows medium: that depends on the boot manager signature of the medium.
