# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""One open OBLink port: reader thread, console ring, frame dispatch, HELLO handshake, monitor RPC."""
import queue
import struct
import threading
import time

from . import framing as F
from .monsched import MonSched, MonClosed

RING_MAX = 4 << 20
HELLO_INTERVAL = 0.5
STALE_PARTIAL_S = 0.5
MON_BUSY = 0x10
BUSY_RETRIES = 3
BUSY_RETRY_S = 0.05


class LinkDown(Exception):
    pass


class Link:
    def __init__(self, port, opener=None, hello_interval=HELLO_INTERVAL, log=None):
        self.port = port
        self.hello_interval = hello_interval
        self.log = log or (lambda m: None)
        if opener is None:
            import serial
            opener = lambda p: serial.Serial(p, 115200, timeout=0.05, write_timeout=5)
        self.ser = opener(port)
        self.dec = F.Decoder()
        self.wlock = threading.Lock()
        self.cv = threading.Condition()           # guards ring, hello, dead
        self.ring = bytearray()
        self.ring_base = 0                        # absolute offset of ring[0]
        self.hello = None                         # dict from HELLO_REPLY once the device answered
        self.dead = None                          # reason string once the port failed
        self.sched = MonSched()                   # one device monitor command at a time (monsched.py)
        self.waiters = {}
        self.wl = threading.Lock()
        self._rid = 0
        self.nonce = int(time.time() * 1000) & 0xFFFFFFFFFFFF
        self.stats = {"rx_bytes": 0, "tx_bytes": 0, "frames_rx": 0, "frames_tx": 0, "bad_frames": 0, "hello_tx": 0, "pongs": 0}
        self._stop = threading.Event()
        self.t = threading.Thread(target=self._reader, daemon=True, name="oblink-rd")
        self.t.start()

    # ------------------------------------------------------------------ plumbing
    def next_id(self):
        with self.wl:
            self._rid = (self._rid % 0xFFFF) + 1
            return self._rid

    def send_frame(self, ftype, payload=b""):
        data = F.encode(ftype, payload)
        self.write_raw(data)
        self.stats["frames_tx"] += 1

    def write_raw(self, data):
        if self.dead:
            raise LinkDown(self.dead)
        try:
            with self.wlock:
                self.ser.write(data)
            self.stats["tx_bytes"] += len(data)
        except Exception as e:
            self._die("write: %s" % e)
            raise LinkDown(self.dead)

    def _die(self, why):
        with self.cv:
            if self.dead is None:
                self.dead = why
            self.cv.notify_all()
        self.sched.close()
        with self.wl:
            for q in self.waiters.values():
                q.put(None)

    def _send_hello(self):
        try:
            self.send_frame(F.T_HELLO, F.pack_hello(F.VERSION, 0, self.nonce))
            self.stats["hello_tx"] += 1
        except LinkDown:
            pass

    def _reader(self):
        last_hello = 0.0
        last_data = time.monotonic()
        try:
            while not self._stop.is_set():
                try:
                    d = self.ser.read(self.ser.in_waiting or 1) # not read(4096): pyserial waits for all 4096 bytes or the 0.05 s timeout, which delayed every short frame (PONG, PUSH_ACK) by up to 50 ms
                except Exception as e:
                    self._die("read: %s" % e)
                    return
                now = time.monotonic()
                if d:
                    last_data = now
                    self.stats["rx_bytes"] += len(d)
                    self._events(self.dec.feed(d))
                elif self.dec.pending() and now - last_data > STALE_PARTIAL_S:
                    self._events(self.dec.abandon())
                if self.hello is None and now - last_hello >= self.hello_interval:
                    last_hello = now
                    self._send_hello()
        finally:
            if self.dead is None and not self._stop.is_set():
                self._die("reader ended")

    def _events(self, evs):
        for e in evs:
            if e[0] == "text":
                self._console(e[1])
            elif e[0] == "bad":
                self.stats["bad_frames"] += 1
            else:
                self.stats["frames_rx"] += 1
                self._frame(e[1], e[2])

    def _console(self, b):
        with self.cv:
            self.ring += b
            over = len(self.ring) - RING_MAX
            if over > 0:
                del self.ring[:over]
                self.ring_base += over
            self.cv.notify_all()

    def _frame(self, t, p):
        if t == F.T_HELLO_REPLY:
            try:
                h = F.unpack_hello_reply(p)
            except struct.error:
                return
            with self.cv:
                self.hello = h
                self.cv.notify_all()
        elif t == F.T_HELLO:
            # the device restarted without a USB re-enumeration: forget the old session and answer
            with self.cv:
                self.hello = None
            self.sched.reset()           # the device lost whatever it was running
            self._send_hello()
        elif t == F.T_PING:
            try:
                self.send_frame(F.T_PONG, p)
            except LinkDown:
                pass
        elif t == F.T_PONG:
            self.stats["pongs"] += 1
            self._deliver(0xFFFF, t, p)
        elif t in (F.T_MON_OUT, F.T_MON_END, F.T_PUSH_ACK, F.T_PUSH_DONE, F.T_ERROR) and len(p) >= 2:
            rid = struct.unpack_from("<H", p)[0]
            if t == F.T_MON_END and (p[2] if len(p) > 2 else 0) != MON_BUSY:
                self.sched.end(rid)      # the device is idle again: the next monitor request may go (even if the caller timed out)
            self._deliver(rid, t, p)

    def _deliver(self, rid, t, p):
        with self.wl:
            q = self.waiters.get(rid)
        if q is not None:
            q.put((t, p))

    def open_request(self, rid=None):
        rid = rid or self.next_id()
        q = queue.Queue()
        with self.wl:
            self.waiters[rid] = q
        return rid, q

    def close_request(self, rid):
        with self.wl:
            self.waiters.pop(rid, None)

    def get(self, q, timeout):
        """Next (type, payload) of a request queue; None on timeout; raises LinkDown if the port died."""
        try:
            item = q.get(timeout=timeout)
        except queue.Empty:
            return None
        if item is None:
            raise LinkDown(self.dead or "link down")
        return item

    # ------------------------------------------------------------------ public
    def wait_ready(self, timeout):
        """True once the device answered HELLO; False on timeout; raises LinkDown if the port died first."""
        end = time.monotonic() + timeout
        with self.cv:
            while self.hello is None:
                if self.dead:
                    raise LinkDown(self.dead)
                left = end - time.monotonic()
                if left <= 0:
                    return False
                self.cv.wait(left)
            return True

    def console_end(self):
        with self.cv:
            return self.ring_base + len(self.ring)

    def console_read(self, since, timeout=0.0, until=None, maxbytes=1 << 20):
        """Bytes from absolute offset `since`: (data, new_offset, truncated). Blocks until some arrive, `until` (bytes) appears
        in the data returned so far, or the timeout; the caller loops for a stream."""
        end = time.monotonic() + timeout
        with self.cv:
            while True:
                truncated = since < self.ring_base
                if truncated:
                    since = self.ring_base
                off = since - self.ring_base
                if off < len(self.ring):
                    data = bytes(self.ring[off:off + maxbytes])
                    return data, since + len(data), truncated
                if self.dead:
                    return b"", since, truncated
                left = end - time.monotonic()
                if left <= 0:
                    return b"", since, truncated
                self.cv.wait(left)

    def monitor(self, cmd, idle=20.0, total=120.0, prio="normal"):
        """Run a monitor command. Returns (text, status): status 0 OK, 1 E01, 0x10 busy, None when no MON_END came in time.
        Raises MonStuck / MonTimeout (lock) and LinkDown."""
        text, st, _w = self.monitor_ex(cmd, idle, total, prio)
        return text, st

    def monitor_ex(self, cmd, idle=20.0, total=120.0, prio="normal"):
        """(text, status, waited_ms). The device runs one command at a time: the lock (self.sched) is held until MON_END or a session reset,
        also when this call times out; a 0x10 answer inside the lock is retried."""
        try:
            tok, waited = self.sched.acquire(prio, total)
        except MonClosed:
            raise LinkDown(self.dead or "link down")
        done = False
        try:
            for attempt in range(1 + BUSY_RETRIES):
                if attempt:
                    time.sleep(BUSY_RETRY_S)
                text, status = self._mon_once(tok, cmd, idle, total)
                if status != MON_BUSY:
                    break
            done = status is not None
            return text, status, int(waited * 1000)
        finally:
            if done:
                self.sched.release(tok)      # MON_END came (a 0x10 included): the device is not running our command
            else:
                self.sched.abandon(tok)      # timeout or LinkDown: stays held until the late MON_END or a reset

    def _mon_once(self, tok, cmd, idle, total):
        rid, q = self.open_request()
        self.sched.bind(tok, rid)
        out = bytearray()
        status = None
        t_end = time.monotonic() + total
        try:
            self.send_frame(F.T_MON_REQ, F.pack_mon_req(rid, cmd))
            while True:
                left = min(idle, t_end - time.monotonic())
                if left <= 0:
                    break
                item = self.get(q, left)
                if item is None:
                    break
                t, p = item
                if t == F.T_MON_OUT:
                    out += p[2:]
                elif t == F.T_MON_END:
                    status = p[2] if len(p) > 2 else 0
                    break
                elif t == F.T_ERROR:
                    out += b"\n[device error %s]\n" % p[2:]
                    status = 1
                    break
        finally:
            self.close_request(rid)
        return out.decode("utf-8", "replace"), status

    def ping(self, timeout=2.0):
        rid, q = self.open_request(0xFFFF)
        try:
            self.send_frame(F.T_PING, struct.pack("<I", 0xFFFFFFFF)[:4])
            return self.get(q, timeout) is not None
        finally:
            self.close_request(rid)

    def close(self):
        self._stop.set()
        try:
            self.ser.close()
        except Exception:
            pass
        self._die("closed")
        self.t.join(timeout=2)
