# run_winetests.ps1 : run Wine's d3d11 conformance tests (d3d11_test.exe) one test per process, on the hardware adapter or on WARP.
#   .\run_winetests.ps1 [-Exe <dir of script>\d3d11_test.exe] [-Only test_blend,test_texture] [-Warp] [-TimeoutSec 60] [-Tag r1] [-OutDir <dir of script>\out]
# Output: <OutDir>\<Tag>\<hw|warp>\<test>.out / .err / <test>-umd-<pid>.log and results.csv. Kills only its own child pid. Creates no scheduled tasks.
param([string]$Exe = (Join-Path $PSScriptRoot 'd3d11_test.exe'), [string[]]$Only = @(), [switch]$Warp,
      [int]$TimeoutSec = 60, [string]$Tag = 'r1', [string]$OutDir = (Join-Path $PSScriptRoot 'out'))
$ErrorActionPreference = 'Stop'
$mode = if ($Warp) { 'warp' } else { 'hw' }
$d = Join-Path (Join-Path $OutDir $Tag) $mode
Remove-Item -Recurse -Force $d -EA 0; New-Item -ItemType Directory -Force $d | Out-Null

# the test list comes from the exe itself (lines "TEST <name>"); --list creates no device
$names = @(& $Exe d3d11 --list | ForEach-Object { if ($_ -match '^TEST (\S+)') { $Matches[1] } })
if ($Only.Count) { $want = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ }); $names = @($names | Where-Object { $want -contains $_ }) }
if (-not $names.Count) { throw 'no tests selected' }

function Parse-Output([string]$text) {
    $r = [ordered]@{ run = 0; todo = 0; flaky = 0; fail = 0; skip = 0; summary = $false; exc = $false; adapter = ''; warp = ''; removed = $false }
    # "<pid>:<test>:<time> N tests executed (T marked as todo, F as flaky, X failures), S skipped."
    if ($text -match '(\d+) tests executed \((\d+) marked as todo, (\d+) as flaky, (\d+) failures?\), (\d+) skipped') {
        $r.run = [int]$Matches[1]; $r.todo = [int]$Matches[2]; $r.flaky = [int]$Matches[3]; $r.fail = [int]$Matches[4]; $r.skip = [int]$Matches[5]; $r.summary = $true
    }
    if ($text -match 'unhandled exception') { $r.exc = $true }
    if ($text -match 'WINETESTS-ADAPTER: none') { $r.adapter = 'none'; $r.warp = '1' }
    elseif ($text -match 'WINETESTS-ADAPTER: (.*?) vid=(\w+) did=(\w+) warp=(\d)') { $r.adapter = $Matches[1]; $r.warp = $Matches[4] }
    if ($text -match '(?i)887a0005|887a0006|887a0007|DEVICE_REMOVED|DEVICE_HUNG|DEVICE_RESET') { $r.removed = $true }
    if (-not $r.summary) { $r.fail = ([regex]::Matches($text, 'Test failed:')).Count }
    return $r
}

$rows = @()
foreach ($t in $names) {
    $out = Join-Path $d "$t.out"; $err = Join-Path $d "$t.err"
    $env:AGXUMD_LOGFILE = Join-Path $d "$t-umd-{pid}.log"
    $a = @('d3d11', '--single', '--strict', '--only', $t); if ($Warp) { $a += '--warp' }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process -FilePath $Exe -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
    $timeout = $false
    if (-not $p.WaitForExit($TimeoutSec * 1000)) { $timeout = $true; Stop-Process -Id $p.Id -Force -EA 0; $p.WaitForExit(5000) | Out-Null }
    $sw.Stop()
    $text = ''; foreach ($f in @($out, $err)) { if (Test-Path $f) { $text += (Get-Content -Raw $f -EA 0) + "`n" } }
    $r = Parse-Output $text
    $crashed = $timeout -or $r.exc -or (-not $r.summary)
    $adapterOk = if ($Warp) { $r.warp -eq '1' } else { $r.warp -eq '0' }
    $verdict = if ($crashed) { 'CRASH' } elseif ($r.fail -gt 0) { 'FAIL' } elseif ($r.run -eq 0 -and $r.skip -gt 0) { 'SKIP' } else { 'PASS' }
    if (-not $Warp -and -not $adapterOk) { $verdict = "$verdict/NOT-OUR-ADAPTER" }
    $rows += [pscustomobject]@{ test = $t; mode = $mode; verdict = $verdict; run = $r.run; fail = $r.fail; todo = $r.todo; skip = $r.skip
        crashed = $(if ($crashed) { 'yes' } else { 'no' }); timeout = $(if ($timeout) { 'yes' } else { 'no' })
        removed = $(if ($r.removed) { 'yes' } else { 'no' }); adapter = $r.adapter; sec = [math]::Round($sw.Elapsed.TotalSeconds, 1) }
    '{0,-7} {1,-48} run={2} fail={3} todo={4} skip={5} {6}s' -f $verdict, $t, $r.run, $r.fail, $r.todo, $r.skip, [math]::Round($sw.Elapsed.TotalSeconds, 1)
}
Remove-Item Env:\AGXUMD_LOGFILE -EA 0
$rows | Export-Csv -NoTypeInformation -Encoding ASCII (Join-Path $d 'results.csv')
''
$rows | Format-Table test, verdict, run, fail, todo, skip, crashed, removed, adapter, sec -AutoSize | Out-String -Width 200
'TOTAL {0} tests: pass={1} fail={2} skip={3} crash={4} removed={5} ({6}); csv {7}' -f $rows.Count,
    @($rows | ? { $_.verdict -eq 'PASS' }).Count, @($rows | ? { $_.verdict -like 'FAIL*' }).Count, @($rows | ? { $_.verdict -like 'SKIP*' }).Count,
    @($rows | ? { $_.crashed -eq 'yes' }).Count, @($rows | ? { $_.removed -eq 'yes' }).Count, $mode, (Join-Path $d 'results.csv')
