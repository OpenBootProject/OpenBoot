+++
title = "Hardware facts policy"
summary = "What hardware facts OpenBoot publishes, and what it never publishes."
status = "draft"
facts_source = "spec"
last_verified = "n/a"
+++

Every hardware value in this documentation is a fact the project has
observed itself or written itself. This page states the rule so a reader
can judge how far a number can be trusted.

## What is published

- Values measured on real hardware by the project, with the method.
- Values that come from the project's own source code or its device
  descriptors.
- Design decisions, stated as decisions.

## What is not published

- Tables, register lists or value lists copied from a vendor document or
  from a third-party reference.
- Output copied from reverse-engineering tools, and fragments of it.
- Vendor binaries or parts of them.
- Serial numbers, unique identifiers and network addresses of a
  particular machine.

If a number cannot be tied to one of the published sources, it is not
in these pages.

## How a fact is written

Each recorded fact answers five questions, in the form shown in the
[fact template](fact-template.md):

| Field | Meaning |
|---|---|
| Value | the number or behaviour |
| How measured | the method, and the tool when there is one |
| Device | the machine and firmware it was measured on |
| Date | when it was measured |
| Reproduction | the steps another person can repeat |

A fact without a reproduction is marked as unverified on its page.

## Constants in pages

A hexadecimal constant on a page must occur in the exported code, in a
device descriptor or in the recorded hardware results. A value used only
as an example is marked as illustrative and is rendered differently, so a
reader never mistakes it for a measurement.

## Changing this rule

The rule is part of the documentation contract. A change to it is
reviewed like a change to code.
