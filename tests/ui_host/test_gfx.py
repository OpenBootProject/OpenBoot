# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools" / "ui"))

W, H = 3456, 2234
OP = dict(FILL=1, FILLA=2, RRECT=3, RING=4, VGRAD=5, TEXT=6, SHADOW=7)
FONT = {"SANS14_M": None}


class Cmd(ctypes.Structure):
    _fields_ = [("op", ctypes.c_int), ("a", ctypes.c_int * 9), ("s", ctypes.c_char * 128)]


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuihost.so"))
    L.uih_fb.restype = ctypes.POINTER(ctypes.c_uint32)
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_text_width.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_cmd.argtypes = [ctypes.POINTER(Cmd)]
    return L


def font_id(name):
    import gen_ui_assets
    return [f["id"] for f in gen_ui_assets.FONT_SET].index("UIF_" + name)


def cmd(L, op, *a, s=b""):
    c = Cmd()
    c.op = OP[op]
    for i, v in enumerate(a):
        c.a[i] = v
    c.s = s
    L.uih_cmd(ctypes.byref(c))


def px(L, x, y):
    return L.uih_fb()[y * W + x]


def setup():
    L = lib()
    L.uih_reset()
    return L


def bg(y):
    t = min(max(((2 * y + 1) * 256 // H) - 128, 0), 256)
    top, bot = (20, 23, 27), (12, 14, 17)
    return tuple(top[i] + (bot[i] - top[i]) * t // 256 for i in range(3))


def rgb(v):
    return ((v >> 16) & 255, (v >> 8) & 255, v & 255)


def test_fill_clipped_to_tile():
    L = setup()
    cmd(L, "FILL", 250, 30, 270, 36, 0xFF0000)  # straddles tile columns (256) and rows (32)
    L.uih_dirty(240, 20, 300, 50)
    assert L.uih_flush(10**9) == 0
    assert px(L, 250, 30) == 0xFF0000 and px(L, 269, 35) == 0xFF0000
    assert px(L, 249, 30) != 0xFF0000 and px(L, 270, 30) != 0xFF0000
    assert px(L, 250, 29) != 0xFF0000 and px(L, 250, 36) != 0xFF0000


def test_background_gradient_matches_pil_formula():
    L = setup()
    L.uih_dirty(0, 0, 8, H)
    L.uih_flush(10**9)
    for y in (0, 300, 559, 560, 1117, 1700, 2233):
        got = rgb(px(L, 3, y))
        assert all(abs(got[i] - bg(y)[i]) <= 1 for i in range(3)), (y, got, bg(y))


def test_rrect_corner_coverage_monotonic_and_centre_solid():
    L = setup()
    cmd(L, "RRECT", 100, 100, 200, 160, 20, 0xFFFFFF, 255)
    L.uih_dirty(90, 90, 210, 170)
    L.uih_flush(10**9)
    assert rgb(px(L, 150, 130)) == (255, 255, 255)
    assert px(L, 100, 100) == 0xDEADBEEF or rgb(px(L, 100, 100)) != (255, 255, 255)  # corner pixel not solid
    prev = -1
    for d in range(0, 20):  # walk along the diagonal into the corner
        v = rgb(px(L, 100 + d, 100 + d))[0]
        assert v >= prev
        prev = v
    assert rgb(px(L, 140, 100)) == (255, 255, 255)  # straight top edge fully covered


def test_alpha_blend_over_gradient():
    L = setup()
    cmd(L, "FILLA", 10, 1000, 40, 1010, 0xFFFFFF, 128)
    L.uih_dirty(10, 1000, 40, 1010)
    L.uih_flush(10**9)
    got, base = rgb(px(L, 20, 1005)), bg(1005)
    for i in range(3):
        assert abs(got[i] - (base[i] + 255) // 2) <= 1


def test_text_truncates_with_ellipsis_and_never_exceeds_max_w():
    L = setup()
    f = font_id("SANS14_M")
    long = b"This is a very long log message that cannot fit"
    cmd(L, "TEXT", 100, 200, f, 0xFFFFFF, 150, s=long)
    L.uih_dirty(0, 150, 500, 230)
    L.uih_flush(10**9)
    xs = [x for x in range(0, 500) if any(px(L, x, y) not in (0xDEADBEEF,) and rgb(px(L, x, y))[0] > 100
                                          for y in range(180, 206))]
    assert xs and max(xs) < 100 + 150 and min(xs) >= 100
    assert L.uih_text_width(f, b"\xe2\x80\xa6") > 0  # the ellipsis glyph exists (U+2026)


def test_text_sanitises_nonascii_and_control_chars():
    L = setup()
    f = font_id("SANS14_M")
    assert abs(L.uih_text_width(f, b"\xc3\xa9\x07") - 2 * L.uih_text_width(f, b"?")) <= 1  # e-acute and BEL -> '?' '?'


def test_flush_budget_carries_over():
    L = setup()
    L.uih_dirty(0, 0, 1024, 128)  # 4x4 tiles
    left = L.uih_flush(0)
    assert left > 0 and L.uih_writes() == 0
    total = 0
    for _ in range(100):
        left = L.uih_flush(8192)  # about one tile of words per call
        if left == 0:
            break
    assert left == 0 and L.uih_writes() == 1024 * 128


def test_only_dirty_tiles_written():
    L = setup()
    L.uih_dirty(300, 70, 310, 80)  # one 16x16 region -> exactly one tile touched
    L.uih_flush(10**9)
    assert 0 < L.uih_writes() <= 256 * 32
    assert px(L, 0, 0) == 0xDEADBEEF


def test_text_width_matches_pillow_without_cumulative_drift():
    import uikit
    L = setup()
    for name, face, size, w in (("SANS14_M", "sans", 14, "Medium"), ("MONO12_R", "mono", 12, "Regular")):
        f = font_id(name)
        text = "reply length timeout, retry 1/3 succeeded " * 2
        ref = getattr(uikit, face)(size, w).getlength(text)
        assert abs(L.uih_text_width(f, text.encode()) - ref) <= 2, name  # per-glyph rounding must not accumulate
