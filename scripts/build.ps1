[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [ValidateSet('', 'Visual Studio 18 2026', 'Visual Studio 17 2022')][string]$Generator = '',
    [switch]$Package,
    [switch]$Preview,
    [switch]$BootstrapInno,
    [switch]$SkipBuild,
    [switch]$SkipTests,
    [ValidatePattern('^V?\d+\.\d+\.\d+$')][string]$ReleaseVersion,
    [ValidatePattern('^[A-Za-z0-9-]+$')][string]$BuildLabel,
    [string]$InnoCompiler
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$buildRoot = Join-Path $projectRoot 'build'
$appName = 'Define Translate'
$appExeName = "$appName.exe"
function Resolve-VsGenerator {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $versions = & $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion 2>$null
        foreach ($v in @($versions)) {
            if ($v -match '^18\.') { return 'Visual Studio 18 2026' }
        }
        foreach ($v in @($versions)) {
            if ($v -match '^17\.') { return 'Visual Studio 17 2022' }
        }
    }
    return 'Visual Studio 17 2022'
}
if (!$Generator) { $Generator = Resolve-VsGenerator }
function Invoke-Checked {
    param([string]$Program, [string[]]$ToolArguments)
    & $Program @ToolArguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE." }
}
& (Join-Path $PSScriptRoot 'Get-Ocr.ps1') -BuildRoot $buildRoot
if (!$SkipBuild) {
    & (Join-Path $PSScriptRoot 'Get-WinUI.ps1') -BuildRoot $buildRoot
    Invoke-Checked 'cmake' @('-S', $projectRoot, '-B', $buildRoot, '-G', $Generator, '-A', 'x64')
    Invoke-Checked 'cmake' @('--build', $buildRoot, '--config', $Configuration, '--parallel', '1')
}
if (!$SkipTests -and (Test-Path -LiteralPath (Join-Path $projectRoot 'tests/CoreTests.cpp')) -and (Test-Path -LiteralPath (Join-Path $buildRoot 'CTestTestfile.cmake'))) {
    Invoke-Checked 'ctest' @('--test-dir', $buildRoot, '-C', $Configuration, '--output-on-failure')
}
$appBinary = Join-Path $buildRoot "$Configuration/$appExeName"
if (!(Test-Path -LiteralPath $appBinary)) { throw "Application binary missing: $appBinary" }
$appVersion = (Get-Item -LiteralPath $appBinary).VersionInfo.ProductVersion
$iconSource = Join-Path $projectRoot 'resources/app.ico'
$iconHash = (Get-FileHash -LiteralPath $iconSource -Algorithm SHA256).Hash.ToLowerInvariant()
$iconName = "$appName-icon-$($iconHash.Substring(0,16)).ico"
$builtIcon = Join-Path (Split-Path -Parent $appBinary) $iconName
if (!(Test-Path -LiteralPath $builtIcon) -or (Get-FileHash -LiteralPath $builtIcon -Algorithm SHA256).Hash.ToLowerInvariant() -ne $iconHash) { throw 'Built taskbar icon is missing or differs from source. Rebuild before packaging.' }
if ($appVersion -notmatch '^\d+\.\d+\.\d+(?:\.\d+)?$') { throw 'Application version is missing or invalid.' }
$suffix = if ($Preview) { '-WinUI3-preview' } else { '' }
if ($BuildLabel) { $suffix += "-$BuildLabel" }
if ($ReleaseVersion -and $ReleaseVersion.TrimStart('V') -ne $appVersion) { throw 'Requested release version does not match the application binary. Version numbers are not changed automatically.' }
$distributionRoot = Join-Path $projectRoot '__release_packages__/临时'
if ($ReleaseVersion) { $distributionRoot = Join-Path $projectRoot "__release_packages__/V$($ReleaseVersion.TrimStart('V'))" }
else {
    $buildTime = [TimeZoneInfo]::ConvertTime([DateTimeOffset]::UtcNow, [TimeZoneInfo]::FindSystemTimeZoneById('China Standard Time')).ToString('yyyyMMdd-HHmmss-fff')
    $distributionRoot = Join-Path $distributionRoot $buildTime
}
$portableZipPath = Join-Path $distributionRoot "$appName-V$appVersion$suffix-portable.zip"
$setupName = "$appName-Setup-V$appVersion$suffix"
$setupPath = Join-Path $distributionRoot "$setupName.exe"
$plannedOutputs = @($portableZipPath)
if ($Package) { $plannedOutputs += $setupPath }
foreach ($outputPath in $plannedOutputs) {
    if (Test-Path -LiteralPath $outputPath) { throw "Existing delivery package will not be overwritten: $outputPath" }
}
$stageRoot = Join-Path $buildRoot "package-stage/$Configuration$suffix"
# 暂存目录仅包含可再发行文件；构建、测试及诊断文件不进入交付包。
if (Test-Path -LiteralPath $stageRoot) {
    $resolvedStage = (Resolve-Path -LiteralPath $stageRoot).Path
    $allowedStage = [IO.Path]::GetFullPath((Join-Path $buildRoot 'package-stage')) + [IO.Path]::DirectorySeparatorChar
    if (!$resolvedStage.StartsWith($allowedStage, [StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid staging directory.' }
    Remove-Item -LiteralPath $resolvedStage -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $stageRoot, $distributionRoot, (Join-Path $stageRoot 'licenses') | Out-Null
Get-ChildItem -LiteralPath (Join-Path $buildRoot 'ocr-runtime') | Copy-Item -Destination $stageRoot -Recurse -Force
# 清理已被服务端/增强权重遮蔽的回退权重，避免交付包携带运行期不会加载的冗余模型。
foreach ($pair in @(
    @('det-server.onnx', 'det.onnx'),
    @('rec-ja-server.onnx', 'rec-ja.onnx'),
    @('rec-en-server.onnx', 'rec-en.onnx'),
    @('rec-ko-server.onnx', 'rec-ko.onnx')
)) {
    $preferred = Join-Path $stageRoot "models/$($pair[0])"
    $shadowed = Join-Path $stageRoot "models/$($pair[1])"
    if ((Test-Path -LiteralPath $preferred) -and (Test-Path -LiteralPath $shadowed)) {
        Remove-Item -LiteralPath $shadowed -Force
    }
}
Copy-Item -LiteralPath $appBinary -Destination (Join-Path $stageRoot $appExeName)
Copy-Item -LiteralPath $builtIcon -Destination (Join-Path $stageRoot $iconName)
Get-ChildItem -LiteralPath (Join-Path $buildRoot 'winui-runtime') | Copy-Item -Destination $stageRoot -Recurse -Force
Copy-Item -LiteralPath (Join-Path $projectRoot 'third_party/nlohmann/LICENSE.MIT') -Destination (Join-Path $stageRoot 'licenses/nlohmann-json-LICENSE.txt')
$projectLicense = Join-Path $projectRoot 'LICENSE'
if (Test-Path -LiteralPath $projectLicense) {
    Copy-Item -LiteralPath $projectLicense -Destination (Join-Path $stageRoot 'licenses/DefineTranslate-LICENSE.txt')
}
foreach ($name in @('Foundation.1.8.260803002', 'InteractiveExperiences.1.8.260708001', 'WinUI.1.8.260803003')) {
    Copy-Item -LiteralPath (Join-Path $buildRoot "_deps/packages/Microsoft.WindowsAppSDK.$name/license.txt") -Destination (Join-Path $stageRoot "licenses/WindowsAppSDK-$name.txt")
}
foreach ($name in @('Microsoft.UI.Xaml.dll', 'Microsoft.WindowsAppRuntime.dll', 'resources.pri', 'vcruntime140.dll', 'msvcp140.dll')) {
    if (!(Test-Path -LiteralPath (Join-Path $stageRoot $name))) { throw "Required runtime file missing: $name" }
}
$binaryHash = (Get-FileHash -LiteralPath $appBinary -Algorithm SHA256).Hash
if ((Get-FileHash -LiteralPath (Join-Path $stageRoot $appExeName) -Algorithm SHA256).Hash -ne $binaryHash) { throw 'Application copy integrity verification failed.' }
foreach ($binary in Get-ChildItem -LiteralPath $stageRoot -File | Where-Object Extension -In '.exe', '.dll') {
    $signature = Get-AuthenticodeSignature -LiteralPath $binary.FullName
    if ($binary.Name -eq $appExeName) {
        if ($signature.Status -notin @('Valid', 'NotSigned')) { throw "Application signature invalid: $($signature.Status)" }
    } elseif ($signature.Status -ne 'Valid') { throw "Runtime signature invalid: $($binary.Name): $($signature.Status)" }
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($stageRoot, $portableZipPath, [IO.Compression.CompressionLevel]::Optimal, $false)
$archive = [IO.Compression.ZipFile]::OpenRead($portableZipPath)
try {
    $files = @(Get-ChildItem -LiteralPath $stageRoot -Recurse -File)
    if ($archive.Entries.Count -ne $files.Count) { throw 'Portable archive file count differs from staging.' }
    foreach ($file in $files) {
        $relative = $file.FullName.Substring($stageRoot.Length + 1).Replace('\', '/')
        $entry = $archive.GetEntry($relative)
        if (!$entry) { throw "Portable archive entry missing: $relative" }
        $stream = $entry.Open(); $hasher = [Security.Cryptography.SHA256]::Create()
        try { $entryHash = [BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '') }
        finally { $stream.Dispose(); $hasher.Dispose() }
        if ($entryHash -ne (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash) { throw "Portable archive integrity verification failed: $relative" }
    }
} finally { $archive.Dispose() }
Write-Host "Portable archive verified: $portableZipPath"
if ($Package) {
    if ($Configuration -ne 'Release') { throw 'Installer packages must use a Release build.' }
    if (!$InnoCompiler) {
        $localCompiler = Join-Path $projectRoot 'build-tools/inno-6.7.3/ISCC.exe'
        $installedCompiler = Get-Command 'ISCC.exe' -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $localCompiler) { $InnoCompiler = $localCompiler }
        elseif ($installedCompiler) { $InnoCompiler = $installedCompiler.Source }
        elseif ($BootstrapInno) { $InnoCompiler = & (Join-Path $PSScriptRoot 'Get-InnoSetup.ps1') }
        else { throw 'Inno Setup compiler not found. Use -BootstrapInno or -InnoCompiler <absolute ISCC.exe path>.' }
    }
    Invoke-Checked $InnoCompiler @('/Qp', "/DAppVersion=$appVersion", "/DAppStage=$stageRoot", "/DAppIconName=$iconName", "/DPackageOutput=$distributionRoot", "/DPackageName=$setupName", (Join-Path $projectRoot 'installer/setup.iss'))
    if (!(Test-Path -LiteralPath $setupPath)) { throw 'Installer compiler did not produce the expected setup EXE.' }
    $signature = Get-AuthenticodeSignature -LiteralPath $setupPath
    if ($signature.Status -notin @('Valid', 'NotSigned')) { throw "Installer signature verification failed: $($signature.Status)" }
    Write-Host "Installer ready: $setupPath"
}
# Every file written under the workspace inherits its low integrity label. Windows starts a low
# integrity image as a low integrity process, and %TEMP% plus %LOCALAPPDATA% refuse such a process,
# which surfaces as "Setup cannot create directory ... Error 5: Access is denied". Relabel the
# delivery so the installer and the portable build run at medium integrity.
& icacls.exe $distributionRoot /setintegritylevel Medium /T /C /Q | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Delivery integrity label restore failed: $distributionRoot" }
