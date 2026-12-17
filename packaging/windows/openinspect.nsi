; Copyright 2026 The OpenInspect Authors
; SPDX-License-Identifier: Apache-2.0
;
; OpenInspect Windows 安装程序脚本（任务 025，NSIS 3 Unicode + Modern UI 2）。
; 注意：压缩方式由 build_installer.ps1 通过命令行 "/XSetCompressor /SOLID /FINAL zlib" 指定，
; 本脚本不写 SetCompressor（LZMA/bzip2 模块许可不在白名单内，且 /FINAL + /WX 下重复设置会报错）。
; 本脚本不设 InstallDir 属性，以便在 .onInit 中区分命令行是否显式传入了 /D=。

!ifndef VERSION
  !error "VERSION must be defined via /DVERSION=..."
!endif
!ifndef STAGE
  !error "STAGE must be defined via /DSTAGE=..."
!endif
!ifndef VC_REDIST
  !error "VC_REDIST must be defined via /DVC_REDIST=..."
!endif
!ifndef VC_REDIST_VERSION
  !error "VC_REDIST_VERSION must be defined via /DVC_REDIST_VERSION=..."
!endif
!ifndef OUTFILE
  !error "OUTFILE must be defined via /DOUTFILE=..."
!endif

Unicode true
RequestExecutionLevel admin
ManifestDPIAware true
AllowSkipFiles off
ShowInstDetails show
ShowUninstDetails show

Name "OpenInspect ${VERSION}"
OutFile "${OUTFILE}"

!define APP_NAME "OpenInspect"
!define SERVICE_NAME "OpenInspect"
!define FIREWALL_RULE "OpenInspect"
!define PUBLISHER "The OpenInspect Authors"
!define REPO_URL "https://github.com/Sunye-0816/OpenInspect"
!define REG_APP_KEY "Software\OpenInspect"
!define REG_UNINST_KEY "SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OpenInspect"
!define REG_VC_KEY "SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64"

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "FileFunc.nsh"
!include "WordFunc.nsh"

!define MUI_ABORTWARNING
!define MUI_COMPONENTSPAGE_SMALLDESC

; 页面顺序：许可证 -> 组件 -> 目录 -> 安装 -> 完成（网络页和建账号在后续 PR 中添加）。
!insertmacro MUI_PAGE_LICENSE "${STAGE}\core\licenses\OpenInspect\LICENSE"
!insertmacro MUI_PAGE_COMPONENTS
!define MUI_PAGE_CUSTOMFUNCTION_PRE DirectoryPagePre
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE DirectoryPageLeave
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"

VIProductVersion "${VERSION}.0"
VIFileVersion "${VERSION}.0"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "ProductName" "${APP_NAME}"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "FileVersion" "${VERSION}.0"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "FileDescription" "OpenInspect 安装程序"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "LegalCopyright" "Copyright 2026 The OpenInspect Authors"
VIAddVersionKey /LANG=${LANG_SIMPCHINESE} "CompanyName" "${PUBLISHER}"

Var IsUpgrade
Var PrevInstallDir
Var DataDir
Var EdgePath

; 去掉路径末尾多余的反斜杠（保留盘符根如 C:\），便于升级时比对目录。
Function StripTrailingSlash
  Exch $0
  Push $1
  Push $2
  ${Do}
    StrLen $1 $0
    ${If} $1 <= 3
      ${ExitDo}
    ${EndIf}
    StrCpy $2 $0 1 -1
    ${If} $2 != "\"
      ${ExitDo}
    ${EndIf}
    IntOp $1 $1 - 1
    StrCpy $0 $0 $1
  ${Loop}
  Pop $2
  Pop $1
  Exch $0
FunctionEnd

; 检查字符串是否包含非 ASCII 字符：当且仅当纯 ASCII 时 UTF-8 字节数等于 UTF-16 字符数。
Function HasNonAscii
  Exch $0
  Push $1
  Push $2
  StrLen $1 $0
  ${If} $1 == 0
    StrCpy $0 0
  ${Else}
    System::Call 'kernel32::WideCharToMultiByte(i 65001, i 0, w r0, i r1, p 0, i 0, p 0, p 0) i.r2'
    ${If} $2 == $1
      StrCpy $0 0
    ${Else}
      StrCpy $0 1
    ${EndIf}
  ${EndIf}
  Pop $2
  Pop $1
  Exch $0
