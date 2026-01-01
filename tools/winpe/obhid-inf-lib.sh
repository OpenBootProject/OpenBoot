# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Sourced by tools/winpe/obhid-stick.sh and the host tests (check_kmdf.sh, check_obhid_pkg.sh, test_stick.sh).
# The Windows Setup image (boot.wim) has mshidkmdf.sys but no INF\MsHidKmdf.inf.
#
# inf_winpe_problems <inf>: generic, any package. One line per problem; no output = installable in WinPE as far as the INF
#   text shows: no Include/Needs of MsHidKmdf.inf, no CopyFiles of the inbox mshidkmdf.sys (also CopyFiles=@mshidkmdf.sys).
# obhid_inf_problems <inf>: inf_winpe_problems plus the obhid shape: no Include/Needs at all, mshidkmdf service added by the INF
#   (exactly one AddService with 0x2, inbox binary), obhid flag-0 service, LowerFilters (MULTI_SZ append) in the AddReg of the
#   .HW section, KmdfService=obhid.

# inf_body <inf>: the INF without comments and CRs
inf_body() { grep -v '^[[:space:]]*;' "$1" | tr -d '\r'; }

# inf_section <inf> <name>: lines of [name] (case-insensitive), comments stripped
inf_section() {
    inf_body "$1" | awk -v n="$(tr '[:upper:]' '[:lower:]' <<<"$2")" '
        /^[[:space:]]*\[/ { h=tolower($0); gsub(/[][[:space:]]/, "", h); on = (h == n); next }
        on { print }'
}

inf_winpe_problems() {
    local f=$1 body
    body=$(inf_body "$f")
    grep -Eiq '^[[:space:]]*(Include|Needs)[[:space:]]*=.*mshidkmdf' <<<"$body" &&
        echo "references MsHidKmdf.inf via Include/Needs: it does not exist in the Setup image (WinPE)"
    # a file list line naming mshidkmdf.sys (section of CopyFiles) or CopyFiles=@mshidkmdf.sys
    grep -Eiq '^[[:space:]]*(CopyFiles[[:space:]]*=.*)?@?mshidkmdf\.sys[[:space:]]*(,|$)' <<<"$body" &&
        echo "copies mshidkmdf.sys: it is inbox in both images, no CopyFiles"
    return 0
}

obhid_inf_problems() {
    local f=$1 body hw reg n ok
    inf_winpe_problems "$f"
    body=$(inf_body "$f")
    grep -Eiq '^[[:space:]]*(Include|Needs)[[:space:]]*=' <<<"$body" &&
        echo "has Include/Needs: the obhid INF must be self-contained"
    n=$(grep -Eic '^[[:space:]]*AddService[[:space:]]*=.*,[[:space:]]*0x0*2[[:space:]]*,' <<<"$body" || true)
    [ "$n" = 1 ] || echo "need exactly one AddService with the associated-service flag 0x2, found $n"
    grep -Eiq '^[[:space:]]*AddService[[:space:]]*=[[:space:]]*mshidkmdf[[:space:]]*,[[:space:]]*0x0*2[[:space:]]*,' <<<"$body" ||
        echo "no AddService=mshidkmdf,0x00000002 (associated service) in the INF"
    grep -Eiq '^[[:space:]]*ServiceBinary[[:space:]]*=[[:space:]]*%12%\\mshidkmdf\.sys' <<<"$body" ||
        echo "no ServiceBinary=%12%\\mshidkmdf.sys (inbox binary)"
    grep -Eiq '^[[:space:]]*AddService[[:space:]]*=[[:space:]]*obhid[[:space:]]*,[[:space:]]*,' <<<"$body" ||
        echo "no AddService=obhid with flag 0 (filter service)"
    # LowerFilters must be in an AddReg section named by a .HW install section (the device hardware key)
    ok=0
    for hw in $(grep -Eio '^\[[^]]*\.HW\]' <<<"$body" | tr -d '[]'); do
        for reg in $(inf_section "$f" "$hw" | grep -Ei '^[[:space:]]*AddReg[[:space:]]*=' | sed 's/^[^=]*=//' | tr ',' ' '); do
            inf_section "$f" "$reg" | grep -Eiq '^[[:space:]]*HKR,,"?LowerFilters"?,0x00010008,"?obhid"?' && ok=1
        done
    done
    [ "$ok" = 1 ] || echo "no LowerFilters=obhid (0x00010008) in an AddReg of the .HW section"
    grep -Eiq '^[[:space:]]*KmdfService[[:space:]]*=[[:space:]]*obhid' <<<"$body" || echo "no KmdfService=obhid"
    return 0
}
