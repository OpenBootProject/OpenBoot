# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Placeholder data shared by the PNG mockups (tools/ui/mock.py) and the C host harness.

Colours are palette NAMES (green, warn, red, info, dim, muted) so this module needs no PIL."""

LOGS = [
    ('00:00.000', 'INFO', 'boot', 'OpenBoot 2.0.0-54-g51b747dc · descriptor v101'),
    ('00:00.004', 'INFO', 'boot', 'SoC T6050 · board J716s · 18 cores · EL1 under SPTM'),
    ('00:00.011', 'INFO', 'kc', 'VA slide 0x2ce60000 · 1335 pointers relocated'),
    ('00:00.019', 'INFO', 'sptm', 'RETYPE ok · CONFIGURE_ROOT ok · SWITCH_ROOT ok'),
    ('00:00.027', 'INFO', 'sptm', 'MAP_TABLE ok · root 0xfffffd0044300000'),
    ('00:00.231', 'INFO', 'fb', 'MAP_PAGE ×1885 · 3456×2234 stride 13824 · Device-nGnRnE'),
    ('00:00.233', 'INFO', 'ui', 'renderer ready · atlas 3 sizes · dirty-rect mode'),
    ('00:00.301', 'INFO', 'smp', 'REGISTER_CPU 1..5 0x100..0x105 0x200..0x205 → 17/17'),
    ('00:00.338', 'INFO', 'pmgr', 'FAB0 PIOGW active'),
    ('00:00.341', 'INFO', 'pmgr', 'FAB3 SOC active'),
    ('00:00.355', 'INFO', 'pmgr', 'ATC0 COMMON · PHYMXWRAP · DP0–3 · USB AON active'),
    ('00:00.402', 'INFO', 'dart', 'SID1 INIT/POWERUP ok'),
    ('00:00.409', 'INFO', 'dart', 'page tables active · 35 DMA pages mapped'),
    ('00:00.512', 'WARN', 'hpm', 'reply length timeout, retry 1/3'),
    ('00:00.560', 'ERROR', 'hpm', 'SPMI status 0x2 on DBMa write (recovered by retry)'),
    ('00:00.612', 'INFO', 'hpm', 'ACE power state ACTIVE'),
    ('00:00.744', 'INFO', 'hpm', 'debug USB enabled · DVEn 0x646'),
    ('00:00.801', 'INFO', 'usb', 'DWC3 GSNPSID 0x33313130 · reset complete'),
    ('00:00.803', 'INFO', 'usb', 'scratchpad · event buffer · EP0 · CDC endpoints ready'),
    ('00:00.805', 'INFO', 'usb', 'DCTL RUN · waiting for host'),
    ('00:03.114', 'INFO', 'usb', 'host attached · SuperSpeed · address 4'),
    ('00:03.120', 'WARN', 'usb', 'SET_CONFIGURATION retry 1/3'),
    ('00:03.188', 'INFO', 'usb', 'configured · vendor-class debug interface'),
    ('00:03.502', 'INFO', 'proxy', 'NOP request parsed · reply sent'),
    ('00:03.504', 'INFO', 'proxy', 'session 1 opened · 50/50 requests ok'),
    ('00:05.000', 'INFO', 'input', 'source host-proxy registered (keys, pointer)'),
    ('00:05.001', 'WARN', 'input', 'built-in keyboard (MTP/DockChannel): driver not present'),
    ('00:07.730', 'INFO', 'ui', 'page → System (F3)'),
    ('00:09.412', 'INFO', 'ui', 'page → Logs (F2)'),
    ('00:12.006', 'INFO', 'boot', 'entries: macOS (Macintosh HD) · Windows 11 · OpenBoot Debug'),
    ('00:12.010', 'INFO', 'boot', 'default = Windows 11 ARM64 · timeout 10 s'),
    ('00:22.011', 'INFO', 'boot', 'auto-boot countdown cancelled by host key'),
    ('00:31.874', 'INFO', 'proxy', 'session 2 opened · 4 MiB payload write 7.3 MB/s'),
    ('00:36.001', 'INFO', 'smp', 'CPU 0x205 started · mailbox magic ok'),
    ('00:38.204', 'WARN', 'hpm', 'reply length timeout, retry 1/3 succeeded'),
    ('00:41.900', 'INFO', 'usb', 'host attached · session 5 · NOP ok'),
    ('00:42.700', 'INFO', 'ui', 'frame 2530 · dirty 3 rects · 0.4 ms FB time'),
]

STAGES = [
    ('Secure monitor (SPTM) handoff', 'KC slide 0x2ce60000', 'ok', '4 ms'),
    ('Framebuffer mapped', '1885 pages · Device-nGnRnE', 'ok', '212 ms'),
    ('Secondary CPUs registered', '17 / 17 · REGISTER_CPU', 'ok', '31 ms'),
    ('Power domains', 'PMGR · ATC0 · USB · DP0–3', 'ok', '96 ms'),
    ('DART & DMA', 'SID1 · 35 pages', 'ok', '18 ms'),
    ('USB debug link', 'DWC3 · HPM DVEn 0x646', 'run', ''),
    ('Input devices', 'host proxy · MTP · HID', 'wait', ''),
    ('Boot entries', 'macOS · Windows · Debug', 'wait', ''),
]

INIT_TAIL = [
    ('00:00.612', 'INFO', 'hpm', 'ACE power state ACTIVE'),
    ('00:00.744', 'INFO', 'hpm', 'debug USB enabled, DVEn 0x646'),
    ('00:00.801', 'INFO', 'usb', 'DWC3 GSNPSID 0x33313130 · EP0 ready'),
]

BOOT_ITEMS = [
    ('mac', 'macOS', 'Macintosh HD · Full Security'),
    ('win', 'Windows 11 ARM64', 'NVMe0 · EFI · bootmgfw.efi'),
    ('debug', 'OpenBoot Debug', 'Debug channel'),
    ('gear', 'Options', 'Settings'),
]

BOOT_TILES = [
    ('SPTM', 'Online', 'TXM · lockdown 0', 'green', 'shield'),
    ('CPU', '18 / 18', '3 clusters', 'green', 'cpu'),
    ('USB link', 'Connected', 'M1 · 5.8k req/s', 'green', 'usb'),
    ('Input', 'Host only', 'keyboard: no driver', 'warn', 'keyboard'),
    ('Display', '3456×2234', '32 bpp · 60 Hz', 'green', 'monitor'),
]

BOOT_EVENTS = [
    ('00:41.9', 'INFO', 'usb', 'host attached · session 5 · NOP ok', 'info'),
    ('00:38.2', 'WARN', 'hpm', 'reply length timeout, retry 1/3 succeeded', 'warn'),
    ('00:36.0', 'INFO', 'smp', '17 / 17 secondary cores registered', 'info'),
]

LEVEL_ROWS = [
    ('Error', '1', 'red', True),
    ('Warning', '4', 'warn', True),
    ('Info', '214', 'info', True),
    ('Debug', '1,082', 'dim', False),
]

LOG_SOURCES = [
    ('sptm', 41),
    ('usb', 96),
    ('pmgr', 22),
    ('dart', 14),
    ('smp', 38),
    ('hpm', 11),
    ('proxy', 52),
    ('input', 4),
    ('ui', 6),
    ('fb', 2),
]

BOOT_DETAIL = [
    ('Loader', 'EFI\\Microsoft\\Boot\\bootmgfw.efi'),
    ('Handoff', 'UEFI + ACPI'),
    ('Cores', 'reported after EL2 parking'),
    ('Security', 'Permissive · m1n1boot volume'),
]

# System page cards (order = grid order). Colours are palette names; "mono" marks monospaced values.
# kind "kv": rows (key, value, colour[, "mono"]); "cpu": state pill + note; "mem": legend rows + bar fractions;
# "input": rows (label, state text, dot colour).
SYS_CARDS = [
    {"id": "machine", "title": "Machine", "icon": "info", "kind": "kv", "state": "", "col": "green", "rows": [
        ("Model", "MacBook Pro 16″ (Mac17,8)", "fg"), ("Board", "J716s", "fg"),
        ("SoC", "Apple M5 Pro · T6050 “Sotra”", "fg"), ("Boot volume", "m1n1boot (APFS)", "fg"),
        ("Security policy", "Permissive", "fg"), ("iBoot", "J716s · 2026-10", "fg")]},
    {"id": "cpu", "title": "CPU", "icon": "cpu", "kind": "cpu", "state": "18 / 18 online", "col": "green",
     "note": "Secondary cores started via SPTM REGISTER_CPU + PMGR", "rows": []},
    {"id": "secure", "title": "Secure monitor", "icon": "shield", "kind": "kv", "state": "Healthy", "col": "green",
     "rows": [("SPTM", "resident · owns EL2", "fg"), ("TXM", "online", "fg"), ("Lockdown", "0 (ok)", "green"),
              ("Last exception", "none", "green"), ("Panics this boot", "none", "green"),
              ("KC VA slide", "0x2ce60000", "fg", "mono")]},
    {"id": "memory", "title": "Memory map", "icon": "memory", "kind": "mem", "state": "", "col": "green",
     "rows": [("SPTM/TXM carveout", "12 %", "info"), ("Boot kernel collection", "5 %", "accent"),
              ("Framebuffer", "1 %", "green"), ("DMA / USB buffers", "3 %", "warn"), ("Free", "79 %", "surf3")],
     "fractions": [12, 5, 1, 3]},
    {"id": "display", "title": "Display", "icon": "monitor", "kind": "kv", "state": "FB mapped", "col": "green",
     "rows": [("Mode", "3456 × 2234 · 32 bpp", "fg"), ("Stride", "13824 B", "fg"), ("Pages mapped", "1885 / 2000", "fg"),
              ("Memory type", "Device-nGnRnE", "fg"), ("Full-fill time", "2.9 s (slow path)", "warn"),
              ("UI render budget", "≤ 4 ms / loop", "fg")]},
    {"id": "usb", "title": "USB debug link", "icon": "usb", "kind": "kv", "state": "Connected", "col": "green",
     "rows": [("Controller", "DWC3 · GSNPSID 0x33313130", "fg"), ("Role", "Device (vendor-class EP0)", "fg"),
              ("Port", "ATC0 · usb-drd0", "fg"), ("Throughput", "5.8k req/s · 7.3 MB/s", "fg"),
              ("Sessions", "5 (all ok)", "fg"), ("Host", "M1 Pro · lab-host", "fg")]},
    {"id": "input", "title": "Input devices", "icon": "keyboard", "kind": "input", "state": "Limited", "col": "warn",
     "rows": [("Debug host (keys, pointer)", "active", "green"), ("Built-in keyboard (MTP)", "no driver", "warn"),
              ("Trackpad (MTP firmware)", "no driver", "warn"), ("USB keyboard / mouse (xHCI)", "no driver", "warn"),
              ("Hold-key override D / W / O", "needs keyboard", "dim")]},
    {"id": "storage", "title": "Storage & boot media", "icon": "disk", "kind": "kv", "state": "", "col": "green",
     "rows": [("NVMe (ANS)", "not initialised", "muted"), ("Internal SSD", "APFS containers 2", "fg"),
              ("Windows ESP", "not installed", "muted"), ("Installer media", "—", "muted"), ("Boot entries", "3", "fg")]},
    {"id": "build", "title": "Build", "icon": "lock", "kind": "kv", "state": "", "col": "green",
     "rows": [("Version", "v2.0.0-54-g51b747dc", "fg"), ("Image", "openboot.slidefix2.macho", "fg", "mono"),
              ("MD5", "e02f2be1…1889701115655747481b", "fg", "mono"), ("Descriptor", "101", "fg"),
              ("Flavor", "BootKC · EL1", "fg"), ("Uptime", "00:42.7", "fg")]},
]
