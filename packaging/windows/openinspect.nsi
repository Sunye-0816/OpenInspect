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
!define DEFAULT_PORT "8640"

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "FileFunc.nsh"
!include "WordFunc.nsh"
!include "Sections.nsh"
!include "nsDialogs.nsh"

!define MUI_ABORTWARNING
!define MUI_COMPONENTSPAGE_SMALLDESC

; 页面顺序：许可证 -> 组件 -> 目录 -> 网络 -> 安装 -> 完成。
!insertmacro MUI_PAGE_LICENSE "${STAGE}\core\licenses\OpenInspect\LICENSE"
!insertmacro MUI_PAGE_COMPONENTS
!define MUI_PAGE_CUSTOMFUNCTION_PRE DirectoryPagePre
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE DirectoryPageLeave
!insertmacro MUI_PAGE_DIRECTORY
Page custom NetworkPageCreate NetworkPageLeave
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "现在建第一个管理员账号"
!define MUI_FINISHPAGE_RUN_FUNCTION FinishRunAddAdmin
!define MUI_PAGE_CUSTOMFUNCTION_SHOW FinishPageShow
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
Var OptLan
Var OptPort
Var OptTraining
Var OptGpu
Var OptOcr
Var OptPython
Var EffectiveLan
Var HasAnyUsers
Var NetworkDialog
Var CtlLanCheck
Var CtlPortInput
Var ServiceStopped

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

; 校验端口文本是否为 1024~65535 的纯十进制整数，返回 1（有效）或 0（无效）。
Function IsValidPort
  Exch $0
  Push $1
  IntOp $1 $0 + 0
  ${If} $0 != ""
  ${AndIf} "$1" == "$0"
  ${AndIf} $1 >= 1024
  ${AndIf} $1 <= 65535
    StrCpy $0 1
  ${Else}
    StrCpy $0 0
  ${EndIf}
  Pop $1
  Exch $0
FunctionEnd

; 判断子串（栈顶）是否出现在源串（次栈顶）中：返回 1 或 0。
Function StrContains
  Exch $1 ; needle
  Exch
  Exch $0 ; haystack
  Push $2
  Push $3
  Push $4
  Push $5
  Push $6
  StrLen $2 $0
  StrLen $3 $1
  StrCpy $4 0
  IntOp $5 $2 - $3
  ${If} $3 == 0
    StrCpy $0 1
  ${ElseIf} $5 < 0
    StrCpy $0 0
  ${Else}
    ${DoWhile} $4 <= $5
      StrCpy $6 $0 $3 $4
      ${If} $6 == $1
        StrCpy $0 1
        ${ExitDo}
      ${EndIf}
      IntOp $4 $4 + 1
    ${Loop}
    ${If} $4 > $5
      StrCpy $0 0
    ${EndIf}
  ${EndIf}
  Pop $6
  Pop $5
  Pop $4
  Pop $3
  Pop $2
  Exch $0
  Exch
  Pop $1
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

; 调用 oi_station --users ... --list-users 检查数据目录里是否已有账号（写入 $HasAnyUsers）。
; 注意：账号列表为空时 --list-users 仍返回 0，但输出以 "no users in " 开头。
Function CheckHasUsers
  StrCpy $HasAnyUsers 0
  ${IfNot} ${FileExists} "$DataDir\users.json"
    Return
  ${EndIf}
  nsExec::ExecToStack '"$INSTDIR\bin\oi_station.exe" --users "$DataDir\users.json" --list-users'
  Pop $0
  Pop $1
  ${If} $0 == "0"
  ${AndIf} $1 != ""
    Push $1
    Push "no users in"
    Call StrContains
    Pop $2
    ${If} $2 == 0
      StrCpy $HasAnyUsers 1
    ${EndIf}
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
; 超时就报错退出，这时旧版本原样不动。正在运行的 exe 挡不住改名（Windows 允许给它所在的目录改名），
; 所以服务要先用 StopServiceAndWait 等它真的停下。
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

