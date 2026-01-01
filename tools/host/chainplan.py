# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The numbers chainload2.py needs, as pure functions (stdlib only; host-tested in tests/dbg_host/test_chainplan.py).
OB_OBJECT_SIZE = 0x2844000  # openboot.bin span 0x2000000 + package header 0x4000 + slot 0x40000 + FD 0x800000 (layout 3, src/fdpkg.h OB_OBJECT_SIZE)
OB_OBJECT_SIZE_L2 = 0x2804000  # layout 2 (no slot), accepted for one release over a running object of its own size; layout 1: 0x1604000
PAGE = 0x4000
BOOTARGS_SIZE = 0x4000
HOLD_TOKEN_MS = 3000  # how long the M5's hold module waits for the first proxy request


def _align(v):
    return (v + PAGE - 1) & ~(PAGE - 1)


def running_size(base, memory_map):
    # iBoot's own data starts right behind the object it loaded (design F3)
    return memory_map["RTBuddySeg"][0] - base


def plan(base, memory_map, bootargs_addr, new_len, inplace, blob_names=()):
    if inplace:
        running = running_size(base, memory_map)
        if new_len not in (OB_OBJECT_SIZE, OB_OBJECT_SIZE_L2) or running != new_len:
            raise ValueError("--inplace needs an object of 0x%x bytes (layout 2: 0x%x) over a running object of the same size; "
                             "object is 0x%x, running stage is 0x%x (obpack the image; or this is the old proxy stage)"
                             % (OB_OBJECT_SIZE, OB_OBJECT_SIZE_L2, new_len, running))
        return {"mode": "inplace", "copy_len": new_len, "bootargs": bootargs_addr, "relocate": False}
    blobs = []
    end = _align(new_len)
    for name in blob_names:
        value = memory_map.get(name)
        if value is None:
            continue
        src, size = value
        if (src, size) == (0xffffffffffffffff, 0xffffffffffffffff) or size == 0:
            continue
        blobs.append((name, src, size, end))
        end = _align(end + size)
    return {"mode": "relocate", "blobs": blobs, "bootargs_off": end, "bootargs": base + end,
            "copy_len": end + BOOTARGS_SIZE, "relocate": True}


def parse_arm_result(node_seen_ms, reply_ms, window_ms=HOLD_TOKEN_MS, node=None):
    # Times are ms since arm started. The M5 holds only if a proxy request reaches it within the token window
    # (HOLD_TOKEN_MS) of its USB bus reset, which is when the node appears; anything later may be a normal boot.
    if node_seen_ms is None:
        return 1, "NOT HELD: no proxy node appeared"
    if reply_ms is None:
        return 1, "NOT HELD: the node appeared but no proxy reply came"
    if reply_ms - node_seen_ms > window_ms:
        return 1, "NOT HELD: reply %d ms after the node, window is %d ms" % (reply_ms - node_seen_ms, window_ms)
    return 0, "HELD%s after %d ms" % (" " + node if node else "", reply_ms)


def next_node(ignored, current):
    # One poll of the debug node glob. `ignored` is the set of names that were already present when arm started (and have not
    # vanished since): they belong to an earlier session and must never be taken as the node of the reboot that arm waits for.
    # A name that vanishes leaves `ignored`, so the same name coming back after the reboot is new.
    # Returns (ignored', status, node): status "wait" (no new node), "found" (exactly one new node), "ambiguous" (several: refuse).
    ignored = set(ignored) & set(current)
    new = sorted(set(current) - ignored)
    if not new:
        return ignored, "wait", None
    if len(new) > 1:
        return ignored, "ambiguous", None
    return ignored, "found", new[0]


def resume_node(env_device, found):
    # The node resume talks to: M1N1DEVICE when set, else the one match of the glob. Returns (node, None) or (None, why).
    if env_device:
        return env_device, None
    if len(found) == 1:
        return found[0], None
    if not found:
        return None, "no debug node (set M1N1DEVICE or run arm first)"
    return None, "%d debug nodes (%s), set M1N1DEVICE to the right one" % (len(found), " ".join(sorted(found)))
