# Test-sign files with agxkmd-test.pfx. The key is loaded in memory (EphemeralKeySet) because signtool /f and certutil -importPFX
# fail with NTE_PERM in an ssh logon session (the key must be persisted). The chain ends in an untrusted self-signed root: Status
# UnknownError "not trusted" is the expected result; the check is that a signature by the test certificate is present.
param([string]$Pfx, [string]$Pass, [Parameter(ValueFromRemainingArguments)][string[]]$Files)
$ErrorActionPreference = 'Stop'
$c = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2((Resolve-Path $Pfx).Path, $Pass, [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet)
foreach ($f in $Files) {
    $r = Set-AuthenticodeSignature -FilePath $f -Certificate $c -HashAlgorithm SHA256
    if (-not $r.SignerCertificate -or $r.SignerCertificate.Thumbprint -ne $c.Thumbprint) { Write-Error "sign failed: $f ($($r.Status): $($r.StatusMessage))"; exit 1 }
    "signed $f thumbprint=$($c.Thumbprint) status=$($r.Status)"
}