; 停下服务 ${SERVICE_NAME}，等 SCM 报 STOPPED、服务进程也退出以后再返回，这时 $ServiceStopped 为 1（没装这个服务
; 也算停好了）；2 分钟还没停下、或者停下以后进程 30 秒还没退出时为 0。只发停止命令不等不行：CI 上见过旧服务还在
; STOP_PENDING（正在写完日志、关掉运行），安装程序已经换好文件，接着 sc start 就失败了。
Function StopServiceAndWait
  Push $R0
  Push $R1
  Push $R2
  Push $R3
  Push $R4
  Push $R5
  Push $R6
  StrCpy $ServiceStopped 1
  StrCpy $R5 0 ; 服务进程号，停下以后 SCM 就不报了，所以停的过程中记下来
  System::Call 'advapi32::OpenSCManagerW(p 0, p 0, i 0x1) p.R0' ; SC_MANAGER_CONNECT
  ${If} $R0 != 0
    ; SERVICE_QUERY_STATUS | SERVICE_STOP
    System::Call 'advapi32::OpenServiceW(p R0, w "${SERVICE_NAME}", i 0x24) p.R1'
    ${If} $R1 != 0
      ; SERVICE_STATUS_PROCESS：9 个 DWORD。ControlService 往里写的 SERVICE_STATUS 是它的前 7 个。
      System::Alloc 36
      Pop $R2
      StrCpy $R3 0
      ${Do}
        System::Call 'advapi32::QueryServiceStatusEx(p R1, i 0, p R2, i 36, *i .R6) i.R4'
        ${If} $R4 = 0
          ${ExitDo} ; 查不了（比如服务刚被删掉）：当作停了
        ${EndIf}
        IntPtrOp $R6 $R2 + 28 ; dwProcessId
        System::Call '*$R6(i .R6)'
        ${If} $R6 <> 0
          StrCpy $R5 $R6
        ${EndIf}
        IntPtrOp $R4 $R2 + 4 ; dwCurrentState
        System::Call '*$R4(i .R4)'
        ${If} $R4 = 1 ; SERVICE_STOPPED
          ${ExitDo}
        ${EndIf}
        ; 不在 STOP_PENDING 就发 SERVICE_CONTROL_STOP：正在启动（START_PENDING）时服务不收，下一轮再发。
        ${If} $R4 <> 3
          System::Call 'advapi32::ControlService(p R1, i 1, p R2) i.R4'
        ${EndIf}
        ${If} $R3 >= 480 ; 每次 250 毫秒，共 2 分钟
          StrCpy $ServiceStopped 0
          ${ExitDo}
        ${EndIf}
        Sleep 250
        IntOp $R3 $R3 + 1
      ${Loop}
      System::Free $R2
      System::Call 'advapi32::CloseServiceHandle(p R1)'
    ${EndIf}
    System::Call 'advapi32::CloseServiceHandle(p R0)'
  ${EndIf}
  ; 报了 STOPPED 以后进程还要收尾（卸载插件、关文件）：按进程号等它退出（SYNCHRONIZE），最多 30 秒。
  ${If} $ServiceStopped = 1
  ${AndIf} $R5 <> 0
    System::Call 'kernel32::OpenProcess(i 0x100000, i 0, i R5) p.R0'
    ${If} $R0 != 0
      System::Call 'kernel32::WaitForSingleObject(p R0, i 30000) i.R4'
      System::Call 'kernel32::CloseHandle(p R0)'
      ${If} $R4 <> 0 ; 不是 WAIT_OBJECT_0
        StrCpy $ServiceStopped 0
      ${EndIf}
    ${EndIf}
  ${EndIf}
  Pop $R6
  Pop $R5
  Pop $R4
  Pop $R3
  Pop $R2
  Pop $R1
  Pop $R0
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
    DetailPrint "正在停止旧版 ${SERVICE_NAME} 服务..."
    Call StopServiceAndWait
    ${If} $ServiceStopped != 1
      DetailPrint "旧版 ${SERVICE_NAME} 服务没有按时停下。"
      MessageBox MB_OK|MB_ICONSTOP "OpenInspect 服务 2 分钟内没有停下来，过一会儿再装。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}

    DetailPrint "正在等待旧版进程退出..."
    !insertmacro WAIT_BIN_RELEASED "有程序正在用 OpenInspect 的文件（比如开着的 oi_cli），关掉以后再装。"

    DetailPrint "正在清理旧版程序文件..."
    RMDir /r "$INSTDIR\ui"
    RMDir /r "$INSTDIR\licenses"
    RMDir /r "$INSTDIR\examples"
    RMDir /r "$INSTDIR\training"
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

Section "工业相机（网口、USB3）" SecCamera
  DetailPrint "正在安装工业相机组件（Aravis）..."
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

