# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""NTFS-only helpers for test_ntfs.py: image builders and metadata surgery.

The volumes are made by mkntfs + libntfs-3g (fsimg.make_ntfs, tools/ntfs_mutate.c). Where
ntfs-3g cannot be coaxed into a layout (sparse files, huge offsets, a runlist spread over
$ATTRIBUTE_LIST extension records, flipped attribute flags, hostile metadata) the layout is
crafted here by patching an otherwise valid image, and every crafted image is re-read with
the independent oracles (ntfscat / ntfsinfo) before the reader under test is trusted on it.
Everything below is written from the public NTFS on-disk format.
"""

import os
import random
import re
import struct
import subprocess
import tempfile
from pathlib import Path

import fsimg

ATTR_STANDARD_INFORMATION = 0x10
ATTR_LIST = 0x20
ATTR_FILE_NAME = 0x30
ATTR_DATA = 0x80
ATTR_INDEX_ROOT = 0x90
ATTR_INDEX_ALLOCATION = 0xA0
ATTR_BITMAP = 0xB0
ATTR_END = 0xFFFFFFFF


def u16(buf, off):
    return struct.unpack_from("<H", buf, off)[0]


def u32(buf, off):
    return struct.unpack_from("<I", buf, off)[0]


def u64(buf, off):
    return struct.unpack_from("<Q", buf, off)[0]


def s64(buf, off):
    return struct.unpack_from("<q", buf, off)[0]


# --- runlists ---------------------------------------------------------------------------
def decode_runs(data):
    """Mapping pairs -> [(length, lcn or None for a hole)]."""
    runs, pos, lcn = [], 0, 0
    while pos < len(data) and data[pos]:
        header = data[pos]
        length_size, offset_size = header & 15, header >> 4
        length = int.from_bytes(data[pos + 1:pos + 1 + length_size], "little")
        if offset_size:
            delta = int.from_bytes(data[pos + 1 + length_size:pos + 1 + length_size + offset_size],
                                   "little", signed=True)
            lcn += delta
            runs.append((length, lcn))
        else:
            runs.append((length, None))
        pos += 1 + length_size + offset_size
    return runs


def encode_runs(runs, pad=8):
    out, prev = bytearray(), 0
    for length, lcn in runs:
        length_size = 1
        while length >= 1 << (8 * length_size - 1):  # keep the top bit clear: some decoders
            length_size += 1                          # read the length as signed
        if lcn is None:
            out.append(length_size)
            out += length.to_bytes(length_size, "little")
            continue
        delta = lcn - prev
        offset_size = 1
        while not -(1 << (8 * offset_size - 1)) <= delta < 1 << (8 * offset_size - 1):
            offset_size += 1
        out.append(length_size | offset_size << 4)
        out += length.to_bytes(length_size, "little")
        out += delta.to_bytes(offset_size, "little", signed=True)
        prev = lcn
    out.append(0)
    while len(out) % pad:
        out.append(0)
    return bytes(out)


# --- records ------------------------------------------------------------------------------
def remove_fixups(record):
    usa_offset, usa_count = struct.unpack_from("<HH", record, 4)
    sequence = bytes(record[usa_offset:usa_offset + 2])
    for index in range(1, usa_count):
        end = index * 512
        if bytes(record[end - 2:end]) != sequence:
            raise ValueError("update sequence mismatch")
        record[end - 2:end] = record[usa_offset + 2 * index:usa_offset + 2 * index + 2]


def add_fixups(record):
    usa_offset, usa_count = struct.unpack_from("<HH", record, 4)
    sequence = bytes(record[usa_offset:usa_offset + 2])
    for index in range(1, usa_count):
        end = index * 512
        record[usa_offset + 2 * index:usa_offset + 2 * index + 2] = record[end - 2:end]
        record[end - 2:end] = sequence


def attributes(record):
    """Attribute descriptors of a record without fixups: dicts with offset/type/name/..."""
    offset, found = u16(record, 0x14), []
    while u32(record, offset) != ATTR_END:
        length = u32(record, offset + 4)
        attr = {"off": offset, "type": u32(record, offset), "len": length,
                "nonres": record[offset + 8], "name_len": record[offset + 9],
                "name_off": u16(record, offset + 10), "flags": u16(record, offset + 12),
                "inst": u16(record, offset + 14)}
        attr["name"] = bytes(record[offset + attr["name_off"]:
                                    offset + attr["name_off"] + 2 * attr["name_len"]]
                             ).decode("utf-16le")
        if attr["nonres"]:
            attr.update(lowest=u64(record, offset + 0x10), highest=s64(record, offset + 0x18),
                        mp_off=u16(record, offset + 0x20), alloc=u64(record, offset + 0x28),
                        size=u64(record, offset + 0x30), init=u64(record, offset + 0x38))
        else:
            attr.update(val_len=u32(record, offset + 0x10), val_off=u16(record, offset + 0x14))
        found.append(attr)
        offset += length
    return found


def find_attr(record, attr_type, name=""):
    for attr in attributes(record):
        if attr["type"] == attr_type and attr["name"] == name:
            return attr
    return None


def nonresident_attr(attr_type, runs, size, allocated, initialized, lowest=0, highest=None,
                     name="", flags=0, instance=0, compressed=None, comp_unit=0):
    """A non-resident attribute record (header 0x40, or 0x48 with a compressed size)."""
    header = 0x48 if compressed is not None else 0x40
    encoded_name = name.encode("utf-16le")
    name_off = header
    mapping_off = (header + len(encoded_name) + 7) & ~7
    pairs = encode_runs(runs)
    length = mapping_off + len(pairs)
    if highest is None:
        highest = lowest + sum(count for count, _ in runs) - 1
    out = bytearray(length)
    struct.pack_into("<IIBBHHH", out, 0, attr_type, length, 1, len(name), name_off if name else 0,
                     flags, instance)
    struct.pack_into("<QQHB", out, 0x10, lowest, highest & (2**64 - 1), mapping_off, comp_unit)
    struct.pack_into("<QQQ", out, 0x28, allocated, size, initialized)
    if compressed is not None:
        struct.pack_into("<Q", out, 0x40, compressed)
    out[name_off:name_off + len(encoded_name)] = encoded_name
    out[mapping_off:] = pairs
    return bytes(out)


def resident_attr(attr_type, value, name="", flags=0, instance=0, indexed=0):
    encoded_name = name.encode("utf-16le")
    value_off = (0x18 + len(encoded_name) + 7) & ~7
    length = (value_off + len(value) + 7) & ~7
    out = bytearray(length)
    struct.pack_into("<IIBBHHH", out, 0, attr_type, length, 0, len(name), 0x18 if name else 0,
                     flags, instance)
    struct.pack_into("<IHB", out, 0x10, len(value), value_off, indexed)
    out[0x18:0x18 + len(encoded_name)] = encoded_name
    out[value_off:value_off + len(value)] = value
    return bytes(out)


def rebuild_record(record, chunks, next_instance=None):
    """Re-lay the attribute area of *record* from attribute byte strings (in order)."""
    first = u16(record, 0x14)
    out = bytearray(record[:first])
    for chunk in chunks:
        out += chunk
    out += struct.pack("<II", ATTR_END, 0)
    used = len(out)
    allocated = u32(record, 0x1C)
    if used > allocated:
        raise ValueError(f"record overflow: {used} > {allocated}")
    struct.pack_into("<I", out, 0x18, used)
    if next_instance is not None:
        struct.pack_into("<H", out, 0x28, next_instance)
    out += bytes(len(record) - len(out))
    return out


# --- image access ---------------------------------------------------------------------------
class NtfsImage:
    """Read/write access to an NTFS image file (sparse-friendly: pread/pwrite only)."""

    def __init__(self, path):
        self.path = str(path)
        self.fd = os.open(self.path, os.O_RDWR)
        boot = os.pread(self.fd, 512, 0)
        self.bps = u16(boot, 11)
        sectors = boot[13]
        self.cluster = self.bps * (sectors if sectors <= 0x80 else 1 << (256 - sectors))
        self.total_sectors = u64(boot, 0x28)
        self.mft_lcn = u64(boot, 0x30)
        value = struct.unpack_from("<b", boot, 0x40)[0]
        self.record_size = value * self.cluster if value > 0 else 1 << -value
        value = struct.unpack_from("<b", boot, 0x44)[0]
        self.index_size = value * self.cluster if value > 0 else 1 << -value
        self.mft_runs = [(8, self.mft_lcn)]  # (covers record 0) until it says otherwise
        record = self.read_record(0)
        data = find_attr(record, ATTR_DATA)
        self.mft_runs = decode_runs(bytes(record[data["off"] + data["mp_off"]:
                                                  data["off"] + data["len"]]))
        self.mft_size = data["size"]

    def close(self):
        os.close(self.fd)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def read(self, offset, size):
        data = os.pread(self.fd, size, offset)
        return data + bytes(size - len(data))

    def write(self, offset, data):
        os.pwrite(self.fd, data, offset)

    def clusters(self, lcn, count):
        return self.read(lcn * self.cluster, count * self.cluster)

    # -- MFT records
    def record_chunks(self, number):
        offset, left, pieces = number * self.record_size, self.record_size, []
        while left:
            vcn, within = divmod(offset, self.cluster)
            start = 0
            for length, lcn in self.mft_runs:
                if vcn < start + length:
                    take = min(left, (start + length - vcn) * self.cluster - within)
                    pieces.append(((lcn + vcn - start) * self.cluster + within, take))
                    offset += take
                    left -= take
                    break
                start += length
            else:
                raise ValueError(f"record {number} is outside $MFT")
        return pieces

    def read_record(self, number):
        record = bytearray(b"".join(self.read(o, n) for o, n in self.record_chunks(number)))
        if record[:4] != b"FILE":
            raise ValueError(f"record {number}: bad magic {bytes(record[:4])!r}")
        remove_fixups(record)
        return record

    def write_record(self, number, record):
        data = bytearray(record)
        add_fixups(data)
        position = 0
        for offset, size in self.record_chunks(number):
            self.write(offset, bytes(data[position:position + size]))
            position += size

    # -- attribute data
    def attr_data(self, record, attr):
        """The bytes of a resident, or non-resident (runs read through), attribute."""
        if not attr["nonres"]:
            return bytes(record[attr["off"] + attr["val_off"]:
                                attr["off"] + attr["val_off"] + attr["val_len"]])
        runs = decode_runs(bytes(record[attr["off"] + attr["mp_off"]:attr["off"] + attr["len"]]))
        out = bytearray()
        for length, lcn in runs:
            out += bytes(length * self.cluster) if lcn is None else self.clusters(lcn, length)
        return bytes(out[:attr["size"]])

    def write_attr_data(self, number, attr_type, name, offset, data):
        """Overwrite bytes inside a resident or non-resident attribute (no resizing)."""
        record = self.read_record(number)
        attr = find_attr(record, attr_type, name)
        if not attr["nonres"]:
            start = attr["off"] + attr["val_off"] + offset
            record[start:start + len(data)] = data
            self.write_record(number, record)
            return
        runs = decode_runs(bytes(record[attr["off"] + attr["mp_off"]:attr["off"] + attr["len"]]))
        position = 0
        for length, lcn in runs:
            span = length * self.cluster
            if offset < position + span and offset + len(data) > position:
                lo, hi = max(offset, position), min(offset + len(data), position + span)
                self.write(lcn * self.cluster + (lo - position), data[lo - offset:hi - offset])
            position += span

    def data_run_map(self, record):
        """Unnamed $DATA clusters of a record, in file order: [lcn, ...] (holes unsupported)."""
        attr = find_attr(record, ATTR_DATA)
        lcns = []
        for length, lcn in decode_runs(bytes(record[attr["off"] + attr["mp_off"]:
                                                    attr["off"] + attr["len"]])):
            assert lcn is not None
            lcns.extend(range(lcn, lcn + length))
        return attr, lcns

    # -- MFT bookkeeping
    def free_records(self, count):
        """Record numbers whose $MFT bitmap bit is clear (and that lie inside $MFT)."""
        record = self.read_record(0)
        bitmap = self.attr_data(record, find_attr(record, ATTR_BITMAP))
        free = [n for n in range(24, self.mft_size // self.record_size)
                if not bitmap[n >> 3] >> (n & 7) & 1]
        if len(free) < count:
            raise ValueError(f"only {len(free)} free MFT records, need {count}")
        return free[:count]

    def set_record_in_use(self, number):
        record = self.read_record(0)
        bitmap = self.attr_data(record, find_attr(record, ATTR_BITMAP))
        byte = bitmap[number >> 3] | 1 << (number & 7)
        self.write_attr_data(0, ATTR_BITMAP, "", number >> 3, bytes([byte]))


# --- oracles --------------------------------------------------------------------------------
def _run(tool, *args, **kwargs):
    return subprocess.run([str(tool), *map(str, args)], capture_output=True,
                          env=fsimg._ntfs_env(), **kwargs)


def inode_of(image, path):
    """MFT record number of *path*, from ntfsinfo (independent of the reader under test)."""
    run = _run(fsimg.TOOLS / "ntfs-3g/usr/bin/ntfsinfo", "-F", path, image, text=True)
    match = re.search(r"Dumping Inode (\d+)", run.stdout)
    if run.returncode or not match:
        raise RuntimeError(f"ntfsinfo -F {path}: {run.stdout}{run.stderr}")
    return int(match.group(1))


def ntfsls(image, path="/"):
    """Names ntfsls lists in a directory (the independent oracle for directory contents)."""
    run = _run(fsimg.NTFS_LS, "-p", path, image, text=True)
    if run.returncode:
        raise RuntimeError(f"ntfsls {path}: {run.stderr}")
    return run.stdout.splitlines()


def ntfsinfo(image, path):
    run = _run(fsimg.TOOLS / "ntfs-3g/usr/bin/ntfsinfo", "-F", path, "-v", image, text=True)
    return run.stdout


def ntfscat_stream(image, path):
    """Popen of ntfscat writing the file to stdout (the caller consumes and wait()s)."""
    return subprocess.Popen([str(fsimg.NTFS_CAT), str(image), path], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, env=fsimg._ntfs_env())


def ntfscat(image, path):
    run = _run(fsimg.NTFS_CAT, image, path)
    if run.returncode:
        raise RuntimeError(f"ntfscat {path}: {run.stderr.decode(errors='replace')}")
    return run.stdout


# --- helper tool build ------------------------------------------------------------------------
def build_mutate_tool(directory):
    """Compile efi/tests/tools/ntfs_mutate.c against libntfs-3g (headers: ntfs-3g-dev)."""
    include = fsimg.TOOLS / "ntfs-3g-dev/usr/include/ntfs-3g"
    library = fsimg.NTFS_LIB / "libntfs-3g.so.89"
    if not include.exists() or not library.exists():
        raise RuntimeError("ntfs-3g-dev headers missing: run efi/tests/fetch_fs_tools.sh")
    output = Path(directory) / "ntfs_mutate"
    result = subprocess.run(
        ["gcc", "-O2", "-Wall", "-Wextra", f"-I{include}", str(fsimg.ROOT / "efi/tests/tools/ntfs_mutate.c"),
         str(library), f"-Wl,-rpath,{fsimg.NTFS_LIB}", "-o", str(output)],
        capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(result.stderr)
    return output


def mutate(tool, image, command, *args):
    run = subprocess.run([str(tool), command, str(image), *map(str, args)], capture_output=True,
                         text=True, env=fsimg._ntfs_env())
    if run.returncode:
        raise RuntimeError(f"ntfs_mutate {command} failed: {run.stdout}{run.stderr}")
    return run.stdout


# --- directory indexes ----------------------------------------------------------------------------
def index_entries(node, start, end):
    """Entries of an index node: [(name or None, ref, flags, child_vcn or None)]."""
    entries, pos = [], start
    while pos + 0x10 <= end:
        length, key_len, flags = struct.unpack_from("<HHH", node, pos + 8)
        ref = u64(node, pos) & 0xFFFFFFFFFFFF
        name = None
        if key_len:
            chars = node[pos + 0x10 + 0x40]
            name = bytes(node[pos + 0x10 + 0x42:pos + 0x10 + 0x42 + 2 * chars]).decode("utf-16le")
        child = u64(node, pos + length - 8) if flags & 1 else None
        entries.append((name, ref, flags, child))
        if flags & 2 or not length:
            break
        pos += length
    return entries


class Directory:
    """$I30 of one directory, parsed straight from the image."""

    def __init__(self, image, record_number):
        self.image = image
        self.number = record_number
        self.record = image.read_record(record_number)
        root = find_attr(self.record, ATTR_INDEX_ROOT, "$I30")
        value = self.record[root["off"] + root["val_off"]:
                            root["off"] + root["val_off"] + root["val_len"]]
        self.block_size = u32(value, 8)
        entries, total = u32(value, 0x10), u32(value, 0x14)
        self.root_entries = index_entries(value, 0x10 + entries, 0x10 + total)
        self.alloc_attr = find_attr(self.record, ATTR_INDEX_ALLOCATION, "$I30")
        self.bitmap_attr = find_attr(self.record, ATTR_BITMAP, "$I30")
        self.blocks = []
        if self.alloc_attr:
            data = image.attr_data(self.record, self.alloc_attr)
            self.bitmap = image.attr_data(self.record, self.bitmap_attr)
            for number in range(len(data) // self.block_size):
                block = bytearray(data[number * self.block_size:(number + 1) * self.block_size])
                remove_fixups(block)
                entries, total = u32(block, 0x18), u32(block, 0x1C)
                self.blocks.append((number, index_entries(block, 0x18 + entries, 0x18 + total)))

    def in_use(self, block):
        return bool(self.bitmap[block >> 3] >> (block & 7) & 1)

    def child_block(self, vcn):
        unit = self.image.cluster if self.block_size >= self.image.cluster else 512
        return vcn * unit // self.block_size

    def depth(self):
        """Number of B-tree levels (1 = everything in the root)."""
        by_number = dict(self.blocks)

        def walk(entries, level, seen):
            deepest = level
            for _, _, flags, child in entries:
                if flags & 1:
                    block = self.child_block(child)
                    assert block not in seen, "cycle in the index"
                    deepest = max(deepest, walk(by_number[block], level + 1, seen | {block}))
            return deepest

        return walk(self.root_entries, 1, set())

    def leaf_blocks(self):
        return [number for number, entries in self.blocks
                if self.in_use(number) and not any(e[2] & 1 for e in entries)]

    def clear_bitmap_bit(self, block):
        byte = self.bitmap[block >> 3] & ~(1 << (block & 7)) & 0xFF
        self.image.write_attr_data(self.number, ATTR_BITMAP, "$I30", block >> 3, bytes([byte]))


# --- crafted layouts ----------------------------------------------------------------------------------
def attribute_list_entry(attr_type, name, vcn, record, sequence, instance):
    encoded = name.encode("utf-16le")
    length = (0x1A + len(encoded) + 7) & ~7
    out = bytearray(length)
    struct.pack_into("<IHBBQQH", out, 0, attr_type, length, len(name), 0x1A if name else 0, vcn,
                     record | sequence << 48, instance)
    out[0x1A:0x1A + len(encoded)] = encoded
    return bytes(out)


def extension_record(size, number, base, base_sequence, chunk, next_instance=1):
    """A bare extension MFT record holding one attribute (fixups are added on write)."""
    usa_count = size // 512 + 1
    first = (0x30 + 2 * usa_count + 7) & ~7
    record = bytearray(size)
    record[0:4] = b"FILE"
    struct.pack_into("<HH", record, 4, 0x30, usa_count)
    struct.pack_into("<HHHH", record, 0x10, 1, 0, first, 1)
    struct.pack_into("<Q", record, 0x20, base | base_sequence << 48)
    struct.pack_into("<H", record, 0x28, next_instance)
    struct.pack_into("<I", record, 0x2C, number)
    record[0x30:0x32] = b"\x01\x00"
    body = bytes(chunk) + struct.pack("<II", ATTR_END, 0)
    record[first:first + len(body)] = body
    struct.pack_into("<II", record, 0x18, first + len(body), size)
    return record


def split_runs(runs, first_limit, limit):
    """Group runs into extents whose encoded mapping pairs stay within the byte limits."""
    groups, current = [], []
    for run in runs:
        budget = first_limit if not groups else limit
        if current and len(encode_runs(current + [run], pad=1)) + 1 > budget:
            groups.append(current)
            current = []
        current.append(run)
    groups.append(current)
    return groups


def craft_fragmented(image_path, path, seed=1, piece_max=3, first_limit=40, limit=600):
    """Re-lay out the (contiguous) $DATA of *path* in place: its clusters are permuted in
    pieces of 1..piece_max clusters and the runlist is spread over the base record and a chain
    of $ATTRIBUTE_LIST extension records. Returns (runs, extent_count)."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, path)
        record = img.read_record(number)
        data, lcns = img.data_run_map(record)
        total = len(lcns)
        rnd = random.Random(seed)
        pieces, vcn = [], 0
        while vcn < total:
            length = min(rnd.randint(1, piece_max), total - vcn)
            pieces.append((vcn, length))
            vcn += length
        rnd.shuffle(pieces)
        old = [img.clusters(lcn, 1) for lcn in lcns]
        mapping, slot = [None] * total, 0
        for start, length in pieces:
            for j in range(length):
                mapping[start + j] = lcns[slot + j]
                img.write(lcns[slot + j] * img.cluster, old[start + j])
            slot += length
        runs = []
        for lcn in mapping:
            if runs and runs[-1][1] + runs[-1][0] == lcn:
                runs[-1] = (runs[-1][0] + 1, runs[-1][1])
            else:
                runs.append((1, lcn))

        groups = split_runs(runs, first_limit, limit)
        spare = img.free_records(len(groups) - 1)
        sequence = u16(record, 0x10)
        next_instance = u16(record, 0x28)
        list_instance = next_instance
        # extent attribute records (the first stays in the base record)
        starts, vcn = [], 0
        for group in groups:
            starts.append(vcn)
            vcn += sum(length for length, _ in group)
        extent_chunks = []
        for index, group in enumerate(groups):
            first = index == 0
            extent_chunks.append(nonresident_attr(
                ATTR_DATA, group, data["size"] if first else 0, data["alloc"] if first else 0,
                data["init"] if first else 0, lowest=starts[index], flags=data["flags"],
                instance=data["inst"] if first else 0))
        entries = []
        for attr in attributes(record):
            if attr["type"] != ATTR_DATA:
                entries.append((attr["type"], attr["name"], 0, number, sequence, attr["inst"]))
        for index in range(len(groups)):
            owner = number if index == 0 else spare[index - 1]
            entries.append((ATTR_DATA, "", starts[index], owner, sequence if index == 0 else 1,
                            data["inst"] if index == 0 else 0))
        entries.sort(key=lambda e: (e[0], e[1], e[2]))
        value = b"".join(attribute_list_entry(*entry) for entry in entries)
        chunks = []
        for attr in attributes(record):
            if attr["type"] == ATTR_DATA:
                continue
            chunks.append(bytes(record[attr["off"]:attr["off"] + attr["len"]]))
        chunks.append(resident_attr(ATTR_LIST, value, instance=list_instance))
        chunks.append(extent_chunks[0])
        chunks.sort(key=lambda c: u32(c, 0))
        for index in range(1, len(groups)):
            img.write_record(spare[index - 1], extension_record(
                img.record_size, spare[index - 1], number, sequence, extent_chunks[index]))
            img.set_record_in_use(spare[index - 1])
        img.write_record(number, rebuild_record(record, chunks, list_instance + 1))
        return runs, len(groups)


