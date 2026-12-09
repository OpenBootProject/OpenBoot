#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The Thunderbolt Windows drivers (win/usb/obtb, obatc) bind the ids that TbAcpi.asl emits, and obtb expects the resource shape of
its SSDT node (9 memory rows, 30 interrupts; obatc: 5 interrupts, no memory). obhpm has no SSDT device yet: its id must stay out of
the SSDT until one is written. Neither driver connects an interrupt while the SSDT INTIDs are placeholders. Pure text check, no iasl needed. Run: python3 tests/tb_host/test_tbdrv_ids.py"""
import os
import re
import unittest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
ASL = open(os.path.join(ROOT, 'uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/TbAcpi.asl')).read()


def inf_ids(name):
    text = open(os.path.join(ROOT, 'win/usb/%s/%s.inf' % (name, name))).read()
    return re.findall(r'^%DeviceName%\s*=\s*\w+,\s*ACPI\\(\w+)\s*$', text, re.M)


def device_block(name):
    m = re.search(r'Device \(%s\)(.*?)\n        Device \(' % name, ASL, re.S)
    return m.group(1) if m else ''


def drv_const(path, pattern):
    return int(re.search(pattern, open(os.path.join(ROOT, path)).read()).group(1))


class TbDriverIds(unittest.TestCase):
    def test_obtb_id_is_emitted(self):
        self.assertEqual(inf_ids('obtb'), ['OBTB0001'])
        for dev in ('TBN1', 'TBN2'):
            self.assertIn('Name (_HID, "OBTB0001")', device_block(dev))

    def test_obatc_id_is_emitted(self):
        self.assertEqual(inf_ids('obatc'), ['OBAC0001'])
        for dev in ('ATC1', 'ATC2'):
            self.assertIn('Name (_HID, "OBAC0001")', device_block(dev))

    def test_obhpm_id_not_in_ssdt(self):
        self.assertEqual(inf_ids('obhpm'), ['OBHP0001'])
        self.assertNotIn('OBHP0001', ASL)

    def test_obtb_resource_shape(self):
        hdr = open(os.path.join(ROOT, 'win/usb/obtb/kmdf/obtb_drv.h')).read()
        enum = re.search(r'enum obtb_row \{(.*?)\};', hdr, re.S).group(1)
        rows = len(re.findall(r'OBTB_ROW_(?!COUNT)\w+', enum))
        nirq = drv_const('win/usb/obtb/kmdf/obtb_drv.h', r'#define OBTB_NIRQ (\d+)')
        for dev in ('TBN1', 'TBN2'):
            b = device_block(dev)
            # the last row (the root's port-config page 0: apciec1 on TBN1, apciec2 on TBN2) is optional in the driver and present on both
            self.assertEqual(len(re.findall(r'QWordMemory', b)), rows, dev)
            # the plain table (no -D) has OBTB_NIRQ lines; the OB_TB_DP lines (the DP event line, OPENBOOT_ACPI_TB_DP FDs) are one more
            plain = re.sub(r'#ifdef OB_TB_DP\n.*?#endif\n', '', b, flags=re.S)
            self.assertEqual(len(re.findall(r'\n\s*Interrupt \(', plain)), nirq, dev)
            self.assertEqual(len(re.findall(r'\n\s*Interrupt \(', b)), nirq + 1, dev)

    def test_obatc_resource_shape(self):
        nirq = drv_const('win/usb/obatc/kmdf/obatc_drv.c', r'#define OBATC_NIRQ (\d+)')
        for dev in ('ATC1', 'ATC2'):
            b = device_block(dev)
            self.assertEqual(len(re.findall(r'QWordMemory', b)), 0, dev)
            self.assertEqual(len(re.findall(r'\n\s*Interrupt \(', b)), nirq, dev)

    def test_interrupts_only_from_the_record(self):
        """The SSDT INTIDs are sentinels the firmware patches from the type-23 handoff record (TbAcpi.asl header; TbAcpiPatch.c), the blocks EL2
        forwards (openboot/src/tbsvc/tbsvc_irq.h). obtb connects exactly two of its lines (RX ring 0 and the HPM event line, kmdf/obtb_irq.c), plus the DP event
        line (TBN _CRS index 31) in OBTB_DPFWD builds only; obatc connects none (the ATC lines are placeholders EL2 never raises)."""
        self.assertIn('SENTINEL', ASL)
        self.assertNotIn('placeholder pool', ASL)
        creates = {}
        plain_creates = {}
        for d in ('win/usb/obtb', 'win/usb/obatc'):
            for dirpath, _, files in os.walk(os.path.join(ROOT, d)):
                if os.path.basename(dirpath) == 'out':
                    continue
                for f in files:
                    if not f.endswith(('.c', '.h')):
                        continue
                    code = open(os.path.join(dirpath, f)).read()
                    code = re.sub(r'/\*.*?\*/', '', code, flags=re.S)
                    code = re.sub(r'//[^\n]*', '', code)
                    self.assertNotIn('IoConnectInterrupt', code, '%s/%s connects an interrupt outside WDF' % (dirpath, f))
                    n = len(re.findall(r'WdfInterruptCreate\(', code))
                    if n:
                        rel = os.path.relpath(os.path.join(dirpath, f), ROOT)
                        creates[rel] = n
                        # the calls that exist without OBTB_DPFWD (the DP line's own block has no nested #if)
                        plain = re.sub(r'#ifdef OBTB_DPFWD\b.*?#endif', '', code, flags=re.S)
                        plain_creates[rel] = len(re.findall(r'WdfInterruptCreate\(', plain))
        self.assertEqual(creates, {'win/usb/obtb/kmdf/obtb_irq.c': 3})
        self.assertEqual(plain_creates, {'win/usb/obtb/kmdf/obtb_irq.c': 2})


if __name__ == '__main__':
    unittest.main()
