+++
title = "Device List"
summary = "Every machine that has a descriptor in devices/: marketing name, model id, board product, board id and SoC."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++


One row per descriptor file in `devices/`. The list is generated; a machine without a descriptor is not listed and is reported by the firmware as unknown. A dash means the value is not known to the project.

| Marketing name | Model id | Board product | Board id | SoC | Chip id | Tier | Page |
|---|---|---|---|---|---|---|---|
| MacBook Pro (M5 Pro) | Mac17,8 | J716s | `0x0c` | T6050 | `0x6050` | supported | [Mac17,8 (J716s)](../m5/devices/t6050-j716s.md) |
| MacBook Pro (M5 Max) | Mac17,10 | K116c | `0x06` | T6050 | `0x6050` | experimental | [Mac17,10 (K116c)](../m5/devices/t6050-k116c.md) |
| - | - | J716s | `0x0c` | T6051 | `0x6051` | experimental | [T6051 on J716s (unverified)](../m5/devices/t6051-j716s.md) |

The model id is the part of the descriptor name that reads `MacNN,N`. The board id is the number the firmware reads from the device tree and matches exactly (see [Device configuration](../devices/model.md)).
