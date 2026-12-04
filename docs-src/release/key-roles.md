+++
title = "Release key roles"
summary = "The separate signing roles of the release chain and what each holds, signs and does when compromised."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Five separate roles. No private key lives in the repository, in CI secrets as files, or in tooling.

| Role | Holder | Signs | Rotation | If compromised |
|---|---|---|---|---|
| Offline root (Ed25519) | offline medium, two copies | SSH user certificates for release keys; pinned in the bootstrap as `cert-authority` | by shipping a new bootstrap with the new pin | publish a new bootstrap, raise `release_seq`, announce; old releases stop verifying once the pin is replaced |
| Release signing key | v1: maintainer FIDO2 `sk-ssh-ed25519` key with a root-issued certificate (principal `openboot-release`, short validity); later a CI key in KMS/HSM via OIDC on protected tags | `manifest.json` (sshsig, namespace `openboot-release`) | certificate expiry; reissue by the root | root stops reissuing; new certificate for a new key; `release_seq` raised |
| Driver / image CA | separate offline key | Windows driver packages and the CKS policy | per project policy | revoke through the signed policy and the next release |
| Secure Boot PK / KEK | separate offline keys | firmware volume databases (db, dbx updates) | per project policy | key exchange through the standard KEK update path |
| Stage-1 loader key (later) | separate key, not yet in use | the first-stage loader | not applicable yet | not applicable yet |

The maintainer's own development or "own keys" set is lab-only: it is never part of a public release, and release CI refuses inputs signed with it. Public releases use keys created in the [key ceremony](key-ceremony.md).

Manifest rules: `release_seq` is monotonic; a lower value is refused unless the user types `rollback`. `expires` is UTC and an
expired manifest is always refused. The bootstrap verifies the manifest, then every file by sha256 and size, before it unpacks
or runs anything.
