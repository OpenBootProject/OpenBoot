# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Screen texts and the typed confirmation of stage 1. Nothing here runs a command."""

FORENSIC = ("This backup is forensic only. Real recovery of the internal disk is a DFU revive (keeps data) "
            "or restore (erases it).")


def show_plan(out, actions, partition_lines=(), verdict_lines=()):
    for ac in actions:
        out("stage %d%s: %s" % (ac.stage, " (writes)" if ac.writes else "", " ".join(ac.cmd)))
    for ln in partition_lines:
        out(ln)
    for ln in verdict_lines:
        out(ln)
    out(FORENSIC)


def confirm_install(ask, out):
    """True only for the exact word `install`."""
    if ask('Type "install" to continue: ').strip() != "install":
        out("not confirmed, nothing changed")
        return False
    return True


NO_BACKUP_WORD = "I HAVE NO BACKUP"
NO_BACKUP_TEXT = """!!! --no-backup !!!
The installer will NOT record the disk's partition table, boot policies and settings before it writes.
If something goes wrong there is nothing to compare with, and the only recovery of the internal disk is a DFU revive or restore
(a restore erases the Mac). Time Machine or your own copy is the only thing that protects your data."""


def confirm_no_backup(ask, out):
    """True only for the exact words `I HAVE NO BACKUP`."""
    out(NO_BACKUP_TEXT)
    if ask('Type "%s" to skip the installer\'s own backup: ' % NO_BACKUP_WORD).strip() != NO_BACKUP_WORD:
        out("not confirmed, nothing changed")
        return False
    return True
