# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The device runs one monitor command at a time (MON_END 0x10 = busy). MonSched is the host-side lock in front of it.

- The lock is held until the device's MON_END arrives (end) or the session is reset (reset/close), not until the caller's timeout: a caller that gave
  up (abandon) leaves the device still working, and the next request would get 0x10.
- Two classes, "kd" and "normal". Waiters are FIFO inside a class; when both classes wait the grant strictly alternates; a class without waiters never
  blocks the other.
- An abandoned command that never ends marks the monitor stuck after `stuck_after` seconds: new acquires raise MonStuck.
"""
import collections
import threading
import time


class MonStuck(Exception):
    pass


class MonTimeout(Exception):
    pass


class MonClosed(Exception):
    pass


class MonSched:
    def __init__(self, clock=time.monotonic, stuck_after=60.0):
        self.clock = clock
        self.stuck_after = stuck_after
        self.cv = threading.Condition()
        self.q = {"kd": collections.deque(), "normal": collections.deque()}
        self.owner = None            # token of the holder
        self.owner_rid = None
        self.abandoned_at = None
        self.last_cls = None         # class of the last grant
        self.closed = False
        self._n = 0

    def _pick(self):
        """The ticket that may take the lock next, or None."""
        kd, nm = self.q["kd"], self.q["normal"]
        if kd and nm:
            return (nm if self.last_cls == "kd" else kd)[0]
        if kd or nm:
            return (kd or nm)[0]
        return None

    def acquire(self, cls, timeout):
        """Returns (token, waited_seconds). Raises MonTimeout, MonStuck or MonClosed."""
        cls = "kd" if cls == "kd" else "normal"
        t0 = time.monotonic()           # real time for the wait; self.clock (injectable) only dates the stuck rule
        end = t0 + timeout
        with self.cv:
            self._n += 1
            ticket = [self._n, cls]
            self.q[cls].append(ticket)
            try:
                while True:
                    if self.closed:
                        raise MonClosed()
                    if self.owner is not None and self.abandoned_at is not None and self.clock() - self.abandoned_at > self.stuck_after:
                        raise MonStuck()
                    if self.owner is None and self._pick() is ticket:
                        self.owner = ticket[0]
                        self.owner_rid = None
                        self.abandoned_at = None
                        self.last_cls = cls
                        return ticket[0], time.monotonic() - t0
                    left = end - time.monotonic()
                    if left <= 0:
                        raise MonTimeout()
                    self.cv.wait(min(left, 0.1))
            finally:
                try:
                    self.q[cls].remove(ticket)
                except ValueError:
                    pass
                self.cv.notify_all()

    def bind(self, token, rid):
        with self.cv:
            if self.owner == token:
                self.owner_rid = rid

    def abandon(self, token):
        """The caller stopped waiting; the lock stays until the device ends the command."""
        with self.cv:
            if self.owner == token and self.abandoned_at is None:
                self.abandoned_at = self.clock()

    def release(self, token):
        with self.cv:
            if self.owner == token:
                self._free()

    def end(self, rid):
        """MON_END for request `rid` arrived: free the lock if that request is the holder's current one."""
        with self.cv:
            if self.owner is not None and self.owner_rid == rid:
                self._free()
                return True
            return False

    def reset(self):
        with self.cv:
            self._free()

    def close(self):
        with self.cv:
            self.closed = True
            self._free()

    def _free(self):
        self.owner = self.owner_rid = self.abandoned_at = None
        self.cv.notify_all()

    @property
    def stuck(self):
        with self.cv:
            return self.owner is not None and self.abandoned_at is not None and self.clock() - self.abandoned_at > self.stuck_after
