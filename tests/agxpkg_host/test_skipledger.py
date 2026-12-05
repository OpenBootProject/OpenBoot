# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of tools/agxpkg/skipledger.py and impact.py (TOOLSKIP.md): the AGXSKIP line, the per-test columns, skips.tsv, the impact map.
Run: python3 -I -m unittest discover -s tests/agxpkg_host   (from the repository root; the recorded-run tests skip when ./scratch/h-artifacts is absent)"""
import csv
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'tools', 'agxpkg'))
import impact  # noqa: E402
import skipledger as sl  # noqa: E402

W188 = './scratch/h-artifacts/m2/agx-int-188-hw/run/w188/w188/hw'


class LineTests(unittest.TestCase):
    def test_parse_a_line_with_reasons(self):
        p = sl.parse_line('agxumd: [1234] AGXSKIP v1 pid=77 draw.novs=2 res.memonly:typeless_resource=11\n')
        self.assertEqual(p, (77, {'draw.novs': 2, 'res.memonly:typeless_resource': 11}))

    def test_parse_a_clean_process_and_refuse_other_lines(self):
        self.assertEqual(sl.parse_line('agxumd: [1] AGXSKIP v1 pid=5'), (5, {}))
        self.assertIsNone(sl.parse_line('agxumd: [1] AGXSKIP v1 overflow'))
        self.assertIsNone(sl.parse_line('agxumd: [1] AGXSKIP v2 pid=5 a=1'))
        self.assertIsNone(sl.parse_line('agxumd: [1] d3d11 draw: no pixel shader bound'))

    def test_last_line_of_each_pid_wins_and_pids_add_up(self):
        text = '\n'.join([
            'agxumd: [1] AGXSKIP v1 pid=10 a.x=1',
            'agxumd: [2] noise',
            'agxumd: [3] AGXSKIP v1 pid=10 a.x=4 b.y=2',      # cumulative: replaces the first
            'agxumd: [4] AGXSKIP v1 pid=11 a.x=3',
        ])
        found, tot = sl.ledger_of_text(text)
        self.assertTrue(found)
        self.assertEqual(tot, {'a.x': 7, 'b.y': 2})

    def test_no_line_means_not_found_not_zero(self):
        self.assertEqual(sl.ledger_of_text('agxumd: [1] hello'), (False, {}))

    def test_top_three_by_count_then_name(self):
        self.assertEqual(sl.top({'b': 5, 'a': 5, 'c': 9, 'd': 1}), 'c=9 a=5 b=5')

    def test_benign_reasons(self):
        self.assertTrue(sl.BENIGN.match('res.staging_mem'))
        self.assertTrue(sl.BENIGN.match('stub.hit:d3d11_pfngssetsamplers'))
        self.assertFalse(sl.BENIGN.match('stub.hit:d3d11_pfngssetshader'))
        self.assertFalse(sl.BENIGN.match('res.memonly:x'))

    def test_c_ledger_line_parses(self):
        """the line the C ledger formats (agxumd_skip.c) is the line this parser reads"""
        cc = shutil.which('cc')
        if not cc:
            self.skipTest('no cc')
        d = tempfile.mkdtemp()
        try:
            src = os.path.join(d, 't.c')
            with open(src, 'w') as f:
                f.write('#include <stdio.h>\n#include "agxumd_skip.h"\nint main(void){char b[1024];'
                        'agx_skip_note(AGX_SK_DRAW_NOVS);agx_skip_note(AGX_SK_DRAW_NOVS);agx_skip_note_why(AGX_SK_RES_MEMONLY,"Typeless resource!");'
                        'agx_skip_note_why(AGX_SK_RES_MEMONLY,"Typeless resource!");agx_skip_note_n(AGX_SK_LIST_REFUSED,4);'
                        'agx_skip_format(b,sizeof b,99);printf("agxumd: [5] %s\\n",b);return 0;}\n')
            exe = os.path.join(d, 't')
            u = os.path.join(REPO, 'win', 'gpu', 'agxumd')
            subprocess.run([cc, '-I' + u, '-o', exe, src, os.path.join(u, 'agxumd_skip.c')], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertEqual(sl.parse_line(out), (99, {'draw.novs': 2, 'list.refused': 4, 'res.memonly:typeless_resource': 2}))
        finally:
            shutil.rmtree(d)


class RunDirTests(unittest.TestCase):
    def make_run(self, d):
        with open(os.path.join(d, 'results.csv'), 'w', newline='') as f:
            w = csv.writer(f, quoting=csv.QUOTE_ALL)
            w.writerow(['test', 'mode', 'verdict'])
            for t in ('test_a', 'test_b', 'test_c'):
                w.writerow([t, 'hw', 'PASS'])
        def put(name, body):
            with open(os.path.join(d, name), 'w') as f:
                f.write(body)
        put('test_a-umd-1.log', 'agxumd: [1] x\nagxumd: [2] AGXSKIP v1 pid=1 draw.cb_high=3 res.staging_mem=40 res.memonly:foo=1\n')
        put('test_b-umd-2.log', 'agxumd: [1] AGXSKIP v1 pid=2\n')
        # test_c has no ledger (an old UMD)
        put('test_c-umd-3.log', 'agxumd: [1] hello\n')

    def test_columns_and_skips_tsv(self):
        d = tempfile.mkdtemp()
        try:
            self.make_run(d)
            rows, agg = sl.summarize(d)
            self.assertEqual(rows[0], ('test_a', True, 4, 'draw.cb_high=3 res.memonly:foo=1'))   # the staging count is benign: left out
            self.assertEqual(rows[1], ('test_b', True, 0, ''))
            self.assertEqual(rows[2], ('test_c', False, None, ''))
            sl.write_skips_tsv(os.path.join(d, 'skips.tsv'), agg)
            back = sl.read_skips_tsv(os.path.join(d, 'skips.tsv'))
            self.assertEqual(back, agg)
            self.assertEqual(back['res.staging_mem'], {'test_a': 40})                             # skips.tsv keeps everything
            self.assertEqual(sl.main(['x', 'summarize', d]), 0)
            with open(os.path.join(d, 'results-skips.csv'), newline='') as f:
                r = list(csv.DictReader(f))
            self.assertEqual([x['skip_total'] for x in r], ['4', '0', ''])
            self.assertEqual(r[0]['skip_top'], 'draw.cb_high=3 res.memonly:foo=1')
        finally:
            shutil.rmtree(d)


@unittest.skipUnless(os.path.isdir(W188), 'recorded 188 defaults run not present')
class RecordedRunTests(unittest.TestCase):
    """package 188's defaults run (w188, 165 UMD logs with prose reasons, no ledger yet): the --prose reader and the impact map"""
    @classmethod
    def setUpClass(cls):
        cls.rows, cls.agg = sl.summarize(W188, prose=True)

    def test_prose_finds_the_known_failure_classes(self):
        self.assertGreaterEqual(len(self.rows), 160)
        self.assertIn('test_generate_mips', self.agg['genmips.memonly:texture_format_array_mip_cha'])
        self.assertIn('test_atomic_instructions', self.agg['draw.psuav_store'])
        self.assertIn('test_sample_c_lz', self.agg['clear.memonly'])
        self.assertTrue(any(k.startswith('res.memonly:') for k in self.agg))
        self.assertTrue(any(k.startswith('pso.refused:') for k in self.agg))

    def test_psuav_impact_is_a_handful_of_tests_not_all(self):
        rows = impact.read_map()
        hit = impact.tests_for_bits(self.agg, rows, ['PSUAV'])
        self.assertIn('test_atomic_instructions', hit)
        self.assertIn('test_ps_cs_uav_binding', hit)
        self.assertLess(len(hit), 12)

    def test_bindlim_impact_includes_the_cb_test_and_stays_under_the_whole_suite(self):
        hit = impact.tests_for_bits(self.agg, impact.read_map(), ['BINDLIM'])
        self.assertIn('test_constant_buffer_offset', hit)
        self.assertLess(len(hit), len(self.rows))

    def test_table_runs_everything_for_a_bit_without_a_skip_row(self):
        table = impact.build_table(self.agg, impact.read_map(), impact.gg_bits())
        by = {n: ts for _b, n, ts in table}
        self.assertIsNone(by['FRAGZW'])
        self.assertIsNone(by['VFMT'])
        self.assertIsInstance(by['PSUAV'], list)
        self.assertIn('test_atomic_instructions', by['PSUAV'])


