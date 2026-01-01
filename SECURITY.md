# Security policy

## Reporting a vulnerability

Please report security problems privately, using GitHub's private vulnerability reporting:
open the **Security** tab of this repository and choose **Report a vulnerability**. Do not open a public issue or
pull request for a vulnerability, and do not post it in the chat.

Include what you found, the commit or release you tested, the hardware (device and firmware version) if it matters,
and the steps to reproduce it. We acknowledge a report within a few days and keep you informed until it is fixed.
Please give us a reasonable time to ship a fix before you disclose it.

## Scope

In scope are the code and the signing chain of this project:

- the boot firmware and its monitor code (`openboot/`, `uefi/`);
- the Windows drivers and installer tooling in this tree (`win/`, `tools/`);
- Secure Boot: our key hierarchy, the signed policy, the key-enrolment and signing tools, and anything that lets
  unsigned or differently signed code run where only our signed code should;
- the installer: how it fetches, verifies and writes files, and how it handles firmware taken from your own machine.

Out of scope: vulnerabilities in Apple firmware or hardware, in Microsoft Windows, in EDK II or other upstream
projects (report those to their maintainers; we will pass on what concerns us), problems that need physical
modification of the device, and social-engineering attacks.

## Bounty

There is no bug bounty. We will credit you in the fix unless you prefer to stay anonymous.

## Keys

The project's private signing keys are never in this repository. If you ever find key material, a token or a
firmware file in the tree or its history, report it through the channel above.
