#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# the files test_scancap.c writes (a frame in each layout, through the KMD-side chunked read) decode with tools/agxcap/scanout2png.py to the pixels the test put in; plus the decoder's own test
set -eu
cd "$(dirname "$0")"
d=build/scancap_out
rm -rf "$d"; mkdir -p "$d"
# its own build: the gate runs this check while the groups build and run build/test_scancap (a missing or half-linked binary was the failure of the first parallel gate)
make -s build/chk/test_scancap > "$d/make.log" 2>&1 || { cat "$d/make.log"; exit 1; }
AGX_SCANCAP_OUT="$d" build/chk/test_scancap > "$d/log" || { cat "$d/log"; exit 1; }
for n in linear compressed; do
    python3 -I ../../tools/agxcap/scanout2png.py "$d/$n.bin" "$d/$n.png" > /dev/null
    python3 -I - "$d/$n.png" "$d/$n.bin.rgba" <<'PY'
import struct, sys, zlib
png, exp = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
w, h = struct.unpack('>II', png[16:24])
assert (w, h) == struct.unpack_from('<II', exp, 16), 'size'
i, idat = 8, b''
while i < len(png):
    n = struct.unpack('>I', png[i:i + 4])[0]
    idat += png[i + 8:i + 8 + n] if png[i + 4:i + 8] == b'IDAT' else b''
    i += 12 + n
raw = zlib.decompress(idat)
px = b''.join(raw[y * (w * 4 + 1) + 1:(y + 1) * (w * 4 + 1)] for y in range(h))
assert px == exp[80:], 'pixels differ'
PY
done
python3 -I ../../tools/agxcap/test_scanout2png.py > /dev/null
echo "check_scancap_png: ok"
