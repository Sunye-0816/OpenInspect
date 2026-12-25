# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# Windows 安装包的冒烟测试（任务 025），.github/workflows/package.yml 打好安装包后调用。它真的会安装、卸载
# OpenInspect，要管理员权限，只在 CI 的一次性机器或者测试用的虚拟机上跑：
#
#   pwsh -File .github/scripts/test_installer.ps1 -Setup <OpenInspect-<版本>-win64-setup.exe> -Version <版本>
#
# 依次做这几件事：静默安装；再装一遍（升级）；换端口并打开局域网访问（先在没有账号时，再建一个账号）；
# 选项不对时不装；改回默认、去掉“文字识别（OCR）”、加装“Python 算子”，用它跑一个脚本；加装“模型训练”和“NVIDIA 显卡推理”，用服务的接口把训练环境真的装一遍（没有显卡，装处理器版，
# 从 PyPI 下载约 440 MB，最后训练一次很小的），再从 PyPI 下载 NVIDIA 的运行库（约 76 MB）装上，升级后都还在，再去掉；
# 静默卸载；装到带空格和中文的目录再卸载。安装包要满足的约定（packaging/windows/，任务单 025）：
#   - 静默安装 /S，可以用 /D=<目录> 改安装目录（放在最后、不加引号），默认 C:\Program Files\OpenInspect。
#   - /PORT=<1024~65535> 改端口，默认 8640；/LAN=1 允许局域网里别的电脑打开界面，默认 0。账号文件里一个账号都没有时，
#     静默安装的 /LAN=1 退回只允许本机，照样成功。/TRAINING=1 装“模型训练”组件，/GPU=1 装“NVIDIA 显卡推理”组件，默认
#     都是 0；/OCR=0 不装“文字识别（OCR）”组件，默认是 1；/PYTHON=1 装“Python 算子”组件，默认是 0。/PORT=、/LAN=、
#     /TRAINING=、/GPU=、/OCR=、/PYTHON= 的值不对时不装，退出码 2。
#   - 这几项和所选组件记在 64 位注册表视图的 HKLM\SOFTWARE\OpenInspect：Lan（实际生效的 0 或 1）、Port、
#     Components（逗号分隔，默认是 camera,onnxruntime,openvino,ocr，另外三个装了再按 tensorrt、training、python 的顺序加）。再次安装时
#     命令行没给的选项用记下的值；从还没有 OCR 的旧版本升级时，装上“文字识别（OCR）”。
#   - 装了“文字识别（OCR）”时 bin\plugins\ocr_models 里有 6 个模型，不联网就能读字；没装时没有这个目录。
#   - 装了“模型训练”时程序目录里有 training\，服务带 --training-tools <安装目录>\training；没装时两样都没有。
#   - 装了“NVIDIA 显卡推理”时有插件 oi_plugin_infer_tensorrt.dll，没装时没有。NVIDIA 的运行库不在安装包里。
#   - 装了“Python 算子”时有 bin\python\（openinspect 包和自带的 Python），不联网就能跑脚本；没装时没有这个目录，脚本留着，
#     接口说 unavailable。脚本用 LocalService 账号跑：读不到账号文件，改不了程序和工位文件。
#   - 服务 OpenInspect：自动启动，LocalSystem，跑的是安装目录里的 bin\oi_station.exe，带 --auto-start，装完已经在跑。
#     端口不是 8640 时带 --port <端口>；打开局域网访问时带 --listen 0.0.0.0 --allow-host <计算机名>，否则两个都不带。
#     数据目录 C:\ProgramData\OpenInspect：第一次安装放示例工位 station.json（Aravis 的模拟相机 Fake_1，流程有判定）
#     和没有账号的 users.json，服务的日志写在 logs\ 下。接口在 http://127.0.0.1:<端口>/。
#   - 数据目录只有管理员和 SYSTEM 能写（账号文件里有密码哈希）。
#   - 防火墙一条入站规则，名字 OpenInspect，允许安装目录里的 oi_station.exe，只开专用网络和域网络。
#   - “程序和功能”：64 位注册表视图的 HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OpenInspect，
#     有 DisplayName、DisplayVersion（= 版本）、Publisher、UninstallString（安装目录里的卸载程序）。
#   - 开始菜单（所有用户）的 OpenInspect 文件夹里有 OpenInspect.lnk，参数里有 --app=http://127.0.0.1:<端口>/；
#     还有“添加账号.lnk”，用 Windows PowerShell 带 -ExecutionPolicy Bypass 运行安装目录里的 bin\add-user.ps1。
#   - 安装目录里有 bin\add-user.ps1、ui\index.html、licenses\OpenInspect\LICENSE、licenses\THIRD-PARTY-NOTICES.txt。
#   - 覆盖安装不动数据目录里的任何文件。
#   - 覆盖安装先等旧服务停下、旧进程退出再换文件，装完安装目录里不留 bin.old。
#   - 静默卸载删掉服务、防火墙规则、两个注册表项、开始菜单和程序目录，不删数据目录。
#Requires -Version 7.2
#Requires -RunAsAdministrator

