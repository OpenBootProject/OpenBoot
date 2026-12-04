# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Secure Boot key-set guard of `update` (installer review 2, H4).

An object or firmware volume with another key set (db) than the one installed makes a Windows that was enrolled against the old
set stop booting: re-enrolment, the Code Integrity policy and the armed latch are all tied to it. The guard compares the key-set
id sealed in seal.json (`secureboot_keyset`) with the new object's, and lets the update continue only when they are equal or the
user types the consent word. An unknown id on either side counts as a difference.
"""
CONSENT = "change-keyset"

IMPACT = """The Secure Boot key set changes: installed %s, new %s (unknown means the id could not be read).
What this means for Windows:
  - Windows enrolled against the installed set may no longer boot with the new one; Secure Boot keys have to be re-enrolled.
  - The Code Integrity policy (CKS) signed for the old set is not trusted by the new one; drivers need the policy for the new set.
  - If the Secure Boot latch is armed, Windows will not start until both are redone.
Type %s to continue, anything else stops with nothing changed."""


def guard(installed, new, ask, out):
    """True when the update may continue."""
    if installed and new and installed == new:
        return True
    out(IMPACT % (installed or "unknown", new or "unknown", CONSENT))
    try:
        typed = ask("Type %s: " % CONSENT).strip()
    except EOFError:
        typed = ""
    if typed != CONSENT:
        out("not confirmed, nothing changed")
        return False
    return True
