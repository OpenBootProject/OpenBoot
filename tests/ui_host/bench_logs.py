# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Relative cost of repainting the Logs list on the host (x86, not the M5): seconds per list repaint."""
import ctypes, sys, time, pathlib
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

def bench():
    L = g.lib()
    L.uih_flush.argtypes = [ctypes.c_uint64]; L.uih_flush.restype = ctypes.c_uint32
    L.uih_render(2)
    n = 5
    t0 = time.perf_counter()
    for _ in range(n):
        L.uih_dirty(24, 248, 2768, 2140)  # the whole list rect incl. shadow margin
        while L.uih_flush(10**9):
            pass
    return (time.perf_counter() - t0) / n

if __name__ == "__main__":
    print(f"{bench()*1000:.0f} ms per list repaint")
