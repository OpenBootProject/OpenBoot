#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: The Asahi Linux Contributors
# SPDX-FileCopyrightText: 2026 Sasha Kot
cd "$(dirname "$0")"

dirbase="$(basename "$(pwd)")"

if [ -n "$OPENBOOT_VERSION_TAG" ]; then
    version="$OPENBOOT_VERSION_TAG"
elif git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    version="$(git describe --tags --always --dirty)"
elif [ "$(echo "${dirbase}" | cut -c1-9)" = "openboot-" ]; then
    version=$(echo "${dirbase}" | cut -c10-)
    version="v${version##v}"
else
    version="unknown"
fi

echo "#define BUILD_TAG \"$version\""
