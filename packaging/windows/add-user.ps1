# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 为 OpenInspect 检测服务添加登录账号（Windows PowerShell 5.1 兼容，必须保存为带 BOM 的 UTF-8）。
# 默认交互选择角色；带 -FirstAdmin 时固定创建管理员账号（供安装程序完成页及局域网设置调用）。

param(
    [switch] $FirstAdmin
)

$ErrorActionPreference = 'Stop'

# 不是管理员时通过 UAC 以管理员身份重新运行本脚本。
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"")
    if ($FirstAdmin) {
        $argList += '-FirstAdmin'
    }
    try {
        Start-Process -FilePath "$env:WINDIR\System32\WindowsPowerShell\v1.0\powershell.exe" `
            -ArgumentList $argList -Verb RunAs
    } catch {
        Write-Host "需要管理员权限才能修改账号文件：$($_.Exception.Message)" -ForegroundColor Red
        [void](Read-Host '按回车键关闭窗口')
        exit 1
    }
    exit 0
}

try {
    [Console]::OutputEncoding = [Text.Encoding]::UTF8
} catch {
    # 忽略无控制台句柄时的设置失败
}

$DataDir = Join-Path $env:ProgramData 'OpenInspect'
$UsersFile = Join-Path $DataDir 'users.json'
$AuditDir = Join-Path $DataDir 'data'
$StationExe = Join-Path $PSScriptRoot 'oi_station.exe'

Write-Host '=== OpenInspect 添加账号 ==='
Write-Host "账号文件：$UsersFile"
Write-Host ''

if (-not (Test-Path -LiteralPath $StationExe)) {
    Write-Host "找不到程序：$StationExe" -ForegroundColor Red
    [void](Read-Host '按回车键关闭窗口')
    exit 1
}

$userName = ''
while ($true) {
    $rawName = Read-Host '请输入账号名（直接回车取消）'
    if ([string]::IsNullOrWhiteSpace($rawName)) {
        Write-Host '已取消创建账号。'
        [void](Read-Host '按回车键关闭窗口')
        exit 1
    }
    $userName = $rawName.Trim()
    break
}

if ($FirstAdmin) {
    $role = 'admin'
    Write-Host '角色：管理员（admin）'
} else {
    $role = ''
    while ($role -eq '') {
        Write-Host '请选择角色：'
        Write-Host '  1 - 管理员（admin）'
        Write-Host '  2 - 工程师（engineer）'
        Write-Host '  3 - 操作工（viewer）'
        $choice = (Read-Host '请输入 1、2 或 3').Trim()
        switch ($choice) {
            '1' { $role = 'admin' }
            '2' { $role = 'engineer' }
            '3' { $role = 'viewer' }
            default { Write-Host '无效选择，请输入 1、2 或 3。' -ForegroundColor Yellow }
        }
    }
}

Write-Host ''
Write-Host '接下来请输入密码（至少 8 位，输入时不显示字符）：'
& $StationExe --users $UsersFile --data-dir $AuditDir --add-user $userName --role $role
$exitCode = $LASTEXITCODE

Write-Host ''
if ($exitCode -eq 0) {
    Write-Host "账号 '$userName'（$role）已创建。" -ForegroundColor Green
} else {
    Write-Host "创建账号失败（退出码 $exitCode）。" -ForegroundColor Red
}

[void](Read-Host '按回车键关闭窗口')
exit $exitCode
