#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# QEMU Windows Setup tripwire: boots a stock Windows 11 ARM64 Setup ISO against a synthetic GPT disk (4096-byte blocks) whose writes are
# logged by QEMU's blklogwrites driver, then reports every write that touched the GPT areas (LBA 0-5, last six LBAs) and diffs the
# partition table before and after. A host run, long (TCG emulation of AArch64): the whole Setup takes hours, so the VM is driven by a
# person or a script over VNC and ends when the guest powers off or --timeout expires.
#
# usage: run.sh --iso PATH [--sb on|off] [--work DIR] [--timeout SEC] [--mem MB] [--smp N] [--winre-attrs 0xN] [--tpm on|off]
#   --sb on    secure-boot firmware with the Microsoft keys enrolled (default); off: firmware without Secure Boot
#   --work     run directory (default: a fresh mktemp -d); disk-before.raw, disk.raw, writes.log, qemu.log, report.txt end up there
#   VNC is on a unix socket DIR/vnc.sock, the QEMU monitor on DIR/mon.sock, QMP on DIR/qmp.sock.
# exit: 0 no GPT-area write, 1 a GPT-area write or a GPT difference, 2 harness error (missing tool or file).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
iso= sb=on work= timeout_s=0 mem=8192 smp=4 attrs=0 tpm=on
while [ $# -gt 0 ]; do
    case $1 in
    --iso) iso=$2; shift 2 ;;
    --sb) sb=$2; shift 2 ;;
    --work) work=$2; shift 2 ;;
    --timeout) timeout_s=$2; shift 2 ;;
    --mem) mem=$2; shift 2 ;;
    --smp) smp=$2; shift 2 ;;
    --winre-attrs) attrs=$2; shift 2 ;;
    --tpm) tpm=$2; shift 2 ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
    esac
done
die() { echo "setup-tripwire: $*" >&2; exit 2; }
[ -n "$iso" ] && [ -f "$iso" ] || die "--iso PATH of a Windows 11 ARM64 Setup ISO is required"
case $sb in on|off) ;; *) die "--sb on|off" ;; esac
for t in qemu-system-aarch64 qemu-img python3; do command -v "$t" >/dev/null || die "$t not found"; done
[ "$tpm" = off ] || command -v swtpm >/dev/null || die "swtpm not found (or --tpm off)"
fw=${OB_AAVMF_DIR:-/usr/share/AAVMF}
if [ "$sb" = on ]; then code=$fw/AAVMF_CODE.secboot.fd vars=$fw/AAVMF_VARS.ms.fd; else code=$fw/AAVMF_CODE.no-secboot.fd vars=$fw/AAVMF_VARS.fd; fi
[ -f "$code" ] && [ -f "$vars" ] || die "edk2 firmware $code / $vars not found (OB_AAVMF_DIR)"
[ -n "$work" ] || work=$(mktemp -d)
mkdir -p "$work"
[ ! -e "$work/disk.raw" ] || die "$work already holds a run"

info=$(python3 -I "$here/mkdisk.py" "$work/disk.raw" --winre-attrs "$attrs")
nsze=$(echo "$info" | sed -n 's/^nsze=\([0-9]*\) .*/\1/p')
[ -n "$nsze" ] || die "mkdisk gave no geometry"
cp --reflink=auto "$work/disk.raw" "$work/disk-before.raw"
: > "$work/writes.log"   # blklogwrites needs the log file to exist
cp "$vars" "$work/vars.fd"
chmod u+w "$work/vars.fd"
truncate -s 64M "$work/vars.fd"
cp "$code" "$work/code.fd"
truncate -s 64M "$work/code.fd"

tpmargs=()
if [ "$tpm" = on ]; then
    mkdir -p "$work/tpm"
    swtpm socket --daemon --tpm2 --tpmstate dir="$work/tpm" --ctrl type=unixio,path="$work/tpm/sock" \
        --pid file="$work/tpm/pid" --flags not-need-init,startup-clear --log file="$work/tpm/log"
    trap 'kill "$(cat "$work/tpm/pid" 2>/dev/null)" 2>/dev/null || true' EXIT
    tpmargs=(-chardev socket,id=chrtpm,path="$work/tpm/sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-tis-device,tpmdev=tpm0)
fi

echo "setup-tripwire: work=$work nsze=$nsze sb=$sb tpm=$tpm; VNC unix:$work/vnc.sock"
pre=()
[ "$timeout_s" = 0 ] || pre=(timeout "$timeout_s")
rc=0
"${pre[@]}" qemu-system-aarch64 -M virt,gic-version=3 -cpu max -smp "$smp" -m "$mem" \
    -drive if=pflash,format=raw,unit=0,file="$work/code.fd",readonly=on \
    -drive if=pflash,format=raw,unit=1,file="$work/vars.fd" \
    -blockdev driver=blklogwrites,node-name=disk,file.driver=file,file.filename="$work/disk.raw",log.driver=file,log.filename="$work/writes.log",log-sector-size=4096 \
    -device nvme,serial=tripwire0,drive=disk,logical_block_size=4096,physical_block_size=4096,bootindex=2 \
    -blockdev driver=file,node-name=isofile,filename="$iso",read-only=on \
    -blockdev driver=raw,node-name=isodev,file=isofile,read-only=on \
    -device qemu-xhci -device usb-kbd -device usb-tablet \
    -device usb-storage,drive=isodev,bootindex=1,removable=on \
    -device ramfb \
    "${tpmargs[@]}" \
    -display none -vnc unix:"$work/vnc.sock" -monitor unix:"$work/mon.sock",server,nowait -qmp unix:"$work/qmp.sock",server,nowait \
    -serial file:"$work/serial.log" >"$work/qemu.log" 2>&1 || rc=$?
echo "setup-tripwire: qemu exited $rc" | tee "$work/report.txt"

res=0
python3 -I "$here/gptwatch.py" report --log "$work/writes.log" --nsze "$nsze" --before "$work/disk-before.raw" | tee -a "$work/report.txt" || res=1
python3 -I "$here/gptwatch.py" diff "$work/disk-before.raw" "$work/disk.raw" | tee -a "$work/report.txt" || res=1
python3 -I "$here/gptwatch.py" gpt "$work/disk.raw" | tee -a "$work/report.txt" || true
exit $res
