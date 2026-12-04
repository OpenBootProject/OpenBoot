#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Outer entry of the OpenBoot installer tarball. Everything runs inside ob_main, which is called on
# the last line: a truncated copy of this file parses to nothing or to a syntax error and runs nothing.
# @OB_MIN_MACOS@ is replaced by build.sh from python.lock.

ob_die() {
    echo "install.sh: $*" >&2
    exit 1
}

# ob_ver_ge A B: true when dotted version A >= B (numeric fields, missing fields are 0).
ob_ver_ge() {
    ob_a=$1
    ob_b=$2
    while [ -n "$ob_a" ] || [ -n "$ob_b" ]; do
        ob_x=${ob_a%%.*}
        ob_y=${ob_b%%.*}
        [ -n "$ob_x" ] || ob_x=0
        [ -n "$ob_y" ] || ob_y=0
        case $ob_x$ob_y in *[!0-9]*) return 1 ;; esac
        [ "$ob_x" -gt "$ob_y" ] && return 0
        [ "$ob_x" -lt "$ob_y" ] && return 1
        case $ob_a in *.*) ob_a=${ob_a#*.} ;; *) ob_a= ;; esac
        case $ob_b in *.*) ob_b=${ob_b#*.} ;; *) ob_b= ;; esac
    done
    return 0
}

ob_main() {
    [ "$(uname -s)" = Darwin ] || ob_die "this installer runs on macOS only"

    # Under Rosetta the arm64 slice is still what we want: re-run natively.
    if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ] && [ -z "${OB_REEXEC:-}" ]; then
        OB_REEXEC=1 exec arch -arm64 /bin/sh "$0" "$@"
    fi

    ob_here=$(cd "$(dirname "$0")" && pwd) || ob_die "cannot locate the installer directory"

    ob_min='@OB_MIN_MACOS@'
    # A source-tree copy still holds the placeholder (the check below matches its @...@ shape, not its name, because the tarball
    # build replaces that name everywhere in this file). There is no bundled runtime in a source tree and the system Python is
    # never used instead: its version differs (3.9 on macOS 27.3, no tomllib), so stop with a clear message.
    case $ob_min in
        @*@) ob_die "this is a source-tree copy, not a release tarball (the minimum macOS version was never filled in, and there is no bundled Python). Build the tarball with tools/obinstall/build.sh and run its install.sh" ;;
    esac
    ob_cur=$(sw_vers -productVersion) || ob_die "sw_vers failed"
    ob_ver_ge "$ob_cur" "$ob_min" || ob_die "macOS $ob_cur is too old (need $ob_min or newer)"

    cd "$ob_here" || ob_die "cannot enter $ob_here"
    [ -x python/bin/python3 ] || ob_die "bundled Python is missing"

    # Relocating the bundled Python changed its Mach-O load commands, which breaks the vendor
    # signatures; seal them again ad hoc (inside this unpacked copy only) before anything runs.
    ob_files=$(find python/bin python/lib -type f \( -name '*.so' -o -name '*.dylib' -o -name python3 \) 2>/dev/null)
    # shellcheck disable=SC2086
    codesign --force --sign - python/Python python/Resources/Python.app $ob_files >/dev/null 2>&1 ||
        echo "install.sh: warning: could not re-seal the bundled Python" >&2

    # Prompts read the terminal even when the script itself came through a pipe.
    case " $* " in
        *" --version-check "*) ;;
        *)
            (: </dev/tty) 2>/dev/null || ob_die "no terminal to read answers from"
            exec </dev/tty
            ;;
    esac

    exec caffeinate -dis python/bin/python3 -I -B src/main.py "$@"
}

ob_main "$@"
