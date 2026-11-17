; Inno Setup script for The Dyeworks. Build: ISCC.exe /DAppVersion=2.2.3 installer\TheDyeworks.iss
; Wraps the one-folder PyInstaller bundle in dist\TheDyeworks. Per-user by default (no admin), can install for all users.
; Test builds pass /DAppGuid=<another guid> so they never touch a real install's registration.
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef OutDir
  #define OutDir "..\dist\installer"
#endif
#ifndef AppGuid
  #define AppGuid "6F0B7B7E-5D2C-4E0A-9C31-0A1B2C3D4E5F"
#endif
#define Models "_internal\spektrafilm\data\recover"

[Setup]
AppId={{{#AppGuid}}
AppName=The Dyeworks
AppVersion={#AppVersion}
AppPublisher=The Dyeworks
AppPublisherURL=https://github.com/natcelian/spektrafilm.exe
DefaultDirName={autopf}\The Dyeworks
DefaultGroupName=The Dyeworks
UninstallDisplayIcon={app}\TheDyeworks.exe
SetupIconFile=..\icon.ico
LicenseFile=..\LICENSE
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutDir}
OutputBaseFilename=TheDyeworks-{#AppVersion}-win-x64-setup
Compression=lzma2/fast
SolidCompression=no
DisableProgramGroupPage=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no
UsePreviousAppDir=yes

[Types]
Name: "full"; Description: "Full installation"
Name: "compact"; Description: "Without the denoise models"
Name: "custom"; Description: "Custom installation"; Flags: iscustom

[Components]
Name: "main"; Description: "The Dyeworks"; Types: full compact custom; Flags: fixed
Name: "models"; Description: "Reco denoise models (about 100 MB), needed for Denoise in the Reco tab"; Types: full

[InstallDelete]
; a PyInstaller build changes its _internal folder from version to version; clear it so no stale library survives an update
Type: filesandordirs; Name: "{app}\_internal"

[Files]
Source: "..\dist\TheDyeworks\*"; DestDir: "{app}"; Excludes: "{#Models}\*"; Components: main; Flags: recursesubdirs createallsubdirs ignoreversion
Source: "..\dist\TheDyeworks\{#Models}\*"; DestDir: "{app}\{#Models}"; Components: models; Flags: recursesubdirs createallsubdirs ignoreversion

[Icons]
Name: "{group}\The Dyeworks"; Filename: "{app}\TheDyeworks.exe"
Name: "{autodesktop}\The Dyeworks"; Filename: "{app}\TheDyeworks.exe"; Tasks: desktopicon

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Run]
Filename: "{app}\TheDyeworks.exe"; Description: "Launch The Dyeworks"; Flags: nowait postinstall skipifsilent

[Code]
const
  UninstKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppGuid}}_is1';
  ReleasesApi = 'https://api.github.com/repos/natcelian/spektrafilm.exe/releases/latest';
  ReleasesPage = 'https://github.com/natcelian/spektrafilm.exe/releases/latest';

function InstalledVersion: String;
var v: String;
begin
  v := '';
  if not RegQueryStringValue(HKCU, UninstKey, 'DisplayVersion', v) then
    if not RegQueryStringValue(HKLM, UninstKey, 'DisplayVersion', v) then
      v := '';
  Result := v;
end;

// the tag of GitHub's latest release, or '' when offline or anything goes wrong; nothing about the user is sent
function LatestTag: String;
var
  req: Variant;
  body: String;
  p: Integer;
begin
  Result := '';
  try
    req := CreateOleObject('WinHttp.WinHttpRequest.5.1');
    req.SetTimeouts(3000, 3000, 3000, 3000);
    req.Open('GET', ReleasesApi, False);
    req.SetRequestHeader('User-Agent', 'TheDyeworks-installer');
    req.Send('');
    if req.Status <> 200 then Exit;
    body := req.ResponseText;
    p := Pos('"tag_name"', body);
    if p = 0 then Exit;
    Delete(body, 1, p + 9);
    p := Pos('"', body);
    if p = 0 then Exit;
    Delete(body, 1, p);
    p := Pos('"', body);
    if p = 0 then Exit;
    Result := Copy(body, 1, p - 1);
  except
    Result := '';
  end;
end;

function IsNewerThanThis(tag: String): Boolean;
var
  a, b: Int64;
begin
  while (Length(tag) > 0) and ((tag[1] < '0') or (tag[1] > '9')) do Delete(tag, 1, 1);
  Result := StrToVersion(tag, a) and StrToVersion('{#AppVersion}', b) and (ComparePackedVersion(a, b) > 0);
end;

function InitializeSetup: Boolean;
var
  old, tag: String;
  oldV, newV: Int64;
  code: Integer;
begin
  Result := True;
  if WizardSilent then Exit;

  if ExpandConstant('{param:NOUPDATECHECK|0}') <> '1' then
  begin
    tag := LatestTag;
    if (tag <> '') and IsNewerThanThis(tag) then
      if MsgBox('A newer version, ' + tag + ', is available on GitHub.' + #13#10#13#10 +
          'Open the download page now? (Choose No to continue with {#AppVersion}.)',
          mbInformation, MB_YESNO) = IDYES then
      begin
        ShellExec('open', ReleasesPage, '', '', SW_SHOWNORMAL, ewNoWait, code);
        Result := False;
        Exit;
      end;
  end;

  old := InstalledVersion;
  if old = '' then Exit;
  if StrToVersion(old, oldV) and StrToVersion('{#AppVersion}', newV) then
  begin
    if ComparePackedVersion(oldV, newV) < 0 then
      Result := MsgBox('The Dyeworks ' + old + ' is already installed.' + #13#10#13#10 +
        'This will update it to {#AppVersion}. Your presets, rolls and settings are kept.' + #13#10#13#10 +
        'Update now?', mbConfirmation, MB_YESNO) = IDYES
    else if ComparePackedVersion(oldV, newV) = 0 then
      Result := MsgBox('The Dyeworks ' + old + ' is already installed.' + #13#10#13#10 +
        'Reinstall it (repair)?', mbConfirmation, MB_YESNO) = IDYES
    else
      Result := MsgBox('A newer version, ' + old + ', is already installed.' + #13#10#13#10 +
        'Install the older {#AppVersion} over it anyway?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;
  end;
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  // an update goes to the folder of the existing install
  Result := (PageID = wpSelectDir) and (InstalledVersion <> '');
end;
