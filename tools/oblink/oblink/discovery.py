# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Find the OBLink CDC-ACM port by VID:PID and wait for arrival/removal. No sleeps for synchronisation:
the wait is an Event.wait(poll) loop that ends on the real condition (port present / gone) or the timeout."""
import re
import threading
import time

DEFAULT_VID = 0x1209
DEFAULT_PID = 0x316D


def parse_vidpid(s):
    m = re.fullmatch(r"(?:0x)?([0-9a-fA-F]{4}):(?:0x)?([0-9a-fA-F]{4})", s.strip())
    if not m:
        raise ValueError("VID:PID must look like 1209:316d, got %r" % s)
    return int(m.group(1), 16), int(m.group(2), 16)


def system_ports():
    from serial.tools import list_ports
    return list(list_ports.comports())


def iface_number(p):
    """USB interface number from pyserial's location ('1-1.2:1.2') or hwid; None when unknown."""
    loc = getattr(p, "location", None) or ""
    m = re.search(r":\d+\.(\d+)$", loc)
    return int(m.group(1)) if m else None


def find_ports(vid=DEFAULT_VID, pid=DEFAULT_PID, lister=system_ports):
    return sorted((p for p in lister() if p.vid == vid and p.pid == pid), key=lambda p: p.device)


def pick_console_port(ports, which="first", iface=None):
    """The gadget has two CDC-ACM functions (control iface 0 and 2). Today OpenBoot registers only the first (CDC_ACM_PIPE_0) as
    console + uartproxy, so the default is 'first'. `which`: 'first' (lowest interface, default), 'last', or an integer index;
    `iface` selects by USB control-interface number."""
    if not ports:
        return None
    if iface is not None:
        for p in ports:
            if iface_number(p) == iface:
                return p
        return None
    order = sorted(ports, key=lambda p: (iface_number(p) if iface_number(p) is not None else 0, p.device))
    if which == "first":
        return order[0]
    if which == "last":
        return order[-1]
    return order[int(which)] if int(which) < len(order) else None


class Watcher:
    """Polls the port list and tracks arrivals/removals of the console port. wait_present / wait_gone gate on the real state."""

    def __init__(self, vid=DEFAULT_VID, pid=DEFAULT_PID, lister=system_ports, which="first", iface=None, poll=0.2):
        self.vid, self.pid, self.lister, self.which, self.iface, self.poll = vid, pid, lister, which, iface, poll
        self.cv = threading.Condition()
        self.current = None
        self.arrivals = 0
        self.removals = 0
        self._stop = threading.Event()
        self._t = None

    def scan_once(self):
        p = pick_console_port(find_ports(self.vid, self.pid, self.lister), self.which, self.iface)
        dev = p.device if p else None
        with self.cv:
            old = self.current
            if dev != old:
                if old is not None:
                    self.removals += 1
                if dev is not None:
                    self.arrivals += 1
                self.current = dev
                self.cv.notify_all()
        return dev

    def start(self):
        self._t = threading.Thread(target=self._run, daemon=True, name="oblink-watch")
        self._t.start()
        return self

    def _run(self):
        while not self._stop.is_set():
            try:
                self.scan_once()
            except Exception:
                pass
            self._stop.wait(self.poll)

    def stop(self):
        self._stop.set()
        with self.cv:
            self.cv.notify_all()

    def wait_present(self, timeout, after_arrivals=None):
        """Device path once a port is present (and, with after_arrivals=N, only once arrivals > N); None on timeout."""
        end = time.monotonic() + timeout
        with self.cv:
            while True:
                if self.current and (after_arrivals is None or self.arrivals > after_arrivals):
                    return self.current
                left = end - time.monotonic()
                if left <= 0 or self._stop.is_set():
                    return None
                self.cv.wait(min(left, self.poll))

    def wait_gone(self, timeout):
        end = time.monotonic() + timeout
        with self.cv:
            while self.current is not None:
                left = end - time.monotonic()
                if left <= 0:
                    return False
                self.cv.wait(min(left, self.poll))
            return True
