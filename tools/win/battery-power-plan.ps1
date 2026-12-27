# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
<#
.SYNOPSIS
  Run on the laptop (as administrator) BEFORE the first boot of a firmware that gives Windows a battery.
.DESCRIPTION
  In the active power plan: every "on battery" value becomes equal to "plugged in"; the critical and low battery actions and the lid close action
  become "do nothing" (both sources). Every setting it changes is printed with its old values and written to a file, and -Restore puts them back.
  Nothing is hidden or unhidden. Only the plan that is active now is changed.
.EXAMPLE
  battery-power-plan.ps1
  battery-power-plan.ps1 -Restore .\power-plan-old-<time>.json
#>
[CmdletBinding()]
param([string]$Restore)

$ErrorActionPreference = 'Stop'

function Invoke-Powercfg {
    $out = & powercfg.exe @args
    if ($LASTEXITCODE -ne 0) { throw "powercfg $args failed ($LASTEXITCODE)" }
    $out
}

if ($Restore) {
    $saved = Get-Content -Raw -LiteralPath $Restore | ConvertFrom-Json
    foreach ($s in $saved.settings) {
        Invoke-Powercfg /setacvalueindex $saved.scheme $s.sub $s.setting $s.ac | Out-Null
        Invoke-Powercfg /setdcvalueindex $saved.scheme $s.sub $s.setting $s.dc | Out-Null
    }
    Invoke-Powercfg /setactive $saved.scheme | Out-Null
    "restored $($saved.settings.Count) settings of plan $($saved.scheme)"
    return
}

$guid = '[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}'
$scheme = [regex]::Match((Invoke-Powercfg /getactivescheme), $guid).Value
if (-not $scheme) { throw 'no active power plan found' }

# The forced values, by powercfg alias: 0 is "do nothing".
$forced = @{}
foreach ($f in @(@('SUB_BATTERY', 'BATACTIONCRIT'), @('SUB_BATTERY', 'BATACTIONLOW'), @('SUB_BUTTONS', 'LIDACTION'))) {
    $forced[$f[1]] = $f[0]
}

# Every setting of the plan, hidden ones too (/qh). The text is localised, so only GUIDs and the hex values are read: the last two
# hex numbers of a setting's block are its current AC and DC values.
function Get-Settings {
    $text = (Invoke-Powercfg /qh $scheme) -join "`n"
    $sub = $null
    $setting = $null
    $hex = @()
    $list = @()
    foreach ($line in ($text -split "`n")) {
        $m = [regex]::Match($line, $guid)
        if ($m.Success) {
            if ($setting -and $hex.Count -ge 2) { $list += [pscustomobject]@{ sub = $sub; setting = $setting; ac = $hex[-2]; dc = $hex[-1] } }
            $setting = $null
            $hex = @()
            $indent = $line.Length - $line.TrimStart().Length
            if ($indent -ge 4) { $setting = $m.Value } elseif ($indent -ge 2) { $sub = $m.Value }
            continue
        }
        # a possible value of a setting is listed without "0x"; current, minimum, maximum and increment have it
        $v = [regex]::Match($line, ':\s*(0x[0-9a-fA-F]{8})\s*$')
        if ($v.Success) { $hex += [Convert]::ToUInt32($v.Groups[1].Value, 16) }
    }
    if ($setting -and $hex.Count -ge 2) { $list += [pscustomobject]@{ sub = $sub; setting = $setting; ac = $hex[-2]; dc = $hex[-1] } }
    $list
}

# The three forced settings by alias, so they are saved even when the list above does not carry them under a GUID we could match.
function Get-One([string]$sub, [string]$setting) {
    $hex = @()
    foreach ($line in (Invoke-Powercfg /qh $scheme $sub $setting)) {
        $v = [regex]::Match($line, ':\s*(0x[0-9a-fA-F]{8})\s*$')
        if ($v.Success) { $hex += [Convert]::ToUInt32($v.Groups[1].Value, 16) }
    }
    if ($hex.Count -lt 2) { throw "cannot read $sub $setting" }
    [pscustomobject]@{ sub = $sub; setting = $setting; ac = $hex[-2]; dc = $hex[-1] }
}

$old = @(Get-Settings)
if ($old.Count -eq 0) { throw 'no settings read from powercfg /qh: nothing changed' }
$oldForced = @($forced.GetEnumerator() | ForEach-Object { Get-One $_.Value $_.Key })

# The old values go to the file and the screen before anything changes. The forced entries come last, so -Restore ends with them.
$file = Join-Path (Get-Location) ("power-plan-old-{0:yyyyMMdd-HHmmss}.json" -f (Get-Date))
[pscustomobject]@{ scheme = $scheme; settings = @($old) + @($oldForced) } | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $file -Encoding ascii
"plan $scheme, old values saved to $file"
'old values of the critical battery, low battery and lid close actions:'
$oldForced | ForEach-Object { '  {0} {1}: plugged in {2}, on battery {3}' -f $_.sub, $_.setting, $_.ac, $_.dc }
'old values that differ between plugged in and on battery:'
$old | Where-Object { $_.ac -ne $_.dc } | ForEach-Object { '  {0} {1}: plugged in {2}, on battery {3}' -f $_.sub, $_.setting, $_.ac, $_.dc }

$failed = 0
foreach ($s in ($old | Where-Object { $_.ac -ne $_.dc })) {
    try { Invoke-Powercfg /setdcvalueindex $scheme $s.sub $s.setting $s.ac | Out-Null }
    catch { $failed++; Write-Warning "on battery value of $($s.sub) $($s.setting) not set: $_" }
}
foreach ($f in $forced.GetEnumerator()) {
    Invoke-Powercfg /setacvalueindex $scheme $f.Value $f.Key 0 | Out-Null
    Invoke-Powercfg /setdcvalueindex $scheme $f.Value $f.Key 0 | Out-Null
}
Invoke-Powercfg /setactive $scheme | Out-Null

foreach ($f in $forced.GetEnumerator()) {
    $now = Get-One $f.Value $f.Key
    if ($now.ac -ne 0 -or $now.dc -ne 0) { throw "$($f.Key) is $($now.ac)/$($now.dc), not 'do nothing'" }
}
"done ($failed settings could not be set). To undo: $($MyInvocation.MyCommand.Name) -Restore `"$file`""
