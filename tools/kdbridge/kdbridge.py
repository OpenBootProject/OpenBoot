#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""kdbridge.py: WinDbg kernel debugging over the guest's virtual serial port (KD_VUART images) as a TCP server.

  WinDbg (build-vm)  <--TCP-->  kdbridge.py  <--monitor `kd poll`-->  the M5's debug core  <--stage-2 PL011-->  Windows kdcom

The bridge is a byte pump. It listens on TCP (default 0.0.0.0:5025); one client at a time (WinDbg). Its loop is one monitor command per round:
    kd poll 1024 <hex bytes from the client, if any>
whose reply (`kd: got= sent= pend= free= seq=` and `kd-data: <hex>`) carries the bytes Windows wrote. Every poll is also the heartbeat that tells the
guest a debugger is connected (without polls the guest drops its serial output, so a Windows with debugging on never blocks without a debugger).

Transports for the monitor (kdvuart.h / dbg_mon.c cmd_kd define what is spoken):
  --oblink HOST:PORT  oblinkd's TCP front end (tools/oblink; the plain-USB OBLink link, VID:PID 1209:316d), default OBLINK_CTL or 127.0.0.1:7766. The
                      bridge takes oblinkd's `kd` lease (one writer of the guest rings) and sends every poll as `send-monitor prio=kd`. The monitor
                      rejects command lines of 160 bytes or more, so IN_MAX stays 64 (`kd poll 1024 ` + 128 hex = 141). When the link drops and
                      returns (a sideload hand-over) the WinDbg client is dropped and the bridge keeps listening.
KIS transports (native KIS is removed from the device in a later step; use --oblink):
  --tty PATH          a local tty: the M5's native KIS channel 0 (/dev/cu.kis-100000-ch-0) on the M1, after `macvdmtool debugusb`. The node has ONE reader:
                      do not run this next to a hw-run session that holds it. Console text and RSP packets share the stream; the console text is skipped.
  --pipe "CMD"        a shell command whose stdin/stdout is the same byte stream, e.g.
                        --pipe "ssh m1 ~/m1n1-work/.venv/bin/python3 -u /path/kdbridge.py --relay-tty /dev/cu.kis-100000-ch-0"
                      (runs a relay process on the M1: NEEDS THE MAINTAINER'S OK, the M1 runs only the launcher's work)
  --agent "CMD"       the hw-run M1 agent protocol (JSON lines, tools/hw-run/m1/hwrun_m1.py: {"op":"mon","cmd":...}); for when an agent this bridge started owns the link
  --sim               a simulated target (an echo guest on a Python copy of the ring model): the self-test and a dry run for the TCP side
  --relay-tty PATH    (the M1 side of --pipe) copy bytes between stdin/stdout and the tty, nothing else

