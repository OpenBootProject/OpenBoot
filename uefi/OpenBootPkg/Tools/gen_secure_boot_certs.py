#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate SecureBootCerts.inc for OpenBootSecureBootDxe from PUBLIC certificates.

The tree ships no project certificates. The build takes them as an input directory:

  OB_SECUREBOOT_CERT_DIR=<dir>   with pk.cer, kek.cer, db.cer (DER or PEM, public part only)
                                 (optional cks.cer: the code-integrity policy signer; it is not
                                 compiled into the firmware, the script only checks that it parses)

  gen_secure_boot_certs.py [--cert-dir DIR] [--output FILE]

Production releases pass the project's public certificates from the signing pipeline. Contributors
create a stable development set once with make_dev_secure_boot_certs.sh and pass that directory;
the set is never regenerated per build (a new set would break the trust chain of every image
already enrolled with the old one). A missing directory or file is an error: there is no silent
fallback.

Output: a C include with the four compiled-in EFI_SIGNATURE_LIST blobs (PK, KEK, db, dbx) plus a
provenance comment with SHA-256 fingerprints. The Microsoft certificates and the dbx payload are
public data kept in secure_boot_ms_trust.json next to this script.
"""
import argparse
import hashlib
import json
import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
DEFAULT_OUT = HERE.parent / "Drivers" / "OpenBootSecureBootDxe" / "SecureBootCerts.inc"
MS_TRUST = HERE / "secure_boot_ms_trust.json"

EFI_CERT_X509_GUID = "a5c059a1-94e4-4aa7-87b5-ab155c2bf072"
SHA256_LIST_GUID = "c1c41626-504c-4092-aca9-41f936934328"
# One canonical owner GUID for entries OpenBoot compiles in.
OWNER_GUID = "afb2a43c2aab449b920a28cb661081a6"  # gOpenBootPkgTokenSpaceGuid, bytes raw


def guid_bytes_le(hexstr: str) -> bytes:
    b = bytes.fromhex(hexstr.replace("-", ""))
    # EFI GUID wire form: Data1/Data2/Data3 little-endian
    return (b[0:4][::-1] + b[4:6][::-1] + b[6:8][::-1] + b[8:16])


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def cert_der(path: pathlib.Path) -> bytes:
    if not path.is_file():
        sys.exit(f"gen_secure_boot_certs: missing {path}")
    data = path.read_bytes()
    if b"-----BEGIN" in data[:64]:
        if b"PRIVATE KEY" in data:
            sys.exit(f"gen_secure_boot_certs: {path} contains a private key; pass the public certificate only")
        data = subprocess.run(["openssl", "x509", "-in", str(path), "-outform", "DER"],
                              check=True, capture_output=True).stdout
    if len(data) < 64 or data[0] != 0x30:
        sys.exit(f"gen_secure_boot_certs: {path} is not a DER or PEM X.509 certificate")
    return data


def x509_siglist(entries: list[tuple[str, bytes]]) -> bytes:
    # One EFI_SIGNATURE_LIST per certificate: a list carries a single
    # SignatureSize, and X.509 DER sizes differ between certificates.
    out = b""
    for owner_hex, der in entries:
        owner = guid_bytes_le(owner_hex)
        body = owner + der
        list_size = 16 + 12 + len(body)
        out += (guid_bytes_le(EFI_CERT_X509_GUID) + list_size.to_bytes(4, "little") +
                (0).to_bytes(4, "little") + (16 + len(der)).to_bytes(4, "little") + body)
    return out


def check_dbx(payload: bytes) -> None:
    # Same walk as ObSbSigListValidate: the blob must be whole EFI_SIGNATURE_LISTs.
    off = 0
    entries = 0
    while off < len(payload):
        if len(payload) - off < 28:
            sys.exit("dbx payload: truncated list header")
        list_type = payload[off:off + 16]
        list_size = int.from_bytes(payload[off + 16:off + 20], "little")
        hdr_size = int.from_bytes(payload[off + 20:off + 24], "little")
        sig_size = int.from_bytes(payload[off + 24:off + 28], "little")
        if list_size < 28 or list_size > len(payload) - off or sig_size < 16:
            sys.exit(f"dbx payload: malformed list at {off}")
        if (list_size - 28 - hdr_size) % sig_size:
            sys.exit(f"dbx payload: entry size mismatch at {off}")
        if list_type != guid_bytes_le(SHA256_LIST_GUID):
            sys.exit(f"dbx payload: unexpected signature type at {off}")
        entries += (list_size - 28 - hdr_size) // sig_size
        off += list_size
    print(f"dbx payload: {entries} SHA-256 entries, {len(payload)} bytes, ok")


def array(name: str, data: bytes) -> str:
    lines = [f"STATIC CONST UINT8  {name}[] = {{"]
    for off in range(0, len(data), 12):
        chunk = ", ".join(f"0x{b:02X}" for b in data[off:off + 12])
        lines.append(f"  {chunk},")
    lines.append("};")
    lines.append(f"STATIC CONST UINTN  {name}Size = sizeof ({name});")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cert-dir", type=pathlib.Path,
                    default=pathlib.Path(os.environ["OB_SECUREBOOT_CERT_DIR"]) if os.environ.get("OB_SECUREBOOT_CERT_DIR") else None)
    ap.add_argument("--output", type=pathlib.Path, default=DEFAULT_OUT)
    args = ap.parse_args()
    if args.cert_dir is None or not args.cert_dir.is_dir():
        sys.exit("gen_secure_boot_certs: OB_SECUREBOOT_CERT_DIR (or --cert-dir) must name a directory with pk.cer, kek.cer, db.cer.\n"
                 "  Release builds: the project's public certificates from the signing pipeline.\n"
                 "  Development: run uefi/OpenBootPkg/Tools/make_dev_secure_boot_certs.sh once and pass the directory it prints.\n"
                 "  See docs/secure-boot-certs.md.")

    ms = json.loads(MS_TRUST.read_text())
    ms_kek = [bytes.fromhex(x) for x in ms["kek_microsoft"]]
    ms_db = [bytes.fromhex(x) for x in ms["db_microsoft"]]
    dbx = bytes.fromhex(ms["dbx"])
    check_dbx(dbx)

    pk = cert_der(args.cert_dir / "pk.cer")
    kek = cert_der(args.cert_dir / "kek.cer")
    db = cert_der(args.cert_dir / "db.cer")
    cks = args.cert_dir / "cks.cer"
    if cks.exists():
        cert_der(cks)

    blobs = {
        "mOpenBootPkSigList": x509_siglist([(OWNER_GUID, pk)]),
        "mOpenBootKekSigList": x509_siglist([(OWNER_GUID, kek)] + [(OWNER_GUID, k) for k in ms_kek]),
        "mOpenBootDbSigList": x509_siglist([(OWNER_GUID, d) for d in ms_db] + [(OWNER_GUID, db)]),
        "mOpenBootDbxSigList": dbx,
    }

    header = ["/* AUTO-GENERATED by uefi/OpenBootPkg/Tools/gen_secure_boot_certs.py - do not edit, do not commit.",
              " * Public trust blobs compiled into the FD.",
              " * PK: exactly one X.509 (the project PK, from OB_SECUREBOOT_CERT_DIR/pk.cer).",
              " * KEK: project KEK + Microsoft Corporation KEK CA 2011 + Microsoft Corporation KEK 2K CA 2023.",
              " * db: Microsoft Windows Production PCA 2011 + Windows UEFI CA 2023 + project UEFI-image CA.",
              " * dbx: verified payload of the Microsoft dbx update (EFI_SIGNATURE_LIST, SHA-256 entries).",
              " * No private key, signature or signed artifact is involved: enrollment uses the",
              " * setup-mode write path with an empty PKCS#7 AUTHINFO2 wrapper (SecureBootLogic.c).",
              " * Provenance (SHA-256):"]
    for n, d in blobs.items():
        header.append(f" *   {n}: {len(d)} bytes, sha256 {sha256(d)}")
    for n, d in (("pk.cer", pk), ("kek.cer", kek), ("db.cer", db)):
        header.append(f" *   {n} (DER): sha256 {sha256(d)}")
    header.append(" */")

    out = "\n".join(header) + "\n\n" + "\n\n".join(array(k, v) for k, v in blobs.items()) + "\n"
    args.output.write_text(out)
    print(f"wrote {args.output} ({len(out)} bytes)")
    for k, v in blobs.items():
        print(f"  {k}: {len(v)} bytes sha256 {sha256(v)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
