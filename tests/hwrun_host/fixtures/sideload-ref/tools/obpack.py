#!/usr/bin/env python3
"""obpack: the OpenBoot boot object is openboot.bin (0x2000000 bytes), a 0x4000-byte package header and the 8 MiB EDK2 FD, always
0x2804000 bytes (openboot/src/fdpkg.h is the reader of this layout).

  obpack.py pack   --bin openboot.bin [--fd OPENBOOT.fd] --payload-tag T [--fd-tag T] -o openboot-full.bin
  obpack.py verify --bin openboot.bin [--fd OPENBOOT.fd] openboot-full.bin     last line: obpack: PASS ... | obpack: FAIL <reason>
  obpack.py info   openboot-full.bin                                           one key=value line per header field

Without --fd the header lacks FDPKG_HAS_FD and the FD slot is zeros. Status 0 = ok, 1 = refused."""
import argparse
import hashlib
import struct
import sys
import zlib

MAGIC = b"OBFDPKG1"
VERSION = 1
HDR_SIZE = 0x4000
FD_SIZE = 0x800000
HAS_FD = 1
IMAGE_SPAN = 0x2000000
OBJECT_SIZE = 0x2804000
FD_BASE = 0x10110000000  # UEFI_FD_BASE_DEFAULT of the payload
FV_OFF = 0x20000
FV_SIZE = 0x7E0000
# openboot/src/el2_guest.c: an OB_FAIL_TEST build holds this token. Such an image raises a boot failure 20 s after every launch: never installable.
FAIL_TEST_TOKEN = b"OBFAILTEST:"
# magic, version, hdr_size, flags, fd_size, fd_base, fv_off, fv_size, fd_crc32, object_size, payload_tag, fd_tag
FMT = "<8sIIIIQIIII32s32s"
FIELDS = ("magic", "version", "hdr_size", "flags", "fd_size", "fd_base", "fv_off", "fv_size", "fd_crc32", "object_size", "payload_tag", "fd_tag")
assert struct.calcsize(FMT) == 112 and IMAGE_SPAN + HDR_SIZE + FD_SIZE == OBJECT_SIZE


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


def build_hdr(flags, fd_crc, payload_tag, fd_tag):
    has = flags & HAS_FD
    body = struct.pack(FMT, MAGIC, VERSION, HDR_SIZE, flags, FD_SIZE, FD_BASE, FV_OFF if has else 0, FV_SIZE if has else 0, fd_crc,
                       OBJECT_SIZE, tag(payload_tag), tag(fd_tag))
    return (body + struct.pack("<I", zlib.crc32(body))).ljust(HDR_SIZE, b"\0")


def parse_hdr(obj):
    if len(obj) < HDR_SIZE or obj[:8] != MAGIC:
        raise Refused("no OBFDPKG1 header")
    body, (crc,) = obj[:112], struct.unpack("<I", obj[112:116])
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
        f.write(image + hdr + fd)


def cmd_verify(a):
    image = read_exact(a.bin, IMAGE_SPAN, a.bin)
    obj = read_exact(a.object, OBJECT_SIZE, a.object)
    if obj[:IMAGE_SPAN] != image:
        raise Refused("the first 0x%x bytes are not %s" % (IMAGE_SPAN, a.bin))
    if FAIL_TEST_TOKEN in image:
        raise Refused("the image is an OB_FAIL_TEST build (it raises a boot failure 20 s after every launch): not installable")
    h = parse_hdr(obj[IMAGE_SPAN:])
    hdr, fd = obj[IMAGE_SPAN:IMAGE_SPAN + HDR_SIZE], obj[IMAGE_SPAN + HDR_SIZE:]
    for k, want in (("version", VERSION), ("hdr_size", HDR_SIZE), ("fd_size", FD_SIZE), ("object_size", OBJECT_SIZE), ("fd_base", FD_BASE)):
        if h[k] != want:
            raise Refused("%s is 0x%x, not 0x%x" % (k, h[k], want))
    if hdr[116:] != bytes(HDR_SIZE - 116):
        raise Refused("the header padding is not zeros")
    if h["flags"] & ~HAS_FD:
        raise Refused("unknown flags 0x%x" % h["flags"])
    if h["flags"] & HAS_FD:
        for k, want in (("fv_off", FV_OFF), ("fv_size", FV_SIZE)):  # the main FV the loader's shape check reads (fd_embed.c)
            if h[k] != want:
                raise Refused("%s is 0x%x, not 0x%x" % (k, h[k], want))
        if zlib.crc32(fd) != h["fd_crc32"]:
            raise Refused("the FD slot has crc32 0x%x, the header says 0x%x" % (zlib.crc32(fd), h["fd_crc32"]))
        if a.fd and fd != read_exact(a.fd, FD_SIZE, a.fd):
            raise Refused("the FD slot is not %s" % a.fd)
    else:
        if a.fd:
            raise Refused("the package has no FD but --fd %s was given" % a.fd)
        if fd != bytes(FD_SIZE) or h["fd_crc32"] != 0:
            raise Refused("a package without FD must have a zero slot and fd_crc32 0")
    print("obpack: PASS size=0x%x bin-sha256=%s fd-crc32=0x%x" % (OBJECT_SIZE, hashlib.sha256(image).hexdigest(), h["fd_crc32"]))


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
    s.add_argument("object")
    s.set_defaults(fn=cmd_verify)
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
