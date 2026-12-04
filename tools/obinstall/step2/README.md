<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# 1TR step 2

`step2.sh.in` is the template of the script the user (or the stub's `Finish Installation.app`) runs in the stub's
recoveryOS. `src/step2gen.py` fills in the baked values (volume group id, object digests, rollback object) and returns the
files for `Finish Installation.app` (the stub builder writes them) plus the objects for `<System volume>/OpenBoot/`.
Digests: `md5 -q` always, `openssl dgst -sha256` as well when recoveryOS has it. Tests: `tests/installer_host/test_step2.sh`.

Remount and policy: the script runs `mount -u -w` on the stub System volume right after it finds it and refuses if that fails; nothing
is written before it (results stay in `/tmp` until then). The generator bakes the policy: `-n` for a plain install, `-n -k` for an
adopt install (`--adopt`), which has no typed `retry-with-kexts` branch. Pairing and "one true recoveryOS" are read from
`bputil -j -d -v`, with the text form as the fallback. Test knobs (`OB_VOLROOT`, `OB_NO_OPENSSL`, `OB_KCDIR_GLOB`, `OB_REBOOT`) are
honoured only when the script was generated with `--test-knobs`.
