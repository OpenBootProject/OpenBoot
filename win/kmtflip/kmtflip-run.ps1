# kmtflip-run.ps1: run C:\agx\kmtflip.exe in the console session (scheduled task /it), output to C:\agx\kmtflip.out, then C:\agx\kmtflip.done.
#   kmtflip arguments: the first line of C:\agx\kmtflip.args when it exists, else '--seconds 10'
#   -Etw   DxgKrnl 0xFFFF level 5 around the run, tracerpt to C:\agx\etw140\dxgk.csv
param([switch]$Etw)
$KArgs = '--seconds 10'
if (Test-Path C:\agx\kmtflip.args) { $KArgs = (Get-Content C:\agx\kmtflip.args -TotalCount 1).Trim() }
$out = 'C:\agx\kmtflip.out'
Remove-Item $out, 'C:\agx\kmtflip.done' -EA 0
$D = 'C:\agx\etw140'
if ($Etw) {
    Remove-Item $D -Recurse -Force -EA 0; New-Item -ItemType Directory -Force $D | Out-Null
    logman stop fk_dxgk140 -ets 2>&1 | Out-Null
    logman create trace fk_dxgk140 -ets -o "$D\dxgk.etl" -p "Microsoft-Windows-DxgKrnl" 0xFFFF 5 -nb 128 256 -bs 1024 2>&1 | Out-File -Append -Encoding ascii $out
}
("{0:o} start: kmtflip {1}" -f [DateTime]::UtcNow, $KArgs) | Out-File -Append -Encoding ascii $out
$p = Start-Process -FilePath C:\agx\kmtflip.exe -ArgumentList $KArgs -NoNewWindow -PassThru -RedirectStandardOutput C:\agx\kmtflip.stdout -RedirectStandardError C:\agx\kmtflip.stderr
("kmtflip pid {0}" -f $p.Id) | Out-File -Append -Encoding ascii $out
if (-not $p.WaitForExit(120000)) { "kmtflip did not exit in 120 s: killing pid $($p.Id)" | Out-File -Append -Encoding ascii $out; Stop-Process -Id $p.Id -Force -EA 0 }
Get-Content C:\agx\kmtflip.stdout, C:\agx\kmtflip.stderr -EA 0 | Out-File -Append -Encoding ascii $out
("{0:o} exit code {1}" -f [DateTime]::UtcNow, $p.ExitCode) | Out-File -Append -Encoding ascii $out
if ($Etw) {
    logman stop fk_dxgk140 -ets 2>&1 | Out-File -Append -Encoding ascii $out
    tracerpt "$D\dxgk.etl" -o "$D\dxgk.csv" -of CSV -y 2>&1 | Select-Object -Last 3 | Out-File -Append -Encoding ascii $out
}
'done' | Out-File -Encoding ascii C:\agx\kmtflip.done
