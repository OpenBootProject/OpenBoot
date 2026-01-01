# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import random
import struct

from oblink import framing as F


def collect(dec, chunks):
    evs = []
    for c in chunks:
        evs += dec.feed(c)
    return evs


def text_of(evs):
    return b"".join(e[1] for e in evs if e[0] == "text")


def frames_of(evs):
    return [(e[1], e[2]) for e in evs if e[0] == "frame"]


def test_roundtrip_and_known_crc():
    f = F.encode(F.T_PING, b"abcd")
    assert f.startswith(F.MAGIC) and len(f) == 8 + 4 + 4
    # crc over ver,type,len,payload
    body = f[4:-4]
    assert struct.unpack("<I", f[-4:])[0] == F.crc32(body)
    assert F.crc32(b"123456789") == 0xCBF43926
    d = F.Decoder()
    assert collect(d, [f]) == [("frame", F.T_PING, b"abcd")]


def test_text_and_frames_interleaved_any_split():
    f1, f2 = F.encode(F.T_MON_OUT, b"\x01\x00hello"), F.encode(F.T_PING, b"")
    stream = b"boot: line1\r\n" + f1 + b"mid text" + f2 + b"tail\r\n"
    for step in (1, 2, 3, 7, 1000):
        d = F.Decoder()
        evs = collect(d, [stream[i:i + step] for i in range(0, len(stream), step)])
        assert text_of(evs) == b"boot: line1\r\nmid texttail\r\n"
        assert frames_of(evs) == [(F.T_MON_OUT, b"\x01\x00hello"), (F.T_PING, b"")]
        assert not d.pending()


def test_random_splits():
    rnd = random.Random(7)
    parts, want_t, want_f = [], b"", []
    for _ in range(200):
        if rnd.random() < 0.5:
            t = bytes(rnd.choice(b"abc xyz\r\n") for _ in range(rnd.randint(0, 30)))
            parts.append(t)
            want_t += t
        else:
            p = os.urandom(rnd.randint(0, 600))
            parts.append(F.encode(rnd.randint(1, 0x30), p))
            want_f.append(p)
    s = b"".join(parts)
    d = F.Decoder()
    evs, i = [], 0
    while i < len(s):
        n = rnd.randint(1, 50)
        evs += d.feed(s[i:i + n])
        i += n
    assert text_of(evs) == want_t
    assert [p for _, p in frames_of(evs)] == want_f


def test_corrupt_crc_dropped_then_resync():
    good = F.encode(F.T_PING, b"zz")
    bad = bytearray(F.encode(F.T_MON_OUT, b"\x01\x00payload"))
    bad[10] ^= 0x40
    d = F.Decoder()
    evs = collect(d, [b"a" + bytes(bad) + b"b" + good + b"c"])
    assert frames_of(evs) == [(F.T_PING, b"zz")]
    assert d.stats["bad_crc"] == 1
    assert b"a" in text_of(evs) and b"c" in text_of(evs)


def test_truncated_frame_followed_by_real_frame():
    full = F.encode(F.T_MON_OUT, b"\x01\x00" + b"x" * 100)
    trunc = full[:50]
    good = F.encode(F.T_PING, b"ok")
    d = F.Decoder()
    evs = collect(d, [trunc + good])
    # the truncated frame claims more bytes than have arrived: it waits; the quiet-period abandon rescans and finds the good frame
    assert d.pending()
    evs += d.abandon()
    assert (F.T_PING, b"ok") in frames_of(evs)
    # with the stream going on, the claimed length fills up, the crc fails, and the frame inside is found without any abandon
    d = F.Decoder()
    evs = collect(d, [trunc + good + b"y" * 200])
    assert (F.T_PING, b"ok") in frames_of(evs) and d.stats["bad_crc"] == 1


def test_partial_frame_abandon_after_quiet():
    f = F.encode(F.T_PING, b"abcdef")
    d = F.Decoder()
    assert collect(d, [f[:9]]) == []
    assert d.pending()
    evs = d.abandon()
    assert frames_of(evs) == [] and not d.pending() or d.pending() is False
    # stream continues normally
    assert frames_of(d.feed(F.encode(F.T_PING, b"n"))) == [(F.T_PING, b"n")]


def test_console_text_with_magic_lookalike_is_survived():
    # the device guarantees text never contains the magic; if it did anyway the host must not hang or lose later frames
    stream = b"before " + F.MAGIC + b"\x01\x10\x03\x00ab" + b" after\r\n" + F.encode(F.T_PING, b"p")
    d = F.Decoder()
    evs = collect(d, [stream])
    assert (F.T_PING, b"p") in frames_of(evs)
    assert b"before " in text_of(evs)


def test_magic_split_across_feeds_and_prefix_text():
    d = F.Decoder()
    evs = d.feed(b"x\xff")          # \xff may start the magic: held back
    assert text_of(evs) == b"x" and d.pending()
    evs = d.feed(b"y")              # not a magic: released as text
    assert text_of(evs) == b"\xffy"


def test_bad_len_and_version():
    d = F.Decoder()
    evs = d.feed(F.MAGIC + struct.pack("<BBH", 1, 1, 60000) + b"tail")
    assert d.stats["bad_len"] == 1
    evs = d.feed(F.MAGIC + struct.pack("<BBH", 9, 1, 0) + b"\0\0\0\0")
    assert d.stats["bad_ver"] == 1


def test_max_payload():
    p = os.urandom(F.MAX_PAYLOAD)
    assert frames_of(F.Decoder().feed(F.encode(F.T_PUSH_DATA, p))) == [(F.T_PUSH_DATA, p)]
    try:
        F.encode(1, b"x" * (F.MAX_PAYLOAD + 1))
        assert False
    except ValueError:
        pass
