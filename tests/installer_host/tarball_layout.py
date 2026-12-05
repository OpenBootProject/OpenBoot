# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Runs from test_build_tarball.sh against an unpacked release tarball: the installer's modules are imported from the tarball's
own layout (src/ with slot/ and obfwextract/ beside it, as install.sh runs it), then a container-placement --dry-run preview on the
fake system is made with them. usage: tarball_layout.py <unpacked tarball dir>"""
import glob
import importlib
import os
import sys
import unittest

root = os.path.abspath(sys.argv[1])
here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(root, "src")
sys.path[:] = [src] + [p for p in sys.path if os.path.abspath(p or ".") not in (here,)]
mods = sorted(os.path.basename(p)[:-3] for p in glob.glob(os.path.join(src, "*.py")))
for m in mods:  # what main.py reaches, each from the tarball
    if m != "main":
        importlib.import_module(m)
importlib.import_module("main")
for m in ("gptmodel", "derive"):
    importlib.import_module(m)
sys.path.append(here)
for m in mods + ["gptmodel", "derive"]:
    f = os.path.abspath(sys.modules[m].__file__)
    if not f.startswith(root + os.sep):
        sys.exit("FAIL %s imported from %s, not from the tarball" % (m, f))
import test_placement_container as T  # noqa: E402  (its own path inserts come after: the modules above are already loaded)

for m in mods + ["gptmodel", "derive"]:
    if not os.path.abspath(sys.modules[m].__file__).startswith(root + os.sep):
        sys.exit("FAIL %s was replaced by a source tree module" % m)
T.MainFlow.DEV = ["--device", os.path.join(root, "devices", "t6050", "j716s.toml")]
suite = unittest.TestSuite([T.MainFlow("test_dry_run_shows_the_plan_and_writes_nothing")])
r = unittest.TextTestRunner(verbosity=1).run(suite)
sys.exit(0 if r.wasSuccessful() else 1)
