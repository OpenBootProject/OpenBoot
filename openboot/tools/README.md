# Register definition tools

This folder contains various scripts that handle ARM and Apple register
symbolic definition.

## Script description

- `gen_reg_class.py` generates Python class from JSON register definition file
- `gen_reg_include.py` generates C include definition (see src/\*\_regs.h)
- `reg2json.py` generates JSON definition files from XML input
- `reg_filter.py` loads JSON register definition file and translates system
  register encoding to symbolic names

## Note on file location

There's two register definition files, `apple_regs.json` and `arm_regs.json`,
that were initially stored alongside these scripts.

They resided in `host/openboot/`, which was removed with the USB proxy
(a development stream); `reg2json.py` regenerates them.
