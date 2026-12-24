<#
.SYNOPSIS
    Makes the key that signs Furl's releases, once. Never again after a release: installed copies trust only the key they were
    built with, so a new one would cut them off from every later update.

.DESCRIPTION
    Writes keys\update-signing-private.pem (RSA 3072, PKCS#8; git ignores the folder) and puts the public half into
    crates\furl-app\src\update\key.rs. Keep a copy of the private key off this PC.
#>
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$private = Join-Path $root 'keys\update-signing-private.pem'
$source = Join-Path $root 'crates\furl-app\src\update\key.rs'

if (Test-Path $private) {
    Write-Host "There is a key already ($private). It is never replaced." -ForegroundColor Yellow
    return
}
$text = Get-Content $source -Raw
if ($text -notmatch 'REPLACED-BY-NEW-SIGNING-KEY') {
    throw 'crates\furl-app\src\update\key.rs trusts a key already, but keys\update-signing-private.pem is missing. Restore it from its copy.'
}
New-Item -ItemType Directory -Force (Split-Path $private) | Out-Null
$rsa = [Security.Cryptography.RSA]::Create(3072)
try {
    [IO.File]::WriteAllText($private, $rsa.ExportPkcs8PrivateKeyPem() + "`n", [Text.UTF8Encoding]::new($false))
    $public = $rsa.ExportSubjectPublicKeyInfoPem().Trim() -replace "`r`n", "`n"
} finally { $rsa.Dispose() }
[IO.File]::WriteAllText($source, $text.Replace('REPLACED-BY-NEW-SIGNING-KEY', $public), [Text.UTF8Encoding]::new($false))
Write-Host "Made $private and put its public half into crates\furl-app\src\update\key.rs. Keep a copy of it off this PC." -ForegroundColor Green