FunctionEnd

; 读取当前注册表视图下 VC++ 14.0 x64 运行库版本号；未安装或读取失败返回 "0.0.0.0"。
Function ReadVcRedistVersion
  Push $1
  Push $2
  Push $3
  Push $4
  ClearErrors
  ReadRegDWORD $1 HKLM "${REG_VC_KEY}" "Major"
  ReadRegDWORD $2 HKLM "${REG_VC_KEY}" "Minor"
  ReadRegDWORD $3 HKLM "${REG_VC_KEY}" "Bld"
  ReadRegDWORD $4 HKLM "${REG_VC_KEY}" "Rbld"
  ${If} ${Errors}
    StrCpy $0 "0.0.0.0"
  ${Else}
    StrCpy $0 "$1.$2.$3.$4"
  ${EndIf}
  Pop $4
  Pop $3
  Pop $2
  Pop $1
FunctionEnd

; 按顺序查找 msedge.exe：64/32 位 App Paths -> ProgramFiles(x86) -> ProgramFiles64。
Function FindEdge
  StrCpy $EdgePath ""
  SetRegView 64
  ClearErrors
  ReadRegStr $0 HKLM "SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\msedge.exe" ""
  ${IfNot} ${Errors}
    ${If} ${FileExists} "$0"
      StrCpy $EdgePath "$0"
      Return
    ${EndIf}
  ${EndIf}

  SetRegView 32
  ClearErrors
  ReadRegStr $0 HKLM "SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\msedge.exe" ""
  SetRegView 64
  ${IfNot} ${Errors}
    ${If} ${FileExists} "$0"
      StrCpy $EdgePath "$0"
      Return
    ${EndIf}
  ${EndIf}

  ${If} ${FileExists} "$PROGRAMFILES32\Microsoft\Edge\Application\msedge.exe"
    StrCpy $EdgePath "$PROGRAMFILES32\Microsoft\Edge\Application\msedge.exe"
    Return
  ${EndIf}
  ${If} ${FileExists} "$PROGRAMFILES64\Microsoft\Edge\Application\msedge.exe"
    StrCpy $EdgePath "$PROGRAMFILES64\Microsoft\Edge\Application\msedge.exe"
  ${EndIf}
FunctionEnd

; 执行命令行并在失败时写日志、弹窗（静默时跳过）并以退出码 2 中止。
!macro EXEC_OR_ABORT CMD FAIL_LABEL
  nsExec::ExecToStack '${CMD}'
  Pop $0
  Pop $1
  ${If} $0 != "0"
    DetailPrint "${FAIL_LABEL}（$0）：$1"
    MessageBox MB_OK|MB_ICONSTOP "${FAIL_LABEL}（退出码 $0）：$\r$\n$1" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}
!macroend

; 等 bin\ 下的文件都没人占着：整个目录能改名才算。改名成功后删掉 bin.old；
; 超时就报错退出，这时旧版本原样不动。
!macro WAIT_BIN_RELEASED ERR_MSG
  RMDir /r "$INSTDIR\bin.old"
  StrCpy $0 0
  ${DoWhile} $0 < 120
    ${IfNot} ${FileExists} "$INSTDIR\bin\*.*"
      ${ExitDo}
    ${EndIf}
    ClearErrors
    Rename "$INSTDIR\bin" "$INSTDIR\bin.old"
    ${IfNot} ${Errors}
      ${ExitDo}
    ${EndIf}
    Sleep 500
    IntOp $0 $0 + 1
  ${Loop}
  ${If} ${FileExists} "$INSTDIR\bin\*.*"
    DetailPrint "${ERR_MSG}"
    MessageBox MB_OK|MB_ICONSTOP "${ERR_MSG}" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}
  RMDir /r "$INSTDIR\bin.old"
!macroend

