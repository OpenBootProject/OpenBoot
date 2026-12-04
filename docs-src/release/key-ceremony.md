+++
title = "Release key ceremony"
summary = "How the project's offline root, release key and Secure Boot and driver-signing keys are created, and how each public release is signed offline."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

This page is a draft of the procedure the maintainer follows to create the project's release trust anchors. It describes steps
that have not been run yet; no command here has been exercised on the real keys. The roles and what each key signs are in
[Release key roles](key-roles.md).

## Rules

- The ceremony runs on a machine that is offline: no network interface up, not inside a git working tree, with removable
  media for the output. The helper scripts (planned in `tools/release/ceremony/`) refuse to run otherwise.
- Private keys are created on the offline machine and never leave it. Only public halves are copied out and committed (for
  example to `keys-public/`). No private key, passphrase or token goes into the repository, CI secrets as files, logs or chat.
- The maintainer's own development or "own keys" set is a separate set. It is never used for a public release, and CI refuses
  inputs signed with it.

## 1. Offline root

Create an Ed25519 root key with a passphrase and make two encrypted copies on separate media held only by the maintainer:

```sh
ssh-keygen -t ed25519 -a 100 -C "openboot-release-root" -f root
```

The public half of `root` is pinned in the bootstrap as the `cert-authority` key. Record its fingerprint (`ssh-keygen -l -f root.pub`)
in the release notes and the README.

## 2. Release key and its certificate

The release key type is decided by an open item: a FIDO2 `sk-ssh-ed25519` key if stock macOS verifies `sk-` signatures with
`ssh-keygen -Y verify`, otherwise a plain Ed25519 key. Create it, then certify it with the root for 90 days and the principal
`openboot-release`:

```sh
ssh-keygen -t ed25519-sk -O resident -f release        # or: ssh-keygen -t ed25519 -f release
ssh-keygen -s root -I openboot-release-<yyyymmdd> -n openboot-release -V +90d release.pub
```

`tools/release/sign.sh` refuses a key without a user certificate that carries the principal `openboot-release`.

## 3. Secure Boot and driver CA keys

New keys, separate from the root and from each other: the Secure Boot PK, KEK and db, and the driver / image CA that signs the
Windows driver packages and the code-integrity policy. Generate them on the offline machine, for example:

```sh
openssl req -x509 -newkey rsa:3072 -sha256 -days 3650 -subj "/CN=<project> PK"  -keyout pk.key  -outform DER -out pk.cer
openssl req -x509 -newkey rsa:3072 -sha256 -days 3650 -subj "/CN=<project> KEK" -keyout kek.key -outform DER -out kek.cer
openssl req -x509 -newkey rsa:3072 -sha256 -days 3650 -subj "/CN=<project> db"  -keyout db.key  -outform DER -out db.cer
```

Protect each `*.key` file with a passphrase (`-nodes` is not used) and keep them with the root copies. Only `pk.cer`, `kek.cer`,
`db.cer` and the driver CA certificate are exported; they feed `OB_SECUREBOOT_CERT_DIR` for public firmware builds
(see `docs/secure-boot-certs.md`).

## 4. Signing a release offline

For each release the maintainer, on the offline machine:

1. Verifies the sha256 of every input listed in the release inputs lock against the CI build output and the local rebuild.
2. Signs the public boot-object package and the code-integrity policy with the Secure Boot / driver keys.
3. Writes the release manifest and signs it with `tools/release/sign.sh <release-key> manifest.json`.
4. Copies the signed files and the public keys to removable media; nothing private is on that media.

`tools/release/verify.sh` and the installer bootstrap verify the manifest against the pinned root before anything is unpacked.

## Rotation and compromise

See [Release key roles](key-roles.md). A release key certificate expires after 90 days and is reissued by the root; a compromised
root means a new bootstrap with a new pin and a raised `release_seq`.

## Open items

- Release key type (FIDO2 or plain Ed25519): depends on the macOS verification check.
- The ceremony helper scripts and their test are not written yet.
- Nobody has run this ceremony; fingerprints are not published.