class MapTests(unittest.TestCase):
    def test_map_is_consistent_with_the_bit_names_and_reason_codes(self):
        self.assertEqual(impact.main(['x', 'check']), 0)

    def test_mask_names_and_diff(self):
        bits = impact.gg_bits()
        self.assertEqual(bits['PSUAV'], 32)
        self.assertEqual(bits['BINDLIM'], 33)
        self.assertEqual([n for _b, n in impact.mask_names(0x203f93d3d, bits)][-1], 'BINDLIM')

    def test_parse_bits_argument(self):
        bits = impact.gg_bits()
        self.assertEqual(impact.parse_bits_arg('0x100000000', bits), ['PSUAV'])
        self.assertEqual(impact.parse_bits_arg('PSUAV,BINDLIM', bits), ['PSUAV', 'BINDLIM'])
        with self.assertRaises(SystemExit):
            impact.parse_bits_arg('NOSUCHBIT', bits)

    def test_the_canary_set_is_ten_names(self):
        with open(impact.CANARY) as f:
            names = [x.strip() for x in f if x.strip() and not x.startswith('#')]
        self.assertEqual(len(names), 10)
        self.assertEqual(len(set(names)), 10)

    def test_every_reason_code_can_be_rooted_in_the_c_header(self):
        with open(impact.SKIP_H) as hf:
            text = hf.read()
        codes = set(sl.re.findall(r'X\(\w+,\s*"([^"]+)"\)', text))
        self.assertGreater(len(codes), 50)
        self.assertEqual(len(codes), len(sl.re.findall(r'X\(\w+,\s*"[^"]+"\)', text)))   # unique


if __name__ == '__main__':
    unittest.main()
