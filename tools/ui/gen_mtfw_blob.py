#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate the C source of the built-in trackpad's firmware image: the CBOR image of the multi-touch firmware, built from the machine's
own multitouch firmware (the payload plist of its IM4P). The firmware is the vendor's: it is never part of this repository and the generated file is git-ignored, never commit it.
usage: gen_mtfw_blob.py PAYLOAD_PLIST OUT.c   (openboot/Makefile calls it; a missing plist exits 2 and removes OUT.c, so the build
fails instead of silently leaving the trackpad without firmware; MTFW_NONE=1 builds the stub instead)."""
import hashlib
import pathlib
import sys
import zlib
from typing import Any, Dict, List, Optional

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import ui_mtp_mtfw as M  # noqa: E402

# CBOR image of the bootload objects, in the encoding the trackpad's bootloader accepts.
# Moved here from the removed tools/ui_mtp_touch_boot.py; the encoder is all this generator needs of it.
ALIGN_TAG = 0xD3           # PROVEN: the bootloader's encoder writes byte 0xD3 (major 6 / tag 19) once per pad byte
DATA_ALIGN = 4             # PROVEN: binary data is aligned to 4 bytes


def varuint_size(v: int) -> int:
    """PROVEN: bytes of a CBOR head holding value v: 1 (<24), 2 (<=0xff), 3 (<=0xffff),
    5 (<2**32), else 9."""
    if v < 0:
        raise ValueError("negative")
    if v < 0x18:
        return 1
    if v < 0x100:
        return 2
    if v < 0x10000:
        return 3
    if v >> 32 == 0:
        return 5
    return 9


def head(major_bits: int, v: int) -> bytes:
    """PROVEN (_cbor_write_varuint_unsafe): head byte = major_bits | (v if size==1 else 0x18/0x19/0x1a/0x1b), then v
    big-endian in 1/2/4/8 bytes.  major_bits is 0x00 uint, 0x40 bytes, 0x60 text, 0x80 array, 0xA0 map."""
    n = varuint_size(v)
    if n == 1:
        return bytes([major_bits | v])
    return bytes([major_bits | {2: 0x18, 3: 0x19, 5: 0x1A, 9: 0x1B}[n]]) + v.to_bytes(n - 1, "big")


def align_pad(pos: int, length: int, align: int = DATA_ALIGN) -> int:
    """PROVEN (_cbor_insert_alignment_tags): number of 0xD3 bytes inserted at absolute position pos so that the byte-string
    PAYLOAD (after its head for `length`) starts on an `align` boundary: (align-1) & -(pos + head_size)."""
    return (align - 1) & -(pos + varuint_size(length))


class Unsupported(ValueError):
    pass


def _check_uint(v: int) -> int:
    # PROVEN: OSNumber is read through a 32-bit accessor and written as an unsigned head (major 0).  UNVERIFIED: that
    # the accessor is the 32-bit one (all values in the real mtfw are < 2**32, so it does not matter for it).
    if v < 0 or v >= 1 << 32:
        raise Unsupported(f"integer {v} not representable (unsigned 32-bit only)")
    return v


def encode(obj: Any, out: Optional[bytearray] = None) -> bytearray:
    """Encode a plist-like Python object exactly as the trackpad bootloader's stock encoder does.

    PROVEN mapping:  bool -> 0xF5/0xF4;  non-negative int -> major 0 (uint32);  str -> major 3 text string whose length
    INCLUDES the terminating NUL (len+1 bytes written, NUL included);  bytes -> 0xD3 padding so the payload is 4-aligned
    (relative to the start of the output buffer), then major 2 byte string;  list -> major 4 definite array;
    dict -> major 5 definite map, pairs in the dict's iteration order (UNVERIFIED that the kernel's OSDictionary order
    equals the plist order; harmless if the device looks keys up, which libcbor's cbor_find_key_in_keypairs suggests).
    No floats / None / negative integers / indefinite lengths exist in this encoder."""
    if out is None:
        out = bytearray()
    if isinstance(obj, bool):
        out.append(0xF5 if obj else 0xF4)
    elif isinstance(obj, int):
        out += head(0x00, _check_uint(obj))
    elif isinstance(obj, str):
        raw = obj.encode("utf-8") + b"\x00"
        out += head(0x60, len(raw))
        out += raw
    elif isinstance(obj, (bytes, bytearray, memoryview)):
        data = bytes(obj)
        out += bytes([ALIGN_TAG]) * align_pad(len(out), len(data))
        out += head(0x40, len(data))
        out += data
    elif isinstance(obj, (list, tuple)):
        out += head(0x80, len(obj))
        for item in obj:
            encode(item, out)
    elif isinstance(obj, dict):
        out += head(0xA0, len(obj))
        for k, v in obj.items():
            if not isinstance(k, str):
                raise Unsupported("map keys must be strings")
            encode(k, out)
            encode(v, out)
    else:
        raise Unsupported(f"cannot encode {type(obj).__name__}")
    return out


def bootload_entries(parsed_mtfw: Dict[str, Any], personality: Optional[str] = None) -> List[Dict[str, Any]]:
    """The array the load-image request encodes: the whole personality array of the mtfw payload (key 'C1FD2,3' for
    J716s), minus entries whose 'Requirements' dict is not satisfied.

    PROVEN: the load-image request takes the firmware array, drops entries whose requirements do not hold, and encodes
    the whole array with all keys of every entry; the Config / RequestCalibration / register / Binary entries are NOT
    converted into another structure.
    INFERRED: the firmware array published in the registry equals the plist array 1:1 (loading the personality iterates
    the same array and does not remove entries).
    UNVERIFIED: evaluation of 'Requirements'; the real mtfw has none, so any entry carrying one is rejected rather
    than guessed."""
    if personality is None:
        arrays = [k for k, v in parsed_mtfw.items() if isinstance(v, list)]
        if len(arrays) != 1:
            raise ValueError("cannot pick personality array: %r" % list(parsed_mtfw))
        personality = arrays[0]
    out = []
    for e in parsed_mtfw[personality]:
        if isinstance(e, dict) and "Requirements" in e:
            raise NotImplementedError("Requirements filtering is not implemented (UNVERIFIED semantics)")
        out.append(e)
    return out


def build_cbor_firmware(parsed_mtfw: Dict[str, Any], personality: Optional[str] = None) -> bytes:
    """The exact blob macOS places in shared memory for the 0x95 type-2 message (INFERRED byte-exact, see encode())."""
    return bytes(encode(bootload_entries(parsed_mtfw, personality)))


def blob_from_plist(path):
    return build_cbor_firmware(M.parse_mtfw(pathlib.Path(path).read_bytes()))


def c_source(blob):
    n = len(blob)
    padded = bytes(blob) + bytes(-n & 7)
    rows = []
    for i in range(0, len(padded), 16):
        rows.append("    " + ",".join(f"0x{b:02x}" for b in padded[i:i + 16]) + ",")
    hid = '__attribute__((visibility("hidden")))'
    return ("/* GENERATED by tools/ui/gen_mtfw_blob.py from the machine's own macOS firmware. Do not commit. */\n"
            '#include "ui_mtfw.h"\n'
            "%s const u32 ui_mtfw_blob_len = %d;\n"
            "%s const u32 ui_mtfw_blob_crc32 = 0x%08x;\n"
            '%s const char ui_mtfw_blob_sha256[65] = "%s";\n'
            "%s const u8 ui_mtfw_blob[%d] __attribute__((aligned(8))) = {\n%s\n};\n"
            % (hid, n, hid, zlib.crc32(blob), hid, hashlib.sha256(blob).hexdigest(), hid, len(padded), "\n".join(rows)))


def main(argv):
    if len(argv) != 3:
        print("usage: gen_mtfw_blob.py PAYLOAD_PLIST OUT.c", file=sys.stderr)
        return 2
    src, out = argv[1], pathlib.Path(argv[2])
    if not pathlib.Path(src).exists():
        print(f"gen_mtfw_blob: no firmware plist at {src}", file=sys.stderr)
        out.unlink(missing_ok=True)
        return 2
    blob = blob_from_plist(src)
    out.write_text(c_source(blob))
    print(f"embedded {len(blob)} bytes crc32 {zlib.crc32(blob):08x} sha256 {hashlib.sha256(blob).hexdigest()} -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
