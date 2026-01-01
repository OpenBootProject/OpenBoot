# OBLink host side (oblinkd)

Small daemon + library for the plain-USB debug link to the M5 (VID:PID 1209:316d, CDC-ACM, no VDM, no Apple KIS). python3 stdlib + pyserial.
Wire format and the M5 side TODO: [PROTOCOL.md](PROTOCOL.md). Tests: `tests/oblink_host` (pytest, no hardware: a pty fake device).

## Install

```
python3 -m venv ~/oblink-venv && ~/oblink-venv/bin/pip install pyserial     # or: apt install python3-serial
```

## Run on the Pi 4 (Linux)

```
sudo apt install python3-serial uhubctl            # uhubctl only for vbus-cycle
cd tools/oblink && python3 oblinkd.py -v           # listens on 127.0.0.1:7766
python3 -m oblink ctl status
python3 -m oblink ctl wait-arrival since=-1 timeout=120
python3 -m oblink ctl info
python3 -m oblink ctl send-monitor cmd=help
python3 -m oblink ctl push-image path=/tmp/image.bin
python3 -m oblink ctl vbus-cycle location=1-1 port=2     # or start oblinkd with --vbus-location 1-1 --vbus-port 2
```

The user needs access to `/dev/ttyACM*` (`sudo usermod -aG dialout $USER`, log in again). `sudo uhubctl` lists hubs/ports; the Pi 4 USB-A ports sit
behind one hub (location usually `1-1`); per-port power switching on the Pi 4 switches all four ports together.
Run as a service: a systemd unit with `ExecStart=/usr/bin/python3 /path/tools/oblink/oblinkd.py` and `Restart=always`.
For hw-run on another machine, forward the port with `ssh -L 7766:127.0.0.1:7766 pi` (the daemon only listens on localhost).

## Run on a Mac

```
python3 -m venv ~/oblink-venv && ~/oblink-venv/bin/pip install pyserial
~/oblink-venv/bin/python tools/oblink/oblinkd.py -v
```
The port appears as `/dev/cu.usbmodemXXXX1`. Chrome/Edge do not take it (class driver owns the interface; to be proven by gate G2).
Windows: the same commands; the port is a COM port (`usbser`).

## Without hardware

```
python3 -m oblink fake                       # prints a pty path, e.g. /dev/pts/7
python3 oblinkd.py --port /dev/pts/7 -v      # point the daemon at it
```

## Options
`--vidpid 1209:316d`, `--which first|last|N` / `--iface N` (which of the two CDC ports; default: the lower one, the console), `--listen host:port`,
`--vbus-location`, `--vbus-port`.

## Library
`oblink.framing` (pure codec + `Decoder`), `oblink.discovery.Watcher`, `oblink.link.Link` (console ring, `monitor()`), `oblink.push.push()`,
`oblink.daemon.Daemon` (`op_*` methods), `oblink.server.serve()`, `oblink.fakedev.FakeDevice`.
Waiting is always on an event (arrival, handshake, reply) with a timeout; the only polling is the 200 ms port-list scan.
