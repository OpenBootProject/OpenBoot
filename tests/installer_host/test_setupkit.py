# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import hashlib
import json
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))
import setupkit  # noqa: E402

PKG = b"synthetic obans package"


class T(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.TemporaryDirectory()
        self.addCleanup(self.d.cleanup)
        self.rel = os.path.join(self.d.name, "rel")
        self.out = os.path.join(self.d.name, "out")
        os.makedirs(self.rel)
        os.makedirs(self.out)

    def release(self, pkg=PKG, digest=None, policy=True):
        with open(os.path.join(self.rel, "obans-pkg.zip"), "wb") as f:
            f.write(pkg)
        sha = digest or hashlib.sha256(PKG).hexdigest()
        m = {"schema": 1, "release": "v0.0.0-test", "obans_pkg": sha,
             "files": [{"name": "obans-pkg.zip", "sha256": sha, "md5": "0" * 32, "size": len(pkg)}]}
        with open(os.path.join(self.rel, "manifest.json"), "w") as f:
            json.dump(m, f)
        if policy:
            with open(os.path.join(self.rel, setupkit.POLICY_NAME), "wb") as f:
                f.write(b"policy")
        return sha

    def test_kit_has_package_hash_from_manifest(self):
        sha = self.release()
        root = setupkit.make(self.out, self.rel, sb=False)
        self.assertEqual(open(os.path.join(root, "drivers", "obans", "obans-pkg.zip"), "rb").read(), PKG)
        self.assertIn(sha, open(os.path.join(root, "README.txt")).read())

    def test_kit_without_policy_when_sb_off(self):
        self.release(policy=True)
        root = setupkit.make(self.out, self.rel, sb=False)
        self.assertFalse(os.path.exists(os.path.join(root, "cks")))

    def test_kit_with_policy_when_sb_on(self):
        self.release()
        root = setupkit.make(self.out, self.rel, sb=True)
        self.assertEqual(open(os.path.join(root, "cks", "policy.cip"), "rb").read(), b"policy")

    def test_sb_without_policy_refused(self):
        self.release(policy=False)
        with self.assertRaises(setupkit.KitError):
            setupkit.make(self.out, self.rel, sb=True)

    def test_package_not_matching_manifest_refused(self):
        self.release(pkg=b"tampered", digest=hashlib.sha256(PKG).hexdigest())
        with self.assertRaises(setupkit.KitError):
            setupkit.make(self.out, self.rel)
        self.assertFalse(os.path.exists(os.path.join(self.out, "OpenBoot")))

    def test_existing_kit_not_overwritten(self):
        self.release()
        setupkit.make(self.out, self.rel)
        with self.assertRaises(setupkit.KitError):
            setupkit.make(self.out, self.rel)


if __name__ == "__main__":
    unittest.main()
