# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The EL2 sender and the FD's validator must agree on every handoff record's size and version (G4b review F1, 2026-12-05):
an object whose EL2 sends the 104-byte WLAN record v2 cannot start an FD that validates the 72-byte v1 record."""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "uefi" / "OpenBootPkg" / "Tools"))
import handoff_abi  # noqa: E402

HEADER = ROOT / "uefi/OpenBootPkg/Include/OpenBootHandoff.h"
VALIDATE = ROOT / "uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c"
SENDER = ROOT / "openboot/src/edk2_handoff.c"


def test_wlan_record_numbers_are_the_sender_and_validator_numbers():
    t = handoff_abi.table(handoff_abi.read_header(HEADER))
    # written out on purpose: a new record version forces an edit here and a rebuild of the FD (tools: handoff_abi.py check)
    assert t["WLAN"] == {"size": 104, "version": 2}
    assert t["HANDOFF"]["size"] == 320 and len(t) >= 12


def test_sender_and_validator_use_the_header_sizes_never_literals():
    header = HEADER.read_text()
    validate, sender = VALIDATE.read_text(), SENDER.read_text()
    assert '#include <OpenBootHandoff.h>' in validate or "OpenBootHandoffLib.h" in validate
    # every WLAN-like record: the validator's Expected is sizeof(<type>), the sender fills Header.Size from sizeof(extension)
    assert re.search(r"case OPENBOOT_EXT_WLAN:.*?Expected = sizeof \(OPENBOOT_WLAN_EXTENSION\);", validate, re.S)
    assert not re.search(r"Expected\s*=\s*\d+\s*;", validate.split("case OPENBOOT_EXT_WLAN:")[1].split("break;")[0])
    produce = sender.split("static bool produce_wlan")[1].split("\n}\n")[0]
    assert "extension.Header.Size = sizeof(extension);" in produce
    assert "extension.Version = OPENBOOT_WLAN_VERSION;" in produce
    assert not re.search(r"Header\.Size\s*=\s*\d", produce) and not re.search(r"\.Version\s*=\s*\d", produce)
    assert "OPENBOOT_WLAN_VERSION      2U" in header or re.search(r"OPENBOOT_WLAN_VERSION\s+2U", header)


def _fd(tmp_path, abi):
    fd = tmp_path / "OPENBOOT.fd"
    fd.write_bytes(b"\0")
    manifest = {"format": "x"}
    if abi is not None:
        manifest["ext_abi"] = abi
    (tmp_path / "OpenBootHandoff.json").write_text(json.dumps(manifest))
    return fd


def test_check_accepts_only_the_same_abi(tmp_path):
    want = handoff_abi.table(handoff_abi.read_header(HEADER))
    assert handoff_abi.check(_fd(tmp_path, want), HEADER) is None
    old = json.loads(json.dumps(want))
    old["WLAN"] = {"size": 72, "version": 1}  # the FD of 2026-12-03 (visrun)
    err = handoff_abi.check(_fd(tmp_path, old), HEADER)
    assert err and "WLAN" in err and "72" in err
    assert "no ext_abi" in handoff_abi.check(_fd(tmp_path, None), HEADER)
    assert "missing" in handoff_abi.check(tmp_path / "nofd" / "OPENBOOT.fd", HEADER)
    short = {k: v for k, v in want.items() if k != "WLAN"}
    assert handoff_abi.check(_fd(tmp_path, short), HEADER)


def test_finalize_firmware_stamps_the_table():
    s = (ROOT / "uefi/OpenBootPkg/Tools/FinalizeFirmware.py").read_text()
    assert '"ext_abi": handoff_abi.table(' in s
    b = (ROOT / "openboot/tools/tso-kc/build-native.sh").read_text()
    assert "handoff_abi.py" in b and b.index("handoff_abi.py") < b.index('step "5/12')
