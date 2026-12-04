<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# 1TR step 2

`step2.sh.in` is the template of the script the user (or the stub's `Finish Installation.app`) runs in the stub's
recoveryOS. `src/step2gen.py` fills in the baked values (volume group id, object digests, rollback object) and returns the
files for `Finish Installation.app` (the stub builder writes them) plus the objects for `<System volume>/OpenBoot/`.
Digests: `md5 -q` always, `openssl dgst -sha256` as well when recoveryOS has it. Tests: `tests/installer_host/test_step2.sh`.
