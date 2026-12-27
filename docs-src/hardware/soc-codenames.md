+++
title = "SoC Codenames"
summary = "The SoC identifiers used by the descriptors, their chip ids and marketing names."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++


The name of a directory under `devices/` is the SoC identifier. The chip id is the number the device tree reports. Only SoCs that have a descriptor are listed.

| SoC | Chip id | Marketing name | Family | Descriptors |
|---|---|---|---|---|
| T6050 | `0x6050` | M5 Pro, M5 Max | M5 Series | `devices/t6050/j716s.toml`, `devices/t6050/k116c.toml` |
| T6051 | `0x6051` | unknown | M5 Series | `devices/t6051/j716s.toml` |

- T6051: never seen on real hardware, so its marketing name is not known.