[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Setup,
    [Parameter(Mandatory)] [string] $Version
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

$ServiceName = 'OpenInspect'
$RuleName = 'OpenInspect'
$DefaultDir = Join-Path $env:ProgramFiles 'OpenInspect'
$DataDir = Join-Path $env:ProgramData 'OpenInspect'
$StartMenuDir = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\OpenInspect'
$UninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OpenInspect'
$AppKey = 'HKLM:\SOFTWARE\OpenInspect'
$DefaultPort = 8640
# 开始菜单里的“添加账号.lnk”：中文用码位写，不管这个脚本按什么编码读都一样。
$AddUserLink = "$([char]0x6DFB)$([char]0x52A0)$([char]0x8D26)$([char]0x53F7).lnk"

# 每秒查一次，直到 $Condition 为真；超时就报错，带上最后一次的出错信息。
function Wait-Until([scriptblock] $Condition, [string] $What, [int] $Seconds = 90) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
    $last = $null
    while ($true) {
        try {
            if (& $Condition) { return }
        } catch {
            $last = $_.Exception.Message
        }
        if ([DateTime]::UtcNow -gt $deadline) {
            $detail = if ($last) { " (last error: $last)" } else { '' }
            throw "timed out after $Seconds s waiting for $What$detail"
        }
        Start-Sleep -Seconds 1
    }
}

# 运行安装或卸载程序，等它退出，返回退出码。参数原样传：NSIS 的 /D= 不能加引号。
function Invoke-Exe([string] $Path, [string] $Arguments) {
    $p = Start-Process -FilePath $Path -ArgumentList $Arguments -PassThru
    $null = $p.Handle  # 先拿到句柄，进程退出后才读得到退出码
    $p.WaitForExit()
    return $p.ExitCode
}

