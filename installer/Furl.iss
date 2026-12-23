; Furl: the app, the command line tool and 7-Zip's library, installed for the current user (no administrator rights), so
; that the app can update itself. The AppId is permanent: another one would install a second copy beside the first. The
; app knows it as well (src\app\update\installer.cpp).
#define AppName "Furl"
#define ExeName "FurlApp.exe"
#ifndef AppVersion
#define AppVersion "0.0.0"
#endif
#ifndef SourceDir
#define SourceDir "..\dist\Furl"
#endif
; where the user's PATH is; tests put something else in its place
#ifndef EnvironmentKey
#define EnvironmentKey "Environment"
#endif
#ifndef OutputDir
#define OutputDir "..\dist"
#endif

[Setup]
AppId={{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=rockenrooster
AppPublisherURL=https://github.com/rockenrooster/Furl
AppSupportURL=https://github.com/rockenrooster/Furl/issues
AppUpdatesURL=https://github.com/rockenrooster/Furl/releases
DefaultDirName={localappdata}\Programs\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
DisableDirPage=auto
OutputDir={#OutputDir}
OutputBaseFilename=Furl-Setup
SetupIconFile=..\assets\furl.ico
UninstallDisplayIcon={app}\{#ExeName}
UninstallDisplayName={#AppName}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
ChangesEnvironment=yes
CloseApplications=yes
CloseApplicationsFilter={#ExeName},furl.exe
RestartApplications=no
VersionInfoVersion={#AppVersion}
VersionInfoCompany=rockenrooster
VersionInfoDescription={#AppName} Setup
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}

[Tasks]
; "checkedonce": not ticked where Furl is installed already, whatever was chosen then. There it means "leave it as it is".
Name: "menu"; Description: "Add Furl to the right-click menu of files, folders and archives"; Flags: checkedonce
Name: "path"; Description: "Make the furl command available in the command line (PATH)"; Flags: checkedonce
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#SourceDir}\FurlApp.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\furl.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\7z.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\7-Zip License.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; DestName: "License.txt"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#ExeName}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#ExeName}"; Tasks: desktopicon

[Run]
; the app writes the entries itself, so that its settings know them
Filename: "{app}\{#ExeName}"; Parameters: "--add-menu"; StatusMsg: "Adding Furl to the right-click menu..."; Flags: runhidden waituntilterminated; Tasks: menu; Check: MayAddMenu
Filename: "{app}\{#ExeName}"; Description: "Start {#AppName}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\{#ExeName}"; Parameters: "--updated"; Flags: nowait skipifnotsilent

[UninstallRun]
; what the switches for Explorer have written
Filename: "{app}\{#ExeName}"; Parameters: "--clean-up"; Flags: runhidden waituntilterminated; RunOnceId: "Explorer"

[UninstallDelete]
Type: filesandordirs; Name: "{localappdata}\{#AppName}\Updates"

[Code]
const
  EnvironmentKey = '{#EnvironmentKey}';
  // where Windows lists us, by the AppId
  InstalledKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}_is1';

var
  WasInstalled: Boolean;

function InitializeSetup: Boolean;
begin
  WasInstalled := RegKeyExists(HKCU, InstalledKey);
  Result := True;
end;

// An update asks nothing, so it must not add anything. The box would be ticked if the version before did not have it yet.
function MayAddMenu: Boolean;
begin
  Result := not (WasInstalled and WizardSilent) or (ExpandConstant('{param:TASKS|}') <> '');
end;

// Whether a part of the user's PATH is our folder.
function IsOurs(const Part: String): Boolean;
begin
  Result := CompareText(RemoveBackslashUnlessRoot(Part), ExpandConstant('{app}')) = 0;
end;

// Adds our folder to the user's PATH or takes it out. The rest stays exactly as it is, and nothing is written when there is
// nothing to change.
procedure SetPath(const Add: Boolean);
var
  Old, New, Rest, Part: String;
  P: Integer;
  Found: Boolean;
begin
  if not RegQueryStringValue(HKCU, EnvironmentKey, 'Path', Old) then
    Old := '';
  New := '';
  Found := False;
  Rest := Old;
  while Rest <> '' do
  begin
    P := Pos(';', Rest);
    if P = 0 then
      P := Length(Rest);
    Part := Copy(Rest, 1, P);
    Delete(Rest, 1, P);
    P := Length(Part);
    if Part[P] = ';' then
      P := P - 1;
    if IsOurs(Copy(Part, 1, P)) then
      Found := True
    else
      New := New + Part;
  end;
  if Found = Add then
    exit;
  if Add then
  begin
    New := Old;
    if (New <> '') and (New[Length(New)] <> ';') then
      New := New + ';';
    New := New + ExpandConstant('{app}');
  end;
  RegWriteExpandStringValue(HKCU, EnvironmentKey, 'Path', New);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('path') then
    SetPath(True);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    SetPath(False);
end;
