<#
.SYNOPSIS
  Builds Furl. Loads the Visual Studio environment, configures once, then builds incrementally.
.EXAMPLE
  .\build.ps1                      # release build of everything
  .\build.ps1 -Preset ui -Target FurlApp
#>
param(
    [string]$Preset = 'release',
    [string[]]$Target = @(),
    [int]$Jobs = 8
)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
if (-not $env:VSCMD_VER) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Visual Studio with the C++ tools was not found.' }
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"
    cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1 && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
}
$cmake = 'C:\Program Files\CMake\bin\cmake.exe'
if (-not (Test-Path $cmake)) { $cmake = 'cmake' }
if (-not (Test-Path "build\$Preset\build.ninja")) {
    $log = & $cmake --preset $Preset 2>&1
    if ($LASTEXITCODE) { $log | Out-Host; throw "configure failed ($LASTEXITCODE)" }
}
$buildArgs = @('--build', "build\$Preset", '-j', $Jobs)
if ($Target) { $buildArgs += @('--target') + $Target }
& $cmake @buildArgs
exit $LASTEXITCODE
