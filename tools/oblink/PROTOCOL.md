# OBLink protocol, version 1

OBLink is the plain-USB debug link between a host (Pi 4, Mac, PC) and the M5.
(architecture B). This file is the only coordination point between the host side (`tools/oblink`, `oblinkd`) and the M5 side.
The host side is written and tested against `oblink/fakedev.py`; the M5 side implements section 9 from this file.

Status tags: **[TODAY]** the M5 already does this (code read 2026-12-03); **[NEW]** the M5 side has to implement it.

## 1. Transport

**[TODAY]** The OpenBoot hold brings up a CDC gadget on the debug port (`dbg_hold.c`: `usb_phy_bringup` + `usb_iodev_init`; descriptors and
dwc3 driver in `openboot/src/usb_dwc3.c`, m1n1-derived): VID:PID **1209:316d** (`CDC_USB_VID/PID`), composite of two CDC-ACM functions
(control interfaces 0 and 2, data interfaces 1 and 3, `CDC_ACM_PIPE_0/1`). OpenBoot registers only pipe 0 as an iodev
(`usb.c`: `USAGE_CONSOLE | USAGE_UARTPROXY`): console text (printf, the lifeline log ring replay) and the m1n1 uartproxy share that one pipe. Pipe 1 is
unused. No driver is needed on the host (`/dev/ttyACM*`, `cu.usbmodem*`, Windows `usbser`).
The Apple KIS gadget (`dbg_desc.c`, 05ac:1881) is a different device and is not used by OBLink.

**OBLink uses CDC pipe 0 (the lower ACM interface, `ttyACM` with control interface 0).** The host selects it by VID:PID plus "lowest
interface number" (`--which first`, default; `--iface N` overrides). The VID:PID is a host option (`--vidpid`) because pid.codes may assign
another one later.

Baud rate / line coding is ignored on both ends. The host opens the port raw, 8N1, no flow control.

## 2. One byte stream, two kinds of content

The stream in both directions is **console text** with **frames** embedded in-band.

- **[TODAY]** device to host: raw ASCII console text, exactly as today (`printf`, `\r\n` line ends).
- **[NEW]** device to host and host to device: frames (section 3), anywhere in the stream, always whole (a frame is written with one
  `usb_dwc3_write`-class call or with the console lock held, so console text never splits a frame).
- **[NEW]** The device sends the console as text only if it cannot contain the frame magic: the console writer replaces every byte
  >= 0x80 and every control byte except `\t \r \n` by `?`. The frame magic starts with 0xFF 0xFE, so it cannot occur in text.
  (The host decoder survives a violation: a magic that does not start a valid frame is dropped, see 3.2.)
- Host to device text bytes outside frames are ignored by OBLink (they belong to the m1n1 uartproxy while it runs, see section 10).

## 3. Framing **[NEW]**

```
offset  size  field
0       4     MAGIC   FF FE 4F 42      (0xFF 0xFE "OB")
4       1     VER     1
5       1     TYPE
6       2     LEN     little endian, payload length, 0..16384
8       LEN   PAYLOAD
8+LEN   4     CRC32   little endian, zlib/IEEE CRC-32 (poly 0xEDB88320, init/xorout 0xFFFFFFFF) over bytes 4 .. 8+LEN-1 (VER TYPE LEN PAYLOAD)
```

All integers in payloads are little endian. Check value: `crc32("123456789") = 0xCBF43926`.

### 3.1 Versioning
VER is 1. A receiver drops frames with another VER (counted, not answered). The handshake (section 4) carries the version each side
speaks; both use `min(host max, device)`. A change that old receivers cannot ignore bumps VER; new frame types do not (unknown TYPE is ignored).

### 3.2 Receiver rules (the host decoder in `oblink/framing.py` is the reference)
1. Scan for MAGIC. Bytes before it are console text. A suffix that is a proper prefix of MAGIC is held back until the next read.
2. After MAGIC need 8 header bytes; VER not accepted, or LEN > 16384: drop the 4 magic bytes (nothing goes to the console), rescan after them.
3. Wait for LEN+4 more bytes; CRC mismatch: drop the 4 magic bytes, rescan after them (a real frame may start inside the claimed length).
4. A partial frame with no new byte for 500 ms is abandoned (magic dropped, rescan). The M5 does the same on its receive side.
Consequence: a lost or corrupted frame costs that frame only; text before and after is intact; every request has its own retry rule (below).

## 4. Handshake and entry into the hold **[NEW]**

