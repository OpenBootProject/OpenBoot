<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->

# Offline signing of the public driver package and the CKS policy (owner step, per release)

Run on the offline machine of the key ceremony, with the driver CA key from `mksb.sh`. Nothing here runs on a networked
machine or in CI.

1. Copy in from the CI artefacts: the unsigned `obans` driver package, the unsigned code-integrity (CKS) policy source and
   `release-inputs.lock`. Check each sha256 against the lock and against your local rebuild before signing.
2. Sign the driver package catalog and binaries with the driver CA key (Windows `signtool` on a Windows build machine that is
   itself offline, or `osslsigncode`; the choice is recorded in the release notes).
3. Sign the CKS policy as a PKCS#7 version 1 structure (`signtool sign /p7` or the project's `sign-policy-pkcs7v1.py`); an
   `openssl cms` signature is a version 3 structure that Windows code integrity rejects.
4. Compute sha256 of the signed package and policy, and the SHA-256 fingerprint of the signing certificate. Put both into
   `tools/release/release-inputs.lock` (a networked commit, public data only).
5. Copy the signed files and the public certificates to the transfer medium. No `*.key`, no passphrase, no root copy.

The release workflow refuses a package whose digest or signer fingerprint differs from the lock, and refuses anything signed
by the lab key set.
