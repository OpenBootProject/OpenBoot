+++
title = "Wi-Fi driver"
summary = "The Windows driver for the built-in Wi-Fi function as the operating system sees it: binding, behaviour toward Windows, build and host tests."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental**. The hardware, the way the code reaches it,
firmware and results are on the page of each generation; the table at the end
links them.

## What the driver is

`obwlan` (`drivers/wifi` in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers)) is a WiFiCx client driver (KMDF with NetAdapterCx and WiFiCx)
for the built-in wireless module's Wi-Fi function, bound by the PCI
id of that function (given on the generation pages). The function is passed through to the guest as a PCI
device with one message interrupt; the driver talks to the module's firmware
over the module's own ring-based transport.

From the header of `kmdf/obwlan.cpp`, the driver:

- **Starts the module.** It maps the first BAR, reads the machine's Wi-Fi
  address from a vendor capability in PCI configuration space, allocates one
  contiguous buffer, starts the firmware's main stage, opens the control
  rings and reads the firmware version, rate policy and channel list. A
  failed start fails the device.
- **Scans.** A scan request becomes a firmware scan; every management
  message the firmware delivers becomes a Windows BSS entry. Scans are passive
  until a country is set.
- **Joins networks.** The firmware runs authentication, association and the
  WPA2 four-way handshake (or SAE) itself, so it needs the pairwise master
  key or the passphrase, which WiFiCx does not give a driver. A companion
  user-mode DLL, `obwlanihv.dll`, loaded by Windows' WLAN service as an IHV
  extension, obtains the key from the network profile and hands it to the
  driver. Toward Windows the driver plays the authenticator of a local
  WPA2 handshake with the same key so that Windows opens the port; the
  frames of that local handshake are never transmitted.
- **Carries data.** Receive and transmit rings are driven from the
  NetAdapterCx queue callbacks. The firmware exchanges Ethernet frames
  while Windows uses 802.11 frames with an LLC/SNAP header, so the driver
  converts both ways and copies each frame.
- **Survives a device restart.** The firmware transport cannot be stopped
  and started without a function reset, so releasing the hardware parks it
  and the next instance takes it over.
- **Keeps trying for a link.** An access point that asks to come back later
  is asked again inside the same Windows connect task; after another refusal
  the next candidate follows. While a link is up the driver watches it: a
  link the firmware no longer has, or that carries nothing, is given up so
  that Windows connects again. Without a link a watchdog takes growing steps
  with growing pauses: it asks Windows for a connect (through the IHV
  extension), restarts the firmware's interface, then the device. A function
  whose firmware no longer answers comes back only when the boot object
  offers its reset; otherwise the driver keeps asking and logs that a reboot
  is needed. None of this has run on hardware yet.

`Supervise` (`REG_DWORD` in the device's hardware key) switches the steps: 1
link watch, 2 ask Windows, 4 interface restart, 8 device restart, 16 also
after a disconnect that Windows asked for. The default is 15 (all but the last).

While a wired network is connected, Windows by default starts no Wi-Fi
connection by itself and lets an existing one go. The driver then asks for
nothing and restarts nothing. `AskWired` = 1 (`REG_DWORD` in
`HKLM\SOFTWARE\OpenBoot\obwlanihv`) makes it ask Windows all the same. A
disconnect by the user while a cable is connected cannot be told from Windows'
own: after the cable is gone the driver may ask Windows to connect again.

After a refusal the connect task goes on with the next access point. With
"Preferred Band" set, those of that band come first; the default is 6 GHz.

The registry key `HKLM\SYSTEM\CurrentControlSet\Control\OpenBootLog` holds
the last 256 events as text values `obwlan.000` to `obwlan.255`, each starting
with a running number. It survives reboots, device restarts and driver
updates. It contains numbers only: an access point is a 16-bit tag; no network
name, address or key is written there.

The INF exposes advanced settings, including a preferred band.

The pure parts are the transport and message layouts
(`core/obwlan_core.h`), the handshake and cryptography
(`core/obwlan_wpa.h`: SHA-1, HMAC-SHA1, AES key wrap, EAPOL-Key frames),
the IHV interface (`core/obwlan_ihv.h`) and the supervision
(`core/obwlan_sup.h`).

## Build and host tests

- **Host tests:** `tests/obwlan_host/run.sh` of the driver repository builds and runs all of them.
  `test_core`, `test_conn`, `test_ihv` and `test_sup` cover the header-only
  core; `test_handshake.py` is an independent WPA2 supplicant against the
  driver's authenticator (it needs the Python package `cryptography`).
  `test_sim` compiles the driver's own `kmdf/obwlan.cpp` against small
  stand-ins for the Windows headers and runs it on a simulated clock against a
  simulated firmware, access points and Windows, with fixed scenarios and
  random runs. `ihv_harness.c` is a Windows-side harness and is not part of
  the host run. A pass is not a result on hardware.
- **Windows package:** built in the driver repository; see its README and the
  [overview](index.md#build-sign-and-load). The build uses the WiFiCx
  headers of the WDK.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/wifi.md) |
