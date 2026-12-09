# DP alt mode on a Type-C port (no dock): design, wave 1

Status: design from static analysis and one read-only hardware run. Nothing in the DP alt path has been executed on a
monitor; no monitor was plugged directly. Labels: PROVEN (code, ADT or hardware read), INFERRED, UNKNOWN.

Target: port 3 (port-usb-c-3: hpm2, atc-phy2, atc2). Port 2 carries the dock and is not touched; port 1 is the debug link.
The HDMI port (atc3) has no HPM and no ACIO and is out of scope.

## Differences from the dock path

- The DisplayPort transmitter is the DCP external pipe (dcpext) behind the display crossbar. With a dock the stream enters
  through a DP-IN adapter of the ACIO (atcN-dpinK, DFP port K+1) after CIO and tunnelling are up. In DP alt mode the stream
  leaves through the PHY itself: DFP port 0 of the ATC, node atcN-dpphy (`transport-tunneled 0`). PROVEN (ADT).
- No ACIO, no NHI, no CM, no tunnel, no ACIO DART. The ACIO firmware is not started.
- DPCD bandwidth allocation (dp_seq.c `tb_dp_bw_request`) does not apply: the link is a native DP link, lane count and rate
  are trained directly (macOS AppleATCDPPort getMaxLinkRate asks the PHY for 0x82, 0x84, 0x81 and falls back to 0x1e).

## Sequence

1. HPM (no AP action). The HPM firmware does PD attach, Discover Identity, Discover SVIDs, Enter Mode for SVID 0xff01 and
   the DP Configure on its own (INFERRED: the macOS path has no AP write to the HPM for this). The AP sees the result in
   Data Status 0x5f: bit 8 DP connection, bit 9 DP sink, bits 11:10 pin assignment, bit 15 HPD level, bit 14 HPD IRQ,
   bit 1 orientation. Decoded by `hpm_data_status_normalise`. Interrupt event bit 4 means "re-read Data Status". The raw DP
   SID status is register 0x58 (9 bytes read; layout UNKNOWN on Apple HPM).
2. Pin configuration. macOS maps N11:10 = 0 -> 5 and 1 -> 3 (other values skip) and publishes it as the port's pin
   configuration; the DP pin assignment letters behind 5 and 3 are UNKNOWN. The PHY driver turns the pin pairs into lane
   transports: (5,6) or (8,7) = DP, (2,1) or (4,3) = USB3, (10,9) or (12,11) = CIO.
3. ATC PHY. Mode and orientation come from the HPM driver (ADT overrides `atc-lane-config`, `atc-plug-orientation`). For
   DP alt the PHY mode is not CIO: mode 4 (USB3+DP, starts the PHY firmware, R39+0x8 bit 1 = lane swap) or a DP-only
   variant; the register list of these modes is UNKNOWN (11-atc-phy-cio 1.16). Known: row 2 +0x6c carries one 3-bit lane
   field per lane at [4:2] and [7:5], DP = 2 (INFERRED from the Asahi enum), so DP+DP = 0x48 and USB3+DP = 0x44 or 0x28,
   bits [1:0] = 2; row 2 +0x78 [4:0] is the crossbar protocol. Power: ATCn_COMMON, USB_AON, PHYMXWRAP, then PHY power-up
   A1..A8 (as for CIO), then the COMMON_DP_k domains. On this machine the COMMON_DP_0..3 domains of ATC1 and ATC2 already
   read ON (0x2ff) with nothing in DP use (PROVEN, run dpalt-1).
4. Display crossbar. dpxbar of the ATC (atc2: 0x38324c000, INFERRED from base + 0x324c000): connect then bring-up as in
   dp_seq.c but with DFP port 0 instead of K+1, for the dispext pair the DCP uses: mux = 2N+p, UFP bit, pclk select. The
   tunnel-use gate of dp_seq does not exist (no dpin). Whether the dpxbar is readable before connect is UNKNOWN, so the
   first access is a write sequence on hardware with diagnostics.
5. Which dcpext serves the port. The binding is dynamic (dpxbar current-state `ufpX-dfpY` pairs). With the dock, dcpext0/1
   serve XDR A (dpin0) and dcpext2/3 serve XDR B (dpin1). A direct monitor takes a free pair; which one macOS picks first is
   UNKNOWN (INFERRED: dcpext0). A 5K tiled panel needs a pair, a single-tile monitor one.
6. DCP side. Same DCP DPTX port protocol as for the dock (connectTo, Activate, SetLinkRate, SetActiveLaneCount,
   Will/DidChangeLinkConfiguration, SetDisplayHints), with the connectTo word of the PHY role instead of DFP_CIO; that word
   layout is UNKNOWN (dp_seq.c has the tunnel form only). Link training runs in the DCP over AUX; the AP supplies lane
   count, rate and drive settings (GetMaxDriveSettings / SetDriveSettings matter here, unlike CIO). Source of the drive
   settings tables: UNKNOWN.
7. Hotplug. HPM interrupt (plug bit 1, data-status bit 10) -> re-read 0x5f -> N15 HPD level and N13 HPD IRQ forwarded to the
   DCP; the HPD IRQ is acknowledged by writing bit 13 of register 0x50 (macOS ackDPIRQ). Unplug is the reverse (dpxbar
   take-down, PHY off, DCP deactivate).

## Open questions (need a direct monitor)

- Real 0x5f / 0x58 / 0x1a values (the read-only `tb dpalt` gives them).
- PHY mode and register writes of DP-only and USB3+DP bring-up.
- connectTo word and drive settings for the PHY role.
- dispext / dcpext choice and the dpxbar current-state with a direct monitor.
- The 0x29 mux config register and the retimer state in DP mode.

## Tooling (TB_MON=1, default off)

`tb dpalt [2|3]`: one `TBV DPALT` line per port: HPM status and data words, DP / sink / pin / HPD / IRQ / CIO / USB3 / flip
bits, raw DP SID status, COMMON_DP_0..3 PS words, PHY state (R39) and, only when R39 says the PHY is up, lane mode and
protocol (row 2). Read only; port 1 is refused before any read. `tb hpm <port> 0x58` reads the DP SID status raw.
