#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Static checks of the release workflow (installer plan 6.3): trigger, environment, permissions, pinning, order of checks."""
import os
import re
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
WF = os.path.join(ROOT, ".github", "workflows")


def read(*p):
    with open(os.path.join(ROOT, *p)) as f:
        return f.read()


def jobs(text):
    """Split the text of a workflow into {job name: block text}; the jobs: section is two-space indented."""
    head, _, body = text.partition("\njobs:\n")
    out = {}
    cur = None
    for ln in body.split("\n"):
        m = re.match(r"^  ([a-z][a-z0-9_-]*):\s*$", ln)
        if m:
            cur = m.group(1)
            out[cur] = []
        elif cur is not None:
            out[cur].append(ln)
    return head, {k: "\n".join(v) for k, v in out.items()}


class ReleaseWorkflow(unittest.TestCase):
    def setUp(self):
        self.text = read(".github", "workflows", "release.yml")
        self.head, self.jobs = jobs(self.text)

    def test_only_tag_trigger(self):
        on = self.head.split("\non:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("tags: ['v*']", on)
        for bad in ("pull_request", "pull_request_target", "workflow_dispatch", "branches", "schedule", "workflow_run"):
            self.assertNotIn(bad, on)

    def test_no_pull_request_anywhere_in_release_jobs(self):
        for line in self.text.splitlines():
            if not line.lstrip().startswith("#"):
                self.assertNotIn("pull_request", line)

    def test_top_level_permissions_empty_and_jobs_minimal(self):
        self.assertRegex(self.head, r"(?m)^permissions: \{\}$")
        for name, b in self.jobs.items():
            m = re.search(r"permissions:\n((?:      \S.*\n)+)", b + "\n")
            self.assertIsNotNone(m, name)
            perms = dict(x.strip().split(": ") for x in m.group(1).strip().split("\n"))
            self.assertEqual(perms.get("contents"), "read" if name == "build" else "write", name)
            for k in perms:
                self.assertEqual(k, "contents", "%s: only the contents permission" % name)

    def test_every_job_gated_on_tag(self):
        self.assertEqual(set(self.jobs), {"build", "manifest", "publish"})
        for name, b in self.jobs.items():
            self.assertIn("if: startsWith(github.ref, 'refs/tags/v')", b, name)

    def test_environment_release_on_signing_and_publishing_jobs(self):
        self.assertIn("environment: release", self.jobs["manifest"])
        self.assertIn("environment: release", self.jobs["publish"])

    def test_no_secrets_other_than_the_token(self):
        for m in re.findall(r"secrets\.([A-Za-z0-9_]+)", self.text):
            self.fail("release workflow uses secret %s" % m)

    def test_actions_pinned_by_sha_in_every_workflow(self):
        n = 0
        for fn in sorted(os.listdir(WF)):
            for ln in read(".github", "workflows", fn).splitlines():
                m = re.match(r"\s*-?\s*uses:\s*(\S+)", ln)
                if m:
                    n += 1
                    self.assertRegex(m.group(1), r"^[\w./-]+@[0-9a-f]{40}$", "%s: %s" % (fn, ln.strip()))
        self.assertGreater(n, 4)

    def test_container_by_digest(self):
        self.assertRegex(self.jobs["build"], r"container: [\w./-]+@sha256:[0-9a-f]{64}")

    def test_checks_present_and_ordered(self):
        b = self.jobs["build"]
        order = ["ci-build.sh", "installer_host/run.sh", "check_release_marker.sh", "check_nvme_slotgate.sh", "check_mtfw.sh",
                 "scan_no_firmware.py", "repro.sh", "upload-artifact"]
        pos = [b.find(x) for x in order]
        self.assertNotIn(-1, pos, dict(zip(order, pos)))
        self.assertEqual(pos, sorted(pos))
        self.assertLess(self.text.find("check_inputs.py"), self.text.find("mkmanifest.py"))
        self.assertLess(self.text.find("mkmanifest.py"), self.text.find("verify.sh"))
        self.assertLess(self.text.find("verify.sh"), self.text.find("gh release upload"))

    def test_publish_rehashes_the_artefact_against_the_signed_manifest(self):
        p = self.jobs["publish"]
        self.assertIn("check_manifest_files.py", p)
        self.assertLess(p.find("verify.sh"), p.find("check_manifest_files.py"))
        self.assertLess(p.find("check_manifest_files.py"), p.find("gh release upload"))

    def test_build_has_no_hold(self):
        ci = open(os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "tools", "release", "ci-build.sh")).read()
        self.assertIn("OB_HOLD=0", ci)
        self.assertNotIn("OB_LAB_HOLD", ci)

    def test_publish_job_verifies_before_upload_and_signs_nothing(self):
        p = self.jobs["publish"]
        self.assertLess(p.find("verify.sh"), p.find("gh release upload"))
        self.assertNotIn("sign.sh", self.text.replace("verify.sh", ""))

    def test_release_profile_and_public_cert_set(self):
        s = read("tools", "release", "ci-build.sh")
        self.assertIn("OB_PROFILE=release", s)
        self.assertIn("OB_SECUREBOOT_CERT_DIR:?", s)
        self.assertNotIn("OB_PROFILE=gate", s)

    def test_lock_unset_until_ceremony(self):
        lock = read("tools", "release", "release-inputs.lock")
        rows = [ln.split() for ln in lock.splitlines() if ln.strip() and not ln.startswith("#")]
        self.assertEqual({r[0] for r in rows}, {"obans_pkg", "cks_policy"})
        for r in rows:
            self.assertEqual(len(r), 3)
            self.assertTrue(all(v == "UNSET" or re.fullmatch(r"[0-9a-f]{64}", v) for v in r[1:]))

    def test_bootstrap_body_is_one_function_called_last(self):
        lines = [ln for ln in read("tools", "obinstall", "bootstrap.sh").splitlines() if ln.strip()]
        self.assertEqual(lines[-1], 'main "$@"')
        self.assertEqual(lines[-2], "}")
        self.assertTrue(any(ln == "main() {" for ln in lines))
        # nothing executable between the function end and the call, and no top-level exec before main
        self.assertFalse(any(re.match(r"^exec\b", ln) for ln in lines))


if __name__ == "__main__":
    unittest.main()