# $Port、$Lan：这次安装实际生效的端口和局域网访问开关。$Training：装了“模型训练”。
# $Gpu：装了“NVIDIA 显卡推理”。$NoOcr：没装“文字识别（OCR）”。$Python：装了“Python 算子”。
function Assert-Installed([string] $Dir, [int] $Port = $DefaultPort, [int] $Lan = 0, [switch] $Training, [switch] $Gpu, [switch] $NoOcr, [switch] $Python) {
    $exe = Join-Path $Dir 'bin\oi_station.exe'
    $baseUrl = "http://127.0.0.1:$Port"
    foreach ($rel in 'bin\oi_station.exe', 'bin\add-user.ps1', 'ui\index.html', 'licenses\OpenInspect\LICENSE',
        'licenses\THIRD-PARTY-NOTICES.txt') {
        if (-not (Test-Path -LiteralPath (Join-Path $Dir $rel))) { throw "missing $rel in $Dir" }
    }
    # 换文件时旧程序还在跑，bin.old 就删不干净（Windows 允许给正在运行的 exe 所在的目录改名）。
    if (Test-Path -LiteralPath (Join-Path $Dir 'bin.old')) {
        throw "bin.old is still in ${Dir}: the old version was still running when the files were replaced"
    }

    # 服务：自动启动、LocalSystem、跑的是装好的 oi_station，装完已经在跑。
    $svc = Get-CimInstance -ClassName Win32_Service -Filter "Name='$ServiceName'"
    if (-not $svc) { throw "service $ServiceName is not installed" }
    Write-Host "service command line: $($svc.PathName)"
    if (-not $svc.PathName.Contains($exe, [StringComparison]::OrdinalIgnoreCase)) {
        throw "service $ServiceName does not run $exe"
    }
    if ($svc.StartMode -ne 'Auto') { throw "service start mode is $($svc.StartMode), expected Auto" }
    if ($svc.StartName -ne 'LocalSystem') { throw "service account is $($svc.StartName), expected LocalSystem" }

    # 命令行里的端口和局域网访问参数（值加不加引号都认）。
    $cmd = $svc.PathName
    $ports = [regex]::Matches($cmd, '(?:^|\s)--port\s+"?(\d+)"?(?=\s|$)')
    $cmdPort = if ($ports.Count -eq 0) { $DefaultPort } elseif ($ports.Count -eq 1) { [int]$ports[0].Groups[1].Value } else { -1 }
    if ($cmdPort -ne $Port) { throw "the service command line does not give port $Port" }
    $listenAll = $cmd -match '(?:^|\s)--listen\s+"?0\.0\.0\.0"?(?=\s|$)'
    $allowName = $cmd -match ('(?:^|\s)--allow-host\s+"?' + [regex]::Escape($env:COMPUTERNAME) + '"?(?=\s|$)')
    $anyLan = $cmd -match '(?:^|\s)--(?:listen|allow-host)(?=\s|$)'
    if ($Lan -eq 1 -and -not ($listenAll -and $allowName)) {
        throw "the service command line has no --listen 0.0.0.0 --allow-host $env:COMPUTERNAME"
    }
    if ($Lan -eq 0 -and $anyLan) { throw 'the service command line has --listen or --allow-host, expected neither' }
    $tools = Join-Path $Dir 'training'
    $withTools = $cmd -match ('(?:^|\s)--training-tools\s+"?' + [regex]::Escape($tools) + '"?(?=\s|$)')
    if ($Training) {
        foreach ($rel in 'uv.exe', 'oi_tools\worker.py', 'oi_tools\training_packages.json') {
            if (-not (Test-Path -LiteralPath (Join-Path $tools $rel))) { throw "missing $rel in $tools" }
        }
        if (-not $withTools) { throw "the service command line has no --training-tools $tools" }
    } elseif ((Test-Path -LiteralPath $tools) -or $cmd -match '--training-tools') {
        throw 'the training tools are installed, expected none'
    }
    $hasGpuPlugin = Test-Path -LiteralPath (Join-Path $Dir 'bin\plugins\oi_plugin_infer_tensorrt.dll')
    if ($hasGpuPlugin -ne [bool]$Gpu) { throw "infer.tensorrt installed: $hasGpuPlugin, expected $([bool]$Gpu)" }
    $ocrModels = @(Get-ChildItem -Path (Join-Path $Dir 'bin\plugins\ocr_models\*\model.onnx') -ErrorAction SilentlyContinue)
    if ($ocrModels.Count -ne ($NoOcr ? 0 : 6)) { throw "$($ocrModels.Count) OCR models in $Dir, NoOcr: $NoOcr" }
    $pythonDir = Join-Path $Dir 'bin\python'
    if ($Python) {
        foreach ($rel in 'runtime\python.exe', 'openinspect\worker.py') {
            if (-not (Test-Path -LiteralPath (Join-Path $pythonDir $rel))) { throw "missing $rel in $pythonDir" }
        }
    } elseif (Test-Path -LiteralPath $pythonDir) {
        throw "$pythonDir is installed, expected none"
    }
    $nvidia = @(Get-ChildItem -LiteralPath $Dir -Recurse -File -Filter 'tensorrt_*.dll')
    if ($nvidia) { throw "the installer brought NVIDIA files: $($nvidia.FullName -join ', ')" }
    Wait-Until { (Get-Service -Name $ServiceName).Status -eq 'Running' } "service $ServiceName to run"

    # 接口：版本对，界面首页能打开，示例工位在检测、有判定、没出错。
    Wait-Until { (Invoke-RestMethod -Uri "$baseUrl/api/v1/info" -TimeoutSec 5).service_version -eq $Version } `
        "GET /api/v1/info to report version $Version"

    # 监听的地址：打开局域网访问时是 0.0.0.0，否则只有 127.0.0.1。
    $listening = @(Get-NetTCPConnection -State Listen -LocalPort $Port -ErrorAction SilentlyContinue |
        ForEach-Object { $_.LocalAddress } | Sort-Object -Unique) -join ','
    $expectedAddress = if ($Lan -eq 1) { '0.0.0.0' } else { '127.0.0.1' }
    if ($listening -ne $expectedAddress) {
        throw "listening on port $Port at '$listening', expected $expectedAddress"
    }

    # Host 头是计算机名时：打开局域网访问（--allow-host）才放行，否则 403。
    $hostHeader = "$($env:COMPUTERNAME):$Port"
    $client = [System.Net.Http.HttpClient]::new()
    try {
        $client.Timeout = [TimeSpan]::FromSeconds(10)
        $request = [System.Net.Http.HttpRequestMessage]::new([System.Net.Http.HttpMethod]::Get, "$baseUrl/api/v1/info")
        $request.Headers.Host = $hostHeader
        $response = $client.Send($request)
        $status = [int]$response.StatusCode
        $response.Dispose()
    } finally {
        $client.Dispose()
    }
    $expectedStatus = if ($Lan -eq 1) { 200 } else { 403 }
    if ($status -ne $expectedStatus) {
        throw "GET /api/v1/info with Host $hostHeader returned $status, expected $expectedStatus"
    }

    $trainingState = (Invoke-RestMethod -Uri "$baseUrl/api/v1/training" -TimeoutSec 10).state
    if (($trainingState -ne 'unavailable') -ne [bool]$Training) { throw "GET /api/v1/training says $trainingState" }
    $gpuState = (Invoke-RestMethod -Uri "$baseUrl/api/v1/acceleration" -TimeoutSec 10).state
    if (($gpuState -ne 'unavailable') -ne [bool]$Gpu) { throw "GET /api/v1/acceleration says $gpuState" }

    $pythonState = (Invoke-RestMethod -Uri "$baseUrl/api/v1/python" -TimeoutSec 90).state  # 第一次要等 Python 起来
    if ($pythonState -ne ($Python ? 'ready' : 'unavailable')) { throw "GET /api/v1/python says $pythonState" }

    $page = Invoke-WebRequest -Uri "$baseUrl/" -TimeoutSec 10
    if ($page.StatusCode -ne 200 -or "$($page.Headers['Content-Type'])" -notmatch 'text/html') {
        throw "GET / returned $($page.StatusCode) $($page.Headers['Content-Type'])"
    }
    Wait-Until {
        $run = Invoke-RestMethod -Uri "$baseUrl/api/v1/run" -TimeoutSec 5
        $total = $run.stations[0].total
        if ($total.error_count -gt 0) { throw "the example station has errors: $($run | ConvertTo-Json -Depth 8 -Compress)" }
        $run.state -eq 'running' -and ($total.pass_count + $total.fail_count) -gt 0
    } 'the example station to produce verdicts'

    # 服务的日志：读内容来查。服务一直开着日志文件，NTFS 要等文件关掉才更新目录项里的大小，
    # 所以 Get-ChildItem 看到的 Length 可能还是 0。
    $logDir = Join-Path $DataDir 'logs'
    $logText = @(Get-ChildItem -LiteralPath $logDir -Filter '*.log' -File -ErrorAction SilentlyContinue |
        ForEach-Object { Get-Content -LiteralPath $_.FullName -Raw }) -join "`n"
    if ($logText -notmatch 'listening on') { throw "the service log in $logDir does not say 'listening on'" }

    # 数据目录只有管理员（S-1-5-32-544）和 SYSTEM（S-1-5-18）能写，连同通用的写权限一起查。
    $write = [long][System.Security.AccessControl.FileSystemRights]'WriteData, AppendData, WriteExtendedAttributes, WriteAttributes, Delete, DeleteSubdirectoriesAndFiles, ChangePermissions, TakeOwnership'
    $write = $write -bor 0x10000000 -bor 0x40000000  # GENERIC_ALL、GENERIC_WRITE
    foreach ($ace in (Get-Acl -LiteralPath $DataDir).Access) {
        if ("$($ace.AccessControlType)" -ne 'Allow') { continue }
        $sid = $ace.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value
        if ($sid -in 'S-1-5-18', 'S-1-5-32-544') { continue }
        if (([long]$ace.FileSystemRights -band $write) -ne 0) {
            throw "the data directory lets $($ace.IdentityReference) write ($($ace.FileSystemRights))"
        }
    }

    # 防火墙：一条规则，入站、允许、只开专用和域网络，程序是装好的 oi_station。
    $rules = @(Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue)
    if ($rules.Count -ne 1) { throw "expected one firewall rule named $RuleName, found $($rules.Count)" }
    $rule = $rules[0]
    $profiles = (@("$($rule.Profile)" -split ',\s*') | Sort-Object) -join ','
    if ("$($rule.Direction)" -ne 'Inbound' -or "$($rule.Action)" -ne 'Allow' -or "$($rule.Enabled)" -ne 'True' -or
        $profiles -ne 'Domain,Private') {
        throw "firewall rule ${RuleName}: direction $($rule.Direction), action $($rule.Action), enabled $($rule.Enabled), profiles $($rule.Profile)"
    }
    $program = ($rule | Get-NetFirewallApplicationFilter).Program
    if (-not [string]::Equals($program, $exe, [StringComparison]::OrdinalIgnoreCase)) {
        throw "firewall rule $RuleName allows '$program', expected $exe"
    }

    # 程序和功能。
    $entry = Get-ItemProperty -LiteralPath $UninstallKey -ErrorAction SilentlyContinue
    if (-not $entry) { throw "no uninstall entry at $UninstallKey (64-bit registry view)" }
    foreach ($name in 'DisplayName', 'DisplayVersion', 'Publisher', 'UninstallString') {
        if (-not $entry.PSObject.Properties[$name] -or -not $entry.$name) { throw "the uninstall entry has no $name" }
    }
    if ($entry.DisplayVersion -ne $Version) { throw "the uninstall entry says version $($entry.DisplayVersion)" }

    # 记下的选项：实际生效的局域网开关、端口，默认全选的组件。
    $app = Get-ItemProperty -LiteralPath $AppKey -ErrorAction SilentlyContinue
    if (-not $app) { throw "no $AppKey (64-bit registry view)" }
    foreach ($name in 'Lan', 'Port', 'Components') {
        if (-not $app.PSObject.Properties[$name]) { throw "$AppKey has no $name" }
    }
    $components = 'camera,onnxruntime,openvino' + ($NoOcr ? '' : ',ocr') + ($Gpu ? ',tensorrt' : '') + ($Training ? ',training' : '') + ($Python ? ',python' : '')
    if ($app.Lan -ne $Lan -or $app.Port -ne $Port -or $app.Components -ne $components) {
        throw "$AppKey has Lan=$($app.Lan) Port=$($app.Port) Components=$($app.Components), expected Lan=$Lan Port=$Port Components=$components"
    }

    # 开始菜单。
    $lnk = Join-Path $StartMenuDir 'OpenInspect.lnk'
    if (-not (Test-Path -LiteralPath $lnk)) { throw "missing start menu shortcut $lnk" }
    $shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut($lnk)
    if ($shortcut.Arguments -notmatch "--app=http://127\.0\.0\.1:$Port/") {
        throw "start menu shortcut runs '$($shortcut.TargetPath) $($shortcut.Arguments)'"
    }
    # 中文名的快捷方式用 Shell.Application 读：WScript.Shell 打不开它，读出来的目标和参数都是空的。
    $item = (New-Object -ComObject Shell.Application).Namespace($StartMenuDir).ParseName($AddUserLink)
    if (-not $item -or -not $item.IsLink) { throw "missing start menu shortcut $AddUserLink in $StartMenuDir" }
    $link = $item.GetLink
    $target = "$($link.Path)"
    $arguments = "$($link.Arguments)"
    $script = Join-Path $Dir 'bin\add-user.ps1'
    if (-not $target.EndsWith('\WindowsPowerShell\v1.0\powershell.exe', [StringComparison]::OrdinalIgnoreCase) -or
        $arguments -notmatch '-ExecutionPolicy\s+Bypass' -or
        -not $arguments.Contains($script, [StringComparison]::OrdinalIgnoreCase)) {
        throw "start menu shortcut $AddUserLink runs '$target $arguments'"
    }
    Write-Host "installed in ${Dir}: OK"
}

