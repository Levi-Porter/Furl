; Furl: the app, the command line tool and 7-Zip's library, installed for everybody who uses the PC. build.ps1 compiles this.
;
; Versions 1.0 and 1.1 were installed for one user, in AppData, with the same AppId. The app moves away from such a copy when
; it is asked to, and tells what that had switched on (crates\furl-app\src\shell\old_copy.rs). So updates from there end up
; here, and settings stay where they are, in the user's profile.
;
; The AppId is permanent: another one would install a second copy beside the first. The app knows it as well
; (crates\furl-app\src\update\installer.rs).
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\dist\Furl"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif
#define ExeName "FurlApp.exe"
; installer\test.ps1 tries all this out beside the real one: with another name and AppId, and other places in the registry.
; Test is a folder for what it needs.
#ifdef Test
  #define AppName "Furl Test"
  #define Id "{7D0C2F55-9A0B-4C57-A9A4-5B1F0B6E1F01}"
  #define EnvironmentKey "Software\FurlTest\Environment"
  ; where Windows lists the old copy, and the name of its folder
  #define OldCopy " ""Software\Microsoft\Windows\CurrentVersion\Uninstall\" + Id + "_is1"" """ + AppName + """"
  #define More " --below Software\FurlTest --settings """ + Test + "\settings.json"""
  ; what the others write into those is not for the app that is started after an update
  #define ForApp " --below Software\FurlTest --settings """ + Test + "\app.json"""
#else
  #define AppName "Furl"
  #define Id "{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}"
  #define EnvironmentKey "SYSTEM\CurrentControlSet\Control\Session Manager\Environment"
  #define OldCopy ""
  #define More ""
  #define ForApp ""
#endif