; 默认勾上：装好就能读字，不用联网。
Section "文字识别（OCR）" SecOcr
  DetailPrint "正在安装文字识别的模型..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\ocr\*"
SectionEnd

; 默认不勾：装了 NVIDIA 显卡（GTX 16、RTX 20 系列以后）的电脑才要。NVIDIA 的运行库不在安装包里，由用户在界面里装。
Section /o "NVIDIA 显卡推理" SecTensorRt
  DetailPrint "正在安装 NVIDIA 显卡推理后端..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\tensorrt\*"
SectionEnd

; 默认不勾：只有训练用的电脑要装，工控机不装。
Section /o "模型训练" SecTraining
  DetailPrint "正在安装模型训练工具..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\training\*"
SectionEnd

; 默认不勾：装了它，管理员就能在界面里写程序、在这台电脑上运行，不需要的不装。
Section /o "Python 算子" SecPython
  DetailPrint "正在安装 Python 算子的运行环境..."
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\python\*"
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} "OpenInspect 检测服务（oi_station）、命令行工具（oi_cli）、核心库、网页界面、基础插件与许可证文件（必装）。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCamera} "接 GigE Vision 和 USB3 Vision 相机的插件（acquire.aravis）及其运行库，含模拟相机 Fake_1。USB3 相机第一次用要换驱动，见安装指南。也能通过相机厂商自己的驱动（GenTL）取图，厂商软件要另外装。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecOnnxRuntime} "ONNX Runtime 推理后端插件（infer.onnxruntime）及官方运行库。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecOpenVino} "OpenVINO 推理后端插件（infer.openvino）及 Intel CPU/GPU 运行库。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecOcr} "“读文字（深度学习）”用的模型 PP-OCRv6（微型、小、中三种，约 176 MB），能读中文、英文和数字。不读文字的电脑可以不勾。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecTensorRt} "让模型在 NVIDIA 显卡（GTX 16、RTX 20 系列或更新）上跑。装好以后，管理员在界面的“模型”页装 NVIDIA 的运行库（另外下载，约 76 MB），再打开“显卡加速”。没有这种显卡的电脑不用勾。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecTraining} "在这台电脑上训练模型、转换权重。装好以后，管理员在界面的“模型”页点“安装训练环境”（联网下载 PyTorch 等，几 GB）。产线上的工控机不用勾。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecPython} "用 Python 写自己的检测算子，和自带的一样在流程里用。带 Python、numpy 和 OpenCV，约 200 MB，不用联网，也不用另外装 Python。只有管理员能存脚本。不写算子的电脑不用勾。"
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ---------------------------------------------------------------------------
; 4. 隐藏 Section（收尾）：数据目录权限、示例、账号/局域网、服务、防火墙、开始菜单、注册表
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

  ; 4.2 检查账号状态并决定局域网监听是否生效（必须在注册服务前确认，监听 0.0.0.0 需要至少一个账号）
  Call CheckHasUsers
  StrCpy $EffectiveLan $OptLan
  ${If} $EffectiveLan == 1
  ${AndIf} $HasAnyUsers == 0
    ${If} ${Silent}
      DetailPrint "静默安装时尚无登录账号，局域网访问改为仅限本机。"
      StrCpy $EffectiveLan 0
    ${Else}
      MessageBox MB_YESNO|MB_ICONQUESTION "允许别的电脑访问之前，要先建一个管理员账号。现在建吗？" /SD IDNO IDYES lan_create_admin
      Goto lan_check_again
      lan_create_admin:
        DetailPrint "正在打开窗口创建第一个管理员账号..."
        ExecWait '"$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\bin\add-user.ps1" -FirstAdmin'
        Call CheckHasUsers
      lan_check_again:
      ${If} $HasAnyUsers == 0
        MessageBox MB_OK|MB_ICONINFORMATION "这次先只允许本机访问。建好账号以后再运行一次安装程序，把这一项勾上。" /SD IDOK
        DetailPrint "尚未创建登录账号，本次先只允许本机访问。"
        StrCpy $EffectiveLan 0
      ${EndIf}
    ${EndIf}
  ${EndIf}

  ; 4.3 拼装网络附加参数并注册、启动 Windows 服务
  StrCpy $R5 ""
  ${If} $EffectiveLan == 1
    StrCpy $R5 "$R5 --listen 0.0.0.0"
    ReadEnvStr $0 "COMPUTERNAME"
    ${If} $0 != ""
      StrCpy $R5 '$R5 --allow-host "$0"'
    ${EndIf}
  ${EndIf}
  ${If} $OptPort != "${DEFAULT_PORT}"
    StrCpy $R5 "$R5 --port $OptPort"
  ${EndIf}

  ${If} ${SectionIsSelected} ${SecTraining}
    StrCpy $R5 '$R5 --training-tools "$INSTDIR\training"'
  ${EndIf}

  DetailPrint "正在注册 Windows 服务 ${SERVICE_NAME}..."
  !insertmacro EXEC_OR_ABORT '"$INSTDIR\bin\oi_station.exe" --install-service "$DataDir\station.json" --plugins "$INSTDIR\bin\plugins" --ui-dir "$INSTDIR\ui" --users "$DataDir\users.json" --data-dir "$DataDir\data" --log-file "$DataDir\logs\oi_station.log"$R5 --auto-start' "注册 OpenInspect Windows 服务失败"

  DetailPrint "正在启动服务 ${SERVICE_NAME}..."
  !insertmacro EXEC_OR_ABORT '"$WINDIR\Sysnative\sc.exe" start ${SERVICE_NAME}' "启动 OpenInspect 服务失败"

  ; 4.4 防火墙规则（先删同名旧规则再建，保证正好一条，仅专用网络和域网络）
  DetailPrint "正在配置 Windows 防火墙规则..."
  nsExec::ExecToStack '"$WINDIR\Sysnative\netsh.exe" advfirewall firewall delete rule name="${FIREWALL_RULE}"'
  Pop $0
  Pop $1
  !insertmacro EXEC_OR_ABORT '"$WINDIR\Sysnative\netsh.exe" advfirewall firewall add rule name="${FIREWALL_RULE}" dir=in action=allow program="$INSTDIR\bin\oi_station.exe" enable=yes profile=private,domain' "添加防火墙规则失败"

  ; 4.5 开始菜单快捷方式（所有用户）
  DetailPrint "正在创建开始菜单快捷方式..."
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  Call FindEdge
  SetOutPath "$INSTDIR"
  ${If} $EdgePath != ""
    Delete "$SMPROGRAMS\${APP_NAME}\OpenInspect.url"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\OpenInspect.lnk" "$EdgePath" "--app=http://127.0.0.1:$OptPort/"
  ${Else}
    Delete "$SMPROGRAMS\${APP_NAME}\OpenInspect.lnk"
    FileOpen $0 "$SMPROGRAMS\${APP_NAME}\OpenInspect.url" w
    FileWrite $0 "[InternetShortcut]$\r$\nURL=http://127.0.0.1:$OptPort/$\r$\n"
    FileClose $0
  ${EndIf}
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\添加账号.lnk" "$WINDIR\System32\WindowsPowerShell\v1.0\powershell.exe" '-NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\bin\add-user.ps1"'
  SetOutPath "$DataDir"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\打开数据目录.lnk" "$DataDir"
  SetOutPath "$INSTDIR"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\卸载 OpenInspect.lnk" "$INSTDIR\uninstall.exe"

  ; 4.6 记录所选可选组件并写注册表（64 位视图）
  StrCpy $R6 ""
  ${If} ${SectionIsSelected} ${SecCamera}
    StrCpy $R6 "camera"
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecOnnxRuntime}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,onnxruntime"
    ${Else}
      StrCpy $R6 "onnxruntime"
    ${EndIf}
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecOpenVino}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,openvino"
    ${Else}
      StrCpy $R6 "openvino"
    ${EndIf}
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecOcr}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,ocr"
    ${Else}
      StrCpy $R6 "ocr"
    ${EndIf}
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecTensorRt}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,tensorrt"
    ${Else}
      StrCpy $R6 "tensorrt"
    ${EndIf}
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecTraining}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,training"
    ${Else}
      StrCpy $R6 "training"
    ${EndIf}
  ${EndIf}
  ${If} ${SectionIsSelected} ${SecPython}
    ${If} $R6 != ""
      StrCpy $R6 "$R6,python"
    ${Else}
      StrCpy $R6 "python"
    ${EndIf}
  ${EndIf}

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
  WriteRegDWORD HKLM "${REG_APP_KEY}" "Lan" $EffectiveLan
  WriteRegDWORD HKLM "${REG_APP_KEY}" "Port" $OptPort
  WriteRegStr HKLM "${REG_APP_KEY}" "Components" "$R6"
  WriteRegDWORD HKLM "${REG_APP_KEY}" "OcrOffered" 1
  DetailPrint "安装完成。"
