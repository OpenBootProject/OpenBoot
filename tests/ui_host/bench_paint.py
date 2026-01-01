# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host-side paint benchmark: wall time of the compositor per scenario (x86, relative cost of the device's CPU
composition). Run: python tests/ui_host/bench_paint.py [repeat]. Prints ms, 32-row store calls and words stored."""
import ctypes, sys, time, pathlib
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

NAMES = ["init", "boot", "logs", "system", "settings"]


def timed(L, fn, n):
    best = None
    for _ in range(n):
        L.uih_clear_counts()
        t0 = time.perf_counter()
        fn()
        dt = time.perf_counter() - t0
        best = dt if best is None else min(best, dt)
    return best, L.uih_store_rows(), L.uih_writes()


def flush_all(L):
    while L.uih_flush(10**12):
        pass


def bench(n=3):
    L = g.lib()
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_store_rows.restype = ctypes.c_uint64
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_get.restype = ctypes.c_uint32
    rows = []
    for page in range(5):
        L.uih_render(page)

        def full():
            L.uih_dirty_all()
            flush_all(L)
        rows.append((f"full repaint {NAMES[page]}",) + timed(L, full, n))
    # Boot page: selection change (Right/Left keys alternate between the enabled entries), single empty tile
    L.uih_render(1)
    L.uih_push_key.argtypes = [ctypes.c_int]

    def sel_change():
        key = 2 if L.uih_get(1) < 2 else 1  # UIK_RIGHT=2, UIK_LEFT=1
        L.uih_push_key(key)
        L.uih_step()
        flush_all(L)
    rows.append(("boot selection change",) + timed(L, sel_change, max(n, 4)))

    def tile():
        L.uih_dirty(100, 300, 356, 332)
        flush_all(L)
    rows.append(("single empty tile 256x32",) + timed(L, tile, max(n, 10)))
    return rows


if __name__ == "__main__":
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    print(f"{'scenario':32s} {'ms':>9s} {'rows':>7s} {'Mwords':>8s}")
    for name, t, r, w in bench(n):
        print(f"{name:32s} {t*1000:9.3f} {r:7d} {w/1e6:8.3f}")