Function .onInit
  SetRegView 64
  SetShellVarContext all

  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "OpenInspect 只支持 64 位 Windows。" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}
  ${IfNot} ${AtLeastWin10}
    MessageBox MB_OK|MB_ICONSTOP "OpenInspect 需要 Windows 10 或更高版本。" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}

  UserInfo::GetAccountType
  Pop $0
  ${If} $0 != "Admin"
    MessageBox MB_OK|MB_ICONSTOP "安装 OpenInspect 需要管理员权限，请以管理员身份运行。" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}

  StrCpy $IsUpgrade 0
  ClearErrors
  ReadRegStr $PrevInstallDir HKLM "${REG_APP_KEY}" "InstallDir"
  ${If} ${Errors}
    StrCpy $PrevInstallDir ""
  ${EndIf}

  ${If} $PrevInstallDir != ""
    Push $PrevInstallDir
    Call StripTrailingSlash
    Pop $PrevInstallDir
    ${If} ${FileExists} "$PrevInstallDir\bin\oi_station.exe"
      StrCpy $IsUpgrade 1
    ${EndIf}
  ${EndIf}

  ${If} $IsUpgrade == 1
    ${If} $INSTDIR == ""
      StrCpy $INSTDIR $PrevInstallDir
    ${Else}
      Push $INSTDIR
      Call StripTrailingSlash
      Pop $0
      ${If} $0 != $PrevInstallDir
        MessageBox MB_OK|MB_ICONSTOP "本机已安装 OpenInspect 到 $PrevInstallDir。要更换安装目录，请先卸载旧版本。" /SD IDOK
        SetErrorLevel 2
        Abort
      ${EndIf}
      StrCpy $INSTDIR $PrevInstallDir
    ${EndIf}
  ${Else}
    ${If} $INSTDIR == ""
      ${If} $PrevInstallDir != ""
        StrCpy $INSTDIR $PrevInstallDir
      ${Else}
        StrCpy $INSTDIR "$PROGRAMFILES64\${APP_NAME}"
      ${EndIf}
    ${EndIf}
  ${EndIf}

  ; Windows 10 1903（18362）起才支持清单中的 UTF-8 活动代码页；静默安装时在此提前校验。
  ${If} ${Silent}
    ${IfNot} ${AtLeastBuild} 18362
      Push $INSTDIR
      Call HasNonAscii
      Pop $0
      ${If} $0 == 1
        SetErrorLevel 2
        Abort
      ${EndIf}
    ${EndIf}
  ${EndIf}
FunctionEnd

Function DirectoryPagePre
  ${If} $IsUpgrade == 1
    Abort
  ${EndIf}
FunctionEnd

Function DirectoryPageLeave
  ${IfNot} ${AtLeastBuild} 18362
    Push $INSTDIR
    Call HasNonAscii
    Pop $0
    ${If} $0 == 1
      MessageBox MB_OK|MB_ICONSTOP "当前 Windows 版本低于 1903，安装目录不能包含中文或其它非 ASCII 字符。" /SD IDOK
      Abort
    ${EndIf}
  ${EndIf}
FunctionEnd

