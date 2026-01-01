# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""A fake OBLink device on a pty, for host tests and for trying the daemon without hardware.
python3 -m oblink fake   prints the pty path to point `oblinkd --port` at."""
import os
import select
import struct
import threading
import tty

from . import framing as F
from .fakemon import LINE_MAX_MON


class FakeDevice:
    def __init__(self, max_chunk=4096, window=16384, build="fake-1", drop_data_every=0, ack_every=1, state=1, replay_text=b"", monitor=None):
        self.monitor = monitor                     # optional handler(line) -> (text, status) | None; see fakemon.py
        self.max_chunk, self.window, self.build, self.state = max_chunk, window, build, state
        self.drop_data_every = drop_data_every     # ignore every Nth PUSH_DATA frame (a lost frame)
        self.ack_every = ack_every                 # ack every Nth accepted chunk
        self.silent_hello = False
        self.replay_text = replay_text             # console text the device sends after every HELLO_REPLY (OBL_CAP_REPLAY: the log ring from its start)
        self.pushes = {}                           # (addr, total, crc) -> bytearray: the received prefix (device RAM, survives a re-attach)
        self.cur = None
        self.ndata = 0
        self.hellos = 0
        self.mon_log = []
        self.mon_busy = False                      # a `slow` command is running: a further MON_REQ is answered with MON_END 0x10, like the device
        self.busy_rejects = 0
        self.busy_once = 0                         # answer the next N MON_REQs with 0x10 without running them
        self.max_concurrent = 0
        self._running = 0
        self.path = None
        self.master = self.slave = None
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self.t = None
        self.attach()

    # ---- USB attach / detach
    def attach(self):
        self.master, self.slave = os.openpty()
        tty.setraw(self.slave)
        tty.setraw(self.master)
        self.path = os.ttyname(self.slave)
        self._stop.clear()
        self.dec = F.Decoder()
        self.t = threading.Thread(target=self._run, args=(self.master,), daemon=True)
        self.t.start()
        return self.path

    def detach(self):
        """The cable is pulled: the host's next read/write on the old port fails."""
        self._stop.set()
        if self.t:
            self.t.join(timeout=2)
        for fd in (self.master, self.slave):
            try:
                os.close(fd)
            except OSError:
                pass
        self.path = None

    # ---- device output
    def write(self, data):
        with self._lock:
            try:
                os.write(self.master, data)
            except OSError:
                pass

    def console(self, text):
        self.write(text if isinstance(text, bytes) else text.encode())

    def frame(self, t, p=b""):
        self.write(F.encode(t, p))

    # ---- device behaviour
    def _run(self, master):
        while not self._stop.is_set():
            r, _, _ = select.select([master], [], [], 0.05)
            if not r:
                continue
            try:
                d = os.read(master, 65536)
            except OSError:
                return
            for e in self.dec.feed(d):
                if e[0] == "frame":
                    self._handle(e[1], e[2])

    def _handle(self, t, p):
        if t == F.T_HELLO:
            self.hellos += 1
            if not self.silent_hello:
                h = F.unpack_hello(p)
                self.frame(F.T_HELLO_REPLY, F.pack_hello_reply(min(h["ver"], F.VERSION), self.state, 0x7, self.max_chunk, self.window, h["nonce"], self.build.encode()))
                if self.replay_text:
                    self.console(self.replay_text)
        elif t == F.T_PING:
            self.frame(F.T_PONG, p)
        elif t == F.T_MON_REQ:
            rid, _fl = struct.unpack_from("<HH", p)
            self._mon(rid, p[4:].decode())
        elif t == F.T_PUSH_BEGIN:
            rid, _fl, addr, total, chunk, crc = struct.unpack_from("<HHQQII", p)
            if total > (1 << 30):
                self.frame(F.T_PUSH_ACK, F.pack_push_ack(rid, F.P_BAD_ARGS, 0, 0))
                return
            addr = addr or 0x800000000
            key = (addr, total, crc)
            self.cur = key
            buf = self.pushes.setdefault(key, bytearray())
            self.frame(F.T_PUSH_ACK, F.pack_push_ack(rid, F.P_OK, len(buf), addr))
        elif t == F.T_PUSH_DATA:
            rid, off = struct.unpack_from("<HQ", p)
            self.ndata += 1
            if self.drop_data_every and self.ndata % self.drop_data_every == 0:
                return
            buf = self.pushes.get(self.cur)
            if buf is None:
                return
            if off != len(buf):
                self.frame(F.T_PUSH_ACK, F.pack_push_ack(rid, F.P_OUT_OF_ORDER, len(buf), self.cur[0]))
                return
            buf += p[10:]
            if (self.ndata % max(1, self.ack_every) == 0) or len(buf) >= self.cur[1]:
                self.frame(F.T_PUSH_ACK, F.pack_push_ack(rid, F.P_OK, len(buf), self.cur[0]))
        elif t == F.T_PUSH_END:
            rid, total, crc = struct.unpack_from("<HQI", p)
            buf = self.pushes.get(self.cur)
            if buf is None or len(buf) != total:
                self.frame(F.T_PUSH_DONE, F.pack_push_done(rid, F.P_OUT_OF_ORDER, 0, len(buf) if buf is not None else 0))
            elif F.crc32(bytes(buf)) != crc:
                self.frame(F.T_PUSH_DONE, F.pack_push_done(rid, F.P_CRC_MISMATCH, F.crc32(bytes(buf)), 0))
                del self.pushes[self.cur]
            else:
                self.frame(F.T_PUSH_DONE, F.pack_push_done(rid, F.P_OK, crc, total))

    def _mon(self, rid, cmd):
        w = lambda s: self.frame(F.T_MON_OUT, struct.pack("<H", rid) + s)
        end = lambda st: self.frame(F.T_MON_END, struct.pack("<HB", rid, st))
        if self.mon_busy or self.busy_once > 0:
            if self.busy_once > 0:
                self.busy_once -= 1
            self.busy_rejects += 1
            end(0x10)
            return
        self.mon_log.append(cmd)
        if self.monitor is not None:
            if len(cmd.encode()) >= LINE_MAX_MON:          # dbg_mon.c mon_exec: a line of LINE_BYTES (160) or more is `bad arguments`
                w(b"bad arguments (monitor help)\n")
                end(1)
                return
            r = self.monitor(cmd)
            if r is not None:
                if r[0]:
                    w(r[0].encode())
                end(r[1])
                return
        if cmd.startswith("slow "):
            self.mon_busy = True
            self._running += 1
            self.max_concurrent = max(self.max_concurrent, self._running)

            def done():
                w(b"slow done\n")
                self._running -= 1
                self.mon_busy = False
                end(0)
            threading.Timer(int(cmd[5:]) / 1000.0, done).start()
            return
        if cmd == "info":
            w(b"build: fake-1\nchip: 0x6050\ndebug cpu: 17 mpidr 0x80010011\nmain: idle hb age 12 ms\nuptime: 42 s\nconsole: con_drop=0\n")
            end(0)
        elif cmd.startswith("echo "):
            w(cmd[5:].encode() + b"\n")
            end(0)
        elif cmd == "big":
            for _ in range(5):
                w(b"x" * 9000)
            end(0)
        elif cmd == "busy":
            end(0x10)
        elif cmd == "silent":
            self.mon_busy = True                   # never ends (a hung command)
        elif cmd == "fail":
            w(b"bad args\n")
            end(1)
        else:
            w(b"unknown command\n")
            end(1)

    def stop(self):
        self.detach()
