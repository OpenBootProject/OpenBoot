# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of tools/agxpkg/perfledger.py (NATIVE-PERF S0): the KMD PL lines and the UMD AGXPERF line, as the C formatters write them."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'tools', 'agxpkg'))
import perfledger as pl  # noqa: E402

KMD_A = ['agxkmd: PL v1 pid=1234 img=dwm.exe jobs=10 passes=12 chains=1 c0kib=8192 c1kib=64 pst=5:4,7:6 pow=10',
         'agxkmd: PL v1 pid=1234 s1 ddi_thr=10:120:30 cache0=10:3200:400 prepare=10:900:100 kick_ta=9:2700:400',
         'agxkmd: PL v1 pid=1234 s2 ta=9:900:100 ta_3d=9:90:20 d3=9:13500:2000 end_seen=9:450:80',
         'agxkmd: PL v1 pid=1234 s3 cache1=10:200:30 report=10:100:20 total=10:22000:3000']
KMD_B = [l.replace('jobs=10', 'jobs=30').replace('d3=9:13500:2000', 'd3=29:40500:2500') for l in KMD_A]


class ParseTests(unittest.TestCase):
    def test_kmd_snapshot_and_last_wins(self):
        r = pl.parse(['noise'] + KMD_A + ['agxkmd: health gpu: busy 42% (x), P-state 7 (900 MHz; -1 = not read), cmo 800 KiB per submit over 12 submits'] + KMD_B)
        snaps = r['kmd'][1234]
        self.assertEqual(len(snaps), 2)
        last = pl.snapshot(snaps, False)
        self.assertEqual(last['jobs'], 30)
        self.assertEqual(last['pst'], {5: 4, 7: 6})
        self.assertEqual(last['stages']['d3'], {'n': 29, 'sum_us': 40500, 'max_us': 2500})
        self.assertIn('busy 42%', r['health'][0])

    def test_delta_is_last_minus_first(self):
        r = pl.parse(KMD_A + KMD_B)
        d = pl.snapshot(r['kmd'][1234], True)
        self.assertEqual(d['jobs'], 20)
        self.assertEqual(d['stages']['d3'], {'n': 20, 'sum_us': 27000, 'max_us': 2500})   # a delta keeps the later maximum
        self.assertEqual(d['img'], 'dwm.exe')

    def test_histogram_lines(self):
        r = pl.parse(KMD_A + ['agxkmd: PLH v1 pid=1234 d3 9:4 11:5'])
        self.assertEqual(r['kmd'][1234][0]['hist']['d3'], {9: 4, 11: 5})
        self.assertIn('hist d3', pl.fmt_kmd(1234, r['kmd'][1234][0]))

    def test_umd_line_and_text(self):
        line = ('agxumd: AGXPERF v1 pid=77 flush=100 ops=900 passes=300 ecl_us=500000 build_us=200000 place_us=100000 submit_us=50000 wait_us=120000 lock_us=9000 locks=70 subs=110 '
                'poolkib=2048 gap_us=30000 retw=40/8000/512 vpblt=3/90000/6075 vprefused=1 cpucopy=5/100 maprd=2/700 mapwr=9/90 update=11/220 fr.flush=60 fr.present=40')
        r = pl.parse([line])
        s = r['umd'][77][0]
        self.assertEqual(s['retw'], [40, 8000, 512])
        self.assertEqual(s['maprd'], [2, 700])
        self.assertEqual(s['fr.present'], 40)
        t = pl.fmt_umd(77, s)
        self.assertIn('100 flushes', t)
        self.assertIn('VideoProcessorBlt (CPU)', t)
        self.assertIn('flush=60', t)
        self.assertIn('present=40', t)

    def test_no_lines_is_rc1(self):
        d = tempfile.mkdtemp()
        try:
            f = os.path.join(d, 'x.txt')
            with open(f, 'w') as fh:
                fh.write('agxkmd: nothing here\n')
            self.assertEqual(pl.main([f]), 1)
        finally:
            shutil.rmtree(d)

    def test_c_umd_line_parses(self):
        cc = shutil.which('cc')
        if not cc:
            self.skipTest('no cc')
        d = tempfile.mkdtemp()
        try:
            src = os.path.join(d, 't.c')
            with open(src, 'w') as fh:
                fh.write('#include <stdio.h>\n#include "agxumd_ledger.h"\nint main(void){char b[1900];g_agx_ul.on=1;agx_ul_add(AGX_ULE_RETWIDDLE,2000,4096);agx_ul_flush(0,"flush",5,2);'
                                 'agx_ul_ecl(100,40,20,10,5,3,7,2048,2,9);agx_ul_format(b,sizeof b,99,1000000);printf("agxumd: %s\\n",b);return 0;}\n')
            exe = os.path.join(d, 't')
            u = os.path.join(REPO, 'win', 'gpu', 'agxumd')
            subprocess.run([cc, '-I' + u, '-o', exe, src, os.path.join(u, 'agxumd_skip.c')], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            s = pl.parse([out])['umd'][99][0]
            self.assertEqual(s['flush'], 1)
            self.assertEqual(s['retw'], [1, 2000, 4])
            self.assertEqual(s['fr.flush'], 1)
            self.assertEqual(s['poolkib'], 2)
        finally:
            shutil.rmtree(d)

    def test_c_kmd_lines_parse(self):
        cc = shutil.which('cc')
        if not cc:
            self.skipTest('no cc')
        d = tempfile.mkdtemp()
        try:
            src = os.path.join(d, 't.c')
            with open(src, 'w') as fh:
                fh.write('#include <stdio.h>\n#include <string.h>\n#include "agx_perfledger.h"\nstatic struct agx_pl pl;\n'
                                 'int main(void){char b[512];struct agx_pl_job j;struct agx_pl_proc *p;unsigned i,w;agx_pl_init(&pl);p=agx_pl_slot(&pl,321,"app.exe");'
                                 'for(i=0;i<AGX_PLS_N;i++)j.us[i]=AGX_PL_NA;j.us[AGX_PLS_D3]=1500;j.us[AGX_PLS_TOTAL]=2500;j.c0_bytes=1<<20;j.c1_bytes=0;j.passes=3;j.pstate=6;j.powered=1;'
                                 'agx_pl_job(p,&j);agx_pl_job(p,&j);agx_pl_fmt_head(p,b,sizeof b);printf("agxkmd: %s\\n",b);'
                                 'for(w=1;w<=3;w++){agx_pl_fmt_stages(p,w,b,sizeof b);printf("agxkmd: %s\\n",b);}'
                                 'agx_pl_fmt_hist(p,AGX_PLS_D3,b,sizeof b);printf("agxkmd: %s\\n",b);return 0;}\n')
            exe = os.path.join(d, 't')
            k = os.path.join(REPO, 'win', 'gpu', 'agxkmd', 'core')
            subprocess.run([cc, '-I' + k, '-o', exe, src, os.path.join(k, 'agx_perfledger.c')], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            s = pl.parse(out.splitlines())['kmd'][321][0]
            self.assertEqual((s['img'], s['jobs'], s['passes'], s['chains'], s['c0kib']), ('app.exe', 2, 6, 2, 2048))
            self.assertEqual(s['pst'], {6: 2})
            self.assertEqual(s['stages']['d3'], {'n': 2, 'sum_us': 3000, 'max_us': 1500})
            self.assertEqual(s['stages']['total']['sum_us'], 5000)
            self.assertEqual(len(s['hist']['d3']), 1)
        finally:
            shutil.rmtree(d)


if __name__ == '__main__':
    unittest.main()