; ---------------------------------------------------------------------------
; 1. 隐藏 Section（最先执行）：检查并按需安装 VC++ 运行库
; ---------------------------------------------------------------------------
Section "-VcRedist"
  DetailPrint "正在检查 Microsoft Visual C++ 运行库..."
  SetRegView 32
  Call ReadVcRedistVersion
  StrCpy $R0 $0
  SetRegView 64
  Call ReadVcRedistVersion
  StrCpy $R1 $0

  ${VersionCompare} $R0 $R1 $R2
  ${If} $R2 == 2
    StrCpy $R0 $R1
  ${EndIf}

  ${VersionCompare} $R0 "${VC_REDIST_VERSION}" $R2
  ${If} $R2 == 2
    InitPluginsDir
    File "/oname=$PLUGINSDIR\vc_redist.x64.exe" "${VC_REDIST}"
    DetailPrint "正在安装 Microsoft Visual C++ 运行库（${VC_REDIST_VERSION}）..."
    ClearErrors
    StrCpy $R3 "-1"
    ExecWait '"$PLUGINSDIR\vc_redist.x64.exe" /install /quiet /norestart' $R3
    ${If} ${Errors}
      DetailPrint "无法启动 Microsoft Visual C++ 运行库安装程序。"
      MessageBox MB_OK|MB_ICONSTOP "无法启动 Microsoft Visual C++ 运行库安装程序。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${ElseIf} $R3 == 0
      DetailPrint "Microsoft Visual C++ 运行库安装完成。"
    ${ElseIf} $R3 == 1638
      DetailPrint "系统已安装更新版本的 Microsoft Visual C++ 运行库。"
    ${ElseIf} $R3 == 3010
      DetailPrint "Microsoft Visual C++ 运行库已安装，需要重启电脑生效。"
      SetRebootFlag true
    ${Else}
      DetailPrint "Microsoft Visual C++ 运行库安装失败（退出码 $R3）。"
      MessageBox MB_OK|MB_ICONSTOP "安装 Microsoft Visual C++ 运行库失败（退出码 $R3）。详细日志位于 %TEMP% 目录下的 dd_vcredist_*.log。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${Else}
    DetailPrint "Microsoft Visual C++ 运行库已满足要求（当前 $R0 >= ${VC_REDIST_VERSION}）。"
  ${EndIf}
SectionEnd

; ---------------------------------------------------------------------------
; 2. 隐藏 Section：升级时停止旧服务并清理四个程序子目录
; ---------------------------------------------------------------------------
Section "-StopOldVersion"
  ${If} $IsUpgrade == 1
    SetRegView 64
    ClearErrors
    ReadRegStr $0 HKLM "SYSTEM\CurrentControlSet\Services\${SERVICE_NAME}" "ImagePath"
    ${IfNot} ${Errors}
      DetailPrint "正在停止旧版 ${SERVICE_NAME} 服务..."
      nsExec::ExecToStack '"$WINDIR\Sysnative\sc.exe" stop ${SERVICE_NAME}'
      Pop $0
      Pop $1
    ${EndIf}

    DetailPrint "正在等待旧版进程退出..."
    !insertmacro WAIT_BIN_RELEASED "有程序正在用 OpenInspect 的文件（比如开着的 oi_cli），关掉以后再装。"

    DetailPrint "正在清理旧版程序文件..."
    RMDir /r "$INSTDIR\ui"
    RMDir /r "$INSTDIR\licenses"
    RMDir /r "$INSTDIR\examples"
  ${EndIf}
SectionEnd

; ---------------------------------------------------------------------------
; 3. 安装各组件文件
; ---------------------------------------------------------------------------
Section "核心和界面" SecCore
  SectionIn RO
  DetailPrint "正在安装核心程序、界面与许可证..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\core\*"
  WriteUninstaller "$INSTDIR\uninstall.exe"
SectionEnd

Section "GigE 相机（Aravis）" SecCamera
  DetailPrint "正在安装 GigE 相机驱动（Aravis）..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\camera\*"
SectionEnd

Section "ONNX Runtime" SecOnnxRuntime
  DetailPrint "正在安装 ONNX Runtime 推理后端..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\onnxruntime\*"
SectionEnd

