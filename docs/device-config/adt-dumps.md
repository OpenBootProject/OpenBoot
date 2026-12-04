# ADT dumps: sanitising and fixtures

See also [analysis-mode.md](analysis-mode.md) for the report and the draft.

A raw ADT (the device tree iBoot hands over) carries per-unit secrets and identifiers: serial numbers, MAC addresses,
ECIDs, the GID/UID key slots, the boot nonce, NVRAM contents. A raw dump must never be committed. `tools/adtsan` turns a
raw dump into a trimmed tree that is safe to publish.

## What the sanitiser does

`tools/adtsan/adtsan.py` is an allowlist, not a denylist: every node is kept, a property is kept only if its name is on
the allowlist (`adtsan.DEFAULT_ALLOW`, or a file given with `--allow`), and every other property is dropped from the tree.
No heuristic that looks for MACs or serials is used, and none is claimed as protection.

```
python3 -I tools/adtsan/adtsan.py sanitize RAW.bin OUT.bin --manifest OUT.manifest.txt
python3 -I tools/adtsan/adtsan.py verify   RAW.bin OUT.bin [--benign FILE]
python3 -I tools/adtsan/adtsan.py check    OUT.bin
python3 -I tools/adtsan/adtsan.py audit    OUT.bin
```

- `sanitize` writes the trimmed tree and, with `--manifest`, one `path<TAB>name<TAB>length` line per dropped property.
  The manifest keeps the property names and sizes for later study; it holds no values.
- `verify` fails if any dropped value of 4 bytes or more with at least 4 distinct bytes occurs anywhere in the output
  (flatter values such as 0 or 1 occur in every tree and cannot be told apart). Properties named in a `--benign` file are
  skipped: address and model-name values that coincide with kept bytes. Read that file before trusting it.
- `check` fails if a property outside the allowlist is present. CI runs it on every ADT fixture committed under
  `tests/dbg_host/fixtures/` (`tests/dbg_host/check_adtsan.sh`).
- `audit` prints every kept property with its path and full value in hex. Read all of it before you publish a dump:
  nothing can know what is sensitive in a tree it has not seen. `verify` and `check` catch only what the input and the
  allowlist define.

## Fixtures

| file | what |
|---|---|
| `devices/t6050/j716s/adt-min.bin` | the older trimmed M5 Pro tree for the layout tests |
| `devices/t6050/j716s/adt.bin`, `adt.manifest.txt`, `adt.benign.txt` | the M5 Pro (Mac17,8 / J716s) tree, all nodes, allowlisted properties only |
| `adt_unknown_board.bin` | board-id changed: a descriptor miss |
| `adt_unknown_chip.bin` | the M5 tree relabelled chip-id 0x8103: tests the descriptor miss, it is not a real other SoC |
| `adt_no_aic.bin` | `/arm-io/aic` removed |
| `adt_aic_version.bin` | `/arm-io/aic` compatible changed to `aic,9` |
| `adt_extra_block.bin` | `/arm-io/i2c0` with an unbound compatible `frobnicate,v1` |
| `adt_no_reg.bin` | `/arm-io/aic` without `reg` |

`tests/dbg_host/fixtures/mk_analysis_fixtures.sh variants` rebuilds the synthetic variants (with `tools/adtsan/mkvariant.py`);
`mk_analysis_fixtures.sh base FULL_ADT.bin` rebuilds the base from a private full dump and runs `verify` and `check`.
Only one real tree exists (the M5 Pro); every variant is an edit of it.

## Running the analyzer on a dump

`make -C tests/dbg_host build/devanalyze` builds the host CLI from the same `devcomp.c` and `devanalyze.c` that the
firmware will link. Usage: `build/devanalyze [--draft] FILE.adt`. It prints the report, or with `--draft` the DRAFT
`device.toml`. Exit status: 0 when every needed block has a node, 1 when one is missing, 2 when the file is unreadable or
not an ADT. `tests/dbg_host/check_devanalyze.sh` runs it over the fixtures and runs `devgen.py --check` on a draft.
