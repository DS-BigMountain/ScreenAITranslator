#define AppName "Define Translate"
#define AppNameZh "你给我翻译翻译什么叫翻译"
#define AppExeName AppName + ".exe"
#ifndef AppVersion
  #define AppVersion "3.5.0"
#endif
#ifndef AppStage
  #define AppStage "..\build\package-stage\Release"
#endif
#ifndef PackageOutput
  #error PackageOutput must identify a new delivery directory supplied by scripts/build.ps1
#endif
#ifndef PackageName
  #define PackageName AppName + "-Setup-V" + AppVersion
#endif
#ifndef AppIconName
  #error AppIconName must identify the icon included in AppStage
#endif

[Setup]
AppId={{2B5E7B5E-E962-42F0-A42D-6A5843E925FA}
AppName={cm:AppDisplayName}
AppVersion={#AppVersion}
AppVerName={cm:AppDisplayName} V{#AppVersion}
UninstallDisplayName={#AppName}
AppPublisher={#AppName}
DefaultDirName={localappdata}\Programs\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputDir={#PackageOutput}
OutputBaseFilename={#PackageName}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppIconName}
VersionInfoVersion={#AppVersion}
VersionInfoDescription={#AppName}
VersionInfoProductName={#AppName}
CloseApplications=yes
RestartApplications=no
SetupLogging=yes
ShowLanguageDialog=yes
LanguageDetectionMethod=none

[Languages]
Name: "chinesesimplified"; MessagesFile: "languages\ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
SelectLanguageTitle=Language
SelectLanguageLabel=选择您的语言 / Select your language
chinesesimplified.ButtonOK=OK
chinesesimplified.ButtonCancel=Cancel

[CustomMessages]
chinesesimplified.AppDisplayName={#AppNameZh}
chinesesimplified.TaskGroup=启动选项：
chinesesimplified.TaskStartup=登录 Windows 后在后台启动
chinesesimplified.TaskDesktop=创建桌面快捷方式
chinesesimplified.LaunchApp=打开{#AppNameZh}
chinesesimplified.UninstallApp=卸载 {#AppName}
english.AppDisplayName={#AppName}
english.TaskGroup=Startup options:
english.TaskStartup=Start in background when signing in to Windows
english.TaskDesktop=Create a desktop shortcut
english.LaunchApp=Launch {#AppName}
english.UninstallApp=Uninstall {#AppName}

[Tasks]
Name: "startup"; Description: "{cm:TaskStartup}"; GroupDescription: "{cm:TaskGroup}"
Name: "desktopicon"; Description: "{cm:TaskDesktop}"; Flags: unchecked

[Files]
Source: "{#AppStage}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[InstallDelete]
Type: files; Name: "{app}\ScreenAITranslator.exe"
Type: files; Name: "{app}\{#AppNameZh}.exe"
Type: files; Name: "{autoprograms}\Screen AI Translator\Screen AI Translator.lnk"
Type: files; Name: "{autoprograms}\Screen AI Translator\卸载屏幕翻译.lnk"
Type: dirifempty; Name: "{autoprograms}\Screen AI Translator"
Type: files; Name: "{autodesktop}\Screen AI Translator.lnk"
Type: files; Name: "{autoprograms}\{#AppNameZh}\{#AppNameZh}.lnk"
Type: files; Name: "{autoprograms}\{#AppNameZh}\卸载{#AppNameZh}.lnk"
Type: dirifempty; Name: "{autoprograms}\{#AppNameZh}"
Type: files; Name: "{autodesktop}\{#AppNameZh}.lnk"

[Icons]
Name: "{autoprograms}\{#AppName}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppIconName}"; AppUserModelID: "ScreenAITranslator.Desktop"
Name: "{autoprograms}\{#AppName}\{cm:UninstallApp}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon; IconFilename: "{app}\{#AppIconName}"; AppUserModelID: "ScreenAITranslator.Desktop"

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "ScreenAITranslator"; ValueData: """{app}\{#AppExeName}"" --background"; Tasks: startup; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "ScreenAITranslator"; Tasks: not startup; Flags: deletevalue

[Run]
Filename: "{app}\{#AppExeName}"; Description: "{cm:LaunchApp}"; Flags: nowait postinstall skipifsilent

; User settings and DPAPI ciphertext live outside {app}.
; Uninstall preserves user data, including untouched legacy files, and never launches the program.

[Code]
procedure CurPageChanged(CurPageID: Integer);
begin
  if ActiveLanguage = 'chinesesimplified' then
    WizardForm.CancelButton.Caption := '取消';
end;

procedure CancelButtonClick(CurPageID: Integer; var Cancel, Confirm: Boolean);
var
  Form: TSetupForm;
  Lbl: TNewStaticText;
  YesBtn, NoBtn: TNewButton;
  BtnWidth, BtnTop: Integer;
begin
  if ActiveLanguage = 'english' then
  begin
    Confirm := False;
    Form := CreateCustomForm(ScaleX(360), ScaleY(148), False, True);
    try
      Form.Caption := SetupMessage(msgExitSetupTitle);
      Form.BorderIcons := [biSystemMenu];

      Lbl := TNewStaticText.Create(Form);
      Lbl.Parent := Form;
      Lbl.Left := ScaleX(16);
      Lbl.Top := ScaleY(16);
      Lbl.Width := Form.ClientWidth - ScaleX(32);
      Lbl.WordWrap := True;
      Lbl.AutoSize := True;
      Lbl.Caption := SetupMessage(msgExitSetupMessage);

      BtnTop := Lbl.Top + Lbl.Height + ScaleY(20);
      if BtnTop < ScaleY(108) then
        BtnTop := ScaleY(108);
      Form.ClientHeight := BtnTop + ScaleY(23) + ScaleY(12);

      YesBtn := TNewButton.Create(Form);
      YesBtn.Parent := Form;
      YesBtn.Caption := SetupMessage(msgButtonYes);
      YesBtn.ModalResult := mrYes;

      NoBtn := TNewButton.Create(Form);
      NoBtn.Parent := Form;
      NoBtn.Caption := SetupMessage(msgButtonNo);
      NoBtn.ModalResult := mrNo;
      NoBtn.Cancel := True;
      NoBtn.Default := True;

      BtnWidth := Form.CalculateButtonWidth([YesBtn.Caption, NoBtn.Caption]);
      NoBtn.SetBounds(Form.ClientWidth - ScaleX(12) - BtnWidth, BtnTop, BtnWidth, ScaleY(23));
      YesBtn.SetBounds(NoBtn.Left - ScaleX(6) - BtnWidth, BtnTop, BtnWidth, ScaleY(23));

      Form.FlipAndCenterIfNeeded(True, WizardForm, False);
      Form.ActiveControl := NoBtn;
      Cancel := (Form.ShowModal() = mrYes);
    finally
      Form.Free();
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ConfigPath: String;
  LegacyConfigPath: String;
  UiLang: String;
begin
  if CurStep = ssPostInstall then
  begin
    ConfigPath := ExpandConstant('{localappdata}\DefineTranslate\config.json');
    LegacyConfigPath := ExpandConstant('{localappdata}\ScreenAITranslator\config.json');
    if (not FileExists(ConfigPath)) and (not FileExists(LegacyConfigPath)) then
    begin
      if ActiveLanguage = 'english' then
        UiLang := 'en'
      else
        UiLang := 'zh-CN';
      RegWriteStringValue(HKCU, 'Software\DefineTranslate', 'FirstInstallLanguage', UiLang);
    end;
  end;
end;
