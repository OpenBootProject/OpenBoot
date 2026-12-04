# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Windows Setup kit: the files a user puts on a stick next to stock Windows Setup.

make(out_dir, release, sb=...) reads a release directory (manifest.json, the public obans package the manifest pins by
sha256 in "obans_pkg", and for the Secure Boot path a signed CKS policy) and writes

    OpenBoot/README.txt
    OpenBoot/drivers/obans/<package file>
    OpenBoot/cks/policy.cip            only when sb is true

The package is checked against the digest in the manifest before it is copied, and again from the copy. A kit never carries a
partitioning or BCD script: Setup installs into the partition stage 1 created.
"""
import hashlib
import json
import os
import shutil

POLICY_NAME = "cks-policy.cip"


class KitError(Exception):
    pass


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def load_manifest(release_dir):
    p = os.path.join(release_dir, "manifest.json")
    try:
        with open(p, "rb") as f:
            m = json.load(f)
    except (OSError, ValueError) as e:
        raise KitError("manifest.json unreadable: %s" % e)
    if not isinstance(m, dict) or m.get("schema") != 1:
        raise KitError("manifest.json: unknown schema")
    return m


def _package_entry(m):
    want = m.get("obans_pkg")
    if not isinstance(want, str) or len(want) != 64:
        raise KitError("manifest has no obans_pkg digest")
    for e in m.get("files", []):
        if e.get("sha256") == want:
            return e
    raise KitError("obans_pkg digest names no file in the manifest")


def readme(release, pkg_name, pkg_sha256, sb):
    lines = [
        "OpenBoot Windows Setup kit, release %s" % release,
        "",
        "1. Boot the Windows Setup stick. Choose the partition stage 1 created for Windows (type Basic Data); do not delete,",
        "   create or format any other partition. Setup must not need to change the partition table.",
        "2. When Setup asks for a storage driver, or after first boot, install drivers\\obans from this folder.",
        "   package file: drivers/obans/%s" % pkg_name,
        "   package sha256: %s" % pkg_sha256,
        "   Compare the sha256 with the one the installer printed before you continue.",
    ]
    if sb:
        lines += ["3. Secure Boot path: after first boot copy cks/policy.cip as the installer instructs, then turn Secure Boot on."]
    else:
        lines += ["3. This kit has no Secure Boot policy: keep Secure Boot off during Setup, then follow the Secure Boot page."]
    return "\n".join(lines) + "\n"


def make(out_dir, release, sb=False):
    """Write the kit under out_dir/OpenBoot. release is the release directory. Returns the kit root."""
    m = load_manifest(release)
    e = _package_entry(m)
    name = e["name"]
    src = os.path.join(release, name)
    if not os.path.isfile(src) or os.path.islink(src):
        raise KitError("package file %s missing from the release directory" % name)
    if _sha256(src) != e["sha256"]:
        raise KitError("package file %s does not match the manifest digest" % name)
    base = os.path.basename(name)
    pol = None
    if sb:
        pol = os.path.join(release, POLICY_NAME)
        if not os.path.isfile(pol):
            raise KitError("Secure Boot kit needs %s in the release directory" % POLICY_NAME)
    root = os.path.join(out_dir, "OpenBoot")
    if os.path.exists(root):
        raise KitError("%s already exists" % root)
    os.makedirs(os.path.join(root, "drivers", "obans"))
    dst = os.path.join(root, "drivers", "obans", base)
    shutil.copyfile(src, dst)
    if _sha256(dst) != e["sha256"]:
        raise KitError("copy of %s does not match the manifest digest" % base)
    if pol:
        os.makedirs(os.path.join(root, "cks"))
        shutil.copyfile(pol, os.path.join(root, "cks", "policy.cip"))
    with open(os.path.join(root, "README.txt"), "w") as f:
        f.write(readme(m.get("release", "?"), base, e["sha256"], sb))
    return root
