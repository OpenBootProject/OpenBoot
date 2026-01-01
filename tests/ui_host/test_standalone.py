# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess, unittest

HERE = pathlib.Path(__file__).resolve().parent
WIN, USB, MAC, FW, OPTIONS = range(5)
E = b"184DEB02-559C-4FF4-9451-DC8E645CAD76"


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuihost_sa.so"))
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_nv_win.argtypes = [ctypes.c_char_p]
    L.uih_nv_win(E)  # the build has a window: the internal entry exists
    return L


class Standalone(unittest.TestCase):
    def test_windows_is_enabled_and_selected_with_a_good_fd_but_is_not_the_default(self):
        L = lib()
        ctypes.c_int.in_dll(L, "uih_fd_ok").value = 1
        L.uih_model_reset()
        self.assertEqual(L.uih_get(13), 0xFFFFFFFF)  # no default is stored: the choice is the maintainer's (D)
        self.assertEqual(L.uih_get(11), 1)        # the Windows entry is enabled
        self.assertEqual(L.uih_get(1), WIN)       # and selected

    def test_windows_entry_is_off_without_a_good_fd(self):
        L = lib()
        ctypes.c_int.in_dll(L, "uih_fd_ok").value = 0
        L.uih_model_reset()
        self.assertEqual(L.uih_get(11), 0)
        self.assertEqual(L.uih_get(1), OPTIONS)   # the highlight never sits on a disabled entry; with no firmware to start it is Options


if __name__ == "__main__":
    unittest.main()
