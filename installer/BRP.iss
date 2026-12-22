[Setup]
AppId={{633CB19C-47A3-4CA3-899F-581AF30516A4}
AppName=БРП
AppVersion={#ReleaseVersion}
VersionInfoVersion={#ReleaseVersion}
DefaultDirName={localappdata}\Programs\BRP
DefaultGroupName=БРП
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
SetupIconFile={#SetupIcon}
UninstallDisplayIcon={app}\brp_tu.exe
CloseApplications=no
RestartApplications=no
DisableProgramGroupPage=yes
Compression=lzma2
SolidCompression=yes

[Languages]
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"

[Files]
Source: "{#Stage}\*"; DestDir: "{app}"; Excludes: "\data\*"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#Stage}\data\*"; DestDir: "{code:DataDir}\data"; Flags: onlyifdoesntexist uninsneveruninstall

[Icons]
Name: "{group}\БРП · ТУ"; Filename: "{app}\brp_tu.exe"; WorkingDir: "{app}"
#if FullEdition == "1"
Name: "{group}\БРП · Debug"; Filename: "{app}\brp_debug.exe"; WorkingDir: "{app}"
#else
[InstallDelete]
Type: files; Name: "{app}\brp_debug.exe"
Type: files; Name: "{app}\runtime\brp_debug.exe"
Type: files; Name: "{group}\БРП · Debug.lnk"
#endif

[UninstallDelete]
Type: files; Name: "{app}\.brp-installed"
Type: files; Name: "{app}\.brp-active"
Type: filesandordirs; Name: "{app}\.brp-versions"
Type: filesandordirs; Name: "{app}\.brp-launchers"

[Code]
const
  InvalidHandle = -1;
  GenericReadWrite = $C0000000;
  OpenAlways = 4;
  FileAttributeNormal = $80;

var
  PackageLock: Integer;
  Locked: Boolean;

function OpenFileLock(Name: String; Access, Share, Security, Creation, Flags, Template: Cardinal): Integer;
  external 'CreateFileW@kernel32.dll stdcall';
function ReleaseFileLock(Handle: Integer): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';

function DataDir(Param: String): String;
var
  Existing: AnsiString;
  Marker: String;
begin
  Marker := ExpandConstant('{app}\.brp-installed');
  if LoadStringFromFile(Marker, Existing) then
    Result := Utf8Decode(Existing)
  else begin
    Result := ExpandConstant('{param:BRPDATA|}');
    if Result = '' then
      Result := ExpandConstant('{localappdata}\BRP');
  end;
  Result := ExpandFileName(Result);
end;

function HoldPackageLock(): Boolean;
begin
  if not Locked then begin
    PackageLock := OpenFileLock(DataDir('') + '\.brp-lock', GenericReadWrite, 0, 0,
      OpenAlways, FileAttributeNormal, 0);
    Locked := PackageLock <> InvalidHandle;
  end;
  Result := Locked;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Destination: String;
begin
  Result := '';
  Destination := DataDir('');
  if (CompareText(Destination, ExpandConstant('{app}')) = 0) or
     (CompareText(Copy(AddBackslash(Destination), 1, Length(AddBackslash(ExpandConstant('{app}')))),
        AddBackslash(ExpandConstant('{app}'))) = 0) then begin
    Result := 'Каталог данных должен находиться вне папки программы.';
    Exit;
  end;
  if FileExists(ExpandConstant('{app}\.brp-active')) then begin
    Result := 'Сначала вернитесь к базовой версии штатным откатом БРП.';
    Exit;
  end;
  if not ForceDirectories(Destination) then
    Result := 'Не удалось создать каталог пользовательских данных БРП.'
  else if not HoldPackageLock() then
    Result := 'БРП запущен. Завершите испытание и закройте приложение перед установкой.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and
    not SaveStringToFile(ExpandConstant('{app}\.brp-installed'), Utf8Encode(DataDir('')), False) then
    RaiseException('Не удалось записать путь пользовательских данных БРП.');
end;

procedure DeinitializeSetup();
begin
  if Locked then ReleaseFileLock(PackageLock);
end;

function InitializeUninstall(): Boolean;
begin
  Result := HoldPackageLock();
  if not Result then
    SuppressibleMsgBox('БРП запущен. Закройте приложение перед удалением.', mbError, MB_OK, IDOK);
end;

procedure DeinitializeUninstall();
begin
  if Locked then ReleaseFileLock(PackageLock);
end;
