#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""obpack: the OpenBoot boot object is openboot.bin (0x2000000 bytes), a 0x4000-byte package header, the 0x40000-byte measured install slot and
the 8 MiB EDK2 FD, always 0x2844000 bytes (layout 3; openboot/src/fdpkg.h is the reader of this layout). The slot is all zero in a packed
object (an empty slot means read-only); `fill-slot` writes the installer's slot into it.

  obpack.py pack   --bin openboot.bin [--fd OPENBOOT.fd] --payload-tag T [--fd-tag T] -o openboot-full.bin
  obpack.py verify --bin openboot.bin [--fd OPENBOOT.fd] [--empty-slot] openboot-full.bin     last line: obpack: PASS ... | obpack: FAIL <reason>
  obpack.py info   openboot-full.bin                                           one key=value line per header field
  obpack.py pack-kc   --kc openboot-nobx-kc.macho [--fd OPENBOOT.fd] --payload-tag T [--fd-tag T] -o out.macho
  obpack.py verify-kc --kc openboot-nobx-kc.macho [--fd OPENBOOT.fd] [--empty-slot] out.macho
      the kernel-collection object (0x3000000 bytes): the same package written into its empty payload slot at 0x27b8000 (KC_PAYLOAD_OFF,
      tools/tso-kc/openboot-nobx-kc.ld); everything else is the KC's bytes
  obpack.py fill-slot <object> <slot.bin> -o <out>   write the install slot into an object (raw or KC) whose slot is empty; refuses a filled
      object, a slot over 0x40000 bytes or one that is not a well-formed slot, and a v1 (layout 2) package
  obpack.py slot-digest <object>                     sha256 and md5 of the 0x40000-byte slot region, and whether it is empty or filled

