# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
<#
.SYNOPSIS
  Compares Windows' battery classes with the EL2 telemetry page. Run on the laptop; read-only.
.DESCRIPTION
  A Windows program cannot read the page itself, so take the EL2 line at the same moment on the debug host (monitor command `power`, e.g.
  python3 -m oblink ctl send-monitor cmd=power) and pass it in -Power. Without -Power only the Windows side is printed.
  Exit code: 0 all compared values agree, 1 a value differs, 2 nothing to compare (no battery in Windows, or no live page line).
.EXAMPLE
  battery-check.ps1 -Power 'power: page=live age=12ms mains=1 charging=0 batt=88% batt_i=0mA batt_v=12895mV ...'
#>
[CmdletBinding()]
param([string]$Power)

$ErrorActionPreference = 'Stop'
$UNKNOWN = [uint32]::MaxValue

function Get-Wmi([string]$class, [string]$ns = 'root\wmi') {
    try { Get-CimInstance -Namespace $ns -ClassName $class | Select-Object -First 1 } catch { $null }
}

$win32 = Get-Wmi Win32_Battery 'root\cimv2'
$status = Get-Wmi BatteryStatus
$full = Get-Wmi BatteryFullChargedCapacity
$static = Get-Wmi BatteryStaticData
$cycles = Get-Wmi BatteryCycleCount

if (-not $win32 -and -not $status) { 'no battery in Windows'; exit 2 }

"Win32_Battery: charge=$($win32.EstimatedChargeRemaining)% status=$($win32.BatteryStatus) voltage=$($win32.DesignVoltage)"
"BatteryStatus: online=$($status.PowerOnline) charging=$($status.Charging) discharging=$($status.Discharging) remaining=$($status.RemainingCapacity) voltage=$($status.Voltage) chargerate=$($status.ChargeRate) dischargerate=$($status.DischargeRate)"
"BatteryFullChargedCapacity: $($full.FullChargedCapacity)   BatteryStaticData: design=$($static.DesignedCapacity)   BatteryCycleCount: $($cycles.CycleCount)"
'note: capacities and rates are mWh and mW: the firmware scales the page''s mAh and mA by a nominal 11540 mV. Capacities of 100 mean the page had no full capacity.'

if (-not $Power) { exit 2 }
if ($Power -notmatch 'page=live') { 'the page line is not live'; exit 2 }

function Field([string]$name) {
    if ($Power -match "\b$name=(-?\d+)") { [long]$Matches[1] } else { $null }
}

$script:bad = 0
$script:compared = 0
function Compare-One([string]$what, $page, $windows, [long]$slack = 0) {
    if ($null -eq $page) { "  ${what}: page unknown, Windows $windows (not compared)"; return }
    $script:compared++
    $ok = $null -ne $windows -and [math]::Abs([long]$windows - [long]$page) -le $slack
    if (-not $ok) { $script:bad++ }
    '  {0}: page {1}, Windows {2} {3}' -f $what, $page, $windows, $(if ($ok) { 'ok' } else { 'DIFFERS' })
}

$mains = Field 'mains'
$charging = Field 'charging'
$ma = Field 'batt_i'
Compare-One 'external power' $mains $(if ($status) { [int]$status.PowerOnline })
Compare-One 'charging' $charging $(if ($status) { [int]$status.Charging })
if ($null -ne $charging -and $null -ne $mains) {
    $dis = [int]($charging -eq 0 -and ($mains -eq 0 -or ($null -ne $ma -and $ma -lt 0)))
    Compare-One 'discharging' $dis $(if ($status) { [int]$status.Discharging })
}
Compare-One 'percent' (Field 'batt') $win32.EstimatedChargeRemaining 1
# The lid has no WMI class: the raw SMC byte is printed, and the reader notes whether the lid is open or closed right now (1 = closed is assumed).
$lid = Field 'lid'
"  lid: page raw value $(if ($null -eq $lid) { 'unknown or not in this EL2' } else { $lid })"
Compare-One 'voltage mV' (Field 'batt_v') $status.Voltage 100
if ($status.RemainingCapacity -eq $UNKNOWN) { '  note: Windows says the remaining capacity is unknown' }

if ($script:compared -eq 0) { exit 2 }
if ($script:bad) { "$($script:bad) of $($script:compared) differ"; exit 1 }
"all $($script:compared) compared values agree"
exit 0
