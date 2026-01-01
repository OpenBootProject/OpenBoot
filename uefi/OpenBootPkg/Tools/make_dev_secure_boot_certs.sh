#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Create a STABLE development Secure Boot key set (PK, KEK, db) once, in your own directory.
#
#   make_dev_secure_boot_certs.sh [dir]     default dir: ${OB_SECUREBOOT_DEV_DIR:-~/.config/openboot/secureboot-dev}
#
# The set is created only when the directory has no pk.cer yet; an existing set is never touched or
# regenerated (a new set would invalidate every image and enrolled system that trusts the old one).
# The private keys (*.key) stay in that directory (mode 0700) and are never committed. The build
# needs only the public part: export OB_SECUREBOOT_CERT_DIR=<dir> (pk.cer, kek.cer, db.cer).
# Development keys are for your own test machines. Production releases use the project's public
# certificates from the signing pipeline.
set -euo pipefail
DIR=${1:-${OB_SECUREBOOT_DEV_DIR:-$HOME/.config/openboot/secureboot-dev}}
if [ -e "$DIR/pk.cer" ]; then
  echo "dev certificate set already exists, left untouched: $DIR"
  echo "export OB_SECUREBOOT_CERT_DIR=$DIR"
  exit 0
fi
umask 077
mkdir -p "$DIR"
chmod 700 "$DIR"
for n in pk kek db; do
  case $n in
    pk) cn="OpenBoot Development PK" ;;
    kek) cn="OpenBoot Development KEK" ;;
    db) cn="OpenBoot Development db" ;;
  esac
  openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 -subj "/CN=$cn" \
    -keyout "$DIR/$n.key" -outform DER -out "$DIR/$n.cer" 2>/dev/null
done
echo "created a development certificate set in $DIR (keep the *.key files private)"
echo "export OB_SECUREBOOT_CERT_DIR=$DIR"
