#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host test of the Thunderbolt SSDT: uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/TbAcpi.asl.

Runs from in-tree data only. What it checks (no hardware):
  1. iasl compiles the ASL (copied to a temp dir) with 0 errors and 0 warnings; the AML is disassembled and everything below is read back from
     the DISASSEMBLY, so what is compared is what the compiler emitted;
  2. names end in a digit 0-7, there is no ACPI0015, port 1 (index 0) is absent, no two _CRS memory descriptors overlap;
  3. self-consistency of the resources (row counts, interrupt counts, _SEG = _UID, DROM unique id is the synthetic port index);
  4. the apciec bridge and root port are _STA 0 until TBNn.RCON(1) and 0 again after RCON(0) (AML run in acpiexec);
  5. _OSC never grants beyond the request: an AML-vs-Python-model sweep (acpiexec runs the real AML) and granted & ~requested == 0;
  6. port 1 stays undescribed by structure alone: _UID only 2 and 3, port-number / index follow the _UID, every _CRS window and _DSD row lies in
     its own port's register range (one named exception, an 8-byte per-port register in a shared block); placeholder INTIDs are SPI-legal and
     clear of every INTID EL2 allocates.
  7. -D OB_TB_DP (OPENBOOT_ACPI_TB_DP FDs): the same ASL compiles clean; each TBN _CRS has 32 interrupts (the 32nd is the DP event line, sentinel
     index 40) against 31 without -D; the "dp-regs" _DSD buffer equals the atcN-dpxbar / atcN-dpin0..3 rows of tbsvc_allow_t6050.c (parsed from
     that file), no port-1 (atc0) address in it, and everything else of the two tables is the same apart from those additions.
