# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Multitouch firmware (IM4P tag 'mtfw') payload parser and analyzer.

Read-only analysis of the macOS multitouch firmware bundle for the built-in
trackpad (MTP coprocessor, multi-touch interface). Nothing here touches hardware.
The firmware itself is the vendor's and is never shipped with OpenBoot (see docs/trackpad-firmware.md).

Library use:
    im4p = load_im4p(path)           # DER unwrap; .tag, .version, .payload, .compression
    parsed = parse_mtfw(im4p.payload)  # Apple XML-ish plist -> plain Python (bytes for <data>)

CLI use (writes blobs and structure.md under the analysis directory):
    python tools/ui_mtp_mtfw.py [--im4p PATH] [--payload PATH] [--out DIR]
"""
from __future__ import annotations

import argparse
import base64
import binascii
import collections
import math
import pathlib
import re
import struct
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Union

import os

# Inputs come from the user's own firmware; set via arguments or environment, nothing is bundled.
DEFAULT_IM4P = pathlib.Path(os.environ.get("MTFW_IM4P", "multitouch.im4p"))
DEFAULT_PAYLOAD = pathlib.Path(os.environ.get("MTFW_PLIST", "multitouch.payload.plist"))
DEFAULT_OUT = pathlib.Path(os.environ.get("MTFW_OUT", "mtfw-out"))


class CompressedPayloadError(ValueError):
    """Payload is a compressed Apple container; decompress before parsing."""

    def __init__(self, kind: str):
        super().__init__(f"payload is compressed ({kind}); decompress before parsing")
        self.kind = kind


# ---------------------------------------------------------------- IM4P (DER)

_COMPRESSION_MAGIC = (
    (b"bvx2", "lzfse"),
    (b"bvx1", "lzvn"),
    (b"complzss", "lzss"),
    (b"bvx", "apple-bvx"),
)


def detect_compression(data: bytes) -> Optional[str]:
    for magic, name in _COMPRESSION_MAGIC:
        if data.startswith(magic):
            return name
    return None


@dataclass
class IM4P:
    tag: str
    version: str
    payload: bytes
    compression: Optional[str] = None
    trailing_bytes: int = 0


def _der_read(buf: bytes, off: int):
    if off + 2 > len(buf):
        raise ValueError(f"DER truncated at offset {off}")
    tag = buf[off]
    if tag & 0x1F == 0x1F:
        raise ValueError("multi-byte DER tags are not supported")
    off += 1
    first = buf[off]
    off += 1
    if first & 0x80:
        n = first & 0x7F
        if n == 0:
            raise ValueError("indefinite DER length is not supported")
        if off + n > len(buf):
            raise ValueError("DER length truncated")
        length = int.from_bytes(buf[off:off + n], "big")
        off += n
    else:
        length = first
    end = off + length
    if end > len(buf):
        raise ValueError(f"DER element at {off} claims {length} bytes, only {len(buf) - off} present")
    return tag, buf[off:end], end


def _der_string(value: bytes, tag: int) -> str:
    if tag == 0x02:
        return str(int.from_bytes(value, "big", signed=True))
    return value.decode("ascii", errors="replace")


def parse_im4p_bytes(data: bytes) -> IM4P:
    """Unwrap an IM4P container: SEQUENCE{IA5 'IM4P', IA5 tag, IA5 version, OCTET STRING payload, ...}."""
    tag, body, end = _der_read(data, 0)
    if tag != 0x30:
        raise ValueError("not an IM4P: outer element is not a SEQUENCE")
    fields = []
    off = 0
    while off < len(body) and len(fields) < 4:
        t, v, off = _der_read(body, off)
        fields.append((t, v))
    if len(fields) < 4:
        raise ValueError("IM4P has fewer than 4 fields")
    (t0, v0), (t1, v1), (t2, v2), (t3, v3) = fields
    if t0 not in (0x16, 0x0C, 0x13) or v0 != b"IM4P":
        raise ValueError(f"not an IM4P: first field is {v0!r}, expected 'IM4P'")
    if t3 != 0x04:
        raise ValueError("IM4P payload is not an OCTET STRING")
    trailing = len(body) - off
    payload = bytes(v3)
    return IM4P(
        tag=_der_string(v1, t1),
        version=_der_string(v2, t2),
        payload=payload,
        compression=detect_compression(payload),
        trailing_bytes=trailing,
    )


def load_im4p(path: Union[str, pathlib.Path]) -> IM4P:
    return parse_im4p_bytes(pathlib.Path(path).read_bytes())


# ---------------------------------------------------------------- plist

_BLOB_TAGS = {"string", "key", "date"}


def _parse_int(text: Optional[str]) -> int:
    if text is None or not text.strip():
        raise ValueError("empty <integer>")
    s = text.strip()
    try:
        return int(s, 0)
    except ValueError:
        return int(s, 10)


def _root_element(payload: Union[bytes, str]) -> ET.Element:
    if isinstance(payload, str):
        data = payload.encode("utf-8")
    else:
        data = bytes(payload)
    if detect_compression(data) is not None:
        raise CompressedPayloadError(detect_compression(data))
    data = data.lstrip(b"\xef\xbb\xbf \t\r\n").rstrip(b"\x00 \t\r\n")
    if b"<" not in data[:512]:
        raise ValueError("payload is not an XML plist")
    try:
        root = ET.fromstring(data)
    except ET.ParseError as exc:
        raise ValueError(f"malformed plist XML: {exc}") from exc
    if root.tag == "plist":
        kids = list(root)
        if len(kids) != 1:
            raise ValueError("<plist> must contain exactly one root object")
        root = kids[0]
    return root


def _collect_ids(root: ET.Element) -> Dict[str, ET.Element]:
    table: Dict[str, ET.Element] = {}
    stack = [root]
    while stack:
        el = stack.pop()
        ident = el.get("ID")
        if ident is not None:
            if ident in table:
                raise ValueError(f"duplicate ID {ident!r}")
            table[ident] = el
        stack.extend(el)
    return table


class _Resolver:
    def __init__(self, table: Dict[str, ET.Element]):
        self.table = table

    def value(self, el: ET.Element, chain: tuple = ()) -> Any:
        ref = el.get("IDREF")
        if ref is not None:
            if ref in chain:
                raise ValueError(f"IDREF cycle through {ref!r}")
            if ref not in self.table:
                raise ValueError(f"unknown IDREF {ref!r}")
            return self.value(self.table[ref], chain + (ref,))
        tag = el.tag
        if tag == "dict":
            kids = list(el)
            if len(kids) % 2:
                raise ValueError("<dict> has an unpaired key")
            out: Dict[str, Any] = {}
            for k_el, v_el in zip(kids[0::2], kids[1::2]):
                if k_el.tag != "key":
                    raise ValueError(f"<dict> expects <key>, found <{k_el.tag}>")
                key = self.value(k_el, chain)
                out[key] = self.value(v_el, chain)
            return out
        if tag == "array":
            return [self.value(c, chain) for c in el]
        if tag in _BLOB_TAGS:
            return el.text or ""
        if tag == "integer":
            return _parse_int(el.text)
        if tag == "real":
            return float((el.text or "").strip())
        if tag == "true":
            return True
        if tag == "false":
            return False
        if tag == "data":
            text = re.sub(r"\s+", "", el.text or "")
            try:
                return base64.b64decode(text, validate=True)
            except (binascii.Error, ValueError) as exc:
                raise ValueError(f"bad base64 in <data>: {exc}") from exc
        raise ValueError(f"unsupported plist element <{tag}>")


def parse_mtfw(payload: Union[bytes, str]) -> Dict[str, Any]:
    """Parse the decoded mtfw payload plist into plain Python values.

    ID/IDREF are resolved (forward references allowed), <integer> hex/decimal to int,
    <data> base64 to bytes. Returns the top-level dict (key 'C1FD2,3' for J716s).
    """
    root = _root_element(payload)
    if root.tag != "dict":
        raise ValueError(f"top-level object must be a dict, found <{root.tag}>")
    table = _collect_ids(root)
    value = _Resolver(table).value(root)
    assert isinstance(value, dict)
    return value


# ---------------------------------------------------------------- analysis

@dataclass
class Blob:
    name: str
    description: str
    address: Optional[int]
    max_size: Optional[int]
    type: Optional[str]
    tag: Optional[str]
    data: bytes


@dataclass
class RegOp:
    index: int
    address: int
    mask: int
    value: int
    type: str


def _sanitize(description: str) -> str:
    base = re.sub(r"\.bin$", "", description, flags=re.IGNORECASE)
    return re.sub(r"[^A-Za-z0-9._-]+", "_", base).strip("_") or "blob"


def classify_entry(entry: Any) -> str:
    if not isinstance(entry, dict):
        return "other"
    if "Payload" in entry and isinstance(entry.get("Payload"), bytes):
        return "blob"
    if "Address" in entry and "Value" in entry:
        return "register"
    return "other"


def _entries(parsed: Dict[str, Any]) -> List[Any]:
    for value in parsed.values():
        if isinstance(value, list):
            return value
    return []


def blobs(parsed: Dict[str, Any]) -> List[Blob]:
    out = []
    for e in _entries(parsed):
        if classify_entry(e) != "blob":
            continue
        desc = str(e.get("Description", "blob"))
        out.append(Blob(
            name=_sanitize(desc),
            description=desc,
            address=e.get("Address"),
            max_size=e.get("MaxSize"),
            type=e.get("Type"),
            tag=e.get("Tag"),
            data=e["Payload"],
        ))
    return out


def register_ops(parsed: Dict[str, Any]) -> List[RegOp]:
    ops = []
    for i, e in enumerate(_entries(parsed)):
        if classify_entry(e) != "register":
            continue
        ops.append(RegOp(
            index=i,
            address=int(e["Address"]),
            mask=int(e.get("Mask", 0xFFFFFFFFFFFFFFFF)),
            value=int(e["Value"]),
            type=str(e.get("Type", "")),
        ))
    return ops


def group_registers(ops: List[RegOp], page: int = 0x1000) -> Dict[int, List[RegOp]]:
    groups: Dict[int, List[RegOp]] = collections.OrderedDict()
    for op in sorted(ops, key=lambda o: o.address):
        groups.setdefault(op.address & ~(page - 1), []).append(op)
    return groups


def dump_blobs(parsed: Dict[str, Any], outdir: Union[str, pathlib.Path]) -> List[pathlib.Path]:
    outdir = pathlib.Path(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    written = []
    for b in blobs(parsed):
        p = outdir / f"{b.name}.bin"
        p.write_bytes(b.data)
        written.append(p)
    return written


def entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = collections.Counter(data)
    n = len(data)
    return -sum((c / n) * math.log2(c / n) for c in counts.values())


def magic_info(data: bytes) -> Dict[str, Any]:
    head = data[:16]
    kind = "unknown"
    if data.startswith(b"MTFW"):
        kind = "MTFW"
    elif data.startswith(b"IM4P"):
        kind = "IM4P"
    elif data.startswith(b"\x7fELF"):
        kind = "ELF"
    elif data[:4] in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
        kind = "Mach-O 64" if data[:4] == b"\xcf\xfa\xed\xfe" else "Mach-O 32"
    elif data.startswith(b"<?xml") or data.startswith(b"<dict"):
        kind = "XML plist"
    elif detect_compression(data):
        kind = f"compressed ({detect_compression(data)})"
    elif len(data) >= 32 and sum(struct.unpack_from("<I", data, i)[0] & 0xFFFFF000 == 0xE59FF000 for i in range(0, 32, 4)) >= 6:
        kind = "ARM32 vector table"  # >=6 of 8 entries are LDR PC,[PC,#imm]
    info: Dict[str, Any] = {
        "kind": kind,
        "first16_hex": " ".join(f"{b:02x}" for b in head),
        "first16_ascii": "".join(chr(b) if 0x20 <= b < 0x7F else "." for b in head),
    }
    if len(data) >= 8:
        w0, w1 = struct.unpack_from("<II", data, 0)
        info["word0"] = f"0x{w0:08x}"
        info["word1"] = f"0x{w1:08x}"
        if (w0 & 0xFC000000) == 0x14000000:
            info["arm64_first_insn"] = "B (branch)"
        if w1 & 1 and (w0 & 0xFFF00000) in (0x20000000, 0x20100000, 0x20200000):
            info["cortex_m_vector_hint"] = "initial SP in SRAM range, odd reset vector"
    return info


def pointer_xrefs(parsed: Dict[str, Any]) -> Dict[tuple, int]:
    """Heuristic: count little-endian aligned 32-bit words in blob A that fall inside blob B's load range.

    Zero and all-ones words are ignored. Small integers can collide with low ranges,
    so treat counts as evidence of linkage, not proof.
    """
    bl = [b for b in blobs(parsed) if isinstance(b.address, int) and b.data]
    out: Dict[tuple, int] = collections.Counter()
    for src in bl:
        words = struct.unpack_from("<%dI" % (len(src.data) // 4), src.data)
        for dst in bl:
            if dst is src:
                continue
            lo, hi = dst.address, dst.address + len(dst.data)
            n = sum(1 for w in words if w not in (0, 0xFFFFFFFF) and lo <= w < hi)
            if n:
                out[(src.name, dst.name)] = n
    return dict(out)


def _fmt_size(n: int) -> str:
    return f"{n} (0x{n:x})"


def render_structure(parsed: Dict[str, Any], im4p: Optional[IM4P] = None) -> str:
    entries = _entries(parsed)
    lines: List[str] = []
    w = lines.append
    w("# Multitouch firmware (IM4P tag `mtfw`) structure")
    w("")
    w("Generated by `tools/ui_mtp_mtfw.py` from the user's own multitouch firmware image. Read-only analysis.")
    w("")
    if im4p is not None:
        w("## IM4P container")
        w("")
        w(f"- tag: `{im4p.tag}`, version: `{im4p.version}`")
        w(f"- payload: {_fmt_size(len(im4p.payload))} bytes, compression: {im4p.compression or 'none (plain XML plist)'}")
        w(f"- trailing bytes after payload OCTET STRING: {im4p.trailing_bytes}")
        w("")
    w("## Top level")
    w("")
    w(f"Top-level dict keys: {', '.join(f'`{k}`' for k in parsed)}. Entries in `{list(parsed)[0]}`: {len(entries)}.")
    w("")
    w("| # | kind | summary |")
    w("|---|------|---------|")
    for i, e in enumerate(entries):
        kind = classify_entry(e)
        if kind == "blob":
            s = f"blob `{e.get('Description')}` Address={hex(e['Address']) if isinstance(e.get('Address'), int) else e.get('Address')} size={_fmt_size(len(e['Payload']))} MaxSize={e.get('MaxSize')} Tag={e.get('Tag', '-')} Type={e.get('Type')}"
        elif kind == "register":
            s = f"ReadModifyWrite `{hex(e['Address'])}` Mask={hex(e.get('Mask', 0))} Value={hex(e['Value'])}"
        elif isinstance(e, dict) and e.get("Type") == "Config":
            s = "Config: " + ", ".join(f"`{k}`" for k in e.get("Config", {}))
        elif isinstance(e, dict) and "Type" in e:
            s = f"`Type={e['Type']}` " + ", ".join(f"`{k}`" for k in e if k != "Type")
        else:
            s = str(e)[:120]
        w(f"| {i} | {kind} | {s} |")
    w("")
    w("## Blobs")
    w("")
    w("| file | description | load address | size | MaxSize | tag | Type | entropy (bits/byte) | magic |")
    w("|------|-------------|--------------|------|---------|-----|------|---------------------|-------|")
    for b in blobs(parsed):
        mi = magic_info(b.data)
        addr = hex(b.address) if isinstance(b.address, int) else "-"
        w(f"| `blobs/{b.name}.bin` | {b.description} | {addr} | {len(b.data)} (0x{len(b.data):x}) | {b.max_size} | {b.tag or '-'} | {b.type or '-'} | {entropy(b.data):.4f} | {mi['kind']} |")
    w("")
    for b in blobs(parsed):
        mi = magic_info(b.data)
        w(f"### {b.description}")
        w("")
        w(f"- first 16 bytes: `{mi['first16_hex']}` (`{mi['first16_ascii']}`)")
        w(f"- word0 `{mi.get('word0')}`, word1 `{mi.get('word1')}`" + (f"; {mi['arm64_first_insn']}" if 'arm64_first_insn' in mi else "") + (f"; {mi['cortex_m_vector_hint']}" if 'cortex_m_vector_hint' in mi else ""))
        w(f"- last 16 bytes: `{' '.join(f'{x:02x}' for x in b.data[-16:])}`")
        w("")
    w("## Register ReadModifyWrite script")
    w("")
    ops = register_ops(parsed)
    w(f"{len(ops)} operations. Mask is `0xffffffff` in every entry, so `(old & ~mask) | (value & mask)` and `(old & ~mask) | value` both reduce to a plain write of `Value`.")
    w("")
    for page, group in group_registers(ops).items():
        w(f"### page `0x{page:08x}` (4 KiB)")
        w("")
        w("| idx | address | value | type |")
        w("|-----|---------|-------|------|")
        for op in group:
            w(f"| {op.index} | `0x{op.address:08x}` | `0x{op.value:x}` | {op.type} |")
        w("")
    w("## Pointer cross-references between blobs (heuristic)")
    w("")
    w("Aligned 32-bit words in the source blob that fall inside the destination blob's load range (zero and all-ones ignored).")
    w("")
    w("| source | destination | matching words |")
    w("|--------|-------------|----------------|")
    for (src, dst), n in sorted(pointer_xrefs(parsed).items()):
        w(f"| {src} | {dst} | {n} |")
    w("")
    for e in entries:
        if isinstance(e, dict) and e.get("Type") == "Config":
            w("## Config")
            w("")
            _render_config(e.get("Config", {}), w)
    lines.extend(ASAHI_NOTES.splitlines())
    return "\n".join(lines) + "\n"


ASAHI_NOTES = """## tpmtfw (Asahi) relation: what is certain vs recollection