Section "OpenVINO" SecOpenVino
  DetailPrint "正在安装 OpenVINO 推理后端..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\openvino\*"
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} "OpenInspect 检测服务（oi_station）、命令行工具（oi_cli）、核心库、网页界面、基础插件与许可证文件（必装）。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCamera} "Aravis GigE Vision 相机驱动插件（acquire.aravis）及其运行库，含模拟相机 Fake_1。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecOnnxRuntime} "ONNX Runtime 推理后端插件（infer.onnxruntime）及官方运行库。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecOpenVino} "OpenVINO 推理后端插件（infer.openvino）及 Intel CPU/GPU 运行库。"
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ---------------------------------------------------------------------------
; 4. 隐藏 Section（收尾）：数据目录权限、示例、服务、防火墙、开始菜单、注册表
; ---------------------------------------------------------------------------
Section "-Finalize"
  SetRegView 64
  SetShellVarContext all
  StrCpy $DataDir "$APPDATA\${APP_NAME}"

  ; 4.1 数据目录及权限（SYSTEM、Administrators 完全控制，Users 只读）
  DetailPrint "正在配置数据目录：$DataDir"
  CreateDirectory "$DataDir"
  !insertmacro EXEC_OR_ABORT '"$WINDIR\Sysnative\icacls.exe" "$DataDir" /inheritance:r /grant:r *S-1-5-18:(OI)(CI)F *S-1-5-32-544:(OI)(CI)F *S-1-5-32-545:(OI)(CI)RX' "设置数据目录权限失败"

  ${IfNot} ${FileExists} "$DataDir\station.json"
    DetailPrint "正在复制示例工位与流程到数据目录..."
    CopyFiles /SILENT "$INSTDIR\examples\*.*" "$DataDir"
    ${IfNot} ${FileExists} "$DataDir\station.json"
      DetailPrint "复制示例工位文件失败。"
      MessageBox MB_OK|MB_ICONSTOP "复制示例工位文件到 $DataDir 失败。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${Else}
    DetailPrint "保留已有工位文件：$DataDir\station.json"
  ${EndIf}

  CreateDirectory "$DataDir\flows"
  CreateDirectory "$DataDir\models"
  CreateDirectory "$DataDir\data"
  CreateDirectory "$DataDir\logs"

  ${IfNot} ${FileExists} "$DataDir\users.json"
    DetailPrint "正在初始化空账号文件：$DataDir\users.json"
    FileOpen $0 "$DataDir\users.json" w
    FileWrite $0 '{"format":"openinspect.users","version":1,"users":[]}$\n'
    FileClose $0
  ${EndIf}

  ; 4.2 注册并启动 Windows 服务
  DetailPrint "正在注册 Windows 服务 ${SERVICE_NAME}..."
  !insertmacro EXEC_OR_ABORT '"$INSTDIR\bin\oi_station.exe" --install-service "$DataDir\station.json" --plugins "$INSTDIR\bin\plugins" --ui-dir "$INSTDIR\ui" --users "$DataDir\users.json" --data-dir "$DataDir\data" --log-file "$DataDir\logs\oi_station.log" --auto-start' "注册 OpenInspect Windows 服务失败"

  DetailPrint "正在启动服务 ${SERVICE_NAME}..."
  !insertmacro EXEC_OR_ABORT '"$WINDIR\Sysnative\sc.exe" start ${SERVICE_NAME}' "启动 OpenInspect 服务失败"

  ; 4.3 防火墙规则（先删同名旧规则再建，保证正好一条，仅专用网络和域网络）
  DetailPrint "正在配置 Windows 防火墙规则..."
  nsExec::ExecToStack '"$WINDIR\Sysnative\netsh.exe" advfirewall firewall delete rule name="${FIREWALL_RULE}"'
  Pop $0
  Pop $1
  !insertmacro EXEC_OR_ABORT '"$WINDIR\Sysnative\netsh.exe" advfirewall firewall add rule name="${FIREWALL_RULE}" dir=in action=allow program="$INSTDIR\bin\oi_station.exe" enable=yes profile=private,domain' "添加防火墙规则失败"

  ; 4.4 开始菜单快捷方式（所有用户）
  DetailPrint "正在创建开始菜单快捷方式..."
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  Call FindEdge
  SetOutPath "$INSTDIR"
  ${If} $EdgePath != ""
    Delete "$SMPROGRAMS\${APP_NAME}\OpenInspect.url"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\OpenInspect.lnk" "$EdgePath" "--app=http://127.0.0.1:8640/"
  ${Else}
    Delete "$SMPROGRAMS\${APP_NAME}\OpenInspect.lnk"
    FileOpen $0 "$SMPROGRAMS\${APP_NAME}\OpenInspect.url" w
    FileWrite $0 "[InternetShortcut]$\r$\nURL=http://127.0.0.1:8640/$\r$\n"
    FileClose $0
  ${EndIf}
  SetOutPath "$DataDir"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\打开数据目录.lnk" "$DataDir"
  SetOutPath "$INSTDIR"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\卸载 OpenInspect.lnk" "$INSTDIR\uninstall.exe"

  ; 4.5 写注册表（64 位视图）
  DetailPrint "正在写入卸载与应用配置注册表..."
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${REG_UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegStr HKLM "${REG_UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayIcon" "$INSTDIR\uninstall.exe"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "URLInfoAbout" "${REPO_URL}"
  WriteRegDWORD HKLM "${REG_UNINST_KEY}" "EstimatedSize" $0
  WriteRegDWORD HKLM "${REG_UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${REG_UNINST_KEY}" "NoRepair" 1

  WriteRegStr HKLM "${REG_APP_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "${REG_APP_KEY}" "Version" "${VERSION}"
  DetailPrint "安装完成。"
SectionEnd

; ---------------------------------------------------------------------------
; 卸载程序
; ---------------------------------------------------------------------------
Function un.onInit
  SetRegView 64
  SetShellVarContext all

  UserInfo::GetAccountType
  Pop $0
  ${If} $0 != "Admin"
    MessageBox MB_OK|MB_ICONSTOP "卸载 OpenInspect 需要管理员权限，请以管理员身份运行。" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}