# 用装好的 oi_cli 和模型读一张合成的标签图，三种大小的模型都要一字不差。微型的模型有时不读空格，所以不比空格。
function Assert-ReadsText([string] $Dir) {
    [Console]::OutputEncoding = [Text.Encoding]::UTF8
    $data = Join-Path $PSScriptRoot '..\..\tests\data\ocr'
    $flow = Get-Content -LiteralPath (Join-Path $data 'read_label.flow.json') -Raw
    # “生产日期”用码位写，不管这个脚本按什么编码读都一样。
    $made = "$([char]0x751F)$([char]0x4EA7)$([char]0x65E5)$([char]0x671F)"
    $expected = "LOTA2B8-0157${made}2026/12/24SN7083561942"
    foreach ($model in 'tiny', 'small', 'medium') {
        $file = Join-Path $env:RUNNER_TEMP "read_$model.flow.json"
        Set-Content -LiteralPath $file -Value $flow.Replace('"small"', "`"$model`"") -Encoding utf8NoBOM
        $output = & (Join-Path $Dir 'bin\oi_cli.exe') run $file (Join-Path $data 'label.png') `
            --plugins (Join-Path $Dir 'bin\plugins') | Out-String
        if ($LASTEXITCODE -ne 0) { throw "reading text with the $model model exited with ${LASTEXITCODE}: $output" }
        $text = [regex]::Match($output, '(?s)read\.text:(.*?)\r?\n\s*\r?\n').Groups[1].Value -replace '\s', ''
        Write-Host "read with the $model model: $text"
        if ($text -cne $expected) { throw "the $model model read '$text', expected '$expected': $output" }
    }
}

# 用管理员账号调服务的接口。服务每次重启后要重新登录。
function Connect-Api([string] $BaseUrl) {
    $body = @{ user = 'ci-admin'; password = 'ci-password-1' } | ConvertTo-Json
    $login = Invoke-RestMethod -Method Post -Uri "$BaseUrl/api/v1/auth/login" -ContentType 'application/json' `
        -Body $body -TimeoutSec 30
    return @{ BaseUrl = $BaseUrl; Headers = @{ Authorization = "Bearer $($login.token)" } }
}

function Invoke-Api([hashtable] $Api, [string] $Method, [string] $Path, [hashtable] $Body = @{}) {
    $request = @{ Method = $Method; Uri = "$($Api.BaseUrl)$Path"; Headers = $Api.Headers; TimeoutSec = 60 }
    if ($Method -eq 'Post') {
        $request.ContentType = 'application/json'
        $request.Body = $Body | ConvertTo-Json -Depth 10
    }
    return Invoke-RestMethod @request
}

# 测试用的 Python 算子：用一个另外装的包，把自己用的账号、能不能碰不该碰的文件交出来。
$ProbeScript = @'
import ctypes
import json

import ci_probe
import cv2
import openinspect as oi


def allowed(path, mode):
    try:
        with open(path, mode):
            return True
    except PermissionError:
        return False


class Probe(oi.Operator):
    label = "CI probe"
    inputs = [oi.Port("image", oi.Image)]
    outputs = [oi.Port("facts", str)]
    params = [oi.Param("program", "."), oi.Param("data", ".")]

    def run(self, image):
        name = ctypes.create_unicode_buffer(256)
        size = ctypes.c_uint32(256)
        ctypes.windll.advapi32.GetUserNameW(name, ctypes.byref(size))
        with open("note.txt", "w") as note:
            note.write("the working directory can be written")
        return json.dumps({
            "answer": ci_probe.ANSWER,
            "shape": cv2.bitwise_not(image).shape,
            "user": name.value,
            "accounts": allowed(self.data + "/users.json", "rb"),
            "station": allowed(self.data + "/station.json", "ab"),
            "program": allowed(oi.__file__, "ab"),
        })
'@

# 和界面上一样：先装一个包（这里现做一个 .whl），再存一个用它的脚本。
function Save-PythonProbe([hashtable] $Api) {
    $wheel = Join-Path $env:RUNNER_TEMP 'ci_probe-1.0-py3-none-any.whl'
    Remove-Item -LiteralPath $wheel -ErrorAction SilentlyContinue
    $zip = [System.IO.Compression.ZipFile]::Open($wheel, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        $files = [ordered]@{
            'ci_probe.py' = "ANSWER = 42`n"
            'ci_probe-1.0.dist-info/METADATA' = "Metadata-Version: 2.1`nName: ci-probe`nVersion: 1.0`n"
            'ci_probe-1.0.dist-info/WHEEL' = "Wheel-Version: 1.0`nGenerator: ci`nRoot-Is-Purelib: true`nTag: py3-none-any`n"
            'ci_probe-1.0.dist-info/RECORD' = "ci_probe.py,,`n"
        }
        foreach ($name in $files.Keys) {
            $writer = [System.IO.StreamWriter]::new($zip.CreateEntry($name).Open())
            $writer.Write($files[$name])
            $writer.Dispose()
        }
    } finally {
        $zip.Dispose()
    }
    $upload = (Invoke-RestMethod -Method Post -Uri "$($Api.BaseUrl)/api/v1/uploads?name=$(Split-Path -Leaf $wheel)" `
        -Headers $Api.Headers -ContentType 'application/octet-stream' -InFile $wheel -TimeoutSec 60).upload
    $packages = (Invoke-Api $Api Post '/api/v1/python/packages' @{ uploads = @($upload.id) }).packages
    if ("$($packages.name)" -ne 'ci-probe') { throw "installed the packages '$($packages.name)', expected ci-probe" }

    $headers = $Api.Headers + @{ 'If-None-Match' = '*' }
    $saved = Invoke-RestMethod -Method Put -Uri "$($Api.BaseUrl)/api/v1/python/operators/ci_probe" -Headers $headers `
        -SkipHeaderValidation -ContentType 'application/json' -Body (@{ source = $ProbeScript } | ConvertTo-Json) -TimeoutSec 90
    if ($saved.operator.problem -or $saved.operator.label -ne 'CI probe') { throw "saved as $($saved | ConvertTo-Json -Depth 5)" }
}

