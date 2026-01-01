# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""OBLink wire framing (see ../PROTOCOL.md section 3). Pure logic, no I/O.

A frame is  MAGIC(4) VER(1) TYPE(1) LEN(2 LE) PAYLOAD(LEN) CRC32(4 LE)
where the CRC is zlib.crc32 over VER..PAYLOAD. Everything outside frames is console text.
"""
import struct
import zlib

MAGIC = b"\xff\xfeOB"
VERSION = 1
HDR_LEN = 8
MAX_PAYLOAD = 16384

# frame types
T_HELLO = 0x01
T_HELLO_REPLY = 0x02
T_PING = 0x03
T_PONG = 0x04
T_MON_REQ = 0x10
T_MON_OUT = 0x11
T_MON_END = 0x12
T_PUSH_BEGIN = 0x20
T_PUSH_DATA = 0x21
T_PUSH_END = 0x22
T_PUSH_ACK = 0x23
T_PUSH_DONE = 0x24
T_ERROR = 0x7F


def crc32(data, start=0):
    return zlib.crc32(data, start) & 0xFFFFFFFF


def encode(ftype, payload=b"", ver=VERSION):
    payload = bytes(payload)
    if len(payload) > MAX_PAYLOAD:
        raise ValueError("payload %d > MAX_PAYLOAD" % len(payload))
    body = struct.pack("<BBH", ver, ftype, len(payload)) + payload
    return MAGIC + body + struct.pack("<I", crc32(body))


class Decoder:
    """Incremental splitter of a CDC byte stream into console text and frames.

    feed(bytes) -> list of events:
      ("text", bytes)             console bytes, in order, with the frames cut out
      ("frame", type, payload)    a frame whose CRC holds
      ("bad", reason, raw)        a frame candidate that failed (crc / len / version); raw is dropped from the console
    Bytes that could still be the start of a magic stay buffered until the next feed (or abandon()).
    """

    def __init__(self, accept_versions=(VERSION,)):
        self.buf = b""
        self.accept = tuple(accept_versions)
        self.stats = {"frames": 0, "bad_crc": 0, "bad_len": 0, "bad_ver": 0, "text_bytes": 0}

    def pending(self):
        """True while a possible frame start is buffered (the caller may abandon() it after a quiet period)."""
        return bool(self.buf)

    def abandon(self):
        """Give up the buffered partial frame: its first byte is dropped and the rest is rescanned. Returns events."""
        if not self.buf:
            return []
        n = 4 if self.buf.startswith(MAGIC) else len(self.buf)
        raw = self.buf[:n]
        self.buf = self.buf[n:]
        ev = [("bad", "abandoned", raw)]
        return ev + self._scan(final=True)

    def feed(self, data):
        self.buf += data
        return self._scan(final=False)

    def _text(self, out, b):
        if b:
            self.stats["text_bytes"] += len(b)
            if out and out[-1][0] == "text":
                out[-1] = ("text", out[-1][1] + b)
            else:
                out.append(("text", bytes(b)))

    def _scan(self, final):
        out = []
        buf = self.buf
        i = 0
        while True:
            j = buf.find(MAGIC, i)
            if j < 0:
                # keep a tail that is a proper prefix of MAGIC
                keep = 0
                if not final:
                    for k in range(min(len(MAGIC) - 1, len(buf) - i), 0, -1):
                        if buf.endswith(MAGIC[:k]):
                            keep = k
                            break
                self._text(out, buf[i:len(buf) - keep])
                i = len(buf) - keep
                break
            self._text(out, buf[i:j])
            i = j
            if len(buf) - j < HDR_LEN:
                break  # header incomplete
            ver, ftype, ln = struct.unpack_from("<BBH", buf, j + 4)
            if ver not in self.accept:
                self.stats["bad_ver"] += 1
                out.append(("bad", "version %d" % ver, buf[j:j + 4]))
                i = j + 4
                continue
            if ln > MAX_PAYLOAD:
                self.stats["bad_len"] += 1
                out.append(("bad", "len %d" % ln, buf[j:j + 4]))
                i = j + 4
                continue
            end = j + HDR_LEN + ln + 4
            if len(buf) < end:
                break  # body incomplete
            body = buf[j + 4:j + HDR_LEN + ln]
            (crc,) = struct.unpack_from("<I", buf, end - 4)
            if crc != crc32(body):
                self.stats["bad_crc"] += 1
                out.append(("bad", "crc", buf[j:j + 4]))
                i = j + 4  # rescan inside: a real frame may start within the claimed length
                continue
            self.stats["frames"] += 1
            out.append(("frame", ftype, bytes(buf[j + HDR_LEN:j + HDR_LEN + ln])))
            i = end
        self.buf = buf[i:]
        return out


# ---- payload codecs -------------------------------------------------------------------------

def pack_hello(ver=VERSION, flags=0, nonce=0):
    return struct.pack("<BBHQ", ver, 0, flags, nonce)


def unpack_hello(p):
    ver, _r, flags, nonce = struct.unpack_from("<BBHQ", p)
    return {"ver": ver, "flags": flags, "nonce": nonce}


HELLO_REPLY_FMT = "<BBHIIQ"  # ver, state, caps, max_chunk, window, nonce ; then build id (utf-8)


def pack_hello_reply(ver, state, caps, max_chunk, window, nonce, build=b""):
    return struct.pack(HELLO_REPLY_FMT, ver, state, caps, max_chunk, window, nonce) + bytes(build)


def unpack_hello_reply(p):
    n = struct.calcsize(HELLO_REPLY_FMT)
    ver, state, caps, mc, win, nonce = struct.unpack_from(HELLO_REPLY_FMT, p)
    return {"ver": ver, "state": state, "caps": caps, "max_chunk": mc, "window": win, "nonce": nonce,
            "build": p[n:].decode("utf-8", "replace")}


def pack_mon_req(rid, cmd, flags=0):
    return struct.pack("<HH", rid, flags) + cmd.encode()


def pack_push_begin(rid, addr, total, chunk, image_crc, flags=0):
    return struct.pack("<HHQQII", rid, flags, addr, total, chunk, image_crc)


def pack_push_data(rid, offset, data):
    return struct.pack("<HQ", rid, offset) + bytes(data)


def pack_push_end(rid, total, image_crc):
    return struct.pack("<HQI", rid, total, image_crc)


ACK_FMT = "<HBQQ"      # rid, status, next_off, addr
DONE_FMT = "<HBIQ"     # rid, status, device_crc, next_off

P_OK, P_BAD_ARGS, P_NO_WINDOW, P_BUSY, P_OUT_OF_ORDER, P_CRC_MISMATCH = 0, 1, 2, 3, 4, 5


def pack_push_ack(rid, status, next_off, addr):
    return struct.pack(ACK_FMT, rid, status, next_off, addr)


def unpack_push_ack(p):
    rid, st, off, addr = struct.unpack_from(ACK_FMT, p)
    return {"rid": rid, "status": st, "next_off": off, "addr": addr}


def pack_push_done(rid, status, dev_crc, next_off):
    return struct.pack(DONE_FMT, rid, status, dev_crc, next_off)


def unpack_push_done(p):
    rid, st, crc, off = struct.unpack_from(DONE_FMT, p)
    return {"rid": rid, "status": st, "crc": crc, "next_off": off}