Without --fd the header lacks FDPKG_HAS_FD and the FD slot is zeros. Status 0 = ok, 1 = refused."""
import argparse
import hashlib
import struct
import sys
import zlib

MAGIC = b"OBFDPKG1"
VERSION = 2
HDR_SIZE = 0x4000
FD_SIZE = 0x800000
HAS_FD = 1
HAS_SLOT = 2
SLOT_OFF = 0x4000           # openboot/src/fdpkg.h FDPKG_SLOT_OFF
SLOT_SIZE = 0x40000         # openboot/src/fdpkg.h FDPKG_SLOT_SIZE
FD_OFF = HDR_SIZE + SLOT_SIZE
PKG_SIZE = HDR_SIZE + SLOT_SIZE + FD_SIZE
SLOT_MAGIC = b"OBSLOT01"    # openboot/src/obslot.h
SLOT_FIXED = 0x4000
# Layout 3 (2026-12-03); layout 2 was 0x2804000 / 0x27f8000, layout 1 0xe00000 / 0x1604000 / 0x1700000 / 0xef8000. tests/dbg_host/test_obpack.sh checks these against openboot/src/fdpkg.h.
IMAGE_SPAN = 0x2000000      # openboot/src/fdpkg.h OB_IMAGE_SPAN
OBJECT_SIZE = 0x2844000     # openboot/src/fdpkg.h OB_OBJECT_SIZE
KC_OBJECT_SIZE = 0x3000000  # openboot/src/fdpkg.h OB_KC_OBJECT_SIZE
KC_PAYLOAD_OFF = 0x27B8000  # openboot/src/fdpkg.h OB_KC_PAYLOAD_OFF
FD_BASE = 0x10110000000  # UEFI_FD_BASE_DEFAULT of the payload
FV_OFF = 0x20000
FV_SIZE = 0x7E0000
# openboot/src/el2_guest.c: an OB_FAIL_TEST build holds this token. Such an image raises a boot failure 20 s after every launch: never installable.
FAIL_TEST_TOKEN = b"OBFAILTEST:"
# magic, version, hdr_size, flags, fd_size, fd_base, fv_off, fv_size, fd_crc32, object_size, payload_tag, fd_tag, slot_off, slot_size; then hdr_crc32 (offset 120)
FMT = "<8sIIIIQIIII32s32sII"
FIELDS = ("magic", "version", "hdr_size", "flags", "fd_size", "fd_base", "fv_off", "fv_size", "fd_crc32", "object_size", "payload_tag", "fd_tag",
          "slot_off", "slot_size")
CRC_OFF = 120
assert struct.calcsize(FMT) == CRC_OFF and IMAGE_SPAN + PKG_SIZE == OBJECT_SIZE and KC_PAYLOAD_OFF + PKG_SIZE + 0x4000 == KC_OBJECT_SIZE


class Refused(Exception):
    pass


def read_exact(path, size, what):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) != size:
        raise Refused("%s is 0x%x bytes, not 0x%x" % (what, len(data), size))
    return data


def tag(text):
    raw = text.encode("ascii")
    if len(raw) > 31:
        raise Refused("tag %r is longer than 31 bytes" % text)
    return raw


def build_hdr(flags, fd_crc, payload_tag, fd_tag, object_size=OBJECT_SIZE):
    flags |= HAS_SLOT
    has = flags & HAS_FD
    body = struct.pack(FMT, MAGIC, VERSION, HDR_SIZE, flags, FD_SIZE, FD_BASE, FV_OFF if has else 0, FV_SIZE if has else 0, fd_crc,
                       object_size, tag(payload_tag), tag(fd_tag), SLOT_OFF, SLOT_SIZE)
    return (body + struct.pack("<I", zlib.crc32(body))).ljust(HDR_SIZE, b"\0")


def parse_hdr(obj):
    if len(obj) < HDR_SIZE or obj[:8] != MAGIC:
        raise Refused("no OBFDPKG1 header")
    if struct.unpack("<I", obj[8:12])[0] == 1:
        raise Refused("a v1 package header (layout 2, no slot)")
    body, (crc,) = obj[:CRC_OFF], struct.unpack("<I", obj[CRC_OFF:CRC_OFF + 4])
    if crc != zlib.crc32(body):
        raise Refused("hdr_crc32 0x%x, computed 0x%x" % (crc, zlib.crc32(body)))
    h = dict(zip(FIELDS, struct.unpack(FMT, body)))
    h["hdr_crc32"] = crc
    return h


def cmd_pack(a):
    image = read_exact(a.bin, IMAGE_SPAN, a.bin)
    if a.fd:
        fd = read_exact(a.fd, FD_SIZE, a.fd)
        hdr = build_hdr(HAS_FD, zlib.crc32(fd), a.payload_tag, a.fd_tag)
    else:
        fd = bytes(FD_SIZE)
        hdr = build_hdr(0, 0, a.payload_tag, a.fd_tag)
    with open(a.output, "wb") as f:
        f.write(image + hdr + bytes(SLOT_SIZE) + fd)


def slot_problem(slot):
    """None when `slot` (the SLOT_SIZE-byte region or a shorter slot file) is a well-formed install slot (openboot/src/obslot.h): magic, a declared
    size between the fixed part and the region, a good sha256 trailer, nothing after the declared size. Field rules are the parser's and the Python model's."""
    if len(slot) < SLOT_FIXED + 32 or slot[:8] != SLOT_MAGIC:
        return "not an OBSLOT01 slot"
    size = struct.unpack_from("<I", slot, 12)[0]
    if size < SLOT_FIXED + 32 or size > SLOT_SIZE or size > len(slot):
        return "the declared slot size 0x%x is out of range" % size
    if hashlib.sha256(slot[:size - 32]).digest() != slot[size - 32:size]:
        return "the slot's sha256 trailer does not match"
    if slot[size:] != bytes(len(slot) - size):
        return "bytes after the declared slot size are not zero"
    return None


def check_package(pkg, fd_path, object_size, empty_slot=False):
    """The header, slot and FD of one package (PKG_SIZE bytes) packed for an object of object_size bytes; returns the header."""
    h = parse_hdr(pkg)
    hdr, slot, fd = pkg[:HDR_SIZE], pkg[SLOT_OFF:SLOT_OFF + SLOT_SIZE], pkg[FD_OFF:]
    for k, want in (("version", VERSION), ("hdr_size", HDR_SIZE), ("fd_size", FD_SIZE), ("object_size", object_size), ("fd_base", FD_BASE),
                    ("slot_off", SLOT_OFF), ("slot_size", SLOT_SIZE)):
        if h[k] != want:
            raise Refused("%s is 0x%x, not 0x%x" % (k, h[k], want))
    if hdr[CRC_OFF + 4:] != bytes(HDR_SIZE - CRC_OFF - 4):
        raise Refused("the header padding is not zeros")
    if h["flags"] & ~(HAS_FD | HAS_SLOT) or not h["flags"] & HAS_SLOT:
        raise Refused("flags 0x%x: a layout-3 package carries FDPKG_HAS_SLOT and nothing unknown" % h["flags"])
    if slot != bytes(SLOT_SIZE):
        if empty_slot:
            raise Refused("the install slot is not empty (--empty-slot)")
        why = slot_problem(slot)
        if why:
            raise Refused("the install slot is filled but malformed: %s" % why)
    if h["flags"] & HAS_FD:
        for k, want in (("fv_off", FV_OFF), ("fv_size", FV_SIZE)):  # the main FV the loader's shape check reads (fd_embed.c)
            if h[k] != want:
                raise Refused("%s is 0x%x, not 0x%x" % (k, h[k], want))
        if zlib.crc32(fd) != h["fd_crc32"]:
            raise Refused("the FD slot has crc32 0x%x, the header says 0x%x" % (zlib.crc32(fd), h["fd_crc32"]))
        if fd_path and fd != read_exact(fd_path, FD_SIZE, fd_path):
            raise Refused("the FD slot is not %s" % fd_path)
    else:
        if fd_path:
            raise Refused("the package has no FD but --fd %s was given" % fd_path)
        if fd != bytes(FD_SIZE) or h["fd_crc32"] != 0:
            raise Refused("a package without FD must have a zero slot and fd_crc32 0")
    return h


def cmd_verify(a):
    image = read_exact(a.bin, IMAGE_SPAN, a.bin)
    obj = read_exact(a.object, OBJECT_SIZE, a.object)
    if obj[:IMAGE_SPAN] != image:
        raise Refused("the first 0x%x bytes are not %s" % (IMAGE_SPAN, a.bin))
    if FAIL_TEST_TOKEN in image:
        raise Refused("the image is an OB_FAIL_TEST build (it raises a boot failure 20 s after every launch): not installable")
    h = check_package(obj[IMAGE_SPAN:], a.fd, OBJECT_SIZE, a.empty_slot)
    print("obpack: PASS size=0x%x bin-sha256=%s fd-crc32=0x%x" % (OBJECT_SIZE, hashlib.sha256(image).hexdigest(), h["fd_crc32"]))


def cmd_pack_kc(a):
    kc = read_exact(a.kc, KC_OBJECT_SIZE, a.kc)
    slot = kc[KC_PAYLOAD_OFF:KC_PAYLOAD_OFF + PKG_SIZE]
    if slot != bytes(PKG_SIZE):
        raise Refused("the KC's payload slot at 0x%x is not empty (not a KC of this layout, or packed already)" % KC_PAYLOAD_OFF)
    if FAIL_TEST_TOKEN in kc:
        raise Refused("the KC is an OB_FAIL_TEST build: not installable")
    if a.fd:
        fd = read_exact(a.fd, FD_SIZE, a.fd)
        hdr = build_hdr(HAS_FD, zlib.crc32(fd), a.payload_tag, a.fd_tag, KC_OBJECT_SIZE)
    else:
        fd = bytes(FD_SIZE)
        hdr = build_hdr(0, 0, a.payload_tag, a.fd_tag, KC_OBJECT_SIZE)
    with open(a.output, "wb") as f:
        f.write(kc[:KC_PAYLOAD_OFF] + hdr + bytes(SLOT_SIZE) + fd + kc[KC_PAYLOAD_OFF + PKG_SIZE:])


def cmd_verify_kc(a):
    kc = read_exact(a.kc, KC_OBJECT_SIZE, a.kc)
    obj = read_exact(a.object, KC_OBJECT_SIZE, a.object)
    end = KC_PAYLOAD_OFF + PKG_SIZE
    if obj[:KC_PAYLOAD_OFF] != kc[:KC_PAYLOAD_OFF] or obj[end:] != kc[end:]:
        raise Refused("outside the payload slot the object is not %s" % a.kc)
    if kc[KC_PAYLOAD_OFF:end] != bytes(end - KC_PAYLOAD_OFF):
        raise Refused("the KC's own payload slot is not empty")
    if FAIL_TEST_TOKEN in kc:
        raise Refused("the KC is an OB_FAIL_TEST build: not installable")
    h = check_package(obj[KC_PAYLOAD_OFF:end], a.fd, KC_OBJECT_SIZE, a.empty_slot)
    print("obpack: PASS kc size=0x%x kc-sha256=%s fd-crc32=0x%x" % (KC_OBJECT_SIZE, hashlib.sha256(kc).hexdigest(), h["fd_crc32"]))


def locate(obj):
    """(package offset, object size) of a raw full object or a KC object, by its length."""
    if len(obj) == OBJECT_SIZE:
        return IMAGE_SPAN
    if len(obj) == KC_OBJECT_SIZE:
        return KC_PAYLOAD_OFF
    raise Refused("the object is 0x%x bytes: not a layout-3 raw object (0x%x) or KC (0x%x)" % (len(obj), OBJECT_SIZE, KC_OBJECT_SIZE))


def cmd_fill_slot(a):
    with open(a.object, "rb") as f:
        obj = f.read()
    with open(a.slot, "rb") as f:
        slot = f.read()
    at = locate(obj)
    parse_hdr(obj[at:at + HDR_SIZE])  # refuses no package and a v1 package
    if len(slot) > SLOT_SIZE:
        raise Refused("the slot is 0x%x bytes, the region holds 0x%x" % (len(slot), SLOT_SIZE))
    why = slot_problem(slot) if slot else "empty file"
    if why:
        raise Refused("the slot file is not a well-formed slot: %s" % why)
    region = obj[at + SLOT_OFF:at + SLOT_OFF + SLOT_SIZE]
    if region != bytes(SLOT_SIZE):
        raise Refused("the object's install slot is already filled")
    h = parse_hdr(obj[at:at + HDR_SIZE])
    if h["slot_off"] != SLOT_OFF or h["slot_size"] != SLOT_SIZE or not h["flags"] & HAS_SLOT:
        raise Refused("the package header does not describe a slot")
    out = obj[:at + SLOT_OFF] + slot.ljust(SLOT_SIZE, b"\0") + obj[at + SLOT_OFF + SLOT_SIZE:]
    with open(a.output, "wb") as f:
        f.write(out)


def cmd_slot_digest(a):
    with open(a.object, "rb") as f:
        obj = f.read()
    at = locate(obj)
    parse_hdr(obj[at:at + HDR_SIZE])
    region = obj[at + SLOT_OFF:at + SLOT_OFF + SLOT_SIZE]
    print("slot-digest: %s sha256=%s md5=%s" % ("empty" if region == bytes(SLOT_SIZE) else "filled", hashlib.sha256(region).hexdigest(),
                                                  hashlib.md5(region).hexdigest()))


def cmd_info(a):
    with open(a.object, "rb") as f:
        f.seek(IMAGE_SPAN)
        h = parse_hdr(f.read(HDR_SIZE))
    for k in FIELDS + ("hdr_crc32",):
        v = h[k]
        if isinstance(v, bytes):
            v = v.rstrip(b"\0").decode("ascii", "replace")
        elif k == "version":
            v = str(v)
        else:
            v = "0x%x" % v
        print("%s=%s" % (k, v))


def main():
    p = argparse.ArgumentParser(prog="obpack")
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("pack")
    s.add_argument("--bin", required=True)
    s.add_argument("--fd")
    s.add_argument("--payload-tag", required=True)
    s.add_argument("--fd-tag", default="")
    s.add_argument("-o", "--output", required=True)
    s.set_defaults(fn=cmd_pack)
    s = sub.add_parser("verify")
    s.add_argument("--bin", required=True)
    s.add_argument("--fd")
    s.add_argument("--empty-slot", action="store_true")
    s.add_argument("object")
    s.set_defaults(fn=cmd_verify)
    s = sub.add_parser("pack-kc")
    s.add_argument("--kc", required=True)
    s.add_argument("--fd")
    s.add_argument("--payload-tag", required=True)
    s.add_argument("--fd-tag", default="")
    s.add_argument("-o", "--output", required=True)
    s.set_defaults(fn=cmd_pack_kc)
    s = sub.add_parser("verify-kc")
    s.add_argument("--kc", required=True)
    s.add_argument("--fd")
    s.add_argument("--empty-slot", action="store_true")
    s.add_argument("object")
    s.set_defaults(fn=cmd_verify_kc)
    s = sub.add_parser("fill-slot")
    s.add_argument("object")
    s.add_argument("slot")
    s.add_argument("-o", "--output", required=True)
    s.set_defaults(fn=cmd_fill_slot)
    s = sub.add_parser("slot-digest")
    s.add_argument("object")
    s.set_defaults(fn=cmd_slot_digest)
    s = sub.add_parser("info")
    s.add_argument("object")
    s.set_defaults(fn=cmd_info)
    a = p.parse_args()
    try:
        a.fn(a)
    except (Refused, OSError) as e:
        print("obpack: FAIL %s" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
