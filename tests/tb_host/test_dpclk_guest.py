#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The Windows drivers under win/ never drive the DP pixel clock themselves: the ClkGenSOC DP words, the ATCn_COMMON_DP PS words and
dp_phyclk are EL2's (TB_SVC call 7, DP_CLK). win/ may name the EL2 call (DP_CLK, dpclk), never dp_phyclk or one of those addresses. A planted self-test proves the
scan finds a name when there is one. Pure text check. Run: python3 tests/tb_host/test_dpclk_guest.py"""
import os
import re
import unittest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
WIN = os.path.join(ROOT, 'win')

# ClkGenSOC ATC0..ATC2 DP words (0x280000048..0x280000077), ATC0..ATC2_COMMON_DP PS words (0x288300098..0x2883000f7), CFG_BLK +0x14..+0x1f
# of atc-phy1 / atc-phy2 r39; typed by hand, written as hex digits without the 0x prefix and compared case-blind, leading zeros allowed
ADDRS = ['28000004[89a-f]', '28000005[0-9a-f]', '28000006[0-9a-f]', '28000007[0-7]',
         '28830009[89a-f]', '2883000[a-e][0-9a-f]', '2883000f[0-7]',
         '2ab20001[4-9a-f]', '38320001[4-9a-f]']
PAT = re.compile(r'dp_phyclk|(?<![0-9a-f])0*(?:' + '|'.join(ADDRS) + r')(?![0-9a-f])', re.I)
EXTS = ('.c', '.h', '.cpp', '.cc', '.hpp', '.rs', '.inf', '.asl', '.inx', '.py', '.txt', '.md', '.toml', '.def')


def scan_text(text):
    return PAT.findall(text.replace('0x', '').replace('0X', ''))


def win_hits():
    hits = []
    for dp, _dn, fns in os.walk(WIN):
        for fn in fns:
            if not fn.lower().endswith(EXTS):
                continue
            path = os.path.join(dp, fn)
            try:
                text = open(path, encoding='utf-8', errors='replace').read()
            except OSError:
                continue
            if PAT.search(fn) or scan_text(text):
                hits.append(os.path.relpath(path, ROOT))
    return hits


class DpclkNotInGuest(unittest.TestCase):
    def test_win_tree_has_no_dpclk_names(self):
        self.assertTrue(os.path.isdir(WIN))
        self.assertEqual(win_hits(), [])

    def test_self_test_finds_planted_names(self):
        for planted in ('x = dp_phyclk_set();', 'write(0x280000058, v);', 'a = 0x00000002883000B8ULL;', 'r39 + 0x14 = 0x2ab200014',
                        'u64 b = 0x383200014;', 'p = 0x28000006c'):
            self.assertTrue(scan_text(planted), planted)

    def test_self_test_allows_the_el2_call_name(self):
        self.assertFalse(scan_text('rc = obtb_el2_dpclk(e, port, op, pclk, rate, r);'))
        self.assertTrue(scan_text('rc = obtb_el2_dpclk(e, dp_phyclk_set(), 0x280000058);'))

    def test_self_test_ignores_neighbours(self):
        for clean in ('0x280000078', '0x2ab200010', '0x2ab200020', '0x383200010', '0x383200020', '0x2883000f8', '0x280000047'):
            self.assertFalse(scan_text(clean), clean)

    def test_planted_file_is_found(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            p = os.path.join(td, 'x.c')
            open(p, 'w').write('void f(void){ poke(0x280000058, 1); }\n')
            self.assertTrue(scan_text(open(p).read()))


if __name__ == '__main__':
    unittest.main()