# 试跑一次上面的脚本，看它交出来的。检测要先停着。
function Assert-PythonRuns([hashtable] $Api) {
    $null = Invoke-Api $Api Post '/api/v1/run/stop'
    Wait-Until { (Invoke-Api $Api Get '/api/v1/run').state -eq 'stopped' } 'the detection to stop'
    $image = Join-Path $PSScriptRoot '..\..\tests\data\ocr\label.png'
    $sample = (Invoke-RestMethod -Method Post -Uri "$($Api.BaseUrl)/api/v1/samples?name=label.png" -Headers $Api.Headers `
        -ContentType 'application/octet-stream' -InFile $image -TimeoutSec 60).sample
    $flow = @{
        format = 'openinspect.flow'
        version = 1
        inputs = @(@{ name = 'image'; type = 'Image' })
        nodes = @(@{ id = 'probe'; op = 'python.ci_probe'; inputs = @{ image = 'input.image' }
                params = @{ program = $DefaultDir; data = $DataDir } })
    }
    $station = (Invoke-Api $Api Get '/api/v1/run').stations[0].id
    $tried = Invoke-Api $Api Post "/api/v1/stations/$station/flow/try" @{ content = $flow; image = @{ sample = $sample.id } }
    $null = Invoke-Api $Api Delete "/api/v1/samples/$($sample.id)"
    if ($tried.error) {
        (Invoke-Api $Api Get '/api/v1/python/operators/ci_probe/log?tail=100').lines | Write-Host
        throw "the Python operator failed: $($tried.error | ConvertTo-Json -Compress)"
    }
    $facts = $tried.nodes[0].outputs.facts.value | ConvertFrom-Json
    Write-Host "Python operator: $($facts | ConvertTo-Json -Compress), loaded in $($tried.load_ms) ms, ran in $($tried.total_ms) ms"
    if ($facts.answer -ne 42 -or $facts.shape[0] -ne $sample.height -or $facts.shape[1] -ne $sample.width) {
        throw 'the Python operator did not get the image or the package'
    }
    if ($facts.user -eq 'SYSTEM' -or $facts.accounts -or $facts.station -or $facts.program) {
        throw 'the Python operator can do more than it should'
    }
}

# 和界面上点“安装训练环境”一样：先停检测，再下载、安装，最后服务自己训练一次很小的，确认能用。
function Install-TrainingEnvironment([hashtable] $Api) {
    $null = Invoke-Api $Api Post '/api/v1/run/stop'
    Wait-Until { (Invoke-Api $Api Get '/api/v1/run').state -eq 'stopped' } 'the detection to stop'
    $check = (Invoke-Api $Api Post '/api/v1/training/env' @{ check_only = $true }).check
    Write-Host "check: $($check | ConvertTo-Json -Depth 4 -Compress)"
    if ($check.network -ne 'ok') { throw "the package sites cannot be reached: $($check.network_error)" }

    $job = (Invoke-Api $Api Post '/api/v1/training/env').job
    $path = "/api/v1/training/jobs/$($job.id)"
    $deadline = [DateTime]::UtcNow.AddMinutes(45)
    $stage = ''
    while ($job.state -eq 'running') {
        if ([DateTime]::UtcNow -gt $deadline) { break }
        Start-Sleep -Seconds 5
        $job = (Invoke-Api $Api Get $path).job
        if ($job.stage -ne $stage) {
            $stage = $job.stage
            Write-Host "$([DateTime]::UtcNow.ToString('HH:mm:ss')) $stage"
        }
    }
    if ($job.state -ne 'done') {
        (Invoke-Api $Api Get "$path/log?tail=200").lines | Write-Host
        throw "installing the training environment ended as $($job.state): $($job.error | ConvertTo-Json -Compress)"
    }
    Write-Host "installed: $($job.result | ConvertTo-Json -Depth 4 -Compress)"
    $state = (Invoke-Api $Api Get '/api/v1/training').state
    if ($state -ne 'ready') { throw "the training environment is $state after installing, expected ready" }
}

# 和界面上装“显卡加速”的运行库一样：从 PyPI 下载 NVIDIA 的运行库，传给服务，让它核对、装上。检测要先停着。
# CI 的机器没有 NVIDIA 显卡，所以只能查到装上为止。
function Install-GpuRuntime([hashtable] $Api) {
    $package = (Invoke-Api $Api Get '/api/v1/acceleration').package
    $url = @($package.urls | Where-Object source -eq 'official')[0].url
    $file = Join-Path $env:RUNNER_TEMP $package.file
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest -Uri $url -OutFile $file -TimeoutSec 600
    $upload = (Invoke-RestMethod -Method Post -Uri "$($Api.BaseUrl)/api/v1/uploads" -Headers $Api.Headers `
        -ContentType 'application/octet-stream' -InFile $file -TimeoutSec 600).upload
    Remove-Item -LiteralPath $file
    $null = Invoke-Api $Api Post '/api/v1/acceleration/runtime' @{ upload = $upload.id; accept_license = $true }
    Assert-GpuRuntime $Api $package.version
}