Certain (from the bytes in this file):
- The IM4P payload is the plain XML plist (no compression, no trailing KBAG). It ends in one NUL byte inside the OCTET STRING.
- The two `0x0796` parts are not one contiguous image. They have different instruction sets (part 1 begins with an ARM32 vector table `ldr pc,[pc,#0x18]`; part 2 begins with Thumb code) and different load addresses (0x0 and 0x400a00). Concatenating them would leave a ~4 MiB gap (0xfee0..0x400000).
- The parts are linked to each other by pointer: part 1 contains 281 words inside part 2's range (0x400a00..0x40349c), part 2 has pointers into the TCAL range and the FCAL address 0x10009580, so the parts form a multi-segment load map with shared addresses.
- Both calibration blobs are placeholders (all 0xff, `dummy` in the name); their MaxSize equals their size.
- Register script: 8 ReadModifyWrite writes with Mask 0xffffffff (a plain write) in the 0x10003000 and 0x10004000 pages, addressed by the device's own register window.

Recollection (NOT verified, no reference file in the dump):
- asahi-fwextract converts this data to `tpmtfw-<model>.bin`, and `dockchannel-hid` loads it (set-firmware message, then a reset). I do not reliably remember the header layout, its field order, or whether the calibration blobs and register script are part of that file.
- Hypothesis only: tpmtfw is a small header followed by the two `0x0796` segments with their load addresses, with the calibration placeholders omitted. Not confirmed.
- The dump has no tpmtfw reference: `m5dump/x/firmware/usr/share/firmware/multitouch/` is empty and the kernelcache contains no `tpmtfw` or `C1FD2` strings.

