#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# kd-cmd.sh DIR 'command' [timeout_s]: send one kd command to a kd-up.sh session and print its output (waits for an .echo marker).
D=$1; C=$2; T=${3:-60}; TAG=ZZ$(date +%s%N)
M=$(stat -c %s "$D/out.log"); echo "$C" > "$D/in"; echo ".echo $TAG" > "$D/in"
for i in $(seq 1 $((T*10))); do
  if tail -c +$((M+1)) "$D/out.log" | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | grep -q "[^o] $TAG\$\|^$TAG\$\|kd> $TAG\$"; then break; fi; sleep 0.1
done
tail -c +$((M+1)) "$D/out.log" | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | grep -v "$TAG"
