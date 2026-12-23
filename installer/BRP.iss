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
Source: "{#Stage}\*"; DestDir: "{app}"; Excludes: "\data\*"; Flags: ignoreversion recursesubdirs createallsubdirs; Check: ReplacePayload
Source: "{#Stage}\data\*"; DestDir: "{code:DataDir}\data"; Flags: onlyifdoesntexist uninsneveruninstall; Check: ReplacePayload

[Icons]
Name: "{group}\БРП · ТУ"; Filename: "{app}\brp_tu.exe"; WorkingDir: "{app}"
#if FullEdition == "1"
Name: "{group}\БРП · Debug"; Filename: "{app}\brp_debug.exe"; WorkingDir: "{app}"
#else
[InstallDelete]
Type: files; Name: "{app}\brp_debug.exe"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\brp_debug.exe"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\Qt6Sql.dll"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\sqldrivers\qsqlite.dll"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\data\parameters.db"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\data\e2010_monitor.json"; Check: ReplacePayload
Type: files; Name: "{app}\runtime\data\yagr_wiring.yaml"; Check: ReplacePayload
Type: files; Name: "{group}\БРП · Debug.lnk"; Check: ReplacePayload
#endif

[UninstallDelete]
Type: files; Name: "{app}\.brp-installed"
Type: files; Name: "{app}\.brp-active"
Type: files; Name: "{app}\.brp-launcher-txn"
Type: filesandordirs; Name: "{app}\.brp-versions"
Type: filesandordirs; Name: "{app}\.brp-launchers"
Type: filesandordirs; Name: "{app}\.brp-launcher-backup"

[Code]
const
  InvalidHandle = -1;
  GenericReadWrite = $C0000000;
  OpenAlways = 4;
  FileAttributeNormal = $80;

var
  PackageLock: Integer;
  Locked: Boolean;
  Maintenance: Boolean;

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

function ReplacePayload(): Boolean;
begin
  Result := not Maintenance;
end;

function ValidVersionId(Id: String): Boolean;
var
  Index: Integer;
begin
  Result := Id = 'runtime';
  if Result or (Length(Id) <> 32) then Exit;
  for Index := 1 to Length(Id) do
    if Pos(Id[Index], '0123456789abcdef') = 0 then Exit;
  Result := True;
end;

function HasVersion(Id: String): Boolean;
var
  Runtime, Data: String;
  Marker: AnsiString;
begin
  Result := False;
  if not ValidVersionId(Id) then Exit;
  if Id = 'runtime' then begin
    Runtime := ExpandConstant('{app}\runtime');
    Data := DataDir('') + '\data';
  end else begin
    Runtime := ExpandConstant('{app}\.brp-versions\') + Id;
    Data := DataDir('') + '\.brp-versions\' + Id + '\data';
    if not FileExists(Runtime + '\.brp-manifest.json') then Exit;
    if not LoadStringFromFile(Data + '\.brp-data-v1', Marker) then Exit;
    if Trim(Utf8Decode(Marker)) <> '1' then Exit;
  end;
  Result := FileExists(Runtime + '\brp_tu.exe') and
    FileExists(Data + '\stand_brp.yaml') and FileExists(Data + '\brp_addresses.json');
#if FullEdition == "1"
  Result := Result and FileExists(Runtime + '\brp_debug.exe') and FileExists(Data + '\parameters.db');
#endif
end;

function CompatibleUpdatedInstall(): Boolean;
var
  State: TArrayOfString;
  Raw: AnsiString;
  Metadata, Flavor: String;
begin
  Result := False;
  if not FileExists(ExpandConstant('{app}\.brp-installed')) then Exit;
  if not LoadStringFromFile(ExpandConstant('{app}\.brp\build.json'), Raw) then Exit;
  Metadata := Utf8Decode(Raw);
  StringChangeEx(Metadata, ' ', '', True);
  StringChangeEx(Metadata, #9, '', True);
#if FullEdition == "1"
  Flavor := 'Full';
#else
  Flavor := 'TU-only';
#endif
  if Pos('"flavor":"' + Flavor + '"', Metadata) = 0 then Exit;
  if not LoadStringsFromFile(ExpandConstant('{app}\.brp-active'), State) then Exit;
  if GetArrayLength(State) <> 5 then Exit;
  if (StrToInt64Def(State[3], -1) < 0) or (StrToInt64Def(State[4], -1) < 0) then Exit;
  if not HasVersion(State[0]) or not HasVersion(State[2]) then Exit;
  if (State[1] <> '-') and not HasVersion(State[1]) then Exit;
  Result := FileExists(ExpandConstant('{app}\brp_tu.exe'));
#if FullEdition == "1"
  Result := Result and FileExists(ExpandConstant('{app}\brp_debug.exe'));
#endif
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
  if not ForceDirectories(Destination) then
    Result := 'Не удалось создать каталог пользовательских данных БРП.'
  else if not HoldPackageLock() then
    Result := 'БРП запущен. Завершите испытание и закройте приложение перед установкой.'
  else if FileExists(ExpandConstant('{app}\.brp-launcher-txn')) then
    Result := 'Восстановите запускатели командой runtime\brp_update.exe repair, затем повторите установку.'
  else if FileExists(ExpandConstant('{app}\.brp-active')) then begin
    if not CompatibleUpdatedInstall() then
      Result := 'Состав или данные обновлённой установки несовместимы. Сохраните данные и используйте подходящий установщик БРП.'
    else begin
      Maintenance := True;
      Log('BRP maintenance reinstall: preserve payloads, active version, recovery state and user data.');
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and not Maintenance and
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
