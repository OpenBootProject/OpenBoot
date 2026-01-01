# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""A fixture, not a client for users: the packet sequence of spec 5.8 sent to build/rsp_pty over its pty,
with the replies asserted. It runs where gdb-multiarch and lldb are not installed, so it gates the
stock-client test. Usage: python3 -I rsp_transcript.py <pty path>"""
import os
import select
import sys
import time
import tty


class Stub:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        self.buf = b""
        self.ack = True

    def fill(self, timeout):
        if not select.select([self.fd], [], [], timeout)[0]:
            return False
        self.buf += os.read(self.fd, 65536)
        return True

    def send(self, body):
        os.write(self.fd, b"$" + body + b"#%02x" % (sum(body) & 0xFF))

    def packet(self):
        """The payload of the next packet, unescaped. In ack mode it acks the packet."""
        end = time.monotonic() + 5
        while True:
            self.buf = self.buf.lstrip(b"+")
            if b"#" in self.buf and len(self.buf) >= self.buf.index(b"#") + 3:
                break
            if not self.fill(max(end - time.monotonic(), 0)):
                sys.exit("transcript: FAIL no reply, got %r" % self.buf)
        raw, rest = self.buf[1 : self.buf.index(b"#")], self.buf[self.buf.index(b"#") + 3 :]
        if self.buf[:1] != b"$" or int(self.buf[len(raw) + 2 : len(raw) + 4], 16) != sum(raw) & 0xFF:
            sys.exit("transcript: FAIL bad packet %r" % self.buf)
        self.buf = rest
        if self.ack:
            os.write(self.fd, b"+")
        out, i = b"", 0
        while i < len(raw):
            if raw[i : i + 1] == b"}":
                i += 1
                out += bytes([raw[i] ^ 0x20])
            else:
                out += raw[i : i + 1]
            i += 1
        return out

    def ask(self, body):
        self.send(body)
        return self.packet()

    def monitor(self, cmd):
        """The O packets of a qRcmd as text, and the packet that ended them."""
        self.send(b"qRcmd," + cmd.encode().hex().encode())
        text = b""
        while True:
            r = self.packet()
            if r[:1] != b"O" or r == b"OK":
                return text, r
            text += bytes.fromhex(r[1:].decode())


def expect(ok, what, got):
    if not ok:
        sys.exit("transcript: FAIL %s, got %r" % (what, got))


s = Stub(sys.argv[1])

r = s.ask(b"qSupported")
expect(b"PacketSize=10000" in r and b"QStartNoAckMode+" in r and b"qXfer:features:read+" in r, "qSupported", r)

r = s.ask(b"QStartNoAckMode")
expect(r == b"OK", "QStartNoAckMode", r)
s.ack = False

r = s.ask(b"?")
expect(r == b"T05thread:1;", "?", r)

r = s.ask(b"qXfer:features:read:target.xml:0,fff")
expect(r[:1] in (b"m", b"l") and b"<architecture>aarch64</architecture>" in r, "target.xml", r)

r = s.ask(b"g")
expect(len(r) == 600, "g size", len(r))
expect(r[31 * 16 : 32 * 16] == b"0020000000000000", "g sp", r[31 * 16 : 32 * 16])
expect(r[32 * 16 : 33 * 16] == b"0010000000000000", "g pc", r[32 * 16 : 33 * 16])

r = s.ask(b"m10023500000,8")
expect(r == b"475544314c4c424f", "m lifeline magic", r)  # 0x4f424c4c31445547, little endian

text, r = s.monitor("info")
expect(r == b"OK" and b"main: MAINLOOP" in text, "monitor info", text + r)

text, r = s.monitor("log sync")  # a main-core command: the thread answers through the mailbox
expect(r == b"OK" and b"stub ok" in text, "monitor log sync", text + r)

s.send(b"k")
expect(not s.fill(0.3), "k has no reply", s.buf)

print("transcript: PASS")
