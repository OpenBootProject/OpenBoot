# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Chunked image push with CRC and resume (PROTOCOL.md section 6). The host drives; the device keeps the received prefix."""
import struct
import time

from . import framing as F
from .link import LinkDown


class PushError(Exception):
    pass


def push(link, data, addr=0, chunk=None, ack_timeout=2.0, max_stalls=6, timeout=300.0, progress=None):
    """Push `data` (bytes) to the device window at `addr` (0 = the device picks its window). Resumes from whatever prefix the
    device already holds for the same (addr, length, crc). Returns {"ok", "addr", "bytes", "crc", "resumed_from", "retransmits", "s"}.
    Raises PushError (device refusal, CRC mismatch, stall) or LinkDown (port gone; the caller may re-run, resume applies)."""
    t0 = time.monotonic()
    total = len(data)
    crc = F.crc32(data)
    h = link.hello or {}
    max_chunk = min(h.get("max_chunk") or 4096, F.MAX_PAYLOAD - 10)
    chunk = min(chunk or max_chunk, max_chunk)
    window = max(h.get("window") or chunk, chunk)
    rid, q = link.open_request()
    stalls = retrans = 0
    rewound = None
    try:
        link.send_frame(F.T_PUSH_BEGIN, F.pack_push_begin(rid, addr, total, chunk, crc))
        ack = _expect(link, q, F.T_PUSH_ACK, ack_timeout * 3)
        if ack["status"] != F.P_OK:
            raise PushError("device refused the push: status %d" % ack["status"])
        addr = ack["addr"]
        acked = sent = resumed = ack["next_off"] if ack["next_off"] <= total else 0
        while True:
            while acked < total:
                while sent < total and sent - acked < window:
                    n = min(chunk, total - sent)
                    link.send_frame(F.T_PUSH_DATA, F.pack_push_data(rid, sent, data[sent:sent + n]))
                    sent += n
                item = link.get(q, ack_timeout)
                if time.monotonic() - t0 > timeout:
                    raise PushError("push timed out at %d/%d" % (acked, total))
                if item is None:
                    stalls += 1
                    if stalls > max_stalls:
                        raise PushError("push stalled at %d/%d" % (acked, total))
                    retrans += sent - acked
                    sent = acked
                    rewound = None
                    continue
                t, p = item
                if t == F.T_ERROR:
                    raise PushError("device error: %r" % p[2:])
                if t != F.T_PUSH_ACK:
                    continue
                a = F.unpack_push_ack(p)
                stalls = 0
                if a["status"] == F.P_OUT_OF_ORDER:
                    # one lost frame makes every later frame of the window answer out-of-order: rewind once per offset
                    if a["next_off"] != rewound:
                        rewound = a["next_off"]
                        retrans += max(0, sent - a["next_off"])
                        acked = sent = a["next_off"]
                elif a["status"] == F.P_OK:
                    acked = max(acked, min(a["next_off"], total))
                    if acked > (rewound if rewound is not None else -1):
                        rewound = None
                else:
                    raise PushError("push ack status %d" % a["status"])
                if progress:
                    progress(acked, total)
            link.send_frame(F.T_PUSH_END, F.pack_push_end(rid, total, crc))
            done = None
            while done is None:
                item = link.get(q, ack_timeout * 3)
                if item is None:
                    stalls += 1
                    if stalls > max_stalls:
                        raise PushError("no PUSH_DONE")
                    link.send_frame(F.T_PUSH_END, F.pack_push_end(rid, total, crc))
                    continue
                if item[0] == F.T_PUSH_DONE:
                    done = F.unpack_push_done(item[1])
            if done["status"] == F.P_OK:
                if done["crc"] != crc:
                    raise PushError("device crc %08x != %08x" % (done["crc"], crc))
                break
            if done["status"] == F.P_OUT_OF_ORDER and done["next_off"] < total:
                retrans += total - done["next_off"]
                acked = sent = done["next_off"]
                continue
            raise PushError("push done status %d (device crc %08x, host %08x)" % (done["status"], done["crc"], crc))
    finally:
        link.close_request(rid)
    return {"ok": True, "addr": addr, "bytes": total, "crc": crc, "resumed_from": resumed, "retransmits": retrans,
            "s": round(time.monotonic() - t0, 3)}


def _expect(link, q, ftype, timeout):
    end = time.monotonic() + timeout
    while True:
        left = end - time.monotonic()
        if left <= 0:
            raise PushError("no reply to PUSH_BEGIN")
        item = link.get(q, left)
        if item is None:
            raise PushError("no reply to PUSH_BEGIN")
        if item[0] == ftype:
            return F.unpack_push_ack(item[1])
        if item[0] == F.T_ERROR:
            raise PushError("device error: %r" % item[1][2:])
