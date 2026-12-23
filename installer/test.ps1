<#
.SYNOPSIS
    Tries the installer on this PC: installs Furl for the current user, looks at the result, and takes it away again.

.DESCRIPTION
    Refuses to run where Furl is installed. Its window opens and closes a few times.

    .\installer\test.ps1                                   what the installer does to PATH, on a pretend registry key, and to
                                                           the right-click menu
    .\installer\test.ps1 -Only 'very long'                 one case of these; 'menu' is the last one
    .\installer\test.ps1 -Update old\Furl-Setup.exe        installs an older version and lets it update itself from GitHub, by
                                                           pressing its buttons

    For an older version: set kVersion in a copy of the project and run tools\ship.py there. Neither the setup file nor TEMP may lie
    behind a link or junction; Setup does not trust those.
#>
param([string]$Only, [string]$Update)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$app = Join-Path $env:LOCALAPPDATA 'Programs\Furl'
$entry = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}_is1'
if ((Test-Path $app) -or (Test-Path $entry)) { throw 'Furl is installed here. This would replace and then remove it.' }
$version = [regex]::Match((Get-Content (Join-Path $root 'include\furl\furl.hpp') -Raw), 'kVersion = L"([\d.]+)"').Groups[1].Value

function Wait-Until([int]$seconds, [scriptblock]$test) {
    for ($w = [Diagnostics.Stopwatch]::StartNew(); $w.Elapsed.TotalSeconds -lt $seconds; Start-Sleep -Milliseconds 100) {
        $x = & $test
        if ($x) { return $x }
    }
}
function Start-Setup([string]$file, [string[]]$more = @()) {
    $p = Start-Process $file -ArgumentList (@('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART') + $more) -PassThru
    $p.WaitForExit()
    if ($p.ExitCode) { throw "$file ended with $($p.ExitCode)" }
}
function Get-App { Get-Process FurlApp -ErrorAction SilentlyContinue | Where-Object Path -like "$app\*" }
function Uninstall-Furl {
    Get-App | Stop-Process
    Start-Setup (Join-Path $app 'unins000.exe')
    # its second process goes on after the first one has ended, even after the folder is gone
    [void](Wait-Until 20 { !(Test-Path $app) -and !(Get-Process _unins*, _iu* -ErrorAction SilentlyContinue) })
    if ((Test-Path $app) -or (Test-Path $entry)) { throw 'The uninstaller has left something behind.' }
}

