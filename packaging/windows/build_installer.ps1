# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 打包 Windows 安装程序（任务 025）：按组件 cmake --install、核对产物与许可证、调用 NSIS 生成
# OpenInspect-<版本>-win64-setup.exe。
#
# 用法（与 .github/workflows/package.yml 约定一致）：
#   pwsh -NoProfile -File packaging/windows/build_installer.ps1 `
#     -BuildDir build/windows-msvc-camera -Config Release `
#     -VcRedist <vc_redist.x64.exe> -Makensis <makensis.exe> -OutDir <目录>
#Requires -Version 7.2

[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $BuildDir,
    [Parameter(Mandatory)] [string] $Config,
    [Parameter(Mandatory)] [string] $VcRedist,
    [Parameter(Mandatory)] [string] $Makensis,
    [Parameter(Mandatory)] [string] $OutDir
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

$RepoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path
$BuildDirFull = (Resolve-Path -LiteralPath $BuildDir).Path
$VcRedistFull = (Resolve-Path -LiteralPath $VcRedist).Path
$MakensisFull = (Resolve-Path -LiteralPath $Makensis).Path

# 1. 从根 CMakeLists.txt 读取版本号（正则与 .github/workflows/package.yml 一致）。
$cmakeFile = Join-Path $RepoRoot 'CMakeLists.txt'
$verMatch = Select-String -LiteralPath $cmakeFile -Pattern 'project\(OpenInspect VERSION ([0-9]+\.[0-9]+\.[0-9]+)'
if (-not $verMatch) {
    throw "cannot find project(OpenInspect VERSION x.y.z) in $cmakeFile"
}
$Version = $verMatch.Matches[0].Groups[1].Value
Write-Host "Building OpenInspect $Version Windows installer..."

# 2. 按组件安装到 <BuildDir>\installer-stage\<组件>，并确认 Unspecified 组件为空。
$StageRoot = Join-Path $BuildDirFull 'installer-stage'
if (Test-Path -LiteralPath $StageRoot) {
    Remove-Item -LiteralPath $StageRoot -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $StageRoot | Out-Null

$Components = @('core', 'camera', 'onnxruntime', 'openvino', 'ocr', 'tensorrt', 'training', 'python')
foreach ($comp in $Components) {
    $prefix = Join-Path $StageRoot $comp
    Write-Host "== cmake --install component: $comp"
    & cmake --install $BuildDirFull --config $Config --component $comp --prefix $prefix
    if ($LASTEXITCODE -ne 0) {
        throw "cmake --install failed for component '$comp' (exit code $LASTEXITCODE)"
    }
}

$unspecDir = Join-Path $StageRoot '_unspecified'
& cmake --install $BuildDirFull --config $Config --component Unspecified --prefix $unspecDir
if ($LASTEXITCODE -ne 0) {
    throw "cmake --install failed for component 'Unspecified' (exit code $LASTEXITCODE)"
}
if (Test-Path -LiteralPath $unspecDir) {
    $unspecFiles = @(Get-ChildItem -LiteralPath $unspecDir -Recurse -File)
    if ($unspecFiles.Count -gt 0) {
        $list = ($unspecFiles | ForEach-Object { $_.FullName }) -join "`n  "
        throw "component 'Unspecified' is not empty (install() missing COMPONENT):`n  $list"
    }
    Remove-Item -LiteralPath $unspecDir -Recurse -Force
}

# 3. 检查必备文件。
$RequiredFiles = @(
    'core\bin\oi_station.exe',
    'core\bin\oi_cli.exe',
    'core\bin\oi_core.dll',
    'core\bin\libssl-3-x64.dll',
    'core\bin\libcrypto-3-x64.dll',
    'core\licenses\openssl\LICENSE.txt',
    'core\ui\index.html',
    'core\licenses\OpenInspect\LICENSE',
    'camera\bin\plugins\oi_plugin_acquire_aravis.dll',
    'camera\bin\plugins\oi_plugin_acquire_gentl.dll',
    'camera\bin\plugins\libusb-1.0.dll',
    'onnxruntime\bin\plugins\oi_plugin_infer_onnxruntime.dll',
    'openvino\bin\plugins\oi_plugin_infer_openvino.dll',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_tiny_det\model.onnx',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_tiny_rec\model.onnx',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_small_det\model.onnx',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_small_rec\model.onnx',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_medium_det\model.onnx',
    'ocr\bin\plugins\ocr_models\PP-OCRv6_medium_rec\model.onnx',
    'tensorrt\bin\plugins\oi_plugin_infer_tensorrt.dll',
    'training\training\uv.exe',
    'training\training\oi_tools\worker.py',
    'training\training\oi_tools\training_packages.json',
    'python\bin\python\runtime\python.exe',
    'python\bin\python\openinspect\worker.py'
)
$missing = @(
    foreach ($rel in $RequiredFiles) {
        if (-not (Test-Path -LiteralPath (Join-Path $StageRoot $rel))) { $rel }
    }
)
if ($missing.Count -gt 0) {
    $detail = $missing -join "`n  "
    throw ("missing required installer files:`n  $detail`n" +
        "Hint: configure with preset 'windows-msvc-camera' with -DOI_WITH_ONNXRUNTIME=ON " +
        "-DOI_WITH_OPENVINO=ON -DOI_WITH_OCR_MODELS=ON -DOI_WITH_TENSORRT=ON -DOI_WITH_TRAINING_TOOLS=ON " +
        "-DOI_WITH_OPENSSL=ON -DOI_WITH_PYTHON=ON, " +
        "and run 'npm run build' inside ui/ first.")
}

# 4. 复制示例工位与流程到 core\examples\，复制添加账号脚本到 core\bin\add-user.ps1。
$examplesSrc = Join-Path $PSScriptRoot 'examples'
$examplesDst = Join-Path $StageRoot 'core\examples'
Copy-Item -LiteralPath $examplesSrc -Destination $examplesDst -Recurse -Force

$addUserSrc = Join-Path $PSScriptRoot 'add-user.ps1'
if (-not (Test-Path -LiteralPath $addUserSrc)) {
    throw "missing $addUserSrc"
}
Copy-Item -LiteralPath $addUserSrc -Destination (Join-Path $StageRoot 'core\bin\add-user.ps1') -Force

# 5. 复制 NSIS 许可证（COPYING 在 makensis.exe 同级目录）。
$nsisCopying = Join-Path (Split-Path -Parent $MakensisFull) 'COPYING'
if (-not (Test-Path -LiteralPath $nsisCopying)) {
    throw "NSIS COPYING file not found next to makensis: $nsisCopying"
}
$nsisLicenseDir = Join-Path $StageRoot 'core\licenses\NSIS'
New-Item -ItemType Directory -Force -Path $nsisLicenseDir | Out-Null
Copy-Item -LiteralPath $nsisCopying -Destination (Join-Path $nsisLicenseDir 'COPYING') -Force

# 6. 读取 vc_redist.x64.exe 四段版本号。
$vcRaw = (Get-Item -LiteralPath $VcRedistFull).VersionInfo.FileVersionRaw
$vcRev = if ($vcRaw.Revision -lt 0) { 0 } else { $vcRaw.Revision }
$VcRedistVersion = "$($vcRaw.Major).$($vcRaw.Minor).$($vcRaw.Build).$vcRev"
Write-Host "vc_redist.x64.exe version: $VcRedistVersion"

# 7. 汇总第三方许可证，生成 core\licenses\THIRD-PARTY-NOTICES.txt。
$collectScript = Join-Path $RepoRoot 'tools\collect_licenses.py'
$noticesOut = Join-Path $StageRoot 'core\licenses\THIRD-PARTY-NOTICES.txt'
$vcpkgInstalled = Join-Path $BuildDirFull 'vcpkg_installed'
$stageDirs = @($Components | ForEach-Object { Join-Path $StageRoot $_ })
& python $collectScript --version $Version --out $noticesOut `
    --vcpkg-installed $vcpkgInstalled --vc-redist $VcRedistVersion @stageDirs
if ($LASTEXITCODE -ne 0) {
    throw "collect_licenses.py failed (exit code $LASTEXITCODE)"
}
if (-not (Test-Path -LiteralPath $noticesOut)) {
    throw "collect_licenses.py did not create $noticesOut"
}

# 8. 调用 NSIS 打包（只在命令行固定 zlib 压缩，openinspect.nsi 中不写 SetCompressor）。
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDirFull = (Resolve-Path -LiteralPath $OutDir).Path
$OutFile = Join-Path $OutDirFull "OpenInspect-$Version-win64-setup.exe"
$NsiScript = Join-Path $PSScriptRoot 'openinspect.nsi'

& $MakensisFull /V3 /WX /INPUTCHARSET UTF8 `
    '/XSetCompressor /SOLID /FINAL zlib' `
    "/DVERSION=$Version" `
    "/DSTAGE=$StageRoot" `
    "/DVC_REDIST=$VcRedistFull" `
    "/DVC_REDIST_VERSION=$VcRedistVersion" `
    "/DOUTFILE=$OutFile" `
    $NsiScript
if ($LASTEXITCODE -ne 0) {
    throw "makensis failed (exit code $LASTEXITCODE)"
}

# 9. 输出安装包路径与大小。
$info = Get-Item -LiteralPath $OutFile
$sizeMiB = [Math]::Round($info.Length / 1MB, 2)
Write-Host "Installer built: $($info.FullName) ($($info.Length) bytes, $sizeMiB MiB)"
