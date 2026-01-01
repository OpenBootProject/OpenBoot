# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Stage OPENBOOT.fd through the running m1n1 proxy, before the chainload.
# usage: M1N1DEVICE=/dev/cu.usbmodem...1 python3 stage-fd.py OPENBOOT.fd OpenBootHandoff.json
# Builds the proxy by hand instead of importing m1n1.setup: setup's HV/RegMonitor objects pull the whole ADT
# (0xb8000 bytes over the proxy), which compressed_writemem does not need.
import os, sys, json, zlib
# M1N1_DIR: the m1n1 checkout (default ~/m1n1)
sys.path.insert(0, os.path.join(os.environ.get("M1N1_DIR", os.path.expanduser("~/m1n1")), "proxyclient"))
from m1n1.proxy import UartInterface, M1N1Proxy
from m1n1.proxyutils import ProxyUtils, bootstrap_port
iface = UartInterface()
p = M1N1Proxy(iface, debug=False)
bootstrap_port(iface, p)
u = ProxyUtils(p)
fd_path, json_path = sys.argv[1], sys.argv[2]
m = json.load(open(json_path))
blob = open(fd_path, "rb").read()
assert len(blob) == m["firmware_size"], "FD size does not match the json"
u.compressed_writemem(m["firmware_base"], blob, True)
print("host crc32 0x%08x" % zlib.crc32(blob))
print("crc: 0x%x 0x%x" % (m["firmware_base"], len(blob)))
print("launch: 0x%x 0x%x 0x%x 0x%x 0x%x" % (m["firmware_base"], m["firmware_size"],
      m["firmware_entry"], m["fv_base"], m["fv_size"]))
print("phit: 0x%x" % (m["firmware_base"] + 0x800000))  # UefiMemoryBase, uefi_launch.c UEFI_UEFIMEM_OFF