The comparison of every number against the device tree of the reference system needs data that is not in the tree: that part is SKIPPED.
iasl / acpiexec come from $IASL / $ACPIEXEC, else PATH. If either is missing the whole test prints SKIP and exits 0.
Run: python3 tests/tb_host/test_tbacpi.py
"""
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))
TBACPI = os.path.join(ROOT, 'uefi', 'OpenBootPkg', 'Drivers', 'OpenBootAcpiDxe', 'TbAcpi')
GRANT_MASK = 0x14   # the documented _OSC grant mask (PCI Firmware bits 2 PME and 4 capability structure)


def tool(env, name):
    return os.environ.get(env) or shutil.which(name)


def le(b):
    return int.from_bytes(b, 'little')


# ---------------------------------------------------------------- the AML side: parse iasl -d output
def parse_dsl(text):
    """Return {path: dict(hid, uid, seg, mem[(min,max,len,tra,producer)], busnum, irq[], dsd{name: value}, text)} for every Device."""
    devs = {}
    stack = []      # (name, depth_at_open)
    depth = 0
    cur_lines = {}
    for ln in text.split('\n'):
        m = re.match(r'\s*Device \((\w+)\)', ln)
        if m:
            stack.append((m.group(1), depth))
            path = '.'.join(x[0] for x in stack)
            devs[path] = {'name': m.group(1)}
            cur_lines[path] = []
        for i in range(len(stack)):
            cur_lines['.'.join(x[0] for x in stack[:i + 1])].append(ln)
        depth += ln.count('{') - ln.count('}')
        while stack and depth <= stack[-1][1] and not re.match(r'\s*Device \(', ln):
            stack.pop()
    for path, ls in cur_lines.items():
        body = '\n'.join(ls)
        d = devs[path]
        d['text'] = body
        m = re.search(r'Name \(_HID, (?:EisaId \("(\w+)"\)|"(\w+)")', body)
        d['hid'] = (m.group(1) or m.group(2)) if m else None
        m = re.search(r'Name \(_UID, (0x[0-9A-Fa-f]+|Zero|One)\)', body)
        d['uid'] = {'Zero': 0, 'One': 1}.get(m.group(1), None) if m and m.group(1) in ('Zero', 'One') else (int(m.group(1), 16) if m else None)
        m = re.search(r'Name \(_SEG, (0x[0-9A-Fa-f]+|Zero|One)\)', body)
        d['seg'] = (int(m.group(1), 16) if m.group(1).startswith('0x') else {'Zero': 0, 'One': 1}[m.group(1)]) if m else None
        mem = []
        for m in re.finditer(r'QWordMemory \((\w+), PosDecode, MinFixed, MaxFixed, (\w+), ReadWrite,\s*'
                             r'0x([0-9A-F]+), // Granularity\s*0x([0-9A-F]+), // Range Minimum\s*0x([0-9A-F]+), // Range Maximum\s*'
                             r'0x([0-9A-F]+), // Translation Offset\s*0x([0-9A-F]+), // Length', body):
            mem.append((int(m.group(4), 16), int(m.group(5), 16), int(m.group(7), 16), int(m.group(6), 16), m.group(1) == 'ResourceProducer', m.group(2)))
        d['mem'] = mem
        m = re.search(r'WordBusNumber \([^)]*\)|WordBusNumber \(ResourceProducer.*?, \)', body, re.S)
        mb = re.search(r'WordBusNumber \(ResourceProducer, MinFixed, MaxFixed, PosDecode,\s*0x([0-9A-F]+),\s*// Granularity\s*0x([0-9A-F]+),\s*// Range Minimum\s*'
                       r'0x([0-9A-F]+),\s*// Range Maximum', body)
        d['bus'] = (int(mb.group(2), 16), int(mb.group(3), 16)) if mb else None
        d['irq'] = [int(x, 16) for x in re.findall(r'Interrupt \(ResourceConsumer, Level, ActiveHigh, Exclusive, ,, \)\s*\{\s*0x([0-9A-F]+),\s*\}', body)]
        d['dsd'] = parse_dsd(body)
    return devs


def parse_dsd(body):
    """The device-property package: {"name": int | [ints] | bytes}. Only the first UUID block (daffd814) of a device is read; others kept by UUID."""
    i = body.find('Name (_DSD')
    if i < 0:
        return {}
    k = body.index('{', i)
    depth = 0
    for j in range(k, len(body)):
        depth += (body[j] == '{') - (body[j] == '}')
        if depth == 0:
            break
    seg = body[i:j + 1]
    props = {}
    for m in re.finditer(r'"([A-Za-z0-9_\-]+)", \s*\n\s*(Package \(0x[0-9A-F]+\)|Buffer \(0x[0-9A-F]+\)|0x[0-9A-Fa-f]+|Zero|One)', seg):
        name, kind = m.group(1), m.group(2)
        if kind in ('Zero', 'One') or kind.startswith('0x'):
            props[name] = {'Zero': 0, 'One': 1}.get(kind) if kind in ('Zero', 'One') else int(kind, 16)
            continue
        k = m.end()
        end = seg.find('}', k)
        blk = seg[k:end]
        if kind.startswith('Package'):
            props[name] = [{'Zero': 0, 'One': 1}[x] if x in ('Zero', 'One') else int(x, 16) for x in re.findall(r'0x[0-9A-Fa-f]+|Zero|One', blk)]
        else:
            data = re.sub(r'/\*.*?\*/', '', blk)
            data = re.sub(r'//.*', '', data)
            props[name] = bytes(int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{2})\b', data))
    return props


class TbAcpiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.iasl = tool('IASL', 'iasl')
        cls.acpiexec = tool('ACPIEXEC', 'acpiexec')
        if not cls.iasl or not cls.acpiexec:
            print('SKIP test_tbacpi: iasl / acpiexec not found (set IASL / ACPIEXEC)')
            sys.exit(0)
        cls.work = tempfile.mkdtemp(prefix='tbacpi-')
        cls.asl_path = os.path.join(TBACPI, 'TbAcpi.asl')
        cls.asl = open(cls.asl_path).read()
        shutil.copy(cls.asl_path, os.path.join(cls.work, 'TbAcpi.asl'))
        r = subprocess.run([cls.iasl, 'TbAcpi.asl'], cwd=cls.work, capture_output=True, text=True)
        cls.compile_out = r.stdout + r.stderr
        cls.compile_rc = r.returncode
        subprocess.run([cls.iasl, '-d', 'TbAcpi.aml'], cwd=cls.work, capture_output=True, text=True)
        dsl = os.path.join(cls.work, 'TbAcpi.dsl')
        cls.dsl = open(dsl).read() if os.path.exists(dsl) else ''
        cls.devs = parse_dsl(cls.dsl) if cls.dsl else {}

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    # ---------------------------------------------------------------- 1, 2
    def test_02_iasl_compiles_clean(self):
        self.assertEqual(self.compile_rc, 0, self.compile_out)
        self.assertRegex(self.compile_out, r'Compilation successful\. 0 Errors, 0 Warnings')
        self.assertTrue(os.path.exists(os.path.join(self.work, 'TbAcpi.aml')))
        self.assertTrue(self.devs, 'disassembly produced no devices')

    # ---------------------------------------------------------------- 4
    def test_03_names_and_ids(self):
        want = {'TBN1', 'TBN2', 'ATC1', 'ATC2', 'PCI1', 'PCI2', 'PCI1.RP01', 'PCI2.RP02'}
        self.assertEqual(set(self.devs), want)
        for p, d in self.devs.items():
            self.assertRegex(d['name'], r'[0-7]$', p)
        code = re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', '', self.asl, flags=re.S))   # comments may say "No ACPI0015"; code may not use it
        self.assertNotIn('ACPI0015', code)
        self.assertNotIn('ACPI0015', self.dsl)
        self.assertEqual(self.devs['TBN1']['hid'], 'OBTB0001')
        self.assertEqual(self.devs['ATC1']['hid'], 'OBAC0001')
        self.assertEqual(self.devs['PCI1']['hid'], 'PNP0A08')
        uids = [self.devs[x]['uid'] for x in ('TBN1', 'TBN2')]
        self.assertEqual(len(set(uids)), 2)

    def test_05_no_memory_overlap(self):
        allm = []
        for p, d in self.devs.items():
            for m in d['mem']:
                if not m[4]:      # consumers only: producer windows are the PCI-side ranges
                    allm.append((m[0], m[1], p))
        allm.sort()
        for a, b in zip(allm, allm[1:]):
            self.assertLess(a[1], b[0], 'overlap %s %x-%x with %s %x-%x' % (a[2], a[0], a[1], b[2], b[0], b[1]))

    def test_04_port1_absent(self):
        """Index 0 is never described: no device name ends in 0. (Its addresses are not in the tree: that check is SKIPPED.)"""
        self.assertFalse([n for n in self.devs if re.search(r'0$', n)])
        print('SKIP test_04 part: port-1 address check against the device tree (data not in the tree)')

    def test_06_nhi_resources(self):
        for i, name in ((1, 'TBN1'), (2, 'TBN2')):
            d = self.devs[name]
            # each TBN has one more row for its PCIe root (P2c, EVENTS-PORTS C): apciec1 / apciec2 port-config page 0, the last memory row
            self.assertEqual(len(d['mem']), 6 + 2 + 1 + 1, name)
            p0 = {'TBN1': 0x2AC020000, 'TBN2': 0x384020000}[name]
            self.assertEqual(d['mem'][9][0:3], (p0, p0 + 0x3FFF, 0x4000), name)
            for m in d['mem']:
                self.assertEqual(m[1] - m[0] + 1, m[2])
                self.assertEqual(m[3], 0)
                self.assertFalse(m[4])
            self.assertEqual(len(d['dsd']['aic-irq']), 25 + 4 + 1)
            # 31 = 30 + the HPM event line (1534ade: the TB SSDT carries the HPM line +30); the DP line (32nd) is only in the OPENBOOT_ACPI_TB_DP table
            self.assertEqual(len(d['irq']), 31)
            self.assertEqual(d['uid'], d['dsd']['port-number'])
            self.assertEqual(d['dsd']['acio-index'], i)
            # the DROM unique id (bytes 1..8, little endian) is the synthetic port index, not a machine id
            drom = d['dsd']['thunderbolt-drom']
            self.assertEqual(le(drom[1:9]), i)
        print('SKIP test_06/07 part: comparison with the device tree of the reference system (data not in the tree)')

    def test_08_atc_resources(self):
        for i, name in ((1, 'ATC1'), (2, 'ATC2')):
            d = self.devs[name]
            self.assertEqual(d['mem'], [], 'ATC _CRS carries lines only (rows overlap)')
            self.assertEqual(len(d['dsd']['usb-drd-rows']), 16 * d['dsd']['usb-drd-row-count'])
            self.assertEqual(len(d['dsd']['atc-phy-rows']), 16 * d['dsd']['atc-phy-row-count'])
            self.assertEqual(len(d['irq']), len(d['dsd']['usb-drd-aic-irq']))
            self.assertEqual(d['uid'], d['dsd']['port-number'])
            self.assertEqual(d['dsd']['atc-index'], i)

    def test_09_pci_resources(self):
        for i, name in ((1, 'PCI1'), (2, 'PCI2')):
            d = self.devs[name]
            self.assertEqual(d['uid'], d['seg'])
            self.assertEqual(d['dsd']['apciec-index'], i)
            prod = [m for m in d['mem'] if m[4]]
            self.assertEqual(len(prod), 3)
            for m in prod:
                self.assertEqual(m[1] - m[0] + 1, m[2])
            self.assertTrue(any(m[3] != 0 for m in prod), 'the 32-bit window is the non-identity one')
            self.assertEqual(len(d['dsd']['ecam']), 16)
            self.assertIsNotNone(d['bus'])

    @staticmethod
    def real_intid(sentinel):
        """The unpatched table carries SENTINELS 0x0B7B0000 | port << 8 | index (1534ade, tbsvc_irq.h); the real INTID EL2 allocates for it is
        TBIRQ_BASE 512 + 64 * (port - 1) + index (OpenBootTbAcpiDxe patches it from the type-23 record)."""
        assert sentinel >> 16 == 0x0B7B, hex(sentinel)
        port, idx = (sentinel >> 8) & 0xff, sentinel & 0xff
        return 512 + 64 * (port - 1) + idx

    def test_10_intid_pool(self):
        """Every interrupt is a unique sentinel (1534ade); its real INTID (TBIRQ block of the port + index) is SPI-legal and clear of the known
        GPU / wlan / MSI-index ranges."""
        ids = [n for d in self.devs.values() for n in d['irq']]
        self.assertEqual(len(ids), len(set(ids)))
        self.assertEqual(len(ids), 31 + 31 + 5 + 5)  # 31 per TBN since 1534ade (HPM line +30)
        for n in ids:
            r = self.real_intid(n)
            self.assertTrue(256 <= r <= 1019, (hex(n), r))
            self.assertFalse(140 <= r <= 143 or 160 <= r <= 191, (hex(n), r))

    def test_14_ports_structural(self):
        """Port 1 is never described, without device-tree data: every TB device carries _UID 2 or 3 (port 2, port 3), its port-number and index
        follow the _UID, and every _CRS window and _DSD row (decoded from the ASL itself) lies inside its own port's register range (the two
        port windows below are fixed in this test, not read from the ASL)."""
        win = {2: (0x2A8 << 24, (0x2AC << 24) - 1), 3: (0x380 << 24, (0x384 << 24) - 1)}
        outside = {}
        for prefix in ('TBN', 'ATC', 'PCI'):
            uids = sorted(d['uid'] for p, d in self.devs.items() if p.startswith(prefix) and '.' not in p)
            self.assertEqual(uids, [2, 3], prefix)
        for p, d in self.devs.items():
            if '.' in p:
                continue
            u = d['uid']
            self.assertIn(u, win, p)
            if p.startswith('PCI'):
                self.assertEqual(d['dsd']['apciec-index'], u - 1, p)
                continue
            self.assertEqual(d['dsd']['port-number'], u, p)
            self.assertEqual(d['dsd']['acio-index' if p.startswith('TBN') else 'atc-index'], u - 1, p)
            lo, hi = win[u]
            rows = [('crs', i, m[0], m[2]) for i, m in enumerate(d['mem'])]
            for key in ('atc-phy-rows', 'usb-drd-rows'):
                blob = d['dsd'].get(key, b'')
                rows += [(key, k // 16, le(blob[k:k + 8]), le(blob[k + 8:k + 16])) for k in range(0, len(blob), 16)]
            self.assertTrue(rows, p)
            for key, i, base, size in rows:
                self.assertGreater(size, 0, '%s %s %d' % (p, key, i))
                if lo <= base and base + size - 1 <= hi:
                    continue
                # the port-config page 0 of the port's own root complex block (apciec1 for TBN1, apciec2 for TBN2): the last _CRS row, nothing else
                if (p, key, i, base, size) in (('TBN1', 'crs', 9, 0x2AC020000, 0x4000), ('TBN2', 'crs', 9, 0x384020000, 0x4000)):
                    continue
                # The one row outside the port block: usb-drd row 9, an 8-byte per-port register in a shared block. It may not reach into any
                # port window (so it cannot be the other port's or port 1's block) and is checked distinct per port below.
                self.assertEqual((key, i), ('usb-drd-rows', 9), '%s %s %d at %x+%x outside port %d window' % (p, key, i, base, size, u))
                self.assertLessEqual(size, 8, p)
                for wlo, whi in win.values():
                    self.assertTrue(base + size - 1 < wlo or base > whi, p)
                outside.setdefault(base, []).append(p)
        self.assertEqual(sorted(len(v) for v in outside.values()), [1, 1], outside)

    def test_15_intids_clear_of_allocated(self):
        """Placeholder INTIDs: SPI range 32..1019, clear of every INTID EL2 allocates (96..107 usbpt, 110..127 reserved PD/NHI, 140..147 AGX,
        148 DCPF_INTID (b314e3d), 160..191 WLAN MSI); 31 per TBN (OBTB_NIRQ, 1534ade), 5 per ATC (OBATC_NIRQ). The ranges are checked against the EL2 sources: every INTID a
        header of openboot/src allocates (a numeric *INTID* define, USBPT_INTID_XHCI over USBPT_ROWS, the WLAN MSI SPI block) must lie in
        one of them, so a new EL2 allocation fails here until the ranges, and the placeholder pool, are revisited."""
        used = [(96, 107), (110, 127), (140, 147), (148, 148), (160, 191)]  # (148, 148): DCPF_INTID, the display-flip edge (b314e3d)
        src = os.path.join(ROOT, 'openboot', 'src')
        defs = {}
        for dp, _, fs in os.walk(src):
            for f in fs:
                if f.endswith('.h'):
                    with open(os.path.join(dp, f), encoding='utf-8', errors='replace') as fh:
                        for m in re.finditer(r'^#define\s+([A-Z0-9_]+)\s+\(?(\d+)[uU]?\)?', fh.read(), re.M):
                            defs[m.group(1)] = int(m.group(2))
        alloc = {k: v for k, v in defs.items()
                 if 'INTID' in k and not re.search(r'_(MIN|MAX)$|SPURIOUS|SPI_BASE|GATE_NODE', k)}
        for k in ('VXHCI_INTID', 'EL2_ANS_NATIVE_INTID', 'AGX_EXT_FW1_INTID_FIRST', 'USBPT_ROWS', 'WLAN_BOOT_MSI_SPI_BASE',
                  'WLAN_BOOT_MSI_SPI_COUNT'):
            self.assertIn(k, defs, 'EL2 INTID source %s not found under openboot/src' % k)
        ids = dict(alloc)
        ids.update({'USBPT_INTID_XHCI(%d)' % i: 100 + i for i in range(defs['USBPT_ROWS'])})
        ids.update({'AGX_EXT_FW1_INTID_FIRST+%d' % i: defs['AGX_EXT_FW1_INTID_FIRST'] + i for i in range(4)})
        ids.update({'WLAN MSI %d' % i: defs['WLAN_BOOT_MSI_SPI_BASE'] + i for i in range(defs['WLAN_BOOT_MSI_SPI_COUNT'])})
        for k, n in ids.items():
            self.assertTrue(any(a <= n <= b for a, b in used), 'EL2 allocates INTID %d (%s) outside the ranges this test knows' % (n, k))
        for p, d in self.devs.items():
            if p.startswith('TBN'):
                self.assertEqual(len(d['irq']), 31, p)  # 1534ade: + the HPM line
            elif p.startswith('ATC'):
                self.assertEqual(len(d['irq']), 5, p)
            for n in d['irq']:
                n = self.real_intid(n)  # the table carries sentinels (1534ade)
                self.assertTrue(32 <= n <= 1019, '%s %d' % (p, n))
                for a, b in used:
                    self.assertFalse(a <= n <= b, '%s INTID %d in allocated range %d..%d' % (p, n, a, b))

    # ---------------------------------------------------------------- 5: D5 exit path, in the real AML
    def run_exec(self, cmds, extra=()):
        r = subprocess.run([self.acpiexec, '-di', '-b', ';'.join(cmds), os.path.join(self.work, 'TbAcpi.aml')] + list(extra),
                           capture_output=True, text=True, timeout=120)
        return r.stdout + r.stderr

    def test_11_d5_hidden_until_tunnel(self):
        out = self.run_exec([r'execute \_SB.PCI1._STA', r'execute \_SB.PCI1.RP01._STA', r'execute \_SB.PCI2._STA',
                             r'execute \_SB.TBN1.RCON 1',
                             r'execute \_SB.PCI1._STA', r'execute \_SB.PCI1.RP01._STA', r'execute \_SB.PCI2._STA',
                             r'execute \_SB.TBN1.RCON 0',
                             r'execute \_SB.PCI1._STA', r'execute \_SB.PCI1.RP01._STA',
                             r'execute \_SB.PCI1._EJ0 1',
                             r'execute \_SB.PCI1._STA', r'execute \_SB.PCI1.RP01._STA'])
        vals = [int(x, 16) for x in re.findall(r'returned object .*?\n\s*\[Integer\] = ([0-9A-Fa-f]+)', out, re.S)]
        # 3 STAs hidden, RCON returns RCP=1, then 0x0F 0x0F and PCI2 still hidden; RCON(0) is an eject request (Notify 3: RCP stays 1 and the
        # bridge stays visible until the OS has removed its devices and evaluates _EJ0), RCON returns 1; after _EJ0 both are hidden again
        self.assertEqual(vals, [0, 0, 0, 1, 0x0F, 0x0F, 0, 1, 0x0F, 0x0F, 0, 0], out)

    # ---------------------------------------------------------------- 6: _OSC
    @staticmethod
    def osc_model(cdw1, cdw2, cdw3, rev, good_uuid=True, size=12):
        """The documented contract of PCI1._OSC, written from the comment in the ASL, not from the ASL code."""
        if not good_uuid:
            return (cdw1 | 0x04, cdw2, cdw3)
        if size < 12:
            return (cdw1 | 0x02, cdw2, cdw3)
        if rev != 1:
            cdw1 |= 0x08
        g = cdw3 & GRANT_MASK
        if g != cdw3:
            cdw1 |= 0x10
        return (cdw1, cdw2, g)

    def test_12_osc_never_grants_more(self):
        wrapper = os.path.join(self.work, 'w.asl')
        with open(wrapper, 'w') as f:
            f.write('''DefinitionBlock ("", "SSDT", 2, "TEST", "OSCT", 1)
{
    External (\\_SB.PCI1._OSC, MethodObj)
    External (\\_SB.PCI2._OSC, MethodObj)
    Method (OSCT, 4, Serialized)
    {
        Local0 = Buffer (12) {}
        CreateDWordField (Local0, 0, A1)
        CreateDWordField (Local0, 4, A2)
        CreateDWordField (Local0, 8, A3)
        A1 = Arg0
        A2 = Arg1
        A3 = Arg2
        Local1 = \\_SB.PCI1._OSC (ToUUID ("33DB4D5B-1FF7-401C-9657-7441C03DD766"), Arg3, 3, Local0)
        Return (Package () {A1, A2, A3})
    }
    Method (OSCB, 4, Serialized)
    {
        Local0 = Buffer (12) {}
        CreateDWordField (Local0, 0, A1)
        CreateDWordField (Local0, 4, A2)
        CreateDWordField (Local0, 8, A3)
        A1 = Arg0
        A2 = Arg1
        A3 = Arg2
        Local1 = \\_SB.PCI2._OSC (ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48"), Arg3, 3, Local0)
        Return (Package () {A1, A2, A3})
    }
    Method (OSCS, 3, Serialized)
    {
        Local0 = Buffer (8) {}
        CreateDWordField (Local0, 0, A1)
        CreateDWordField (Local0, 4, A2)
        A1 = Arg0
        A2 = Arg1
        Local1 = \\_SB.PCI1._OSC (ToUUID ("33DB4D5B-1FF7-401C-9657-7441C03DD766"), 1, 2, Local0)
        Return (Package () {A1, A2, 0})
    }
}
''')
        r = subprocess.run([self.iasl, 'w.asl'], cwd=self.work, capture_output=True, text=True)
        self.assertIn('Compilation successful', r.stdout + r.stderr)
        rnd = random.Random(0x5E6)
        cases = [(1, 0x1F, 0x3F, 1), (0, 0, 0x14, 1), (0, 0, 0x14, 2), (0, 0, 0x00, 1), (0, 0, 0xFFFFFFFF, 1), (1, 0, 0x01, 1), (0, 0, 0x02, 1),
                 (0, 0, 0x28, 1), (0, 0, 0x04, 1), (0, 0, 0x10, 1)]
        cases += [(rnd.getrandbits(1), rnd.getrandbits(32), rnd.getrandbits(32), rnd.choice([1, 1, 1, 0, 2])) for _ in range(40)]
        cmds = [r'execute \OSCT 0x%X 0x%X 0x%X %d' % c for c in cases]
        cmds += [r'execute \OSCB 0 0 0x14 1', r'execute \OSCS 0 0']
        out = ''
        for k in range(0, len(cmds), 10):      # acpiexec -b takes at most 1023 characters
            out += self.run_exec(cmds[k:k + 10], extra=[os.path.join(self.work, 'w.aml')])
        res = re.findall(r'\[Package\] Contains 3 Elements:\s*\[Integer\] = ([0-9A-F]+)\s*\[Integer\] = ([0-9A-F]+)\s*\[Integer\] = ([0-9A-F]+)', out)
        self.assertEqual(len(res), len(cases) + 2, out[-2000:])
        got = [tuple(int(x, 16) for x in t) for t in res]
        for c, g in zip(cases, got):
            self.assertEqual(g, self.osc_model(*c), 'request %s' % (c,))
            self.assertEqual(g[2] & ~c[2], 0, 'granted a bit that was not requested: %s -> %s' % (c, g))
            self.assertEqual(g[2] & ~GRANT_MASK, 0, 'granted a bit outside the mask')
            self.assertEqual(g[2] & 0x03, 0, 'native hot-plug / SHPC must stay with firmware')
        # wrong UUID: unrecognized-UUID bit, nothing granted (the CDW3 is returned unchanged by the contract, the OS ignores it)
        self.assertEqual(got[len(cases)][0] & 0x04, 0x04)
        # too-short buffer: failure bit
        self.assertEqual(got[len(cases) + 1][0] & 0x02, 0x02)

    def test_13_model_properties(self):
        """The model itself (exhaustive over the 6 low bits and the revision) grants a subset of the request and of the mask."""
        for req in range(256):
            for rev in (0, 1, 2):
                _, _, g = self.osc_model(0, 0, req, rev)
                self.assertEqual(g & ~req, 0)
                self.assertEqual(g & ~GRANT_MASK, 0)


class TbAcpiDpTest(unittest.TestCase):
    """The -D OB_TB_DP build of TbAcpi.asl (OPENBOOT_ACPI_TB_DP FDs)."""
    @classmethod
    def setUpClass(cls):
        cls.iasl = tool('IASL', 'iasl')
        if not cls.iasl:
            print('SKIP test_tbacpi (DP): iasl not found (set IASL)')
            sys.exit(0)
        cls.work = tempfile.mkdtemp(prefix='tbacpi-dp-')
        cls.out = {}
        for tag, args in (('plain', []), ('dp', ['-D', 'OB_TB_DP'])):
            d = os.path.join(cls.work, tag)
            os.mkdir(d)
            shutil.copy(os.path.join(TBACPI, 'TbAcpi.asl'), d)
            r = subprocess.run([cls.iasl] + args + ['TbAcpi.asl'], cwd=d, capture_output=True, text=True)
            cls.out[tag] = (r.returncode, r.stdout + r.stderr)
            subprocess.run([cls.iasl, '-d', 'TbAcpi.aml'], cwd=d, capture_output=True, text=True)
        cls.devs = {t: parse_dsl(open(os.path.join(cls.work, t, 'TbAcpi.dsl')).read()) for t in ('plain', 'dp')}

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    @staticmethod
    def allow_rows():
        """{row name: address} for the atc1 / atc2 dpxbar and dpin rows of the allow table (the source EL2 enforces)."""
        with open(os.path.join(ROOT, 'openboot', 'src', 'soc', 't6050', 'tbsvc_allow_t6050.c')) as f:
            src = f.read()
        return {m.group(2): int(m.group(1), 16)
                for m in re.finditer(r'\{0x([0-9a-f]+)ULL, 0x4000ULL, \d+, [A-Z_]+, [A-Z_0-9]+, [A-Z_0-9]+, "(atc\d-(?:dpxbar|dpin\d)\.r0)"\}', src)}

    def test_clean_compile_both(self):
        for tag in ('plain', 'dp'):
            rc, out = self.out[tag]
            self.assertEqual(rc, 0, out)
            self.assertRegex(out, r'Compilation successful\. 0 Errors, 0 Warnings', tag)

    def test_dp_line_is_the_32nd_interrupt(self):
        for t in ('TBN1', 'TBN2'):
            self.assertEqual(len(self.devs['plain'][t]['irq']), 31, t)
            self.assertEqual(len(self.devs['dp'][t]['irq']), 32, t)
            self.assertEqual(self.devs['dp'][t]['irq'][:31], self.devs['plain'][t]['irq'], t)   # index 31 = appended after the HPM line
        # the ATC devices and the host bridges are unchanged
        for t in ('ATC1', 'ATC2'):
            self.assertEqual(self.devs['dp'][t]['irq'], self.devs['plain'][t]['irq'], t)
        # sentinels: HPM 0x1E, DP 0x28 of the port's block
        self.assertEqual(self.devs['dp']['TBN1']['irq'][30], 0x0B7B021E)
        self.assertEqual(self.devs['dp']['TBN1']['irq'][31], 0x0B7B0228)
        self.assertEqual(self.devs['dp']['TBN2']['irq'][31], 0x0B7B0328)

    def test_dp_regs_equal_the_allow_rows(self):
        rows = self.allow_rows()
        self.assertEqual(len(rows), 15, rows)   # atc0 (denied, port 1), atc1, atc2
        for dev, atc in (('TBN1', 'atc1'), ('TBN2', 'atc2')):
            want = [rows[atc + '-dpxbar.r0']] + [rows['%s-dpin%d.r0' % (atc, i)] for i in range(4)]
            self.assertNotIn('dp-regs', self.devs['plain'][dev]['dsd'])
            got = self.devs['dp'][dev]['dsd']['dp-regs']
            self.assertEqual(len(got), 40)
            self.assertEqual([le(got[i:i + 8]) for i in range(0, 40, 8)], want, dev)
            # port 1 (atc0) never appears
            self.assertFalse(any(le(got[i:i + 8]) in (0x2A324C000, 0x2A1E50000, 0x2A1E58000, 0x2A1E68000, 0x2A1E70000) for i in range(0, 40, 8)))
            # the other properties are identical
            a = {k: v for k, v in self.devs['dp'][dev]['dsd'].items() if k != 'dp-regs'}
            self.assertEqual(a, self.devs['plain'][dev]['dsd'], dev)


if __name__ == '__main__':
    unittest.main(verbosity=2)
