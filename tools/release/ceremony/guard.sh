# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Sourced by the ceremony scripts. ceremony_guard <dir...> refuses to continue when
#   - a directory (or its nearest existing parent) is inside a git work tree, or
#   - any network interface other than loopback carries an address.
# CEREMONY_TEST=1 disables both checks and allows empty passphrases; it exists only for the host test with
# throwaway keys and must never be set for the real ceremony.

ceremony_die() { echo "ceremony: REFUSED: $*" >&2; exit 2; }

ceremony_addrs() {
    # one address per line, loopback included; works with iproute2 and with BSD/macOS ifconfig
    if command -v ip >/dev/null 2>&1; then
        ip -o addr show 2>/dev/null | awk '{print $4}'
    elif command -v ifconfig >/dev/null 2>&1; then
        ifconfig -a 2>/dev/null | awk '$1=="inet"||$1=="inet6"{print $2}'
    else
        echo "unknown"
    fi
}

ceremony_guard() {
    [ "${CEREMONY_TEST:-}" = 1 ] && return 0
    local d p
    for d in "$@"; do
        p=$d
        while [ ! -d "$p" ]; do p=$(dirname "$p"); done
        if git -C "$p" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
            ceremony_die "$d is inside a git work tree; run the ceremony on removable media outside any repository"
        fi
    done
    local a
    while IFS= read -r a; do
        a=${a%%/*}
        case $a in
            "") ;;
            127.*|::1) ;;
            *) ceremony_die "a network interface is up ($a); disconnect every network and retry" ;;
        esac
    done <<EOF2
$(ceremony_addrs)
EOF2
    return 0
}

# ceremony_pass_opt: ssh-keygen passphrase handling. Real run: ssh-keygen prompts (no -N); test run: empty passphrase.
ceremony_new_dir() {
    [ -e "$1" ] && ceremony_die "$1 already exists; the ceremony never overwrites"
    ( umask 077 && mkdir -p "$1" ) || ceremony_die "cannot create $1"
}
