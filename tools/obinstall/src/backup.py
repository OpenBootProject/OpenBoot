# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Verified forensic backup of the disk's metadata before stage 1 writes anything (Task 4.3).

take(dir, run, groups, ...) writes into a new private directory (default ~/OpenBoot-install-<UTC>/, mode 0700, created
exclusively):
  diskutil-list.plist, diskutil-apfs-list.plist, diskutil-info-disk0.plist
  gpt-head.bin   dd if=/dev/rdisk0 bs=4096 count=6          (PMBR, header, array)
  gpt-tail.bin   dd if=/dev/rdisk0 bs=4096 skip=<nsze-5> count=5   (backup array, backup header)
  nvram.txt      nvram -p
  bputil-<vgid>.txt  bputil -d -v <vgid> per volume group
  objects.txt    md5 of every installed boot object (md5 -q) per group
Every file is read back from disk and its sha256 compared with the bytes taken (`backup-verify ok|FAILED`), and the raw GPT is
read a second time and must be identical. A mismatch stops the install before any write. It is a forensic record, not a
restore path: see ui.FORENSIC.
"""
import hashlib
import os
import plistlib
import time

import entry
import osenum


class BackupError(Exception):
    pass


def default_dir(home=None, now=None):
    home = home or os.path.expanduser("~")
    return os.path.join(home, "OpenBoot-install-%s" % time.strftime("%Y%m%dT%H%M%SZ", time.gmtime(now)))


def _must(run, argv, what):
    r = run(argv, capture_output=True)
    if r.returncode != 0:
        raise BackupError("%s failed" % what)
    return r.stdout


def _raw_gpt(run, disk, nsze, bs=4096):
    head = _must(run, ["dd", "if=/dev/r%s" % disk, "bs=%d" % bs, "count=6"], "raw GPT head read")
    tail = _must(run, ["dd", "if=/dev/r%s" % disk, "bs=%d" % bs, "skip=%d" % (nsze - 5), "count=5"], "raw GPT tail read")
    if len(head) != 6 * bs or len(tail) != 5 * bs:
        raise BackupError("raw GPT read returned %d and %d bytes" % (len(head), len(tail)))
    return head, tail


def take(dirpath, run, groups, disk="disk0", preboot=entry.PREBOOT, glob=None, out=print):
    """Returns {"dir": path, "files": {name: sha256}, "verified": True}. Raises BackupError."""
    info = _must(run, ["diskutil", "info", "-plist", disk], "diskutil info")
    d = plistlib.loads(info)
    bs, size = d.get("DeviceBlockSize"), d.get("TotalSize")
    if bs != 4096 or not size or size % bs:
        raise BackupError("the disk does not report 4096-byte blocks and a whole-block size")
    nsze = size // bs
    head, tail = _raw_gpt(run, disk, nsze)
    files = {
        "diskutil-list.plist": _must(run, ["diskutil", "list", "-plist"], "diskutil list"),
        "diskutil-apfs-list.plist": _must(run, ["diskutil", "apfs", "list", "-plist"], "diskutil apfs list"),
        "diskutil-info-disk0.plist": info,
        "gpt-head.bin": head,
        "gpt-tail.bin": tail,
        "nvram.txt": _must(run, ["nvram", "-p"], "nvram -p"),
    }
    objs = []
    for g in groups:
        r = osenum.bputil_d(run, g.vgid)
        if r.returncode != 0:
            raise BackupError("bputil -d -v %s failed" % g.vgid)
        files["bputil-%s.txt" % g.vgid] = r.stdout
        if g.coih:
            try:
                path = entry.installed_object(g.vgid, g.coih_words, preboot, *([glob] if glob else []))
            except entry.EntryError as e:
                raise BackupError(str(e))
            objs.append("%s  %s" % (_must(run, ["md5", "-q", path], "md5 of %s" % path).decode().strip(), path))
    files["objects.txt"] = ("\n".join(objs) + "\n").encode()
    os.makedirs(os.path.dirname(os.path.abspath(dirpath)), exist_ok=True)
    os.mkdir(dirpath, 0o700)
    digests = {}
    for name, data in files.items():
        fd = os.open(os.path.join(dirpath, name), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        digests[name] = hashlib.sha256(data).hexdigest()
    bad = verify(dirpath, digests)
    head2, tail2 = _raw_gpt(run, disk, nsze)
    if (head2, tail2) != (head, tail):
        bad.append("gpt (changed between two reads)")
    if bad:
        out("backup-verify FAILED: %s" % ", ".join(bad))
        raise BackupError("backup verification failed: %s" % ", ".join(bad))
    out("backup-verify ok (%d files in %s)" % (len(digests), dirpath))
    return {"dir": dirpath, "files": digests, "verified": True}


def verify(dirpath, digests):
    """Names whose bytes on disk no longer hash to the recorded digest (missing counts)."""
    bad = []
    for name, want in digests.items():
        try:
            with open(os.path.join(dirpath, name), "rb") as f:
                got = hashlib.sha256(f.read()).hexdigest()
        except OSError:
            got = None
        if got != want:
            bad.append(name)
    return bad