if (!$Update) {
    $key = 'HKCU:\Software\FurlPathTest'
    function Read-Path {
        $k = Get-Item $key
        if ($k.GetValueNames() -contains 'Path') { [string]$k.GetValue('Path', $null, 'DoNotExpandEnvironmentNames') } else { '' }
    }
    $iscc = Get-ChildItem "$env:LOCALAPPDATA\Programs\Inno Setup *\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup *\ISCC.exe" -ErrorAction SilentlyContinue |
        Select-Object -Last 1
    $work = Join-Path ([IO.Path]::GetTempPath()) "furl-setup-test-$PID"
    & $iscc.FullName /Q "/DAppVersion=$version" '/DEnvironmentKey=Software\FurlPathTest' "/DSourceDir=$root\dist\Furl-$version" "/DOutputDir=$work" (Join-Path $PSScriptRoot 'Furl.iss')
    if ($LASTEXITCODE) { throw 'Furl.iss does not compile. Has tools\ship.py been run?' }
    $cases = [ordered]@{
        'nothing there'      = $null
        'empty'              = ''
        'one'                = 'C:\Tools'
        'ends with ;'        = 'C:\Tools;'
        'variables'          = '%USERPROFILE%\bin;%LOCALAPPDATA%\Microsoft\WindowsApps;'
        'empty parts'        = 'C:\A;;C:\B;'
        'quotes and unicode' = "`"C:\With; semicolon`";D:\$([char]0x8CC7)$([char]0x6599)\bin;C:\$([char]0xDC)ml"
        'very long'          = (1..200 | ForEach-Object { "C:\Some Folder $_\bin" }) -join ';'
    }
    $bad = 0
    try {
        foreach ($name in $cases.Keys | Where-Object { !$Only -or $_ -eq $Only }) {
            if (Test-Path $key) { Remove-Item $key }
            New-Item $key | Out-Null
            if ($null -ne $cases[$name]) { New-ItemProperty $key Path -Value $cases[$name] -PropertyType ExpandString | Out-Null }
            $before = Read-Path
            Start-Setup "$work\Furl-Setup.exe" '/TASKS="path"'
            $with = Read-Path
            Start-Setup "$work\Furl-Setup.exe" '/TASKS="path"'  # it must not be there twice
            $again = Read-Path
            Start-Setup "$work\Furl-Setup.exe"  # an update
            $updated = Read-Path
            Uninstall-Furl
            [void](Wait-Until 5 { (Read-Path) -cne $with })
            $after = Read-Path
            $semicolon = if ($before -and !$before.EndsWith(';')) { ';' } else { '' }
            # a semicolon at the end may stay
            $good = $with -ceq "$before$semicolon$app" -and $again -ceq $with -and $updated -ceq $with -and ($after -ceq $before -or $after -ceq "$before;")
            if (!$good) { $bad++ }
            '{0,-20} {1}' -f $name, $(if ($good) { 'ok' } else { "WRONG`n  before $before`n  with   $with`n  again  $again`n  update $updated`n  after  $after" })
        }
        if (!$Only -or $Only -eq 'menu') {
            $entries = '*\shell\Furl.Create', 'Directory\shell\Furl.Create', 'SystemFileAssociations\.furl\shell\Furl.Extract1Here',
                'SystemFileAssociations\.zip\shell\Furl.Extract2To'
            function Measure-Menu {
                @($entries | Where-Object {
                    $k = Get-Item -LiteralPath "HKCU:\Software\Classes\$_\command" -ErrorAction SilentlyContinue
                    $k -and $k.GetValue('') -like "`"$app\FurlApp.exe`" --*"
                }).Count
            }
            $settings = Join-Path $env:LOCALAPPDATA 'Furl\settings.json'
            $kept = if (Test-Path $settings) { [IO.File]::ReadAllBytes($settings) }
            $found = [ordered]@{ 'before' = Measure-Menu }
            Start-Setup "$work\Furl-Setup.exe"  # like somebody who only clicks on "Next"
            $found['new'] = Measure-Menu
            Get-App | Stop-Process
            Start-Process (Join-Path $app 'FurlApp.exe') '--clean-up' -Wait  # what the switches in the settings do
            $found['switched off'] = Measure-Menu
            Start-Setup "$work\Furl-Setup.exe"
            $found['after an update'] = Measure-Menu
            foreach ($list in 'Selected', 'Deselected') {  # as if by a version that did not have this choice
                $names = (Get-ItemProperty $entry)."Inno Setup: $list Tasks" -split ',' -ne 'menu' -join ','
                Set-ItemProperty $entry "Inno Setup: $list Tasks" $names
            }
            Start-Setup "$work\Furl-Setup.exe"
            $found['from an old version'] = Measure-Menu
            Start-Setup "$work\Furl-Setup.exe" '/TASKS="menu"'
            $found['ticked again'] = Measure-Menu
            Uninstall-Furl
            $found['uninstalled'] = Measure-Menu
            Start-Setup "$work\Furl-Setup.exe" '/TASKS=""'
            $found['new, not wanted'] = Measure-Menu
            Uninstall-Furl
            if ($kept) { [IO.File]::WriteAllBytes($settings, $kept) } else { Remove-Item $settings -ErrorAction SilentlyContinue }
            $all = $entries.Count
            $good = ($found.Values -join ' ') -eq "0 $all 0 0 0 $all 0 0"
            if (!$good) { $bad++ }
            '{0,-20} {1}' -f 'menu', $(if ($good) { 'ok' } else { 'WRONG' })
            $found.Keys | ForEach-Object { '  {0,-20} {1} of {2} entries' -f $_, $found[$_], $all }
        }
    } finally {
        if (Test-Path $key) { Remove-Item $key }
        Remove-Item "$work\Furl-Setup.exe", $work -ErrorAction SilentlyContinue
    }
    if ($bad) { exit 1 }
    return
}

Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$element, $scope = [System.Windows.Automation.AutomationElement], [System.Windows.Automation.TreeScope]
function Find-Window {
    $element::RootElement.FindFirst($scope::Children, [System.Windows.Automation.PropertyCondition]::new($element::ClassNameProperty, 'FurlWindow'))
}
function Wait-For([string]$what, [int]$seconds, [scriptblock]$test) {
    $w = [Diagnostics.Stopwatch]::StartNew()
    $x = Wait-Until $seconds $test
    if (!$x) { throw "waited $seconds s in vain: $what" }
    Write-Host ('{0,5:N1} s  {1}' -f $w.Elapsed.TotalSeconds, $what)
    $x
}
function Find-Button([string]$name) {
    $window.FindFirst($scope::Descendants, [System.Windows.Automation.PropertyCondition]::new($element::NameProperty, $name))
}
function Push-Button($button) { $button.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke() }

# as if it had never looked for updates
$settings = Join-Path $env:LOCALAPPDATA 'Furl\settings.json'
if (Test-Path $settings) { [IO.File]::WriteAllText($settings, ((Get-Content $settings -Raw) -replace '"updatesChecked": "\d+"', '"updatesChecked": "0"')) }
Start-Setup (Resolve-Path $Update).Path '/TASKS=""'
$old = (Get-Item "$app\FurlApp.exe").VersionInfo.FileVersion
"installed: $old"
$window = Wait-For 'its window' 20 { Find-Window }
$button = Wait-For 'it has found an update' 40 { Find-Button 'Update' }
Push-Button $button
$button = Wait-For 'the sheet about it' 10 { Find-Button 'Update now' }
$process = (Get-App).Id
Push-Button $button
[void](Wait-For 'it has closed itself' 90 { !(Get-Process -Id $process -ErrorAction SilentlyContinue) })
$window = Wait-For 'the new version is open' 90 { Find-Window }
$new = (Get-Item "$app\FurlApp.exe").VersionInfo.FileVersion
"updated to $new; furl.exe is $((Get-Item "$app\furl.exe").VersionInfo.FileVersion), Windows says $((Get-ItemProperty $entry).DisplayVersion)"
Start-Sleep 2
$window.GetCurrentPattern([System.Windows.Automation.WindowPattern]::Pattern).Close()
[void](Wait-Until 10 { !(Get-App) })
Uninstall-Furl
if ([version]$new -le [version]$old) { throw 'That is no newer version.' }
'uninstalled'
