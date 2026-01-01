# Test-sign files with the PFX, no certificate store: the key is loaded ephemeral (signtool /f finds no private key for this PFX
# in an ssh session; Set-AuthenticodeSignature with an ephemeral key works). usage: obhid-sign.ps1 <pfx> <password> <file>...
param([string]$Pfx, [string]$Password, [Parameter(ValueFromRemainingArguments = $true)][string[]]$Files)
$flags = [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet
$cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($Pfx, $Password, $flags)
$rc = 0
foreach ($f in $Files) {
    $r = Set-AuthenticodeSignature -FilePath $f -Certificate $cert -HashAlgorithm SHA256 -IncludeChain signer
    $signed = $null -ne $r.SignerCertificate
    "sign $f : signer=" + $(if ($signed) { $r.SignerCertificate.Subject } else { "none" }) + " status=" + $r.Status + " (" + $r.StatusMessage + ")"
    if (-not $signed) { $rc = 1 }
}
exit $rc