SectionEnd

; ---------------------------------------------------------------------------
; 安装初始化与自定义页面回调（放在各 Section 之后以便引用组件 ID）
; ---------------------------------------------------------------------------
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
  StrCpy $OptLan 0
  StrCpy $OptPort "${DEFAULT_PORT}"
  StrCpy $HasAnyUsers 0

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

  ; 读上次记住的选项（局域网访问、端口、所选组件）
  ClearErrors
  ReadRegDWORD $0 HKLM "${REG_APP_KEY}" "Lan"
  ${IfNot} ${Errors}
    ${If} $0 == 0
    ${OrIf} $0 == 1
      StrCpy $OptLan $0
    ${EndIf}
  ${EndIf}

  ClearErrors
  ReadRegDWORD $0 HKLM "${REG_APP_KEY}" "Port"
  ${IfNot} ${Errors}
    Push $0
    Call IsValidPort
    Pop $1
    ${If} $1 == 1
      StrCpy $OptPort $0
    ${EndIf}
  ${EndIf}

  ClearErrors
  ReadRegStr $1 HKLM "${REG_APP_KEY}" "Components"
  ${IfNot} ${Errors}
    Push ",$1,"
    Push ",camera,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecCamera}
    ${Else}
      !insertmacro UnselectSection ${SecCamera}
    ${EndIf}

    Push ",$1,"
    Push ",onnxruntime,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecOnnxRuntime}
    ${Else}
      !insertmacro UnselectSection ${SecOnnxRuntime}
    ${EndIf}

    Push ",$1,"
    Push ",openvino,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecOpenVino}
    ${Else}
      !insertmacro UnselectSection ${SecOpenVino}
    ${EndIf}

    ; 上次装的版本还没有这个组件（没有 OcrOffered）时，不能当成用户不要它，照默认的勾上。
    ClearErrors
    ReadRegDWORD $3 HKLM "${REG_APP_KEY}" "OcrOffered"
    ${IfNot} ${Errors}
      Push ",$1,"
      Push ",ocr,"
      Call StrContains
      Pop $2
      ${If} $2 == 1
        !insertmacro SelectSection ${SecOcr}
      ${Else}
        !insertmacro UnselectSection ${SecOcr}
      ${EndIf}
    ${EndIf}

    Push ",$1,"
    Push ",tensorrt,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecTensorRt}
    ${Else}
      !insertmacro UnselectSection ${SecTensorRt}
    ${EndIf}

    Push ",$1,"
    Push ",training,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecTraining}
    ${Else}
      !insertmacro UnselectSection ${SecTraining}
    ${EndIf}

    Push ",$1,"
    Push ",python,"
    Call StrContains
    Pop $2
    ${If} $2 == 1
      !insertmacro SelectSection ${SecPython}
    ${Else}
      !insertmacro UnselectSection ${SecPython}
    ${EndIf}
  ${EndIf}

  ; 命令行覆盖：/LAN=0|1、/PORT=<1024..65535>、/TRAINING=0|1（装不装“模型训练”）、
  ; /GPU=0|1（装不装“NVIDIA 显卡推理”）、/OCR=0|1（装不装“文字识别（OCR）”）、
  ; /PYTHON=0|1（装不装“Python 算子”）
  ${GetParameters} $R0
  ClearErrors
  ${GetOptions} $R0 "/LAN=" $0
  ${IfNot} ${Errors}
    ${If} $0 == "0"
    ${OrIf} $0 == "1"
      StrCpy $OptLan $0
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /LAN= 只接受 0 或 1。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  ClearErrors
  ${GetOptions} $R0 "/TRAINING=" $OptTraining
  ${IfNot} ${Errors}
    ${If} $OptTraining == "1"
      !insertmacro SelectSection ${SecTraining}
    ${ElseIf} $OptTraining == "0"
      !insertmacro UnselectSection ${SecTraining}
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /TRAINING= 只接受 0 或 1。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  ClearErrors
  ${GetOptions} $R0 "/GPU=" $OptGpu
  ${IfNot} ${Errors}
    ${If} $OptGpu == "1"
      !insertmacro SelectSection ${SecTensorRt}
    ${ElseIf} $OptGpu == "0"
      !insertmacro UnselectSection ${SecTensorRt}
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /GPU= 只接受 0 或 1。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  ClearErrors
  ${GetOptions} $R0 "/OCR=" $OptOcr
  ${IfNot} ${Errors}
    ${If} $OptOcr == "1"
      !insertmacro SelectSection ${SecOcr}
    ${ElseIf} $OptOcr == "0"
      !insertmacro UnselectSection ${SecOcr}
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /OCR= 只接受 0 或 1。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  ClearErrors
  ${GetOptions} $R0 "/PYTHON=" $OptPython
  ${IfNot} ${Errors}
    ${If} $OptPython == "1"
      !insertmacro SelectSection ${SecPython}
    ${ElseIf} $OptPython == "0"
      !insertmacro UnselectSection ${SecPython}
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /PYTHON= 只接受 0 或 1。" /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  ClearErrors
  ${GetOptions} $R0 "/PORT=" $0
  ${IfNot} ${Errors}
    Push $0
    Call IsValidPort
    Pop $1
    ${If} $1 == 1
      StrCpy $OptPort $0
    ${Else}
      MessageBox MB_OK|MB_ICONSTOP "命令行参数 /PORT= 必须是 1024 到 65535 之间的整数。" /SD IDOK
      SetErrorLevel 2
      Abort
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

