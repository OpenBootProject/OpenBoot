#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Runs every host-only installer test.
set -u
here=$(cd "$(dirname "$0")" && pwd)
rc=0
for t in test_install_kc_1tr.sh test_kit_install.sh test_step2.sh test_release_chain.sh test_bootstrap.sh test_capture_readonly.sh test_h3_flip.sh test_build_tarball.sh test_ceremony.sh test_sign_requires_rebuild.sh test_gates.sh test_c9_gate.sh test_live_adopt.sh test_install_sh_source.sh; do
    out=$(bash "$here/$t" 2>&1) || rc=1
    echo "$out" | tail -1
done
out=$(python3 -I -B -m unittest discover -s "$here" 2>&1) || rc=1
echo "$out" | tail -3
exit $rc
