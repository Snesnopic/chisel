; iscc /DAppVersion=x.y.z /DArch=x64|x86|arm64 /DBinDir=<folder holding chsl.exe and Chisel.exe> chisel.iss

#ifndef AppVersion
  #error AppVersion is not defined
#endif
#ifndef Arch
  #error Arch is not defined
#endif
#ifndef BinDir
  #error BinDir is not defined
#endif

[Setup]
; never change: winget and Windows tell the installed app by it
AppId={{0DD956F3-D080-4F33-B823-86858AF5B03B}
AppName=Chisel
AppVersion={#AppVersion}
AppVerName=Chisel {#AppVersion}
AppPublisher=Snesnopic
AppPublisherURL=https://github.com/Snesnopic/chisel
AppSupportURL=https://github.com/Snesnopic/chisel/issues
AppUpdatesURL=https://github.com/Snesnopic/chisel/releases
VersionInfoVersion={#AppVersion}
DefaultDirName={autopf}\Chisel
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
MinVersion=10.0.18362
ChangesEnvironment=yes
UninstallDisplayName=Chisel
UninstallDisplayIcon={app}\Chisel.exe
SetupIconFile=..\res\chisel.ico
WizardStyle=modern
; the wizard follows Windows' display language and asks only when none of these match it
ShowLanguageDialog=auto
Compression=lzma2/ultra64
SolidCompression=yes
OutputBaseFilename=chisel-setup-windows-{#Arch}
#if Arch == "x64"
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
#elif Arch == "arm64"
ArchitecturesAllowed=arm64
ArchitecturesInstallIn64BitMode=arm64
#elif Arch != "x86"
  #error Arch must be x64, x86 or arm64
#endif

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "de"; MessagesFile: "compiler:Languages\German.isl"
Name: "es"; MessagesFile: "compiler:Languages\Spanish.isl"
Name: "fr"; MessagesFile: "compiler:Languages\French.isl"
Name: "it"; MessagesFile: "compiler:Languages\Italian.isl"
Name: "ko"; MessagesFile: "compiler:Languages\Korean.isl"
Name: "nl"; MessagesFile: "compiler:Languages\Dutch.isl"
Name: "ru"; MessagesFile: "compiler:Languages\Russian.isl"
Name: "sv"; MessagesFile: "compiler:Languages\Swedish.isl"
; Inno ships the chinese ones only as unofficial translations: copied from jrsoftware/issrc tag is-6_7_1, Files/Languages/Unofficial
Name: "zh_hans"; MessagesFile: "languages\ChineseSimplified.isl"
Name: "zh_hant"; MessagesFile: "languages\ChineseTraditional.isl"

[CustomMessages]
en.ContextMenuLabel=Compress with Chisel
en.AddContextMenu=Add "Compress with Chisel" to the Explorer context menu
de.ContextMenuLabel=Mit Chisel komprimieren
de.AddContextMenu="Mit Chisel komprimieren" zum Kontextmenü des Explorers hinzufügen
es.ContextMenuLabel=Comprimir con Chisel
es.AddContextMenu=Añadir "Comprimir con Chisel" al menú contextual del Explorador
fr.ContextMenuLabel=Compresser avec Chisel
fr.AddContextMenu=Ajouter « Compresser avec Chisel » au menu contextuel de l'Explorateur
it.ContextMenuLabel=Comprimi con Chisel
it.AddContextMenu=Aggiungi "Comprimi con Chisel" al menu contestuale di Esplora file
ko.ContextMenuLabel=Chisel로 압축
ko.AddContextMenu=파일 탐색기 상황에 맞는 메뉴에 "Chisel로 압축" 추가
nl.ContextMenuLabel=Comprimeer met Chisel
nl.AddContextMenu="Comprimeer met Chisel" toevoegen aan het contextmenu van Verkenner
ru.ContextMenuLabel=Сжать с помощью Chisel
ru.AddContextMenu=Добавить «Сжать с помощью Chisel» в контекстное меню Проводника
sv.ContextMenuLabel=Komprimera med Chisel
sv.AddContextMenu=Lägg till "Komprimera med Chisel" i Utforskarens snabbmeny
zh_hans.ContextMenuLabel=用 Chisel 压缩
zh_hans.AddContextMenu=将“用 Chisel 压缩”添加到资源管理器右键菜单
zh_hant.ContextMenuLabel=使用 Chisel 壓縮
zh_hant.AddContextMenu=將「使用 Chisel 壓縮」新增至檔案總管右鍵選單

[Tasks]
Name: contextmenu; Description: "{cm:AddContextMenu}"
Name: desktopicon; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#BinDir}\Chisel.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BinDir}\chsl.exe"; DestDir: "{app}"; Flags: ignoreversion
; the CLI again: a terminal looks for chisel.com before chisel.exe (PATHEXT), so "chisel" runs the CLI and the Start menu the GUI
Source: "{#BinDir}\chsl.exe"; DestDir: "{app}"; DestName: "chisel.com"; Flags: ignoreversion

[Registry]
Root: HKCU; Subkey: "Software\Classes\*\shell\Chisel"; ValueType: string; ValueData: "{cm:ContextMenuLabel}"; Flags: uninsdeletekey; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\*\shell\Chisel"; ValueType: string; ValueName: "Icon"; ValueData: """{app}\Chisel.exe"",0"; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\*\shell\Chisel"; ValueType: string; ValueName: "MultiSelectModel"; ValueData: "Player"; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\*\shell\Chisel\command"; ValueType: string; ValueData: """{app}\Chisel.exe"" ""%1"""; Tasks: contextmenu

Root: HKCU; Subkey: "Software\Classes\Directory\shell\Chisel"; ValueType: string; ValueData: "{cm:ContextMenuLabel}"; Flags: uninsdeletekey; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Chisel"; ValueType: string; ValueName: "Icon"; ValueData: """{app}\Chisel.exe"",0"; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Chisel"; ValueType: string; ValueName: "MultiSelectModel"; ValueData: "Player"; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Chisel\command"; ValueType: string; ValueData: """{app}\Chisel.exe"" ""%1"""; Tasks: contextmenu

Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Chisel"; ValueType: string; ValueData: "{cm:ContextMenuLabel}"; Flags: uninsdeletekey; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Chisel"; ValueType: string; ValueName: "Icon"; ValueData: """{app}\Chisel.exe"",0"; Tasks: contextmenu
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Chisel\command"; ValueType: string; ValueData: """{app}\Chisel.exe"" ""%V"""; Tasks: contextmenu

[Icons]
Name: "{autoprograms}\Chisel"; Filename: "{app}\Chisel.exe"
Name: "{autodesktop}\Chisel"; Filename: "{app}\Chisel.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\Chisel.exe"; Description: "{cm:LaunchProgram,Chisel}"; Flags: nowait postinstall skipifsilent

[Code]
const
  EnvKey = 'Environment';

procedure AddToPath(Dir: string);
var
  Paths: string;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', Paths) then
    Paths := '';
  if Pos(';' + Uppercase(Dir) + ';', ';' + Uppercase(Paths) + ';') > 0 then
    exit;
  if (Paths <> '') and (Paths[Length(Paths)] <> ';') then
    Paths := Paths + ';';
  RegWriteExpandStringValue(HKCU, EnvKey, 'Path', Paths + Dir);
end;

procedure RemoveFromPath(Dir: string);
var
  Paths: string;
  P: Integer;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', Paths) then
    exit;
  Paths := ';' + Paths + ';';
  P := Pos(';' + Uppercase(Dir) + ';', Uppercase(Paths));
  if P = 0 then
    exit;
  Delete(Paths, P, Length(Dir) + 1);
  RegWriteExpandStringValue(HKCU, EnvKey, 'Path', Copy(Paths, 2, Length(Paths) - 2));
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    AddToPath(ExpandConstant('{app}'));
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RemoveFromPath(ExpandConstant('{app}'));
end;