WinDbg: `windbg -k com:port=<bridge ip>,ipport=5025,baud=115200` (the debugger is the TCP client; "port" is the host, "ipport" the TCP port; this is the syntax
QEMU/VM serial-over-TCP guides use, UNVERIFIED on this Windows ARM64 target: see DEV-MODE.md). 5025 is a TCP port, the baud value is ignored by the bridge.
"""
import argparse, json, os, re, select, socket, subprocess, sys, termios, threading, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "oblink"))

POLL_MAX = 1024
IN_MAX = 64     # host->guest bytes per command: the monitor's command line holds about 200 characters (HW 2026-11-23: 64 bytes pass, 100 give `bad arguments`)
PKT = re.compile(rb"\$([^#$]*)#[0-9a-fA-F]{2}")
KD_LINE = re.compile(r"kd: got=(\d+) sent=(\d+) pend=(\d+) free=(\d+) seq=(\d+)")
KD_DATA = re.compile(r"kd-data: ([0-9a-fA-F]*)")


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)


# ------------------------------------------------------------------ monitor transports: mon(cmd) -> text
class RspStream:
    """RSP qRcmd over a byte stream (fd pair). The target answers each command with O packets (the text, hex) and one final packet."""

    def __init__(self, rfd, wfd, name):
        self.rfd, self.wfd, self.name = rfd, wfd, name
        self.buf = b""

    def _read(self, timeout):
        r, _, _ = select.select([self.rfd], [], [], timeout)
        if not r:
            return b""
        d = os.read(self.rfd, 4096)
        if not d:
            raise ConnectionError("%s: end of stream" % self.name)
        return d

    def _w(self, data):
        # native KIS hands the M5 only whole 32-bit words of a write (hwrun_m1.py KisNode.write, run native-kis-3): pad every write with spaces (the stub skips them)
        os.write(self.wfd, data + b" " * (-len(data) % 4))

    def mon(self, cmd, total=5.0):
        return self._mon(cmd, total)

    def _mon(self, cmd, total=5.0):
        payload = b"qRcmd," + cmd.encode().hex().encode()
        # what is waiting is console text or a late packet of an earlier command: dropped, the stub speaks only when asked
        self.buf = b""
        while select.select([self.rfd], [], [], 0)[0]:
            if not os.read(self.rfd, 4096):
                raise ConnectionError("%s: end of stream" % self.name)
        self._w(b"$" + payload + b"#%02x" % (sum(payload) & 255))
        out, pos, t0 = b"", 0, time.time()
        while time.time() - t0 < total:
            self.buf += self._read(0.05)
            while True:
                m = PKT.search(self.buf, pos)
                if not m:
                    break
                pos = m.end()
                self._w(b"+")
                body = m.group(1)
                if body[:1] == b"O" and body != b"OK":
                    try:
                        out += bytes.fromhex(body[1:].decode())
                    except ValueError:
                        pass
                else:
                    self.buf = self.buf[pos:]
                    return out.decode("utf-8", "replace")
        raise TimeoutError("%s: no final packet for %r in %.1f s" % (self.name, cmd[:40], total))


def open_tty(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    a = termios.tcgetattr(fd)
    a[0] = a[1] = a[3] = 0
    a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    a[4] = a[5] = termios.B115200
    a[6][termios.VMIN], a[6][termios.VTIME] = 0, 0
    termios.tcsetattr(fd, termios.TCSANOW, a)
    return fd


class TtyMon(RspStream):
    def __init__(self, path):
        fd = open_tty(path)
        super().__init__(fd, fd, path)


class PipeMon(RspStream):
    def __init__(self, cmd):
        self.p = subprocess.Popen(cmd, shell=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        super().__init__(self.p.stdout.fileno(), self.p.stdin.fileno(), cmd)


class AgentMon:
    """hwrun_m1.py's JSON lines: {"id":n,"op":"mon","cmd":...} -> {"t":"re","id":n,"ok":true,"text":...}; the agent's unasked {"t":"con"} lines are skipped."""

    def __init__(self, cmd):
        self.p = subprocess.Popen(cmd, shell=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.n = 0

    def mon(self, cmd, total=5.0):
        self.n += 1
        self.p.stdin.write(json.dumps({"id": self.n, "op": "mon", "cmd": cmd, "idle": total, "total": total}) + "\n")
        self.p.stdin.flush()
        for line in self.p.stdout:
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("t") == "re" and r.get("id") == self.n:
                if not r.get("ok"):
                    raise RuntimeError("agent: %s" % r.get("why", r))
                return r.get("text", "")
        raise ConnectionError("agent ended")


class OblinkMon:
    """The monitor over oblinkd (oblink.client). Takes the kd lease up front, so a second bridge is refused at start."""

    def __init__(self, hostport=None):
        from oblink.client import Oblink
        if hostport:
            host, _, port = hostport.rpartition(":")
            self.c = Oblink(host or "127.0.0.1", int(port))
        else:
            self.c = Oblink()
        self.c.lease("kd")                    # RuntimeError "kd lease held by another client" when another bridge polls

    def mon(self, cmd, total=5.0):
        return self.c.mon(cmd, total, prio="kd")


class SimMon:
    """A simulated target: the Python image of kdvuart.h's rings with a guest that echoes every byte it receives (uppercased, to show it went through)."""

    def __init__(self):
        self.tx = bytearray()   # guest -> host
        self.rx = bytearray()   # host -> guest
        self.seq = 0
        self.lock = threading.Lock()

    def mon(self, cmd, total=5.0):
        w = cmd.split()
        if w[:2] != ["kd", "poll"]:
            return "bad arguments (monitor help)\n"
        mx = int(w[2])
        data = bytes.fromhex(w[3]) if len(w) > 3 else b""
        with self.lock:
            self.seq += 1
            put = min(len(data), 4096 - len(self.rx))
            self.rx += data[:put]
            # the guest drains its RX and echoes: a stand-in for kdcom answering a packet
            self.tx += bytes(b - 32 if 97 <= b <= 122 else b for b in self.rx)
            self.rx.clear()
            got = bytes(self.tx[:mx])
            del self.tx[:mx]
            s = "kd: got=%d sent=%d pend=%d free=%d seq=%d\n" % (len(got), put, len(self.tx), 4096 - len(self.rx), self.seq)
            if got:
                s += "kd-data: %s\n" % got.hex()
        return s


