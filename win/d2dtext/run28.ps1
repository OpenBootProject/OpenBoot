param([string]$Tag = 'r1', [string]$Only = '', [string]$Umd = '')
$d = "C:\agx\probe\$Tag"
Remove-Item -Recurse -Force $d -EA 0; New-Item -ItemType Directory $d | Out-Null
$env:AGXUMD_LOGFILE = "$d\umd-{pid}.log"
$a = @('--outdir', $d); if ($Only) { $a += @('--only', $Only) }; if ($Umd) { $a += @('--umd', $Umd) }
$p = Start-Process -FilePath C:\agx\probe\d2dtext.exe -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardOutput "$d\out.txt" -RedirectStandardError "$d\err.txt"
"PID " + $p.Id
if (-not $p.WaitForExit(120000)) { "TIMEOUT: killing own pid " + $p.Id; Stop-Process -Id $p.Id -Force }
"EXIT " + $p.ExitCode
Get-Content "$d\out.txt"
