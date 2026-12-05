# Self-signed code-signing test certificate for agxkmd, built in memory (no certificate store, no CNG key container:
# New-SelfSignedCertificate and makecert fail with NTE_PERM in an ssh logon session). Writes agxkmd-test.pfx and agxkmd-test.cer.
param([string]$Pfx = 'agxkmd-test.pfx', [string]$Cer = 'agxkmd-test.cer', [string]$Pass = 'agxkmd')
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Security
$rsa = [System.Security.Cryptography.RSA]::Create(3072)
$hash = [System.Security.Cryptography.HashAlgorithmName]::SHA256
$req = New-Object System.Security.Cryptography.X509Certificates.CertificateRequest('CN=agxkmd-test', $rsa, $hash, [System.Security.Cryptography.RSASignaturePadding]::Pkcs1)
$req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509BasicConstraintsExtension($false, $false, 0, $true)))
$req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509KeyUsageExtension([System.Security.Cryptography.X509Certificates.X509KeyUsageFlags]::DigitalSignature, $true)))
$eku = New-Object System.Security.Cryptography.OidCollection
[void]$eku.Add((New-Object System.Security.Cryptography.Oid('1.3.6.1.5.5.7.3.3')))
$req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension($eku, $true)))
$cert = $req.CreateSelfSigned([DateTimeOffset]::UtcNow.AddDays(-1), [DateTimeOffset]::UtcNow.AddYears(5))
[IO.File]::WriteAllBytes($Pfx, $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx, $Pass))
[IO.File]::WriteAllBytes($Cer, $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
