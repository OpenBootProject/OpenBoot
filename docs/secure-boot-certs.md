# Secure Boot certificates for the firmware build

The firmware compiles the public Secure Boot trust set (PK, KEK, db, dbx) into the FD. This tree ships
**no project certificates and no keys**. `SecureBootCerts.inc` is generated at build time from public
certificates that you pass in:

    export OB_SECUREBOOT_CERT_DIR=/path/to/certs      # pk.cer, kek.cer, db.cer (DER or PEM, public part only)
    uefi/build.sh                                      # runs uefi/OpenBootPkg/Tools/gen_secure_boot_certs.py first

An optional `cks.cer` (the code-integrity policy signer) is checked for well-formedness but not compiled in.
If the directory or a file is missing the build stops with an explanation. There is no fallback to a
built-in or random key. A file that contains a private key is refused.

The Microsoft KEK/db certificates and the Microsoft dbx hashes are public data kept in
`uefi/OpenBootPkg/Tools/secure_boot_ms_trust.json`; their provenance (Microsoft's published Secure Boot objects, source,
checksums, licence) is in `NOTICE`.

## Project keys and releases

The project's own Secure Boot and driver-signing keys and certificates are never shipped in this repository, and
contributors do not receive them. Production firmware images and drivers will be built and signed only in the project's GitHub
Actions workflows, from protected tags (these release workflows do not exist yet); the production keys are held outside the repository by the maintainer. Anyone who
needs a Secure Boot or driver-signing set generates a personal one (next section); a development set does not make an image
trusted by anyone else's machine.

## Development

    uefi/OpenBootPkg/Tools/make_dev_secure_boot_certs.sh [dir]
    export OB_SECUREBOOT_CERT_DIR=<the directory it prints>

The helper creates a development PK/KEK/db set **once** (default `~/.config/openboot/secureboot-dev`,
mode 0700, override with `OB_SECUREBOOT_DEV_DIR`) and never regenerates or overwrites an existing set:
a new set would break the trust chain of every image and machine that already trusts the old one.
Keep the `*.key` files private and out of git. Development keys are meant for your own test machines.

## Tests

`uefi/test.sh` generates the include from the same `OB_SECUREBOOT_CERT_DIR` before the Secure Boot host
tests and fails with the same message when it is not set.