# --- windows of pattern data in an otherwise zero file --------------------------------------------------
def window_bytes(windows, start, length):
    """Expected bytes [start, start+length) of a file that is zero except for *windows*,
    each (window_start, window_length, mul, add): byte at p is (p * mul + add) & 0xff."""
    out = bytearray(length)
    for w_start, w_length, mul, add in windows:
        lo, hi = max(start, w_start), min(start + length, w_start + w_length)
        if lo < hi:
            out[lo - start:hi - start] = bytes((p * mul + add) & 0xFF for p in range(lo, hi))
    return bytes(out)


def touched_clusters(windows, cluster):
    """Sorted VCNs of every cluster that holds any window byte."""
    vcns = set()
    for w_start, w_length, _, _ in windows:
        if w_length:
            vcns.update(range(w_start // cluster, (w_start + w_length - 1) // cluster + 1))
    return sorted(vcns)


def staged_window_file(windows, cluster):
    """The data of the touched clusters back to back: what ntfs-3g stores as a plain file
    that craft_sparse() then re-maps to the right virtual offsets."""
    return b"".join(window_bytes(windows, vcn * cluster, cluster)
                    for vcn in touched_clusters(windows, cluster))


def patch_data_attr(image_path, path, patch):
    """Read-modify-write of the base record of *path*: patch(record, data_attr)."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, path)
        record = img.read_record(number)
        attr = find_attr(record, ATTR_DATA)
        patch(record, attr)
        img.write_record(number, record)


def craft_sparse(image_path, path, size, windows):
    """Re-map the staged file *path* (staged_window_file) as a sparse file of *size* bytes:
    holes everywhere except the touched clusters, plus a trailing hole to the allocation."""
    with NtfsImage(image_path) as img:
        cluster = img.cluster
        number = inode_of(image_path, path)
        record = img.read_record(number)
        data, source = img.data_run_map(record)
        vcns = touched_clusters(windows, cluster)
        assert len(source) == len(vcns), (len(source), len(vcns))
        total = -(-size // cluster)
        runs, position, index = [], 0, 0
        while index < len(vcns):
            if vcns[index] > position:
                runs.append((vcns[index] - position, None))
            length = 1
            while (index + length < len(vcns) and vcns[index + length] == vcns[index] + length
                   and source[index + length] == source[index] + length):
                length += 1
            runs.append((length, source[index]))
            position = vcns[index] + length
            index += length
        if total > position:
            runs.append((total - position, None))
        assert sum(length for length, _ in runs) == total
        new = nonresident_attr(ATTR_DATA, runs, size, total * cluster, size,
                               flags=data["flags"] | 0x8000, instance=data["inst"],
                               compressed=len(vcns) * cluster, comp_unit=4)
        info = find_attr(record, ATTR_STANDARD_INFORMATION)
        attributes_at = info["off"] + info["val_off"] + 0x20  # file attributes: add "sparse"
        struct.pack_into("<I", record, attributes_at, u32(record, attributes_at) | 0x200)
        chunks = [bytes(record[a["off"]:a["off"] + a["len"]]) for a in attributes(record)
                  if a["type"] != ATTR_DATA]
        chunks.append(new)
        chunks.sort(key=lambda c: u32(c, 0))
        img.write_record(number, rebuild_record(record, chunks))
        return runs


def craft_empty_nonresident(image_path, path):
    """Turn the $DATA of *path* into a non-resident attribute of size 0 with no clusters (what
    truncating a file to zero leaves behind)."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, path)
        record = img.read_record(number)
        data = find_attr(record, ATTR_DATA)
        new = nonresident_attr(ATTR_DATA, [], 0, 0, 0, highest=-1, instance=data["inst"])
        chunks = [bytes(record[a["off"]:a["off"] + a["len"]]) for a in attributes(record)
                  if a["type"] != ATTR_DATA]
        chunks.append(new)
        chunks.sort(key=lambda c: u32(c, 0))
        img.write_record(number, rebuild_record(record, chunks))


def verify_with_ntfscat(image, path, size, windows, chunk=8 << 20):
    """Stream the whole file through ntfscat (independent reader) and compare with the
    expected zero-plus-windows content, without ever holding more than one chunk."""
    process = ntfscat_stream(image, path)
    zero = bytes(chunk)
    position = 0
    try:
        while True:
            data = process.stdout.read(chunk)
            if not data:
                break
            expected = zero[:len(data)] if not any(
                w_start < position + len(data) and position < w_start + w_length
                for w_start, w_length, _, _ in windows) else window_bytes(windows, position,
                                                                           len(data))
            if data != expected:
                raise AssertionError(f"ntfscat disagrees with the crafted layout near {position}")
            position += len(data)
    finally:
        process.stdout.close()
        process.wait()
        process.stderr.close()
    if position != size:
        raise AssertionError(f"ntfscat produced {position} bytes, expected {size}")


# --- hostile-image surgery -----------------------------------------------------------------------------
def patch_file(image_path, offset, data):
    fd = os.open(str(image_path), os.O_RDWR)
    try:
        os.pwrite(fd, data, offset)
    finally:
        os.close(fd)


def patch_record(image_path, number, patch):
    """patch(img, record) on the fixup-free record; written back with fixups re-applied."""
    with NtfsImage(image_path) as img:
        record = img.read_record(number)
        patch(img, record)
        img.write_record(number, record)


def rewrite_runs(image_path, path, runs, size=None, allocated=None, initialized=None,
                 highest=None):
    """Replace the runlist of the unnamed $DATA of *path* (sizes kept unless given)."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, path)
        record = img.read_record(number)
        data = find_attr(record, ATTR_DATA)
        new = nonresident_attr(
            ATTR_DATA, runs, data["size"] if size is None else size,
            data["alloc"] if allocated is None else allocated,
            data["init"] if initialized is None else initialized, flags=data["flags"],
            instance=data["inst"], highest=highest)
        chunks = [bytes(record[a["off"]:a["off"] + a["len"]]) for a in attributes(record)
                  if a["type"] != ATTR_DATA]
        chunks.append(new)
        chunks.sort(key=lambda c: u32(c, 0))
        img.write_record(number, rebuild_record(record, chunks))
        return decode_runs(encode_runs(runs))


def root_entry_positions(record):
    """[(offset in record, entry dict)] of the $INDEX_ROOT entries of a directory record."""
    root = find_attr(record, ATTR_INDEX_ROOT, "$I30")
    base = root["off"] + root["val_off"]
    entries, total = u32(record, base + 0x10), u32(record, base + 0x14)
    pos, out = base + 0x10 + entries, []
    while pos < base + 0x10 + total:
        length, key_len, flags = struct.unpack_from("<HHH", record, pos + 8)
        name = None
        if key_len:
            chars = record[pos + 0x10 + 0x40]
            name = bytes(record[pos + 0x20 + 0x32:pos + 0x20 + 0x32 + 2 * chars]
                         ).decode("utf-16le")
        out.append((pos, {"name": name, "length": length, "flags": flags,
                          "ref": u64(record, pos)}))
        if flags & 2 or not length:
            break
        pos += length
    return out


def block_entry_positions(block, entries_at=0x18):
    pos = entries_at + u32(block, entries_at)
    end = entries_at + u32(block, entries_at + 4)
    out = []
    while pos + 0x10 <= end:
        length, key_len, flags = struct.unpack_from("<HHH", block, pos + 8)
        chars = block[pos + 0x10 + 0x40] if key_len else 0
        name = bytes(block[pos + 0x10 + 0x42:pos + 0x10 + 0x42 + 2 * chars]).decode("utf-16le")
        out.append((pos, {"name": name, "length": length, "flags": flags}))
        if flags & 2 or not length:
            break
        pos += length
    return out


def patch_index_block(image_path, directory_path, block_number, patch):
    """patch(block) on the fixup-free bytes of one $INDEX_ALLOCATION block of a directory."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, directory_path)
        record = img.read_record(number)
        attr = find_attr(record, ATTR_INDEX_ALLOCATION, "$I30")
        size = u32(record, find_attr(record, ATTR_INDEX_ROOT, "$I30")["off"] +
                   find_attr(record, ATTR_INDEX_ROOT, "$I30")["val_off"] + 8)
        data = bytearray(img.attr_data(record, attr))
        block = bytearray(data[block_number * size:(block_number + 1) * size])
        remove_fixups(block)
        patch(block)
        add_fixups(block)
        img.write_attr_data(number, ATTR_INDEX_ALLOCATION, "$I30", block_number * size,
                            bytes(block))


def device_offset(img, number, offset):
    """Device byte offset of byte *offset* of MFT record *number*."""
    for start, size in img.record_chunks(number):
        if offset < size:
            return start + offset
        offset -= size
    raise ValueError("offset outside the record")


def metadata_ranges(image_path, paths):
    """Device (offset, length) areas worth mutating for the files at *paths*: the boot sector,
    the used part of every MFT record involved (plus the sector-end fixup bytes), attribute
    headers and runlists, extension records and the in-use index blocks of every directory
    on the way."""
    ranges = [(0, 512)]
    with NtfsImage(image_path) as img:
        numbers, dirs = {0, 5}, set()
        for path in paths:
            try:
                numbers.add(inode_of(image_path, path))
            except RuntimeError:
                continue
        for number in sorted(numbers):
            record = img.read_record(number)
            if record[0x16] & 2:
                dirs.add(number)
            lists = [a for a in attributes(record) if a["type"] == ATTR_LIST]
            for attr in lists:
                value = img.attr_data(record, attr)
                pos = 0
                while pos + 0x1A <= len(value):
                    length = u16(value, pos + 4)
                    if length < 0x1A:
                        break
                    ref = u64(value, pos + 0x10) & 0xFFFFFFFFFFFF
                    if ref != number:
                        numbers.add(ref)
                    pos += length
        for number in sorted(numbers):
            record = img.read_record(number)
            used = u32(record, 0x18)
            for start in range(0, used, 0x40):  # the used bytes, one area per 64 bytes
                ranges.append((device_offset(img, number, start), min(0x40, used - start)))
            for sector in range(img.record_size // 512):  # the update-sequence tail bytes
                ranges.append((device_offset(img, number, sector * 512 + 510), 2))
            for attr in attributes(record):  # attribute headers and runlists weigh double
                ranges.append((device_offset(img, number, attr["off"]), min(0x40, attr["len"])))
                if attr["nonres"]:
                    ranges.append((device_offset(img, number, attr["off"] + attr["mp_off"]),
                                   max(1, min(attr["len"] - attr["mp_off"], 0x20))))
        for number in sorted(dirs):
            directory = Directory(img, number)
            if not directory.alloc_attr:
                continue
            record = directory.record
            data_runs = decode_runs(bytes(record[directory.alloc_attr["off"] +
                                                  directory.alloc_attr["mp_off"]:
                                                  directory.alloc_attr["off"] +
                                                  directory.alloc_attr["len"]]))
            lcns = []
            for length, lcn in data_runs:
                lcns.extend(range(lcn, lcn + length))
            per_block = max(1, directory.block_size // img.cluster)
            for block_number, entries in directory.blocks:
                if not directory.in_use(block_number):
                    continue
                if directory.block_size >= img.cluster:
                    start = lcns[block_number * per_block] * img.cluster
                else:
                    start = lcns[block_number * directory.block_size // img.cluster] * img.cluster \
                        + block_number * directory.block_size % img.cluster
                raw = img.read(start, directory.block_size)
                used = 0x18 + u32(raw, 0x1C)
                ranges.append((start, min(used, directory.block_size)))
                for sector in range(directory.block_size // 512):
                    ranges.append((start + sector * 512 + 510, 2))
    return ranges


def patch_index_entry(image_path, directory_path, name, offset, data):
    """Overwrite bytes *offset*.. of the index entry called *name* in a directory, wherever it
    lives (the $INDEX_ROOT value or an in-use $INDEX_ALLOCATION block)."""
    with NtfsImage(image_path) as img:
        number = inode_of(image_path, directory_path)
        record = img.read_record(number)
        for pos, entry in root_entry_positions(record):
            if entry["name"] == name:
                record[pos + offset:pos + offset + len(data)] = data
                img.write_record(number, record)
                return "root"
        directory = Directory(img, number)
    for block_number, _ in directory.blocks:
        if not directory.in_use(block_number):
            continue
        found = []

        def patch(block):
            for pos, entry in block_entry_positions(block):
                if entry["name"] == name:
                    block[pos + offset:pos + offset + len(data)] = data
                    found.append(pos)

        with NtfsImage(image_path) as img:  # patch_index_block opens its own handle
            pass
        patch_index_block(image_path, directory_path, block_number, patch)
        if found:
            return f"block {block_number}"
    raise KeyError(name)


def entry_names(image_path, directory_path):
    """Names of the in-use index entries of a directory, parsed from the image."""
    with NtfsImage(image_path) as img:
        directory = Directory(img, inode_of(image_path, directory_path))
        names = [e[0] for e in directory.root_entries if e[0]]
        for number, entries in directory.blocks:
            if directory.in_use(number):
                names.extend(e[0] for e in entries if e[0])
    return names


def craft_fragmented_mft(image_path, seed=2, piece_max=2):
    """Scatter the clusters of $MFT itself (the first piece, holding record 0, stays where the
    boot sector says) and rewrite its runlist; $MFTMirr's copy of record 0 is refreshed so
    ntfs-3g still accepts the volume. Returns the number of runs."""
    with NtfsImage(image_path) as img:
        record = img.read_record(0)
        data, lcns = img.data_run_map(record)
        total = len(lcns)
        rnd = random.Random(seed)
        pieces, vcn = [(0, 1)], 1
        while vcn < total:
            length = min(rnd.randint(1, piece_max), total - vcn)
            pieces.append((vcn, length))
            vcn += length
        rest = pieces[1:]
        rnd.shuffle(rest)
        pieces = pieces[:1] + rest
        old = [img.clusters(lcn, 1) for lcn in lcns]
        mapping, slot, moves = [None] * total, 0, []
        for start, length in pieces:
            for j in range(length):
                mapping[start + j] = lcns[slot + j]
                moves.append((lcns[slot + j], old[start + j]))
            slot += length
        runs = []
        for lcn in mapping:
            if runs and runs[-1][1] + runs[-1][0] == lcn:
                runs[-1] = (runs[-1][0] + 1, runs[-1][1])
            else:
                runs.append((1, lcn))
        new = nonresident_attr(ATTR_DATA, runs, data["size"], data["alloc"], data["init"],
                               flags=data["flags"], instance=data["inst"])
        chunks = [bytes(record[a["off"]:a["off"] + a["len"]]) for a in attributes(record)
                  if a["type"] != ATTR_DATA]
        chunks.append(new)
        chunks.sort(key=lambda c: u32(c, 0))
        updated = rebuild_record(record, chunks)  # raises if the runlist does not fit: nothing
        for lcn, content in moves:                #  has been written yet
            img.write(lcn * img.cluster, content)
        img.write_record(0, updated)
        mirror = img.read_record(1)  # $MFTMirr: its data is a copy of the first records
        mirror_attr = find_attr(mirror, ATTR_DATA)
        mirror_lcn = decode_runs(bytes(mirror[mirror_attr["off"] + mirror_attr["mp_off"]:
                                              mirror_attr["off"] + mirror_attr["len"]]))[0][1]
        raw = bytearray(updated)
        add_fixups(raw)
        img.write(mirror_lcn * img.cluster, bytes(raw))
        return len(runs)
