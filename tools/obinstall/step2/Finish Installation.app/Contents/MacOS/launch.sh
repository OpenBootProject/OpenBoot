#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Opens Terminal on the 1TR step 2 script that is next to this app (Contents/Resources/step2.sh).
# Whether recoveryOS starts this app by itself (.IAPhysicalMedia) is a hardware question (gate G4c1);
# if it does not, the owner runs `sh "<volume>/Finish Installation.app/Contents/Resources/step2.sh"` by hand.
res=$(cd "$(dirname "$0")/../Resources" && pwd) || exit 1
exec /usr/bin/open -a Terminal "$res/step2.sh"