# ------------------------------------------------------------------ the bridge
class Bridge:
    def __init__(self, mon, idle_ms=5, slow_ms=25):
        if idle_ms == 0:
            slow_ms = 0                       # back to back polling (probe P5): no relaxing either
        self.mon, self.idle, self.slow = mon, idle_ms / 1000.0, slow_ms / 1000.0
        self.session_lost = False             # the monitor failed since the last good poll: the link may have been re-established
        self.out = bytearray()   # client -> target, not yet accepted
        self.lock = threading.Lock()
        self.client = None
        self.stats = dict(polls=0, to_guest=0, from_guest=0, errors=0)
        self.stop = False
        self.traced = 0
        self.statlog = bool(os.environ.get("KDBRIDGE_STATLOG"))

    def poll_once(self):
        with self.lock:
            chunk = bytes(self.out[:IN_MAX])
        cmd = "kd poll %d%s" % (POLL_MAX, (" " + chunk.hex()) if chunk else "")
        text = self.mon.mon(cmd)
        m = KD_LINE.search(text)
        if not m:
            raise RuntimeError("unexpected reply: %r" % text[:120])
        got, sent = int(m.group(1)), int(m.group(2))
        with self.lock:
            del self.out[:sent]
        data = b""
        if got:
            d = KD_DATA.search(text)
            data = bytes.fromhex(d.group(1)) if d else b""
            if len(data) != got:
                raise RuntimeError("kd-data has %d bytes, got=%d" % (len(data), got))
        self.stats["polls"] += 1
        self.stats["to_guest"] += sent
        self.stats["from_guest"] += got
        return data, sent, int(m.group(3))

    def serve_poll(self):
        quiet = 0
        last_stats = ((0, 0), time.time())
        while not self.stop:
            try:
                data, sent, pend = self.poll_once()
            except (TimeoutError, RuntimeError, ValueError, ConnectionError, OSError) as e:
                # a link drop must not kill this thread: the guest drops serial output after 3 s without a poll, polling resumes when the link returns
                self.stats["errors"] += 1
                self.session_lost = self.session_lost or isinstance(e, (ConnectionError, OSError))
                log("poll error:", e)
                time.sleep(0.5)
                continue
            if self.session_lost:
                # the link went away and came back (a hand-over to a new image): whatever WinDbg was in the middle of is gone
                self.session_lost = False
                with self.lock:
                    self.out.clear()
                self.drop_client()
            if time.time() - last_stats[1] > 10:
                cur = (self.stats["to_guest"], self.stats["from_guest"])
                if cur != last_stats[0]:
                    log("stats", self.stats)
                    if self.statlog:
                        try:
                            log("kd stat:", self.mon.mon("kd stat").replace("\n", " | "))
                        except (TimeoutError, RuntimeError, ValueError, ConnectionError, OSError) as e:
                            log("kd stat error", e)
                last_stats = (cur, time.time())
            c = self.client
            if data and c is not None:
                try:
                    c.sendall(data)
                except OSError:
                    self.drop_client()
            busy = bool(data) or sent or pend or self.out
            quiet = 0 if busy else quiet + 1
            if not busy:
                time.sleep(self.idle if quiet < 200 else self.slow)   # 200 quiet polls (about a second): relax, still a heartbeat well inside the guest's 3 s

    def drop_client(self):
        c, self.client = self.client, None
        if c:
            try:
                c.shutdown(socket.SHUT_RDWR)   # wakes the listener thread blocked in recv; a bare close() from this thread would not end the connection
            except OSError:
                pass
            try:
                c.close()
            except OSError:
                pass
            log("client gone")

    def listen(self, host, port):
        ls = socket.socket()
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ls.bind((host, port))
        ls.listen(1)
        log("listening on %s:%d" % (host, port))
        while not self.stop:
            c, addr = ls.accept()
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            log("client", addr)
            with self.lock:
                self.out.clear()
            self.client = c
            while self.client is c:
                try:
                    d = c.recv(4096)
                except OSError:
                    d = b""
                if not d:
                    self.drop_client()
                    break
                if self.statlog and self.traced < 400 and d.strip(b"\x69\x06\x00"):
                    self.traced += 1
                    log("client bytes", d[:48].hex())
                with self.lock:
                    self.out += d


