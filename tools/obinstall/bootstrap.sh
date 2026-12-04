#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OpenBoot installer bootstrap (verification part). Nothing downloaded is executed or unpacked
# before the signed manifest and every file hash check out. The platform gate (macOS only) belongs
# to the outer entry script, not here.
#
# Pinned at build time (sed over the @OB_...@ placeholders; no environment override on purpose):
#   OB_ROOT_PUBKEY   offline root public key ("ssh-ed25519 AAAA...")
#   OB_BASE_URL      release download base URL
#   OB_LASTSEQ       file holding the highest release_seq installed so far
#   OB_TTY           terminal for the typed "rollback" confirmation
set -eu
ROOT_PUBKEY='@OB_ROOT_PUBKEY@'
BASE_URL='@OB_BASE_URL@'
LASTSEQ='@OB_LASTSEQ@'
TTY_DEV='@OB_TTY@'

die() { echo "bootstrap: $*" >&2; exit 1; }

# The whole body is one function that is called on the last line: a download cut short never runs a partial script.
main() {
    # sshsig verification needs ssh-keygen -Y (OpenSSH 8.0+); older macOS is refused.
    if ssh-keygen -Y find-principals 2>&1 </dev/null | grep -qiE 'unknown option|illegal option|invalid option'; then
        die "macOS too old (ssh-keygen has no -Y)"
    fi
    command -v shasum >/dev/null 2>&1 || die "shasum not found"

    umask 077
    WORK=$(mktemp -d "${TMPDIR:-/tmp}/obinstall.XXXXXXXX") || die "cannot create work directory"
    trap 'rm -rf "$WORK"' EXIT HUP INT TERM
    chmod 700 "$WORK"
    cd "$WORK"

    printf 'openboot-release cert-authority,namespaces="openboot-release" %s\n' "$ROOT_PUBKEY" > allowed_signers

    curl -fsSL --no-progress-meter -o manifest.json "$BASE_URL/manifest.json" || die "cannot download manifest.json"
    curl -fsSL --no-progress-meter -o manifest.json.sig "$BASE_URL/manifest.json.sig" || die "cannot download manifest.json.sig"

    ssh-keygen -Y verify -f allowed_signers -I openboot-release -n openboot-release \
        -s manifest.json.sig < manifest.json >/dev/null 2>&1 || die "manifest signature is not valid"

    # Manifest is canonical JSON (sorted keys, no spaces); fields are read with fixed patterns.
    expires=$(grep -o '"expires":"[0-9TZ:-]*"' manifest.json | head -n1 | cut -d'"' -f4)
    seq=$(grep -o '"release_seq":[0-9]*' manifest.json | head -n1 | cut -d: -f2)
    bundle=$(grep -o '"bundle":"[A-Za-z0-9._-]*"' manifest.json | head -n1 | cut -d'"' -f4)
    [ -n "$expires" ] && [ -n "$seq" ] && [ -n "$bundle" ] || die "manifest lacks expires, release_seq or bundle"
    case $expires in
        [0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9]Z) ;;
        *) die "bad expires format" ;;
    esac
    now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    [ "$expires" \> "$now" ] || die "manifest expired ($expires)"

    last=0
    if [ -r "$LASTSEQ" ]; then
        last=$(tr -dc '0-9' < "$LASTSEQ")
        [ -n "$last" ] || last=0
    fi
    if [ "$seq" -lt "$last" ]; then
        echo "bootstrap: release_seq $seq is lower than the installed $last (older release)." >&2
        printf 'Type "rollback" to install it anyway: ' >&2
        ans=
        read -r ans < "$TTY_DEV" || ans=
        [ "$ans" = rollback ] || die "older release refused"
    fi

    # Download and check every file listed in the manifest.
    mkdir dl
    grep -o '{"md5":"[0-9a-f]\{32\}","name":"[A-Za-z0-9][A-Za-z0-9._/-]*","sha256":"[0-9a-f]\{64\}","size":[0-9]*}' manifest.json > files.lst || die "manifest lists no files"
    while IFS= read -r line; do
        name=$(echo "$line" | cut -d'"' -f8)
        sha=$(echo "$line" | cut -d'"' -f12)
        size=$(echo "$line" | sed 's/.*"size":\([0-9]*\)}/\1/')
        case $name in *..*) die "unsafe file name $name" ;; esac
        mkdir -p "dl/$(dirname "$name")"
        curl -fsSL --no-progress-meter -o "dl/$name" "$BASE_URL/$name" || die "cannot download $name"
        got=$(shasum -a 256 "dl/$name" | cut -d' ' -f1)
        gsize=$(wc -c < "dl/$name" | tr -d ' ')
        [ "$got" = "$sha" ] && [ "$gsize" = "$size" ] || die "$name does not match the manifest"
    done < files.lst
    [ -f "dl/$bundle" ] || die "bundle $bundle is not among the manifest files"

    mkdir run
    tar -xzf "dl/$bundle" -C run
    cd run
    OB_RELEASE_SEQ=$seq
    OB_RELEASE_DIR=$WORK/dl   # the verified files (openboot.bin, manifest.json): the installer reads the release object from here
    export OB_RELEASE_SEQ OB_RELEASE_DIR
    trap - EXIT
    exec caffeinate -dis sudo -E ./install.sh
}
main "$@"
