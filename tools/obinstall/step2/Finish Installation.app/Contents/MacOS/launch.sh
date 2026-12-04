#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Portions derived from the Asahi installer's step2_launcher.sh (MIT, see NOTICE).
# Opens Terminal on the 1TR step 2 script that is next to this app (Contents/Resources/step2.sh). recoveryOS starts this app
# by itself when the volume's .IAPhysicalMedia names it (AppName) and SystemVersion.plist is absent; if it does not, the owner
# runs `sh "<volume>/Finish Installation.app/Contents/Resources/step2.sh"` by hand.
res=$(cd "$(dirname "$0")/../Resources" && pwd) || exit 1
exec /System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal "$res/step2.sh"
