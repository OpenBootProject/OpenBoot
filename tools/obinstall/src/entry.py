# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The real wiring of stage 1: the `ob:partition` hook with the slot reader and the new install's ids.

`default_hooks(run, groups)` returns what main.py hands to stage1.run_partition: an Env whose
  read_gpt      is the raw read (dd on /dev/rdisk0, 4096-byte blocks),
  slots         reads the installed object of every OpenBoot volume group from its Preboot volume (read-only) and parses the slot,
  new_slot_ids  gives the prediction the identity the new install will be sealed with.

Every OpenBoot group (boot policy carries `coih`) must have a readable slot: a group whose object cannot be found, found twice,
or does not hold a valid slot makes the prediction impossible, and an impossible prediction refuses before any write.
The new install's VGID does not exist yet (macOS assigns it when the stub's volumes are created); the prediction binds the slot
to a placeholder, and the real VGID is sealed by the `ob:fill-slot` hook (hooks.py). The Apple ANS reports NGUID and EUI-64 as all zero, so the new
slot binds to neither (seal's `no_nguid` case).
"""
import glob as globmod
import os
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import accept  # noqa: E402
import stage1  # noqa: E402

PREBOOT = "/System/Volumes/Preboot"
KC_GLOB = "boot/*/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.*"


class EntryError(accept.Refused):
    pass


def installed_object(vgid, preboot=PREBOOT, glob=globmod.glob):
    """The one installed kernelcache.custom.<coih> file of a volume group, else EntryError."""
    pat = os.path.join(preboot, vgid.upper(), KC_GLOB)
    found = sorted(glob(pat))
    if len(found) != 1:
        raise EntryError("%d installed objects found for group %s (exactly one expected); cannot predict" % (len(found), vgid))
    return found[0]


def existing_slots(groups, preboot=PREBOOT, reader=accept.read_slot, glob=globmod.glob):
    out = []
    for g in groups:
        if not g.coih:
            continue
        slot = reader(installed_object(g.vgid, preboot, glob))
        if accept._guid(slot["vgid"]).upper() != g.vgid.upper():
            raise EntryError("the slot in group %s is bound to another volume group" % g.vgid)
        out.append((g.vgid, slot))
    return out


def new_slot_ids():
    return {"vgid": uuid.uuid4().bytes_le, "nguid": bytes(16), "eui64": bytes(8)}


def default_env(run, groups, disk="disk0", preboot=PREBOOT, reader=accept.read_slot, glob=globmod.glob):
    return stage1.Env(read_gpt=lambda: accept.read_gpt(run, disk),
                      slots=lambda: existing_slots(groups, preboot, reader, glob),
                      new_slot_ids=new_slot_ids, whole=disk)


def default_hooks(run, groups, disk="disk0", preboot=PREBOOT, ctx=None):
    """Every hook of stage 1. Without a hooks.Ctx only `ob:partition` exists and main refuses the other steps (exit 3)."""
    h = {"ob:partition": default_env(run, groups, disk, preboot)}
    if ctx is not None:
        h["ob:partition"].read_gpt = ctx.read_gpt  # one table reader for every step (tests: the fake disk's)
        import hooks
        h.update(hooks.make_hooks(ctx))
    return h
