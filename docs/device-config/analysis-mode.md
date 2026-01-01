# Analysis mode: reading a report and a draft

Analysis mode answers one question about a Mac that has no descriptor: which of its ADT nodes does OpenBoot already have
a driver for? It reads only the device tree, never a register. The report is a porting checklist. It is not evidence
that any block works.

Status: the analyzer and the host tool exist and are tested. The firmware entry (automatic page on a descriptor miss,
the confirmation before booting an unknown device, the menu and monitor entries) is not built; it needs the design
points listed in the analysis-mode plan settled first.

## What the colours mean

| colour | meaning |
|---|---|
| known (green) | the node's `compatible` has an entry equal to a version an existing driver accepts, and `reg` is readable: a driver exists for this compatible |
| version-mismatch (yellow) | the family is known but the version is not one a driver accepts, or the node has no readable `reg` |
| no driver (red) | no component matches the node's `compatible`; or a needed component has no node at all |

"Known" says only that a driver exists. A known block can be power-gated or broken: the ADT has no `status` property, so
nothing in it says a node is disabled. A red node that is not `needed` is normal on a new Mac: the component table lists
only the compatibles that existing code binds. The verdict line `needed blocks: OK` means every needed component
(aic, dart, mcc) has a node, green or yellow.

## Getting an ADT dump

Open: there is no built method to get the raw ADT off an unknown Mac. The candidate is a monitor command that streams the
raw bytes over the OBLink link to the host, where the sanitiser runs; a Mac without a working link would need a screen-only
fallback that is not designed. Until then the host mode has one real input, the M5 Pro tree. See


## Sanitise before you share

A raw dump holds serial numbers, MACs, ECIDs, key slots and nonces. Never commit one. `adt-dumps.md` describes
`tools/adtsan`: `sanitize` keeps every node and only allowlisted properties, `verify` and `check` prove the result, and
`audit` prints everything that was kept so you can read it.

```
python3 -I tools/adtsan/adtsan.py sanitize raw.bin mac.bin --manifest mac.manifest.txt
python3 -I tools/adtsan/adtsan.py verify   raw.bin mac.bin
python3 -I tools/adtsan/adtsan.py check    mac.bin
python3 -I tools/adtsan/adtsan.py audit    mac.bin     # read all of it
```

## Running the analyzer

```
make -C tests/dbg_host build/devanalyze
tests/dbg_host/build/devanalyze tests/dbg_host/fixtures/t6050_adt_analysis.bin
```

Real output for the M5 Pro fixture (the head and tail; the middle is one `R` line per unbound node, 128 rows at most,
the rest counted as dropped):

```
DEVICE UNKNOWN chip-id=0x6050 board-id=0xc
closest: Mac17,8 (J716s)
known 63, version-mismatch 7, no driver 396 (dropped 338)
Y /arm-io/apcie0 apcie apcie,t6050
Y /arm-io/atc-phy3 atc-phy atc-phy,t6050
Y /arm-io/atc-phy2 atc-phy atc-phy,t6050
Y /arm-io/atc-phy1 atc-phy atc-phy,t6050
Y /arm-io/atc-phy0 atc-phy atc-phy,t6050
Y /arm-io/sart-ans sart sart,coastguard
Y /arm-io/mcc mcc mcc,t6050
R /arm-io/dart-acio2/mapper-acio2-tx-3 iommu-mapper
R /arm-io/i2c5/mogul-las mogul,a1222
...
needed blocks: OK
"known" means a driver exists for this compatible, not that the block is powered or works
```

On a supported device the header still reads `DEVICE UNKNOWN`: the tool ignores the device table when it classifies and
only names the closest descriptor. Run on the M5 Pro it is a regression check: `needed blocks: OK` must stay. The yellow
rows are honest: `mcc,t6050`, `apcie,t6050` and `atc-phy,t6050` are not versions the generic drivers accept (the M5 Pro
uses chip-specific code paths for them).

With a needed block missing (`adt_no_aic.bin`), the tool exits 1:

```
R /arm-io/aic needed:aic
needed blocks: MISSING aic
```

Exit status: 0 all needed blocks present, 1 one missing, 2 not an ADT.

## The draft

`devanalyze --draft FILE.adt` writes a DRAFT `device.toml`. For `adt_unknown_board.bin` (the M5 tree with board-id 0xd):

```
# DRAFT written by OpenBoot analysis mode; unverified; edit before submitting
[device]
name = "unknown (0x6050/0xd)"
soc = "t6050"
tier = "experimental"
chip_ids = [0x6050]
board_ids = [0xd]

[quirks]
names = []
# carveout region-id-81 base 0x10bfffc0000 size 0x40000
# carveout region-id-7 base 0x10bfffbc000 size 0x4000
...
```

What the draft holds: `[device]` with the observed ids and the closest descriptor's SoC (`unknown` when none claims the
chip-id), tier `experimental`, and an empty `[quirks]` list. Everything else is a comment: the quirk names of the closest
descriptor as `# try:` lines, the carveout map, and the yellow and red blocks. There is no `[layout]` and no `[cpu]`: a
layout read from the ADT of the machine it describes proves nothing, and a shared chip-id must carry identical layout data
(schema.md, cross-file rules). Edit the draft, put it at `devices/<soc>/<board>.toml` (the `soc` key must equal the
directory), and run `python3 -I tools/devgen/devgen.py --devices devices --check`. See [schema.md](schema.md).

## Not known yet

- Only one real tree exists. The other fixtures are edits of it, and `adt_unknown_chip.bin` is an M5 tree labelled 0x8103,
  not another SoC. A real other-SoC tree may differ in node layout, `reg` cell sizes and compatible naming.
- Analysis mode is not done until one real non-M5 tree has been analysed.
- The component table covers what existing code binds. A new Mac will show red for blocks that are fine but unbound.