Function NetworkPageCreate
  !insertmacro MUI_HEADER_TEXT "网络设置" "配置检测服务的端口与局域网访问权限"
  nsDialogs::Create 1018
  Pop $NetworkDialog
  ${If} $NetworkDialog == error
    Abort
  ${EndIf}

  ${NSD_CreateCheckbox} 0 4u 100% 14u "允许局域网里别的电脑用浏览器打开界面"
  Pop $CtlLanCheck
  ${If} $OptLan == 1
    ${NSD_Check} $CtlLanCheck
  ${EndIf}

  ${NSD_CreateLabel} 0 24u 100% 28u "不勾时只有这台电脑能打开界面；GigE 相机的图像流不受影响，防火墙规则总是会加。"
  Pop $0

  ${NSD_CreateLabel} 0 60u 50u 12u "服务端口："
  Pop $0
  ${NSD_CreateNumber} 54u 58u 60u 13u "$OptPort"
  Pop $CtlPortInput
  ${NSD_SetTextLimit} $CtlPortInput 5
  ${NSD_CreateLabel} 120u 60u 170u 12u "（默认 ${DEFAULT_PORT}，范围 1024~65535）"
  Pop $0

  nsDialogs::Show
FunctionEnd

Function NetworkPageLeave
  ${NSD_GetState} $CtlLanCheck $0
  ${If} $0 == ${BST_CHECKED}
    StrCpy $OptLan 1
  ${Else}
    StrCpy $OptLan 0
  ${EndIf}

  ${NSD_GetText} $CtlPortInput $0
  Push $0
  Call IsValidPort
  Pop $1
  ${If} $1 != 1
    MessageBox MB_OK|MB_ICONSTOP "服务端口必须是 1024 到 65535 之间的整数。" /SD IDOK
    Abort
  ${EndIf}
  StrCpy $OptPort $0
FunctionEnd

Function FinishPageShow
  ${If} $HasAnyUsers == 1
    ShowWindow $mui.FinishPage.Run ${SW_HIDE}
    ${NSD_Uncheck} $mui.FinishPage.Run
  ${EndIf}
FunctionEnd

Function FinishRunAddAdmin
  Exec '"$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\bin\add-user.ps1" -FirstAdmin'
FunctionEnd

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
  RMDir /r "$INSTDIR\training"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  ; 7. 数据目录：静默卸载一律保留；交互卸载询问，默认否
  StrCpy $0 "$APPDATA\${APP_NAME}"
  ${If} ${FileExists} "$0\*.*"
    MessageBox MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2 "也删除数据目录 $0 吗？里面有工位文件、流程、模型、账号和运行记录（训练环境、数据集默认也在这里），删了不能恢复。" /SD IDNO IDYES un_del_data
    Goto un_keep_data
    un_del_data:
      DetailPrint "正在删除数据目录：$0"
      RMDir /r "$0"
    un_keep_data:
  ${EndIf}
  DetailPrint "卸载完成。"
SectionEnd