[Setup]
AppId={{#Id}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=rockenrooster
AppPublisherURL=https://github.com/rockenrooster/Furl
AppSupportURL=https://github.com/rockenrooster/Furl/issues
AppUpdatesURL=https://github.com/rockenrooster/Furl/releases
DefaultDirName={autopf}\{#AppName}
DisableProgramGroupPage=yes
DisableDirPage=auto
OutputDir={#OutputDir}
OutputBaseFilename=Furl-Setup
SetupIconFile=..\assets\furl.ico
UninstallDisplayIcon={app}\{#ExeName}
UninstallDisplayName={#AppName}
Compression=lzma2/ultra64
SolidCompression=yes
; light or dark, as Windows is
WizardStyle=modern dynamic
WizardSmallImageFile=..\assets\furl.png
PrivilegesRequired=admin
; what lies in the profile is only looked at for the user who starts this
UsedUserAreasWarning=no
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
ChangesEnvironment=yes
; the boxes show how things stand, not how they were chosen some time
UsePreviousTasks=no
CloseApplications=yes
CloseApplicationsFilter={#ExeName},furl.exe
RestartApplications=no
VersionInfoVersion={#AppVersion}
VersionInfoCompany=rockenrooster
VersionInfoDescription={#AppName} Setup
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}

[Tasks]
Name: "menu"; Description: "Add Furl to the right-click menu of files, folders and archives"; GroupDescription: "Explorer:"
Name: "open"; Description: "Open .furl files with Furl"; GroupDescription: "Explorer:"
Name: "others"; Description: "Offer Furl for ZIP, 7z, RAR and other archives, too"; GroupDescription: "Explorer:"
Name: "path"; Description: "Make the furl command available in the command line (PATH)"; GroupDescription: "More:"
Name: "desktopicon"; Description: "Create a desktop shortcut"; GroupDescription: "More:"; Flags: unchecked

[Files]
Source: "{#SourceDir}\FurlApp.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\furl.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\Furl.sfx"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\7z.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\7-Zip License.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\License.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\Third-party notices.txt"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#ExeName}"

#ifndef Test
[Registry]
Root: HKLM; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\{#ExeName}"; ValueType: string; ValueName: ""; ValueData: "{app}\{#ExeName}"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\{#ExeName}"; ValueType: string; ValueName: "Path"; ValueData: "{app}"; Flags: uninsdeletekey

[Run]
Filename: "{app}\{#ExeName}"; Description: "Start {#AppName}"; Flags: nowait postinstall skipifsilent runasoriginaluser
Filename: "ms-settings:defaultapps?registeredAppMachine={#AppName}"; Description: "Choose which archives always open with Furl (settings of Windows)"; Flags: shellexec nowait postinstall skipifsilent unchecked runasoriginaluser; Tasks: open
#endif

[UninstallRun]
; closes the app and takes away what it has written for Explorer
Filename: "{app}\{#ExeName}"; Parameters: "--clean-up{#StringChange(More, '"', '""')}"; Flags: runhidden waituntilterminated; RunOnceId: "Explorer"

[UninstallDelete]
Type: files; Name: "{autodesktop}\{#AppName}.lnk"
#ifndef Test
Type: filesandordirs; Name: "{localappdata}\{#AppName}\Updates"
#endif

[Code]
const
  // where Windows lists us, by the AppId
  Entry = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#Id}_is1';
  // what the app answers, added up; see crates\furl-app\src\shell\old_copy.rs
  OpensOwn = 2;
  InMenu = 4;
  ForOthers = 8;
  OnPath = 16;
  OnDesktop = 32;

var
  // where Furl is, or empty if it is not there yet
  Before: String;
  // about a copy of the user in AppData, 0 if there was none
  Old: Integer;
  BoxesSet: Boolean;

function InitializeSetup: Boolean;
begin
  if not RegQueryStringValue(HKLM, Entry, 'InstallLocation', Before) then
    Before := '';
  Result := True;
end;

function WasThere: Boolean;
begin
  Result := (Before <> '') or (Old <> 0);
end;

// Whether the app has started this to update itself (crates\furl-app\src\update\installer.rs).
function IsUpdate: Boolean;
begin
  Result := WizardSilent and WasThere and (Pos('/VERYSILENT', Uppercase(GetCmdTail)) = 0);
end;

// Whether somebody has said what he wants. An update does not ask, so it leaves everything as it is.
function SomebodyChose: Boolean;
begin
  Result := not WizardSilent or (ExpandConstant('{param:TASKS|?}') <> '?');
end;

function DesktopIcon: String;
begin
  Result := ExpandConstant('{autodesktop}\{#AppName}.lnk');
end;

// Runs the app without a window. Returns what it answers.
function Ask(const App, Arguments: String; const AsUser: Boolean): Integer;
var
  Started: Boolean;
begin
  Result := 0;
  try
    if AsUser then
      Started := ExecAsOriginalUser(App, Arguments + '{#More}', '', SW_HIDE, ewWaitUntilTerminated, Result)
    else
      Started := Exec(App, Arguments + '{#More}', '', SW_HIDE, ewWaitUntilTerminated, Result);
    if not Started then
      Result := 0;
  except
    Result := 0;
  end;
  Log(Arguments + ': ' + IntToStr(Result));
end;

// ---- PATH

function IsOurs(const Part: String): Boolean;
begin
  Result := CompareText(RemoveBackslashUnlessRoot(Part), ExpandConstant('{app}')) = 0;
end;

// PATH without our folder, everything else exactly as it is. Found: whether we were in there.
function WithoutUs(const Path: String; var Found: Boolean): String;
var
  Rest, Part: String;
  P: Integer;
begin
  Result := '';
  Found := False;
  Rest := Path;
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
      Result := Result + Part;
  end;
end;

function IsInPath: Boolean;
var
  Path: String;
begin
  Result := False;
  if RegQueryStringValue(HKLM, '{#EnvironmentKey}', 'Path', Path) then
    WithoutUs(Path, Result);
end;

// Nothing is written when there is nothing to change, or when what is there cannot be read.
procedure SetPath(const Add: Boolean);
var
  Path, Rest: String;
  Found: Boolean;
begin
  if not RegQueryStringValue(HKLM, '{#EnvironmentKey}', 'Path', Path) then
    exit;
  Rest := WithoutUs(Path, Found);
  if Found = Add then
    exit;
  if Add then
  begin
    Rest := Path;
    if (Rest <> '') and (Rest[Length(Rest)] <> ';') then
      Rest := Rest + ';';
    Rest := Rest + ExpandConstant('{app}');
  end;
  RegWriteExpandStringValue(HKLM, '{#EnvironmentKey}', 'Path', Rest);
end;

procedure SetDesktopIcon(const Add: Boolean);
begin
  if Add then
    CreateShellLink(DesktopIcon, '', ExpandConstant('{app}\{#ExeName}'), '', ExpandConstant('{app}'), '', 0, SW_SHOWNORMAL)
  else if FileExists(DesktopIcon) then
    DeleteFile(DesktopIcon);
end;

// ---- boxes and steps

function Box(const Name: String; const On: Boolean): String;
begin
  Result := Name;
  if not On then
    Result := '!' + Name;
end;

// Where Furl is installed already the boxes show how things stand.
procedure CurPageChanged(CurPageID: Integer);
var
  State: Integer;
begin
  if (CurPageID <> wpSelectTasks) or WizardSilent or BoxesSet or (Before = '') then
    exit;
  BoxesSet := True;
  State := Ask(AddBackslash(Before) + '{#ExeName}', '--state', False);
  WizardSelectTasks(Box('menu', State and InMenu <> 0) + ',' + Box('open', State and OpensOwn <> 0) + ',' +
    Box('others', State and ForOthers <> 0) + ',' + Box('path', IsInPath) + ',' + Box('desktopicon', FileExists(DesktopIcon)));
end;

function Wish(const Open, Menu, Others: Boolean): String;
begin
  Result := '';
  if Open then
    Result := Result + ',open';
  if Menu then
    Result := Result + ',menu';
  if Others then
    Result := Result + ',others';
  Delete(Result, 1, 1);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  App, Wanted: String;
  Code: Integer;
begin
  if CurStep <> ssPostInstall then
    exit;
  App := ExpandConstant('{app}\{#ExeName}');
  WizardForm.StatusLabel.Caption := 'Adding Furl to Windows...';
  Old := Ask(App, '--leave-old-copy{#OldCopy}', True);
  if SomebodyChose or not WasThere then
  begin
    Wanted := Wish(WizardIsTaskSelected('open'), WizardIsTaskSelected('menu'), WizardIsTaskSelected('others'));
    SetPath(WizardIsTaskSelected('path'));
    SetDesktopIcon(WizardIsTaskSelected('desktopicon'));
  end
  else if Before <> '' then
    Wanted := 'keep'
  else
  begin
    // as the old copy had it; only that its own files open with it was no matter of course there
    Wanted := Wish(True, Old and InMenu <> 0, Old and ForOthers <> 0);
    SetPath(Old and OnPath <> 0);
    SetDesktopIcon(Old and OnDesktop <> 0);
  end;
  Ask(App, '--register "' + Wanted + '"', False);
  // It opens again. An entry of [Run] would be too early: Setup looks at those before it comes here, and only here it
  // turns out whether there was an old copy.
  if IsUpdate then
    try
      ExecAsOriginalUser(App, '--updated{#ForApp}', '', SW_SHOWNORMAL, ewNoWait, Code);
    except
      Log('The app did not open again: ' + GetExceptionMessage);
    end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    SetPath(False);
end;