function Assert-GpuRuntime([hashtable] $Api, [string] $Version) {
    $state = Invoke-Api $Api Get '/api/v1/acceleration'
    Write-Host "GPU acceleration: $($state | ConvertTo-Json -Depth 4 -Compress)"
    if ($state.state -ne 'no_gpu' -or -not $state.runtime -or $state.runtime.version -ne $Version) {
        throw "expected the state no_gpu with the runtime $Version installed"
    }
}

function Invoke-Uninstall([string] $Dir) {
    $command = (Get-ItemProperty -LiteralPath $UninstallKey).UninstallString
    $uninstaller = if ($command.StartsWith('"')) { $command.Substring(1, $command.IndexOf('"', 1) - 1) } else { $command }
    if (-not $uninstaller.StartsWith($Dir, [StringComparison]::OrdinalIgnoreCase)) {
        throw "UninstallString '$command' is not in $Dir"
    }
    $code = Invoke-Exe $uninstaller '/S'
    if ($code -ne 0) { throw "the uninstaller exited with $code" }
    # NSIS 的卸载程序先把自己复制到临时目录再运行，上面的进程很快就退出了，所以等它真的删完。
    Wait-Until { -not (Get-Service -Name $ServiceName -ErrorAction SilentlyContinue) -and -not (Test-Path -LiteralPath $Dir) } `
        "the uninstaller to remove service $ServiceName and $Dir" 180
    if (@(Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue).Count -ne 0) {
        throw "firewall rule $RuleName is still there"
    }
    if (Test-Path -LiteralPath $UninstallKey) { throw "uninstall entry $UninstallKey is still there" }
    if (Test-Path -LiteralPath $AppKey) { throw "$AppKey is still there" }
    if (Test-Path -LiteralPath $StartMenuDir) { throw "start menu folder $StartMenuDir is still there" }
    if (-not (Test-Path -LiteralPath (Join-Path $DataDir 'station.json'))) { throw 'the uninstaller removed the data directory' }
    Write-Host "uninstalled from ${Dir}: OK"
}

# 出错时把看得到的状态都打出来再报错：静默安装不留日志，只能从服务、进程、注册表、防火墙、开始菜单和事件日志
# 推断安装程序停在了哪一步（比如服务命令行里已经有新端口，就是注册服务那步做完了）。
function Write-Diagnostics([datetime] $Since) {
    Write-Host '---- diagnostics ----'
    $sections = [ordered]@{
        'service' = {
            sc.exe queryex $ServiceName
            (Get-CimInstance -ClassName Win32_Service -Filter "Name='$ServiceName'").PathName
        }
        'oi_station processes' = {
            Get-CimInstance -ClassName Win32_Process -Filter "Name='oi_station.exe'" |
                Format-List ProcessId, CreationDate, CommandLine
        }
        "registry $AppKey" = { Get-ItemProperty -LiteralPath $AppKey | Format-List Version, Lan, Port, Components }
        'firewall rules' = {
            Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue | Format-List DisplayName, Enabled, Profile
        }
        'start menu shortcut OpenInspect.lnk' = {
            (New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path $StartMenuDir 'OpenInspect.lnk')).Arguments
        }
        'install directory' = { Get-ChildItem -LiteralPath $DefaultDir -Force | Format-Table Mode, LastWriteTime, Name }
        'service control manager events' = {
            Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Service Control Manager'; StartTime = $Since } `
                -ErrorAction SilentlyContinue | Sort-Object TimeCreated | Format-Table TimeCreated, Id, Message -Wrap
        }
        'application errors' = {
            Get-WinEvent -FilterHashtable @{ LogName = 'Application'; StartTime = $Since } -ErrorAction SilentlyContinue |
                Where-Object { $_.Level -in 1, 2 -or $_.ProviderName -eq 'Windows Error Reporting' } |
                Sort-Object TimeCreated | Format-Table TimeCreated, ProviderName, Id, Message -Wrap
        }
        'service log (last 60 lines)' = {
            Get-ChildItem -LiteralPath (Join-Path $DataDir 'logs') -File |
                ForEach-Object { "[$($_.Name)]"; Get-Content -LiteralPath $_.FullName -Tail 60 }
        }
    }
    foreach ($title in $sections.Keys) {
        Write-Host "-- $title"
        try {
            & $sections[$title] 2>&1 | Out-String -Width 300 | Write-Host
        } catch {
            Write-Host "(failed: $($_.Exception.Message))"
        }
    }
}

