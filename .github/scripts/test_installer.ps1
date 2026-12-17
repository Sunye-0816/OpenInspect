# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# Windows 安装包的冒烟测试（任务 025），.github/workflows/package.yml 打好安装包后调用。它真的会安装、卸载
# OpenInspect，要管理员权限，只在 CI 的一次性机器或者测试用的虚拟机上跑：
#
#   pwsh -File .github/scripts/test_installer.ps1 -Setup <OpenInspect-<版本>-win64-setup.exe> -Version <版本>
#
# 依次做四件事：静默安装；再装一遍（升级）；静默卸载；装到带空格和中文的目录再卸载。安装包要满足的约定
# （packaging/windows/，任务单 025）：
#   - 静默安装 /S，可以用 /D=<目录> 改安装目录（放在最后、不加引号），默认 C:\Program Files\OpenInspect。
#   - 服务 OpenInspect：自动启动，LocalSystem，跑的是安装目录里的 bin\oi_station.exe，带 --auto-start，装完已经在跑。
#     数据目录 C:\ProgramData\OpenInspect：第一次安装放示例工位 station.json（Aravis 的模拟相机 Fake_1，流程有判定），
#     服务的日志写在 logs\ 下。接口在 http://127.0.0.1:8640/。
#   - 数据目录只有管理员和 SYSTEM 能写（账号文件里有密码哈希）。
#   - 防火墙一条入站规则，名字 OpenInspect，允许安装目录里的 oi_station.exe，只开专用网络和域网络。
#   - “程序和功能”：64 位注册表视图的 HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OpenInspect，
#     有 DisplayName、DisplayVersion（= 版本）、Publisher、UninstallString（安装目录里的卸载程序）。
#   - 开始菜单（所有用户）的 OpenInspect 文件夹里有 OpenInspect.lnk，参数里有 --app=http://127.0.0.1:8640/。
#   - 安装目录里有 ui\index.html、licenses\OpenInspect\LICENSE、licenses\THIRD-PARTY-NOTICES.txt。
#   - 覆盖安装不动数据目录里的任何文件。
#   - 静默卸载删掉服务、防火墙规则、注册表项、开始菜单和程序目录，不删数据目录。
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
$BaseUrl = 'http://127.0.0.1:8640'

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

function Assert-Installed([string] $Dir) {
    $exe = Join-Path $Dir 'bin\oi_station.exe'
    foreach ($rel in 'bin\oi_station.exe', 'ui\index.html', 'licenses\OpenInspect\LICENSE',
        'licenses\THIRD-PARTY-NOTICES.txt') {
        if (-not (Test-Path -LiteralPath (Join-Path $Dir $rel))) { throw "missing $rel in $Dir" }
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
    Wait-Until { (Get-Service -Name $ServiceName).Status -eq 'Running' } "service $ServiceName to run"

    # 接口：版本对，界面首页能打开，示例工位在检测、有判定、没出错。
    Wait-Until { (Invoke-RestMethod -Uri "$BaseUrl/api/v1/info" -TimeoutSec 5).service_version -eq $Version } `
        "GET /api/v1/info to report version $Version"
    $page = Invoke-WebRequest -Uri "$BaseUrl/" -TimeoutSec 10
    if ($page.StatusCode -ne 200 -or "$($page.Headers['Content-Type'])" -notmatch 'text/html') {
        throw "GET / returned $($page.StatusCode) $($page.Headers['Content-Type'])"
    }
    Wait-Until {
        $run = Invoke-RestMethod -Uri "$BaseUrl/api/v1/run" -TimeoutSec 5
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

    # 开始菜单。
    $lnk = Join-Path $StartMenuDir 'OpenInspect.lnk'
    if (-not (Test-Path -LiteralPath $lnk)) { throw "missing start menu shortcut $lnk" }
    $shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut($lnk)
    if ($shortcut.Arguments -notmatch '--app=http://127\.0\.0\.1:8640/') {
        throw "start menu shortcut runs '$($shortcut.TargetPath) $($shortcut.Arguments)'"
    }
    Write-Host "installed in ${Dir}: OK"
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
    if (Test-Path -LiteralPath $StartMenuDir) { throw "start menu folder $StartMenuDir is still there" }
    if (-not (Test-Path -LiteralPath (Join-Path $DataDir 'station.json'))) { throw 'the uninstaller removed the data directory' }
    Write-Host "uninstalled from ${Dir}: OK"
}

if (-not (Test-Path -LiteralPath $Setup)) { throw "installer not found: $Setup" }
if (Get-Service -Name $ServiceName -ErrorAction SilentlyContinue) {
    throw "service $ServiceName already exists: run this on a machine without OpenInspect"
}

Write-Host "== 1. silent install into $DefaultDir"
$code = Invoke-Exe $Setup '/S'
if ($code -ne 0) { throw "the installer exited with $code" }
Assert-Installed $DefaultDir

Write-Host '== 2. install the same version again (upgrade): the data directory stays as it is'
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

Write-Host '== 3. silent uninstall'
Invoke-Uninstall $DefaultDir

# C:\OI 测试\OpenInspect：中文用码位写，不管这个脚本按什么编码读都一样。
$custom = "$env:SystemDrive\OI $([char]0x6D4B)$([char]0x8BD5)\OpenInspect"
Write-Host "== 4. silent install into $custom, then uninstall"
$code = Invoke-Exe $Setup "/S /D=$custom"
if ($code -ne 0) { throw "the installer exited with $code for /D=$custom" }
Assert-Installed $custom
Invoke-Uninstall $custom

Write-Host 'installer smoke test passed'
