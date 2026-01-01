+++
title = "Fact template"
summary = "The form used to record one hardware fact."
status = "draft"
facts_source = "spec"
last_verified = "n/a"
+++

Copy this form for each new fact. The values below are examples, marked
as illustrative; they are not measurements.

## Form

| Field | Entry |
|---|---|
| Value | `ex:0x1234` bytes of an example register window |
| How measured | read through the debug link with the project's own tool |
| Device | board name and firmware version |
| Date | `YYYY-MM-DD` |
| Reproduction | numbered steps, each one command or one action |

## Worked example

```text illustrative
value:        0x1234
how measured: read-only register dump over the debug link
device:       example board, firmware example-1
date:         2026-01-01
reproduction: 1. boot to the menu  2. run the dump command
```

## Checklist

- The value is written once, with its unit.
- The method names the tool that produced the number.
- The reproduction can be followed by a person who has the hardware.
- If any part is missing, the page says "not verified".
