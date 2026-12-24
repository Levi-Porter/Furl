; The installer as it was in Furl 1.1.1, for the current user and without administrator rights. test.ps1 needs it to see
; whether today's installer moves such a copy over. Test is a folder for what it needs.
#define AppName "Furl Test"
#define ExeName "FurlApp.exe"
#ifndef AppVersion
#define AppVersion "0.0.0"
#endif
#ifndef SourceDir
#define SourceDir "..\dist\Furl"
#endif
#define EnvironmentKey "Software\FurlTest\Environment"
#ifndef OutputDir
#define OutputDir "..\dist"
#endif

[Setup]
AppId={{7D0C2F55-9A0B-4C57-A9A4-5B1F0B6E1F01}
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
OutputBaseFilename=Furl-Setup-Old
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
Source: "{#SourceDir}\License.txt"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#ExeName}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#ExeName}"; Tasks: desktopicon

[UninstallRun]
; what the switches for Explorer have written
Filename: "{app}\{#ExeName}"; Parameters: "--clean-up --below Software\FurlTest --settings ""{#Test}\settings.json"""; Flags: runhidden waituntilterminated; RunOnceId: "Explorer"

[UninstallDelete]
Type: filesandordirs; Name: "{localappdata}\{#AppName}\Updates"

[Code]
const
  EnvironmentKey = '{#EnvironmentKey}';
  // where Windows lists us, by the AppId
  InstalledKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{7D0C2F55-9A0B-4C57-A9A4-5B1F0B6E1F01}_is1';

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