FunctionEnd

Section "Uninstall"
  SetRegView 64
  SetShellVarContext all

  ; 1. 停下并删除 Windows 服务
  DetailPrint "正在停止并卸载服务 ${SERVICE_NAME}..."
  ${If} ${FileExists} "$INSTDIR\bin\oi_station.exe"
    nsExec::ExecToStack '"$INSTDIR\bin\oi_station.exe" --uninstall-service'
    Pop $0
    Pop $1
  ${EndIf}
  ClearErrors
  ReadRegStr $0 HKLM "SYSTEM\CurrentControlSet\Services\${SERVICE_NAME}" "ImagePath"
  ${IfNot} ${Errors}
    nsExec::ExecToStack '"$WINDIR\Sysnative\sc.exe" stop ${SERVICE_NAME}'
    Pop $0
    Pop $1
    nsExec::ExecToStack '"$WINDIR\Sysnative\sc.exe" delete ${SERVICE_NAME}'
    Pop $0
    Pop $1
  ${EndIf}

  ; 2. 等旧进程完全释放 bin\ 目录（切走工作目录免得自身占用 $INSTDIR）
  DetailPrint "正在等待进程退出..."
  SetOutPath "$TEMP"
  !insertmacro WAIT_BIN_RELEASED "有程序正在用 OpenInspect 的文件（比如开着的 oi_cli），关掉以后再卸载。"

  ; 3. 删防火墙规则
  DetailPrint "正在删除防火墙规则..."
  nsExec::ExecToStack '"$WINDIR\Sysnative\netsh.exe" advfirewall firewall delete rule name="${FIREWALL_RULE}"'
  Pop $0
  Pop $1

  ; 4. 删开始菜单快捷方式
  DetailPrint "正在删除开始菜单快捷方式..."
  RMDir /r "$SMPROGRAMS\${APP_NAME}"

  ; 5. 删注册表项
  DetailPrint "正在清理注册表..."
  DeleteRegKey HKLM "${REG_UNINST_KEY}"
  DeleteRegKey HKLM "${REG_APP_KEY}"

  ; 6. 删剩余程序目录与卸载程序，最后仅当空时删除 $INSTDIR
  DetailPrint "正在删除程序文件..."
  RMDir /r "$INSTDIR\ui"
  RMDir /r "$INSTDIR\licenses"
  RMDir /r "$INSTDIR\examples"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  ; 7. 数据目录：静默卸载一律保留；交互卸载询问，默认否
  StrCpy $0 "$APPDATA\${APP_NAME}"
  ${If} ${FileExists} "$0\*.*"
    MessageBox MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2 "也删除数据目录 $0 吗？里面有工位文件、流程、模型、账号和运行记录，删了不能恢复。" /SD IDNO IDYES un_del_data
    Goto un_keep_data
    un_del_data:
      DetailPrint "正在删除数据目录：$0"
      RMDir /r "$0"
    un_keep_data:
  ${EndIf}
  DetailPrint "卸载完成。"
SectionEnd
