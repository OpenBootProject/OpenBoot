#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hwrun_m1.py: the base of hw-run's M1 agent (docs/hw-runs-standard.md). The only agent is oblink_agent.py (OBLink through oblinkd on the debug host); this module has what
it inherits: the JSON-lines request loop, the shell and launch ops, the monitor reads `ms` and `info`, and the virtual keyboard (monitor `input inject`: key, chord, type).

It speaks JSON lines: a request {"id": n, "op": "...", ...} on stdin gets {"t": "re", "id": n, "ok": bool, ...} on stdout.
Unasked: {"t": "con", "l": "<line>"} for every line of the target machine console, and {"t": "ev", "n": "<name>"} events (console-open).
The KIS agent (cu.kis nodes, macvdmtool, the native KIS link, the m1n1 proxy chain) was removed 2026-12-03/04.
"""
import hashlib, json, os, re, signal, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
PLAIN_HEX = re.compile(r"0x[0-9a-f]+")

out_lock = threading.Lock()

EMIT = {"n": 0, "max_s": 0.0, "total_s": 0.0}      # counters only: how long a write of a message to stdout (ssh -> the launcher) took


def emit(obj):
    t0 = time.monotonic()
    with out_lock:
        sys.stdout.write(json.dumps(obj) + "\n")
        sys.stdout.flush()
    dt = time.monotonic() - t0
    EMIT["n"] += 1
    EMIT["total_s"] += dt
    if dt > EMIT["max_s"]:
        EMIT["max_s"] = dt



def blob_ok(path):
    """A file of /tmp/hwrun/blobs is named by its sha256: true only when its bytes still have that hash."""
    try:
        h = hashlib.sha256()
        with open(path, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
        return h.hexdigest() == os.path.basename(path)
    except OSError:
        return False



class Agent:
    def __init__(self, rundir):
        self.dir = rundir
        self.started_tadfu = False    # this process handed the installed OpenBoot over to an image (the monitor accepted `sideload image`) that has not been rebooted since
        self.con_stop = threading.Event()
        self.con_thread = None
        self.con_session = 0      # how many times the console was opened: one per image that ran
        self.con_opened = threading.Event()

    def op_attach(self, r):
        """Read the console of a machine this run did not start (the held installed OpenBoot): the reader is started once; returns the number of the console session, which later
        `cycle` replies and `console-open` events count on."""
        if not (self.con_thread and self.con_thread.is_alive()):
            self.start_console()
        opened = self.con_opened.wait(r.get("wait", 5))       # event: the console is open
        return {"session": self.con_session, "console": bool(opened)}

    def read_ms(self):
        try:
            text, final = self.mon("ms", 4, 8)
        except Exception:
            self.close_rsp()
            return ""
        if final is None:
            self.close_rsp()
            return ""
        return text

    def read_info(self):
        try:
            text, final = self.mon("info", 4, 8)
        except Exception:
            return ""
        return text if final is not None else ""

    def op_shell(self, r):
        """A caller-supplied shell command on this M1 (hw-run --m1-between), run in its own session. The native ch-0 reader thread goes on meanwhile, nothing here opens a node. At the
        ceiling the command gets SIGTERM (then, 10 s later, SIGKILL): a helper killed in the middle of a transfer can wedge the debug core, so the ceiling is generous and a hit is reported."""
        t0 = time.time()
        p = subprocess.Popen(["/bin/sh", "-c", r["cmd"]], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, start_new_session=True)
        timed_out = False
        try:
            out, _ = p.communicate(timeout=r.get("limit", 300))
        except subprocess.TimeoutExpired:
            timed_out = True
            for sig in (signal.SIGTERM, signal.SIGKILL):
                try:
                    os.killpg(p.pid, sig)
                except OSError:
                    pass
                try:
                    out, _ = p.communicate(timeout=10)
                    break
                except subprocess.TimeoutExpired:
                    out = b""
        text = out.decode("utf-8", "replace")
        return {"ok": True, "rc": p.returncode, "timed_out": timed_out, "out": text[-60000:], "s": round(time.time() - t0, 2)}

    def op_launch(self, r):
        """The monitor commands of a launch, in order; the last one must report `launching entry`."""
        texts = []
        for c in r["cmds"]:
            last = c.startswith("uefi launch")
            m = re.search(r"(?:^| )-t (\d+)(?: |$)", c)      # a launch's own `-t <ms>`: the reply comes in one piece when the command is over
            idle = max(30, int(m.group(1)) // 1000 + 15) if m else 30
            text, final = self.mon(c, idle, idle + 120, b"launching entry" if last else None)
            texts.append("=== monitor %s\n%s" % (c, text))
            if not last and final is None:
                return {"ok": False, "why": "prepare got no reply", "text": "".join(texts)}
            if last and "launching entry" not in text:
                return {"ok": False, "why": "launch did not report 'launching entry'", "text": "".join(texts)}
        return {"ok": True, "text": "".join(texts)}

    def sh(self, argv, timeout=30):
        """(exit status, stdout + stderr) of a command on this M1."""
        p = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr

    def inject_state(self):
        text, _ = self.mon("vxhci")
        m = re.search(r"inject head (\d+) tail (\d+) taken (\d+) bad (\d+) dropped (\d+)", text)
        return (tuple(int(x) for x in m.groups()) if m else None), ("milestone configured" in text)

    def inject(self, sub):
        text, _ = self.mon("input inject " + sub)
        return "queued" in text, text.strip()[:200]

    def drain(self):
        for _ in range(100):   # the 10 ms tick takes every queued event
            st, _ = self.inject_state()
            if st and st[0] == st[1]:
                return st
            time.sleep(0.05)
        return None

    def op_key(self, r):
        st0, cfg = self.inject_state()
        if not cfg:
            return {"ok": False, "why": "virtual keyboard not configured"}
        ok, text = self.inject(("chord " if r.get("chord") else "key ") + r["keys"])
        st1 = self.drain() if ok else None
        return {"ok": bool(ok and st1 and st0 and st1[4] == st0[4]), "why": text, "state": st1}

    def op_type(self, r):
        """Paced typing: at most 4 characters per `input inject text` call (a longer burst loses down/up pairs in the virtual
        keyboard's boot-report queue); a call drops leading and trailing spaces, so a piece never starts or ends with one."""
        st0, cfg = self.inject_state()
        if not cfg:
            return {"ok": False, "why": "virtual keyboard not configured"}
        return self.type_pieces(r, st0)

    def type_pieces(self, r, st0):
        calls = 0
        t0 = time.time()
        for piece in pieces(r["text"]):
            sub = "key space" if piece == " " else "text " + piece.replace("\\", "\\\\")
            ok, text = self.inject(sub)
            calls += 1
            if not ok:
                return {"ok": False, "why": "inject '%s' failed: %s" % (sub, text)}
            time.sleep(0.05)
        if r.get("enter"):
            ok, text = self.inject("key enter")
            if not ok:
                return {"ok": False, "why": "inject enter failed: " + text}
        st1 = self.drain()
        good = bool(st1 and st0 and st1[4] == st0[4])   # `dropped` must not have grown
        return {"ok": good, "calls": calls, "s": round(time.time() - t0, 2), "state0": st0, "state1": st1,
                "why": "" if good else "inject ring did not drain or events were dropped"}

    # ---------------------------------------------------------------- main loop
    def serve(self, watch=False):
        ops = {k[3:]: getattr(self, k) for k in dir(self) if k.startswith("op_")}
        quit_seen = False
        for line in sys.stdin:
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("op") == "quit":
                quit_seen = True
                try:
                    stats = self.op_link_stats({}).get("stats")
                except Exception:
                    stats = None
                emit(dict({"t": "re", "id": r.get("id"), "ok": True}, **({"link_stats": stats} if stats else {})))
                break
            try:
                res = ops[r["op"]](r)
            except Exception as e:
                res = {"ok": False, "why": "%s: %s" % (type(e).__name__, e)}
            res.setdefault("ok", True)
            emit(dict(res, t="re", id=r.get("id")))
        if not quit_seen and self.started_tadfu:   # the host side is gone: an image this process handed the installed OpenBoot over to is this run's no-write image; the monitor reboots it
            try:
                self.op_cycle({"cmd": "reboot", "expect": "rebooting", "kind": "reboot", "gone": 30, "back": 240})
            except Exception:
                pass
        self.stop_console()
        self.close_rsp()



def pieces(text, n=4):
    """Split text for `input inject text`: pieces of at most n characters that neither start nor end with a space; a space that
    cannot be inside a piece is its own piece " " (sent as `key space`)."""
    L = len(text)
    best = [0] * (L + 1)      # best[i]: the fewest pieces for text[i:], step[i]: the length of the first of them
    step = [1] * (L + 1)
    for i in range(L - 1, -1, -1):
        if text[i] == " ":
            best[i] = best[i + 1] + 1
            continue
        best[i] = L + 1
        for k in range(1, min(n, L - i) + 1):
            if text[i + k - 1] != " " and "  " not in text[i:i + k] and best[i + k] + 1 < best[i]:   # the monitor joins words with ONE space
                best[i], step[i] = best[i + k] + 1, k
    out, i = [], 0
    while i < L:
        out.append(text[i:i + step[i]])
        i += step[i]
    return out