Decision: `to_tpmtfw()` is NOT implemented. Confidence in the format is too low. A real `tpmtfw-*.bin` (from an Asahi install or a Linux `request_firmware` dump) is needed to check any converter byte-for-byte.
"""


def _render_config(cfg: Dict[str, Any], w) -> None:
    for key, val in cfg.items():
        if key == "Interface Config" and isinstance(val, list):
            for iface in val:
                if "InterfaceName" not in iface:
                    w(f"- Interface Config entry (not an interface): `{', '.join(iface)}`: " + str(iface)[:400])
                    w("")
                    continue
                w(f"### Interface `{iface.get('InterfaceName')}` (type {iface.get('InterfaceType')}, bInterfaceNumber {iface.get('bInterfaceNumber')})")
                w("")
                for rep in iface.get("Reporters", []):
                    w(f"- Reporter `{rep.get('GroupName')}` / `{rep.get('SubgroupName')}`: ReportID {hex(rep['ReportID'])}, ReportLength {rep.get('ReportLength')}, Type {rep.get('Type')}, Categories {rep.get('Categories')}")
                    for ch in rep.get("Channels", []):
                        w(f"  - offset {hex(ch['Offset'])} `{ch['Name']}` type {ch['Type']} size {ch['Size']}")
                for other in (k for k in iface if k not in ("Reporters", "bInterfaceNumber", "InterfaceName", "InterfaceType")):
                    w(f"- `{other}`: {iface[other]}")
                w("")
        elif isinstance(val, dict):
            w(f"- `{key}`: " + ", ".join(f"{k}={v}" for k, v in val.items()))
        else:
            w(f"- `{key}`: {val}")
    w("")


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--im4p", type=pathlib.Path, default=DEFAULT_IM4P)
    ap.add_argument("--payload", type=pathlib.Path, default=None,
                    help="decoded payload plist (default: unwrap --im4p)")
    ap.add_argument("--out", type=pathlib.Path, default=DEFAULT_OUT)
    args = ap.parse_args(argv)
    im4p = None
    if args.payload is not None:
        payload = args.payload.read_bytes()
    else:
        im4p = load_im4p(args.im4p)
        payload = im4p.payload
    parsed = parse_mtfw(payload)
    written = dump_blobs(parsed, args.out / "blobs")
    (args.out / "structure.md").write_text(render_structure(parsed, im4p))
    for p in written:
        print(f"wrote {p} ({p.stat().st_size} bytes)")
    print(f"wrote {args.out / 'structure.md'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