# 任何一步出错都先打出上面的诊断信息，再照常报错退出。
$ScriptStart = Get-Date
trap {
    Write-Diagnostics $ScriptStart
    break
}

if (-not (Test-Path -LiteralPath $Setup)) { throw "installer not found: $Setup" }
if (Get-Service -Name $ServiceName -ErrorAction SilentlyContinue) {
    throw "service $ServiceName already exists: run this on a machine without OpenInspect"
}

Write-Host "== 1. silent install into $DefaultDir"
$code = Invoke-Exe $Setup '/S'
if ($code -ne 0) { throw "the installer exited with $code" }
Assert-Installed $DefaultDir
Assert-ReadsText $DefaultDir

Write-Host '== 2. install again over a version without OCR: OCR is added, the data directory stays as it is'
# 以前的版本没有“文字识别（OCR）”：注册表里没有 OcrOffered，记下的组件里也没有它。
Remove-ItemProperty -LiteralPath $AppKey -Name 'OcrOffered'
Set-ItemProperty -LiteralPath $AppKey -Name 'Components' -Value 'camera,onnxruntime,openvino'
$station = Join-Path $DataDir 'station.json'
# 工位文件末尾加一个空格：照样是合法的 JSON，被安装包覆盖的话内容就变了。
Add-Content -LiteralPath $station -Value ' ' -NoNewline
$stationHash = (Get-FileHash -LiteralPath $station).Hash
$marker = Join-Path $DataDir 'ci-marker.txt'
Set-Content -LiteralPath $marker -Value 'kept across upgrades'
$code = Invoke-Exe $Setup '/S'
if ($code -ne 0) { throw "the installer exited with $code when upgrading" }
Assert-Installed $DefaultDir
if ((Get-FileHash -LiteralPath $station).Hash -ne $stationHash) { throw 'the upgrade overwrote station.json' }
if (-not (Test-Path -LiteralPath $marker)) { throw 'the upgrade deleted a file in the data directory' }

