# Builds Furl and puts what people get into dist\: the folder Furl-<version>, the same as Furl-<version>.zip, and the installer
# Furl-Setup.exe (that needs Inno Setup 6). Run from PowerShell 7. release.ps1 calls this, signs the result and publishes it.
#
#   .\build.ps1                 everything
#   .\build.ps1 -ProgramsOnly   only target\release\FurlApp.exe and furl.exe
#
# The version stands in Cargo.toml, under [workspace.package].
param([switch]$ProgramsOnly)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$dist = Join-Path $root 'dist'

function Run {
    & $args[0] @($args | Select-Object -Skip 1)
    if ($LASTEXITCODE -ne 0) { throw "$($args -join ' ') failed" }
}

if ((Get-Content (Join-Path $root 'Cargo.toml') -Raw) -notmatch '(?m)^version = "(\d+\.\d+\.\d+)"') { throw 'No version in Cargo.toml.' }
$version = $matches[1]

# Cargo reads .cargo\config.toml (static C runtime, AVX2) and rust-toolchain.toml from the current folder. Only these two
# packages: the tests switch on things in the engine that the programs must not have.
# Messages about mistakes name the source file that they come from. Where that lies on this PC, with the name of its user, is
# nobody's business.
$hide = "target.x86_64-pc-windows-msvc.rustflags=['--remap-path-prefix=$HOME=~', '--remap-path-prefix=$root=.']"
Push-Location $root
try { Run cargo build --release --locked --config $hide -p furl-app -p furl-cli } finally { Pop-Location }
$programs = 'FurlApp.exe', 'furl.exe' | ForEach-Object { Join-Path $root "target\release\$_" }
foreach ($program in $programs) {
    $text = [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($program))
    # They must start on a clean Windows, where there is no runtime of Visual C++.
    if ($text -match '(?i)vcruntime\d+\.dll|api-ms-win-crt-') {
        throw "$program links the C runtime dynamically; .cargo\config.toml was not applied."
    }
    if ($text.Contains($HOME) -or $text.Contains($root)) { throw "$program contains paths of this PC." }
    if ((Get-Item $program).VersionInfo.ProductVersion -notlike "$version*") { throw "$program has another version than $version." }
}
if ($ProgramsOnly) { return }

$name = "Furl-$version"
$folder, $archive, $setup = "$dist\$name", "$dist\$name.zip", "$dist\Furl-Setup.exe"
foreach ($old in $folder, $archive, $setup) { if (Test-Path $old) { Remove-Item $old -Recurse } }
New-Item -ItemType Directory $folder | Out-Null
Copy-Item $programs $folder
Copy-Item "$root\third_party\7-Zip\7z.dll" $folder
Copy-Item "$root\third_party\7-Zip\License.txt" "$folder\7-Zip License.txt"
Copy-Item "$root\LICENSE" "$folder\License.txt"
Copy-Item "$root\THIRD-PARTY-NOTICES.md" "$folder\Third-party notices.txt"
$readme = @"
Furl $version

FurlApp.exe   the app. Drop files on it to furl them, or an archive to unfurl it.
furl.exe      the same for the command line; start it without anything for a list of commands.
7z.dll        opens RAR, 7z and others. Keep it in the same folder as the programs.

Needs Windows 10 or 11 and a processor with AVX2 (Intel since 2013, AMD since 2015). There is nothing to install.
Furl is free software under the MIT License: https://github.com/rockenrooster/Furl

7z.dll is the library of 7-Zip by Igor Pavlov (https://www.7-zip.org, where its source code is, too). 7-Zip is licensed
under the GNU LGPL, some parts under BSD licenses, and its code for RAR may not be used to make a program that creates RAR
archives. See "7-Zip License.txt".
"@
[IO.File]::WriteAllText("$folder\Read me.txt", ($readme -replace "`r?`n", "`r`n") + "`r`n")
[IO.Compression.ZipFile]::CreateFromDirectory($folder, $archive, [IO.Compression.CompressionLevel]::SmallestSize, $true)

$iscc = Get-ChildItem "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe" -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($iscc) {
    Run $iscc.FullName /Q "/DAppVersion=$version" "/DSourceDir=$folder" "/DOutputDir=$dist" "$root\installer\Furl.iss"
} else {
    Write-Warning 'Inno Setup 6 is not there, so there is no installer.'
}
Get-Item $archive, $setup -ErrorAction SilentlyContinue | ForEach-Object { '{0,12:N0}  {1}' -f $_.Length, $_.Name }
Get-ChildItem $folder | ForEach-Object { '{0,12:N0}    {1}' -f $_.Length, $_.Name }
