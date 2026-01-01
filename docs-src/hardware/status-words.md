+++
title = "Status words"
summary = "The status words used for each hardware block and the rules for when a block may be called working."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++


Every generation page and every device row uses these words and no others.

| Word | Meaning |
|---|---|
| `works` | Observed on the device and recorded in the hardware results. |
| `experimental` | Code is in the tree; there is no published hardware result, or only a partial one. |
| `WIP` | Under active development and known to be incomplete. |
| `not started` | No code in the tree. |
| `-` | Nothing is known for this device: never run, or no descriptor. |

## Rules

- `works` is only used for behaviour recorded in the hardware results, and the footnote names the area. A passing host test does not make a block `works` (see [Hardware facts policy](../facts/policy.md)).
- A feature is judged per device. A result on one device says nothing about another device of the same generation.
- Each page lists what is known today. There are no ETAs and no promises; see the [FAQ](../project/faq.md).
- To add a generation or a device, see [Adding a generation](../developers/add-a-generation.md), [Adding a device](../devices/add-a-device.md) and [Help wanted](../developers/help-wanted.md).
