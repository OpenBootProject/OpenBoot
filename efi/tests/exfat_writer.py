# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Minimal exFAT image populator for tests (stdlib only).

mkfs.exfat (exfatprogs) formats the volume; this module then adds directories and
files. Its output is validated by an independent checker (fsck.exfat), which verifies
entry-set checksums, name hashes, the allocation bitmap, FAT chains and NoFatChain
runs, so a structural mistake here cannot silently make the reader tests pass.

It deliberately supports what the reader must survive, not everything exFAT can do:
contiguous (NoFatChain) and FAT-chained files/directories, interleaved allocation to
force fragmentation, growable directories, sparse files with data windows for >4 GiB
offsets, and hostile-image hooks (see ExfatWriter.patch_*).
"""

import os
import struct

EOC = 0xFFFFFFFF
DOS_TIME = (2026 - 1980) << 25 | 1 << 21 | 1 << 16


class _Dir:
    def __init__(self, first, contiguous, capacity, entry_loc=None, used=0):
        self.first = first
        self.contiguous = contiguous  # NoFatChain directory (fixed capacity)
        self.clusters = [first]
        self.capacity_clusters = capacity
        self.entry_loc = entry_loc  # (parent _Dir, slot index, secondary count)
        self.used = used


class ExfatWriter:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR)
        vbr = os.pread(self.fd, 512, 0)
        assert vbr[3:11] == b"EXFAT   ", "not an exFAT volume"
        self.bps = 1 << vbr[108]
        self.cs = self.bps << vbr[109]
        fat_offset, fat_length, heap_offset, count, root = struct.unpack_from("<5I", vbr, 80)
        # fields at 80,84,88,92,96: FatOffset, FatLength, ClusterHeapOffset, ClusterCount, Root
        self.fat_off = fat_offset * self.bps
        self.fat_len = fat_length * self.bps
        self.heap_off = heap_offset * self.bps
        self.count = count
        self.fat = bytearray(os.pread(self.fd, self.fat_len, self.fat_off))
        self.root = self._load_root(root)
        self.dirs = {"": self.root}

    # -- low level -----------------------------------------------------------------
    def _cluster_offset(self, cluster):
        return self.heap_off + (cluster - 2) * self.cs

    def _fat_get(self, cluster):
        return struct.unpack_from("<I", self.fat, cluster * 4)[0]

    def _fat_set(self, cluster, value):
        struct.pack_into("<I", self.fat, cluster * 4, value)

    def _chain(self, first):
        chain, cluster = [], first
        while cluster < 0xFFFFFFF8:
            chain.append(cluster)
            cluster = self._fat_get(cluster)
        return chain

    def _read_cluster(self, cluster):
        return bytearray(os.pread(self.fd, self.cs, self._cluster_offset(cluster)))

    def _load_root(self, root_cluster):
        chain = self._chain(root_cluster)
        data = b"".join(bytes(self._read_cluster(c)) for c in chain)
        used = 0
        bitmap = upcase = None
        for index in range(0, len(data), 32):
            kind = data[index]
            if kind == 0:
                break
            used += 1
            first, length = struct.unpack_from("<IQ", data, index + 20)
            if kind == 0x81:
                bitmap = (first, length)
            elif kind == 0x82:
                upcase = (first, length)
        assert bitmap and upcase, "root directory lacks bitmap/upcase entries"
        self.bitmap_cluster, bitmap_length = bitmap
        self.bitmap = bytearray(os.pread(self.fd, bitmap_length,
                                         self._cluster_offset(self.bitmap_cluster)))
        raw = os.pread(self.fd, upcase[1], self._cluster_offset(upcase[0]))
        self._load_upcase(raw)
        root = _Dir(root_cluster, False, 0, None, used)
        root.clusters = chain
        return root

    def _load_upcase(self, raw):
        words = struct.unpack("<%dH" % (len(raw) // 2), raw)
        table = list(range(0x10000))
        index = position = 0
        while position < len(words) and index < 0x10000:
            word = words[position]
            if word == 0xFFFF and position + 1 < len(words):
                index += words[position + 1]
                position += 2
            else:
                table[index] = word
                index += 1
                position += 1
        self.upcase = table

    # -- allocation ------------------------------------------------------------------
    def _is_used(self, cluster):
        index = cluster - 2
        return bool(self.bitmap[index >> 3] & (1 << (index & 7)))

    def _mark(self, cluster, used=True):
        index = cluster - 2
        if used:
            self.bitmap[index >> 3] |= 1 << (index & 7)
        else:
            self.bitmap[index >> 3] &= ~(1 << (index & 7))

    def _alloc_run(self, length):
        run_start, run = None, 0
        for cluster in range(2, self.count + 2):
            if self._is_used(cluster):
                run_start, run = None, 0
                continue
            if run_start is None:
                run_start = cluster
            run += 1
            if run == length:
                for c in range(run_start, run_start + length):
                    self._mark(c)
                return run_start
        raise RuntimeError("exFAT image full")

    def _alloc_one(self, after=None):
        start = 2 if after is None else after + 1
        for cluster in list(range(start, self.count + 2)) + list(range(2, start)):
            if not self._is_used(cluster):
                self._mark(cluster)
                return cluster
        raise RuntimeError("exFAT image full")

    def _chain_alloc(self, count):
        """FAT-chained allocation; adjacent allocations stay adjacent unless interleaved."""
        clusters = []
        for _ in range(count):
            clusters.append(self._alloc_one(clusters[-1] if clusters else None))
        self._link(clusters)
        return clusters

    def _link(self, clusters):
        for current, following in zip(clusters, clusters[1:]):
            self._fat_set(current, following)
        if clusters:
            self._fat_set(clusters[-1], EOC)

    # -- entry sets --------------------------------------------------------------------
    def _name_hash(self, name):
        value = 0
        for (unit,) in struct.iter_unpack("<H", name.encode("utf-16-le")):
            mapped = self.upcase[unit]
            for byte in (mapped & 0xFF, mapped >> 8):
                value = (((value << 15) | (value >> 1)) + byte) & 0xFFFF
        return value

    @staticmethod
    def _set_checksum(entries):
        value = 0
        for index, byte in enumerate(entries):
            if index in (2, 3):
                continue
            value = (((value << 15) | (value >> 1)) + byte) & 0xFFFF
        return value

    def _entry_set(self, name, attributes, first, size, valid, flags):
        units = name.encode("utf-16-le")
        assert 0 < len(units) // 2 <= 255
        names = [units[i:i + 30] for i in range(0, len(units), 30)]
        primary = bytearray(32)
        primary[0] = 0x85
        primary[1] = 1 + len(names)
        struct.pack_into("<H", primary, 4, attributes)
        struct.pack_into("<III", primary, 8, DOS_TIME, DOS_TIME, DOS_TIME)
        stream = bytearray(32)
        stream[0] = 0xC0
        stream[1] = flags
        stream[3] = len(units) // 2
        struct.pack_into("<H", stream, 4, self._name_hash(name))
        struct.pack_into("<Q", stream, 8, valid)
        struct.pack_into("<I", stream, 20, first)
        struct.pack_into("<Q", stream, 24, size)
        records = [primary, stream]
        for piece in names:
            record = bytearray(32)
            record[0] = 0xC1
            record[2:2 + len(piece)] = piece
            records.append(record)
        struct.pack_into("<H", primary, 2, self._set_checksum(b"".join(map(bytes, records))))
        return b"".join(map(bytes, records))

    def _slot_location(self, directory, slot):
        per_cluster = self.cs // 32
        return directory.clusters[slot // per_cluster], (slot % per_cluster) * 32

    def _write_slots(self, directory, slot, data):
        for offset in range(0, len(data), 32):
            cluster, within = self._slot_location(directory, slot + offset // 32)
            os.pwrite(self.fd, data[offset:offset + 32], self._cluster_offset(cluster) + within)

    def _read_slots(self, directory, slot, count):
        out = b""
        for index in range(count):
            cluster, within = self._slot_location(directory, slot + index)
            out += os.pread(self.fd, 32, self._cluster_offset(cluster) + within)
        return out

    def _grow(self, directory):
        assert not directory.contiguous, "contiguous (NoFatChain) directories have fixed size"
        new = self._alloc_one(directory.clusters[-1])
        self._fat_set(directory.clusters[-1], new)
        self._fat_set(new, EOC)
        directory.clusters.append(new)
        os.pwrite(self.fd, bytes(self.cs), self._cluster_offset(new))
        if directory.entry_loc:  # the parent's stream entry records the directory size
            parent, slot, secondaries = directory.entry_loc
            records = bytearray(self._read_slots(parent, slot, 1 + secondaries))
            size = len(directory.clusters) * self.cs
            struct.pack_into("<Q", records, 32 + 8, size)
            struct.pack_into("<Q", records, 32 + 24, size)
            struct.pack_into("<H", records, 2, self._set_checksum(bytes(records)))
            self._write_slots(parent, slot, bytes(records))

    def _add_set(self, directory, records):
        slots = len(records) // 32
        while directory.used + slots > len(directory.clusters) * (self.cs // 32):
            self._grow(directory)
        slot = directory.used
        self._write_slots(directory, slot, records)
        directory.used += slots
        return slot

    # -- public API ------------------------------------------------------------------
    def _resolve(self, path):
        parts = [p for p in path.split("/") if p]
        return "/".join(parts[:-1]), parts[-1]

    def mkdir(self, path, contiguous=False, clusters=1):
        parent_path, name = self._resolve(path)
        parent = self.dirs[parent_path]
        if contiguous:
            first = self._alloc_run(clusters)
            chain = list(range(first, first + clusters))
        else:
            first = self._alloc_one()
            self._fat_set(first, EOC)
            chain = [first]
        for cluster in chain:
            os.pwrite(self.fd, bytes(self.cs), self._cluster_offset(cluster))
        size = len(chain) * self.cs
        flags = 0x03 if contiguous else 0x01
        records = self._entry_set(name, 0x10, first, size, size, flags)
        slot = self._add_set(parent, records)
        directory = _Dir(first, contiguous, clusters, (parent, slot, len(records) // 32 - 1))
        directory.clusters = chain
        self.dirs["/".join(p for p in (parent_path, name) if p)] = directory

    def _write_data(self, clusters, data, offset=0):
        position = 0
        while position < len(data):
            index, within = divmod(offset + position, self.cs)
            chunk = min(len(data) - position, self.cs - within)
            os.pwrite(self.fd, data[position:position + chunk],
                      self._cluster_offset(clusters[index]) + within)
            position += chunk

    def _add_file(self, path, first, size, flags, valid=None):
        parent_path, name = self._resolve(path)
        records = self._entry_set(name, 0x20, first, size, size if valid is None else valid, flags)
        self._add_set(self.dirs[parent_path], records)

    def write_file(self, path, data, chained=False, valid=None):
        """chained=False: one contiguous run flagged NoFatChain; True: FAT chain.
        valid < len(data) sets ValidDataLength (bytes past it must read as zero)."""
        count = -(-len(data) // self.cs)
        if not count:
            self._add_file(path, 0, 0, 0x01)
            return
        if chained:
            clusters = self._chain_alloc(count)
            first, flags = clusters[0], 0x01
        else:
            first = self._alloc_run(count)
            clusters, flags = list(range(first, first + count)), 0x03
        self._write_data(clusters, data)
        self._add_file(path, first, len(data), flags, valid)

    def write_file_stream(self, path, source, chunk=8 << 20):
        """Contiguous file copied from a host file (for multi-GiB files that must not sit in RAM)."""
        size = os.path.getsize(source)
        count = -(-size // self.cs)
        if not count:
            self._add_file(path, 0, 0, 0x01)
            return
        first = self._alloc_run(count)
        target = self._cluster_offset(first)
        with open(source, "rb") as handle:
            position = 0
            while position < size:
                block = handle.read(min(chunk, size - position))
                os.pwrite(self.fd, block, target + position)
                position += len(block)
        self._add_file(path, first, size, 0x03)

    def write_interleaved(self, items, chained=True):
        """Allocate several FAT-chained files one cluster at a time, alternating."""
        counts = [-(-len(data) // self.cs) for _, data in items]
        clusters = [[] for _ in items]
        for round_index in range(max(counts)):
            for index, count in enumerate(counts):
                if round_index < count:
                    clusters[index].append(self._alloc_one(
                        clusters[index][-1] if clusters[index] else None))
        for (path, data), chain in zip(items, clusters):
            self._link(chain)
            self._write_data(chain, data)
            self._add_file(path, chain[0], len(data), 0x01)

    def write_sparse(self, path, size, windows):
        """Contiguous file of *size* bytes; only *windows* ({offset: bytes}) are written,
        everything else stays whatever the (sparse) image holds, i.e. zeros."""
        count = -(-size // self.cs)
        first = self._alloc_run(count)
        for offset, data in windows.items():
            assert offset + len(data) <= size
            os.pwrite(self.fd, data, self._cluster_offset(first) + offset)
        self._add_file(path, first, size, 0x03)
        return first

    # -- hostile-image hooks (used by malformed-image tests) -------------------------
    def close(self):
        os.pwrite(self.fd, bytes(self.fat), self.fat_off)
        os.pwrite(self.fd, bytes(self.bitmap), self._cluster_offset(self.bitmap_cluster))
        os.fsync(self.fd)
        os.close(self.fd)
