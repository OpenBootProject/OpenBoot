#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Arm and release the OpenBoot debug hold from the M1 (the machine the M5 is cabled to).
#   obhold.py arm [--timeout 120]    run BEFORE the M5 is rebooted: wait for a NEW /dev/cu.usbmodem*1 (one that was there at start is ignored), answer-poll it with proxy NOPs;
#                                    last line "obhold: HELD <node> after <ms> ms" (status 0) or "obhold: NOT HELD: <why>" (status 1).
#                                    Status 1 means the M5 may be booting normally (possibly a write image): send nothing.
#   obhold.py resume [--no-autoboot] [--fd-staged] [--target removable|menu]
#                                    one P_OB_RESUME(flags) to the held M5; prints "obhold: RESUMED flags=0x<n>".
# Runs in the m1n1 venv like kis/stage-fd.py; M1N1DEVICE overrides the node for resume.
import argparse, glob, os, sys, time

sys.path.append(os.path.dirname(os.path.abspath(__file__)))
from chainplan import parse_arm_result, HOLD_TOKEN_MS, next_node, resume_node

NODE_GLOB = "/dev/cu.usbmodem*1"
P_OB_RESUME = 0x1700
OB_RESUME_NO_AUTOBOOT = 1
OB_RESUME_FD_STAGED = 2
OB_RESUME_TARGET_REMOVABLE = 4
OB_RESUME_MENU = 8


def arm(timeout, glob_fn=glob.glob, clock=time.monotonic, sleep=time.sleep, open_iface=None, errors=(OSError,)):
    # Nodes that exist at t=0 are an earlier session's: only a node that appears afterwards is the reboot's (next_node).
    # The injectable arguments are for tests/dbg_host/test_obhold.py.
    if open_iface is None:
        import serial
        from m1n1.proxy import UartInterface, UartError
        errors = (UartError, serial.SerialException, OSError)

        def open_iface(node):
            i = UartInterface(node)
            i.dev.timeout = 0.1
            return i
    t0 = clock()
    ms = lambda: int((clock() - t0) * 1000)
    ignored = set(glob_fn(NODE_GLOB))
    node = node_ms = reply_ms = iface = None
    while ms() < timeout * 1000 and reply_ms is None:
        found = glob_fn(NODE_GLOB)
        ignored, st, new = next_node(ignored, found)
        if node is not None and node not in found:  # the node went away again: wait for the next one
            node = node_ms = iface = None
        if node is None:
            if st == "ambiguous":
                return 1, "NOT HELD: several new debug nodes appeared (%s), refusing to guess" % " ".join(sorted(set(found) - ignored))
            if st == "wait":
                sleep(0.05)
                continue
            node, node_ms = new, ms()
        if ms() - node_ms > HOLD_TOKEN_MS:  # past the token window an answer proves nothing
            break
        try:
            if iface is None:
                iface = open_iface(node)
            iface.nop()
            reply_ms = ms()
        except errors:
            iface = None
            sleep(0.05)
    return parse_arm_result(node_ms, reply_ms, node=node)


def resume(flags):
    node, why = resume_node(os.environ.get("M1N1DEVICE"), glob.glob(NODE_GLOB))
    if node is None:
        return 1, "NOT RESUMED: " + why
    from m1n1.proxy import UartInterface, M1N1Proxy
    from m1n1.proxyutils import bootstrap_port
    iface = UartInterface(node)
    p = M1N1Proxy(iface, debug=False)
    bootstrap_port(iface, p)
    p.request(P_OB_RESUME, flags)
    return 0, "RESUMED flags=0x%x" % flags


def main(argv=None):
    ap = argparse.ArgumentParser(description="OpenBoot debug hold: arm before the M5 reboots, resume when held")
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("arm")
    a.add_argument("--timeout", type=float, default=120)
    r = sub.add_parser("resume")
    r.add_argument("--no-autoboot", action="store_true")
    r.add_argument("--fd-staged", action="store_true")
    r.add_argument("--target", choices=("removable", "menu"))
    args = ap.parse_args(argv)

    sys.path.insert(0, os.environ.get("M1N1_PROXYCLIENT", "~/m1n1-work/m1n1/proxyclient"))
    if args.cmd == "arm":
        status, text = arm(args.timeout)
    else:
        flags = (OB_RESUME_NO_AUTOBOOT * args.no_autoboot | OB_RESUME_FD_STAGED * args.fd_staged
                 | {"removable": OB_RESUME_TARGET_REMOVABLE, "menu": OB_RESUME_MENU, None: 0}[args.target])
        status, text = resume(flags)
    print("obhold: " + text)
    return status


if __name__ == "__main__":
    sys.exit(main())
