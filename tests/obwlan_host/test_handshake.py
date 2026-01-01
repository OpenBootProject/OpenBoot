#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""An independent WPA2-PSK supplicant (hashlib, hmac, cryptography's AES key unwrap) against the driver's authenticator (test_conn hs): the 4-way handshake must
complete, message 3 must unwrap to the RSN element + the GTK KDE, and a wrong PMK must be refused at message 2. usage: test_handshake.py <test_conn binary>"""
import hashlib, hmac, struct, subprocess, sys
from cryptography.hazmat.primitives.keywrap import aes_key_unwrap

def prf(key, label, data, n):
    out = b""
    i = 0
    while len(out) < n:
        out += hmac.new(key, label + b"\0" + data + bytes([i]), hashlib.sha1).digest()
        i += 1
    return out[:n]

def run(pmk_auth, pmk_supp):
    aa, spa = bytes.fromhex("74fa294751ae"), bytes.fromhex("c0c7db1a8864")
    rsne = bytes.fromhex("30140100000fac040100000fac040100000fac020c00")
    p = subprocess.Popen([sys.argv[1], "hs"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    def tx(b): p.stdin.write(b.hex() + "\n"); p.stdin.flush()
    for x in (pmk_auth, aa, spa, rsne): tx(x)
    m1 = bytes.fromhex(p.stdout.readline().strip())
    assert m1[:6] == spa and m1[6:12] == aa and m1[12:14] == b"\x88\x8e" and m1[14:16] == b"\x02\x03" and len(m1) == 14 + 4 + 95
    assert struct.unpack(">H", m1[16:18])[0] == 95 and m1[18] == 2 and struct.unpack(">H", m1[19:21])[0] == 0x008a and m1[21:23] == b"\x00\x10"
    rc, anonce = m1[23:31], m1[31:63]
    snonce = bytes(range(32))
    ptk = prf(pmk_supp, b"Pairwise key expansion", min(aa, spa) + max(aa, spa) + min(anonce, snonce) + max(anonce, snonce), 48)
    kck, kek = ptk[:16], ptk[16:32]
    def key(info, nonce, kd):
        body = bytes([2]) + struct.pack(">HH", info, 0) + rc_cur + nonce + bytes(16 + 8 + 8) + bytes(16) + struct.pack(">H", len(kd)) + kd
        e = bytes([1, 3]) + struct.pack(">H", len(body)) + body
        mic = hmac.new(kck, e, hashlib.sha1).digest()[:16]
        return aa + spa + b"\x88\x8e" + e[:4 + 77] + mic + e[4 + 93:]
    rc_cur = rc
    tx(key(0x010a, snonce, rsne))
    line = p.stdout.readline().strip()
    if line.startswith("m2"):
        p.wait()
        return line
    m3 = bytes.fromhex(line)
    info = struct.unpack(">H", m3[19:21])[0]
    assert info == 0x13ca and m3[31:63] == anonce and int.from_bytes(m3[23:31], "big") == int.from_bytes(rc, "big") + 1
    e = bytearray(m3[14:])
    mic = bytes(e[4 + 77:4 + 93])
    e[4 + 77:4 + 93] = bytes(16)
    assert hmac.new(kck, bytes(e), hashlib.sha1).digest()[:16] == mic, "message 3 MIC"
    kdl = struct.unpack(">H", m3[14 + 4 + 93:14 + 4 + 95])[0]
    assert struct.unpack(">H", m3[16:18])[0] == 95 + kdl and len(m3) == 14 + 4 + 95 + kdl
    kd = aes_key_unwrap(kek, m3[14 + 4 + 95:])
    assert kd[:len(rsne)] == rsne, "RSN element in message 3"
    k = kd[len(rsne):]
    assert k[:8] == bytes.fromhex("dd16000fac010100") and k[8:24] == bytes(range(0x70, 0x80)), "GTK KDE"
    assert k[24:] in (b"", b"\xdd" + bytes(len(k) - 25))
    rc_cur = m3[23:31]
    tx(key(0x030a, bytes(32), b""))
    r = p.stdout.readline().strip()
    p.wait()
    return r

pmk = hashlib.pbkdf2_hmac("sha1", b"test passphrase", b"net", 4096, 32)
assert run(pmk, pmk) == "m4 4"
assert run(pmk, bytes(32)) == "m2 -1"
print("obwlan_host handshake: ALL PASS")