def relay_tty(path):
    fd = open_tty(path)
    pend = b""   # the KIS node takes whole 32-bit words per write: only multiples of 4 go out (the bridge pads every write, so the stream is a multiple of 4)
    while True:
        r, _, _ = select.select([fd, 0], [], [])
        if fd in r:
            d = os.read(fd, 4096)
            os.write(1, d)
        if 0 in r:
            d = os.read(0, 4096)
            if not d:
                return
            pend += d
            n = len(pend) & ~3
            if n:
                os.write(fd, pend[:n])
                pend = pend[n:]


def selftest():
    """The TCP path against the simulated target: bytes in, the echo back; a second connection after the first one closed."""
    sim = SimMon()
    b = Bridge(sim, idle_ms=1, slow_ms=1)
    ls = socket.socket()
    ls.bind(("127.0.0.1", 0))
    port = ls.getsockname()[1]
    ls.close()
    threading.Thread(target=b.listen, args=("127.0.0.1", port), daemon=True).start()
    threading.Thread(target=b.serve_poll, daemon=True).start()
    time.sleep(0.2)
    for round_ in range(2):
        c = socket.create_connection(("127.0.0.1", port))
        for n in (1, 7, 1000, 5000):          # 5000 > one poll and > the 4096 ring: the bridge keeps the rest and offers it again
            msg = bytes((97 + (i % 26)) for i in range(n))
            c.sendall(msg)
            got = b""
            t0 = time.time()
            while len(got) < n and time.time() - t0 < 10:
                c.settimeout(1)
                try:
                    got += c.recv(65536)
                except socket.timeout:
                    pass
            assert got == msg.upper(), (round_, n, len(got))
        c.close()
        time.sleep(0.2)
    # the RSP framing: a console line, a packet split across reads, and O packets before the final one
    r, w = os.pipe()
    r2, w2 = os.pipe()
    st = RspStream(r2, w, "loop")   # reads what we write to w2, writes into r (we play the target below)
    def target():
        req = os.read(r, 4096)
        assert req.startswith(b"$qRcmd,"), req
        os.write(w2, b"console text $ not a packet\r\n")
        body = b"O" + b"kd: got=0 sent=0 pend=0 free=4096 seq=9\n".hex().encode()
        pk = lambda p: b"$" + p + b"#%02x" % (sum(p) & 255)
        os.write(w2, pk(body)[:9]); time.sleep(0.05); os.write(w2, pk(body)[9:])
        os.write(w2, pk(b"OK"))
    threading.Thread(target=target, daemon=True).start()
    text = st.mon("kd poll 1")
    assert text == "kd: got=0 sent=0 pend=0 free=4096 seq=9\n", repr(text)
    print("kdbridge selftest: PASS (stats %s)" % b.stats)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--tty")
    g.add_argument("--pipe")
    g.add_argument("--agent")
    g.add_argument("--oblink", nargs="?", const="", metavar="HOST:PORT")
    g.add_argument("--sim", action="store_true")
    g.add_argument("--relay-tty")
    g.add_argument("--selftest", action="store_true")
    ap.add_argument("--listen", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5025)
    ap.add_argument("--idle-ms", type=float, default=5, help="sleep between quiet polls (0 = back to back, for throughput probes)")
    a = ap.parse_args()
    if a.relay_tty:
        return relay_tty(a.relay_tty)
    if a.selftest:
        return selftest()
    if a.oblink is not None:
        try:
            mon = OblinkMon(a.oblink or None)
        except (RuntimeError, ConnectionError) as e:
            log("oblink: %s" % e)
            return 1
    else:
        mon = TtyMon(a.tty) if a.tty else PipeMon(a.pipe) if a.pipe else AgentMon(a.agent) if a.agent else SimMon()
    b = Bridge(mon, idle_ms=a.idle_ms)
    threading.Thread(target=b.serve_poll, daemon=True).start()
    try:
        b.listen(a.listen, a.port)
    except KeyboardInterrupt:
        b.stop = True
        log("stats", b.stats)


if __name__ == "__main__":
    main()