1. After the host opens the port it sends `HELLO` every 500 ms until it receives `HELLO_REPLY` (event-driven; no other synchronisation).
2. The device answers every `HELLO` with `HELLO_REPLY`. Receiving a `HELLO` is the **host-present proof for the hold**: a dumb charger or hub
   never sends it, so a hold that decides DEBUG on a bus reset can additionally require a HELLO (plan step 4; the hold timing is the M5 side's call).
3. A device that restarts its OBLink stack without USB re-enumeration (image handover) sends `HELLO` (type 1, device to host) once; the host
   treats it as "session lost", drops its state and re-handshakes.

| TYPE | name | dir | payload |
|---|---|---|---|
| 0x01 | HELLO | both | `u8 ver, u8 0, u16 flags(0), u64 nonce` |
| 0x02 | HELLO_REPLY | dev to host | `u8 ver, u8 state, u16 caps, u32 max_chunk, u32 window, u64 nonce_echo, build id (utf-8, rest)` |

`state`: 0 hold (OpenBoot holding for a host), 1 OpenBoot running, 2 guest running (EL2 service), 255 other. `caps` bits: 0 monitor, 1 push,
2 console ring replay (the device resends its log ring after HELLO_REPLY as plain text). `max_chunk`: largest PUSH_DATA data bytes the device
accepts (multiple of 512 recommended, at most 16374). `window`: bytes the host may have in flight unacknowledged (at least `max_chunk`).

## 5. Monitor **[NEW]** (the command set itself is **[TODAY]**: `mon_cmds[]` in `openboot/src/dbg/dbg_mon.c`, e.g. `info`, `help`, `el2 ...`)

Today the monitor is reachable only as GDB-RSP `qRcmd,<hex>` over KIS/dockchannel (`dbg_rsp.c`: output as `O<hex>` packets, then `OK` / `E01` /
`E10` busy). OBLink carries the same command line and the same text.

| TYPE | name | dir | payload |
|---|---|---|---|
| 0x10 | MON_REQ | host to dev | `u16 id, u16 flags(0), command line (utf-8, no newline)` |
| 0x11 | MON_OUT | dev to host | `u16 id, text (utf-8 bytes, any chunking, at most 16382)` |
| 0x12 | MON_END | dev to host | `u16 id, u8 status` (0 = OK, 1 = E01 error, 0x10 = busy, one command at a time) |

`id` is chosen by the host (1..65534). The device runs one command at a time and answers a second MON_REQ with MON_END status 0x10. Text of a command
that never ends is limited by the host's idle/total timeouts (as `hwrun_m1.py mon`); a command that restarts the M5 (`reboot`, `sideload`)
may never send MON_END (the host treats loss of the port as the event).

## 6. Image push **[NEW]** (replaces the Apple TADFU push of `hwrun_m1.py`: `tadfu_window` + `tadfu_push`)

The device has a receive window (the DRAM region where TADFU data landed; the device decides). The host streams the image with a cumulative-ack,
windowed protocol; the device keeps the received prefix, so a push can be resumed after a lost frame or a cable replug.

| TYPE | name | dir | payload |
|---|---|---|---|
| 0x20 | PUSH_BEGIN | host to dev | `u16 id, u16 flags(0), u64 addr (0 = device window), u64 total, u32 chunk, u32 image_crc32` |
| 0x21 | PUSH_DATA | host to dev | `u16 id, u64 offset, data (chunk bytes; the last may be shorter)` |
| 0x22 | PUSH_END | host to dev | `u16 id, u64 total, u32 image_crc32` |
| 0x23 | PUSH_ACK | dev to host | `u16 id, u8 status, u64 next_off, u64 addr` |
| 0x24 | PUSH_DONE | dev to host | `u16 id, u8 status, u32 device_crc32, u64 next_off` |

Status: 0 ok, 1 bad args, 2 no window / too big, 3 busy, 4 out of order / incomplete (`next_off` = what the device has), 5 CRC mismatch.

Rules:
- **Resume key = (addr, total, image_crc32).** On PUSH_BEGIN the device replies PUSH_ACK with `next_off` = the number of contiguous bytes it already
  holds for the same key (0 for a new key), and `addr` = the resolved window address. A different key starts over. The held prefix survives a USB
  re-enumeration (it is DRAM) and is dropped when the device boots the image or resets.
- The host sends PUSH_DATA with consecutive offsets starting at `next_off`, at most `window` bytes beyond the last acked offset.
- The device accepts a PUSH_DATA only if `offset == bytes held`; then it appends and sends PUSH_ACK (status 0, `next_off` = bytes held) at least every
  `window/2` bytes and on the last byte. A PUSH_DATA with any other offset is **not stored** and is answered at once with PUSH_ACK status 4, `next_off` = bytes
  held. (A frame lost to a CRC error makes every later frame of the window out of order: the host rewinds once per offset.)
- The host retransmits from the last acked offset when no ACK arrives for 2 s (up to 6 times in a row).
- PUSH_END: the device checks held == total and computes CRC-32 of the whole window data. Reply PUSH_DONE status 0 with `device_crc32`; status 4 if bytes are
  missing (`next_off`); status 5 on CRC mismatch (and it drops the held prefix). The host compares `device_crc32` with its own and fails on any difference.
- The device may write the held bytes directly into the window; it must not execute anything until a monitor command (`sideload ...`) says so.

## 7. Other frames

| TYPE | name | dir | payload |
|---|---|---|---|
| 0x03 | PING | both | `u32 token` (first two bytes are used by the host as a request key, use 0xFFFF 0xFFFF) |
| 0x04 | PONG | both | echo of the PING payload |
| 0x7F | ERROR | dev to host | `u16 id (0 if none), text` |

Unknown TYPEs are ignored.

## 8. Host front end (oblinkd, TCP, localhost, one JSON object per line)

Not part of the M5 contract. Default `127.0.0.1:7766`. Request `{"op":..., "id":<any>, ...}`; reply `{"id":..., "ok":bool, ...}` (a failing reply has `why`).
Streaming ops send `{"id":..,"event":..}` lines first and finish with a line without `event`.

| op | args | reply |
|---|---|---|
| `status` | | connected, port, attached/detached counters, last_error, hello, frame/CRC counters, console offset |
| `wait-arrival` | `since` (the `attached` counter; default now = only a new arrival; -1 = return at once if attached), `timeout` | port, attached, hello |
| `wait-removal` | `since` (`detached`), `timeout` | |
| `console-tail` | `since` (offset in the current attach; default end), `timeout`, `until` (substring), `follow` (continue across re-attach from offset 0) | stream of `event:"console"` `{text, offset, epoch}`, final `{done, reason}` |
| `console-read` | `since`, `timeout` | one read |
| `info` | `wait` | text, `fields` (the `key: value` lines), hello |
| `send-monitor` | `cmd`, `idle` (20), `total` (120), `wait`, `prio` (`"kd"` or normal), `force_long` | text, status (0 OK, 1 E01, 0x10 busy), `waited_ms` (time spent waiting for the monitor lock), ok=false with `why` on timeout; `kd_gap_ms` when a forced long command ran while a kd lease was held |
| `lease` | `name` (`kd`), `action` (`take`, `drop`, `status`) | `held`, `held_by_other`, `last_gap_ms`; `take` fails with `kd lease held by another client` |
| `push-image` | `path` (file on the daemon's host), `addr` (hex, optional), `chunk`, `timeout`, `reconnects` (3), `rewait` (60) | progress events; ok, addr, bytes, crc, resumed_from, retransmits |
| `vbus-cycle` | `action` (cycle/on/off), `location`, `port`, `delay` | needs `uhubctl`; clear error otherwise |

**Monitor sharing.** The device runs one monitor command at a time. oblinkd serialises all `send-monitor` requests behind one lock that is held until the device's MON_END arrives or the session is reset (HELLO, re-enumeration, port loss), not until the caller's timeout; a 0x10 reply inside the lock is retried 3 times, 50 ms apart. A command that never ends marks the monitor stuck after 60 s (`monitor busy (device did not finish)`). Waiters are FIFO inside a class (`kd`, normal); when both classes wait, grants strictly alternate. `prio:"kd"` and `kd poll` need the kd lease: one TCP connection holds it (released when the connection closes), because the guest's virtual UART rings have one host-side writer. Bytes a `kd poll` took out of the guest's TX ring and handed to a connection that then died are lost; the next holder sees a gap and the kd protocol resynchronises. `kd stat` needs no lease. While the lease is held, `wait`, `prof dump` and `crc32` over more than 64 KiB are refused (`refused while a kd lease is held (use --force-long)`) so the 3 s kd heartbeat window is not exceeded; `force_long` runs them and the reply carries `kd_gap_ms`.

`push-image` reruns itself after a port drop (waits for the next arrival event, then PUSH_BEGIN again; the device returns the held prefix).

## 9. M5 side TODO (coordinate only through this section)

Everything marked **[NEW]** above. In order of value:
1. Console writer: sanitise to printable ASCII + `\t\r\n` (section 2). Keep the log-ring replay.
2. Frame receiver/sender on CDC pipe 0 in the debug core: decoder per 3.2 (500 ms partial-frame timeout), CRC-32 (zlib), whole-frame writes under the console lock.
3. HELLO / HELLO_REPLY (section 4); hold: optional requirement of a HELLO before deciding DEBUG; `state` byte.
4. MON_REQ to the `dbg_mon.c` command table, output as MON_OUT chunks, MON_END with the same codes as RSP (OK/E01/E10).
5. PUSH_* into the receive window with the resume rules of section 6 (held-prefix bookkeeping keyed by addr/total/crc).
6. Debug builds keep the gadget alive across guest start (plan step 5) and arm the watchdog (maintainer decision pending).

Host-side facts the M5 side can rely on: the host never sends a frame larger than 16384+12 bytes; PUSH_DATA chunk is at most `max_chunk`; the host retransmits and
rewinds as in section 6; the host sends HELLO every 500 ms until answered, and one MON_REQ at a time per id (ids are unique per command).

## 10. Open points

- **uartproxy coexistence [TODAY, risk]**: while `uartproxy_run` is active (hold window) the m1n1 proxy parser reads pipe 0. HELLO bytes (0xFF 0xFE ...) must
  not be taken for a proxy header; the M5 side must check what the proxy does with unknown bytes (its header has its own type word) or answer HELLO before the proxy sees it.
- Throughput: 16 KiB frames, 32 KiB window (HW-measured about 9.6 MB/s for a 32 MiB push; the original plan target of >= 20 MB/s (gate G3) is not met).
- Windows hosts: `usbser` ignores the line coding too; COM port numbers change per device instance, discovery by VID:PID does not care.
