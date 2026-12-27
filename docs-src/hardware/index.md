+++
title = "Supported hardware"
summary = "Every Apple silicon generation OpenBoot knows about, which have a descriptor, and where the pages of each are."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++


OpenBoot is meant to support many Apple silicon devices. Support is added by [device descriptors](../devices/model.md), not by editing core code. A generation that has a descriptor has its own section of pages. A generation without one is listed here and nowhere else.

## Generations

| Generation | SoCs with a descriptor | Pages |
|---|---|---|
| M1 Series | no descriptor yet | - |
| M2 Series | no descriptor yet | - |
| M3 Series | no descriptor yet | - |
| M4 Series | no descriptor yet | - |
| M5 Series | T6050 (supported), T6050 (experimental), T6051 (experimental) | [M5 Series](../m5/index.md) |

The machines are in the [Device List](device-list.md), the identifiers in the [SoC Codenames](soc-codenames.md), the words used for each block in the [Status words](status-words.md). To add a generation, see [Adding a generation](../developers/add-a-generation.md).