Write-Host '== 3. /PORT=8641 /LAN=1 while there is no account: port 8641, this computer only'
$code = Invoke-Exe $Setup '/S /PORT=8641 /LAN=1'
if ($code -ne 0) { throw "the installer exited with $code for /PORT=8641 /LAN=1" }
Assert-Installed $DefaultDir -Port 8641 -Lan 0

Write-Host '== 4. add an admin, then /LAN=1 alone: LAN access is on and port 8641 is kept'
# 标准输入不是终端时，oi_station 只读一行当密码，不再要求输第二遍。
'ci-password-1' | & (Join-Path $DefaultDir 'bin\oi_station.exe') --users (Join-Path $DataDir 'users.json') `
    --data-dir (Join-Path $DataDir 'data') --add-user ci-admin --role admin
if ($LASTEXITCODE -ne 0) { throw "oi_station --add-user exited with $LASTEXITCODE" }
$code = Invoke-Exe $Setup '/S /LAN=1'
if ($code -ne 0) { throw "the installer exited with $code for /LAN=1" }
Assert-Installed $DefaultDir -Port 8641 -Lan 1

Write-Host '== 5. bad /PORT=, /LAN=, /TRAINING=, /GPU=, /OCR= and /PYTHON= values: exit code 2, the installed copy stays as it is'
foreach ($bad in '/S /PORT=80', '/S /PORT=65536', '/S /LAN=2', '/S /TRAINING=yes', '/S /GPU=2', '/S /OCR=no', '/S /PYTHON=yes') {
    $code = Invoke-Exe $Setup $bad
    if ($code -ne 2) { throw "the installer exited with $code for '$bad', expected 2" }
}
Assert-Installed $DefaultDir -Port 8641 -Lan 1

Write-Host '== 6. /LAN=0 /PORT=8640 /OCR=0 /PYTHON=1: the default network settings, without OCR, with Python operators'
$code = Invoke-Exe $Setup '/S /LAN=0 /PORT=8640 /OCR=0 /PYTHON=1'
if ($code -ne 0) { throw "the installer exited with $code for /LAN=0 /PORT=8640 /OCR=0 /PYTHON=1" }
Assert-Installed $DefaultDir -NoOcr -Python
$api = Connect-Api "http://127.0.0.1:$DefaultPort"
Save-PythonProbe $api
Assert-PythonRuns $api

Write-Host '== 7. /TRAINING=1 /GPU=1: add both, then install the training environment and the NVIDIA runtime for real'
$code = Invoke-Exe $Setup '/S /TRAINING=1 /GPU=1'
if ($code -ne 0) { throw "the installer exited with $code for /TRAINING=1 /GPU=1" }
Assert-Installed $DefaultDir -Training -Gpu -NoOcr -Python
$api = Connect-Api "http://127.0.0.1:$DefaultPort"
Install-TrainingEnvironment $api
Install-GpuRuntime $api
$gpuRuntime = (Invoke-Api $api Get '/api/v1/acceleration').runtime.version

Write-Host '== 8. /OCR=1: OCR is back; the rest is kept, the environment still works, the NVIDIA runtime and the script are still there'
$code = Invoke-Exe $Setup '/S /OCR=1'
if ($code -ne 0) { throw "the installer exited with $code when upgrading with the training tools and infer.tensorrt" }
Assert-Installed $DefaultDir -Training -Gpu -Python
Assert-ReadsText $DefaultDir
$api = Connect-Api "http://127.0.0.1:$DefaultPort"
$state = (Invoke-Api $api Get '/api/v1/training').state
if ($state -ne 'ready') { throw "the training environment is $state after the upgrade, expected ready" }
Assert-GpuRuntime $api $gpuRuntime
Assert-PythonRuns $api

Write-Host '== 9. delete the training environment and the NVIDIA runtime, then /TRAINING=0 /GPU=0 /PYTHON=0: all gone, the script stays'
$null = Invoke-Api $api Delete '/api/v1/training/env'
$state = (Invoke-Api $api Get '/api/v1/training').state
if ($state -ne 'not_installed') { throw "the training environment is $state after deleting it" }
$null = Invoke-Api $api Post '/api/v1/run/stop'
Wait-Until { (Invoke-Api $api Get '/api/v1/run').state -eq 'stopped' } 'the detection to stop'
$null = Invoke-Api $api Delete '/api/v1/acceleration/runtime'
if ((Invoke-Api $api Get '/api/v1/acceleration').runtime) { throw 'the NVIDIA runtime is still there after deleting it' }
$code = Invoke-Exe $Setup '/S /TRAINING=0 /GPU=0 /PYTHON=0'
if ($code -ne 0) { throw "the installer exited with $code for /TRAINING=0 /GPU=0 /PYTHON=0" }
Assert-Installed $DefaultDir
$scripts = (Invoke-RestMethod -Uri "http://127.0.0.1:$DefaultPort/api/v1/python" -TimeoutSec 30).operators
if ("$($scripts.name)" -ne 'ci_probe') { throw "the scripts are '$($scripts.name)' without Python, expected ci_probe" }

Write-Host '== 10. silent uninstall'
Invoke-Uninstall $DefaultDir

# C:\OI 测试\OpenInspect：中文用码位写，不管这个脚本按什么编码读都一样。
$custom = "$env:SystemDrive\OI $([char]0x6D4B)$([char]0x8BD5)\OpenInspect"
Write-Host "== 11. silent install into $custom, then uninstall"
$code = Invoke-Exe $Setup "/S /D=$custom"
if ($code -ne 0) { throw "the installer exited with $code for /D=$custom" }
Assert-Installed $custom
Invoke-Uninstall $custom

Write-Host 'installer smoke test passed'
