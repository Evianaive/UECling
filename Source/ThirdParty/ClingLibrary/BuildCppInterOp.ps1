[CmdletBinding()]
param(
    [string]$Configuration = 'RelWithDebInfo',
    [string]$Generator = 'Visual Studio 17 2022',
    [string]$Platform = 'x64',
    [string]$LLVMInstallDir = '',
    [string]$LLVMDir = '',
    [string]$ClangDir = '',
    [string]$ClingDir = '',
    [string]$BuildDir = '',
    [switch]$UseCling,
    [switch]$CleanBuildDir
)

$ErrorActionPreference = 'Stop'

function Resolve-ExistingPath {
    param(
        [string]$Path,
        [string]$Description
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        throw "$Description is required."
    }

    $Resolved = Resolve-Path -LiteralPath $Path -ErrorAction Stop
    return $Resolved.Path
}

function Ensure-Directory {
    param([string]$Path)

    if (-not (Test-Path -LiteralPath $Path)) {
        New-Item -ItemType Directory -Path $Path | Out-Null
    }
}

function Find-SingleArtifact {
    param(
        [string]$SearchRoot,
        [string[]]$FileNames,
        [string]$Description
    )

    foreach ($Name in $FileNames) {
        $Match = Get-ChildItem -Path $SearchRoot -Recurse -File -Filter $Name | Select-Object -First 1
        if ($Match) {
            return $Match.FullName
        }
    }

    throw "Failed to find $Description under $SearchRoot."
}

$ThirdPartyDir = Resolve-Path -LiteralPath $PSScriptRoot
$LLVMStageRoot = Join-Path $ThirdPartyDir 'LLVM'
$CppInterOpSourceDir = Join-Path $LLVMStageRoot 'CppInterOp'

if (-not (Test-Path -LiteralPath $CppInterOpSourceDir)) {
    throw "CppInterOp submodule directory was not found: $CppInterOpSourceDir"
}

if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $PluginRoot = Resolve-Path -LiteralPath (Join-Path $ThirdPartyDir '..\..')
    $BuildDir = Join-Path $PluginRoot 'Intermediate\ThirdParty\CppInterOp-build'
}

if ($CleanBuildDir -and (Test-Path -LiteralPath $BuildDir)) {
    Remove-Item -LiteralPath $BuildDir -Recurse -Force
}

Ensure-Directory -Path $BuildDir

if (-not [string]::IsNullOrWhiteSpace($LLVMInstallDir)) {
    $LLVMInstallDir = Resolve-ExistingPath -Path $LLVMInstallDir -Description 'LLVMInstallDir'
    if ([string]::IsNullOrWhiteSpace($LLVMDir)) {
        $LLVMDir = Join-Path $LLVMInstallDir 'lib\cmake\llvm'
    }
    if ([string]::IsNullOrWhiteSpace($ClangDir)) {
        $ClangDir = Join-Path $LLVMInstallDir 'lib\cmake\clang'
    }
    if ($UseCling -and [string]::IsNullOrWhiteSpace($ClingDir)) {
        $ClingDir = Join-Path $LLVMInstallDir 'lib\cmake\cling'
    }
}

$LLVMDir = Resolve-ExistingPath -Path $LLVMDir -Description 'LLVMDir'
$ClangDir = Resolve-ExistingPath -Path $ClangDir -Description 'ClangDir'
if ($UseCling) {
    $ClingDir = Resolve-ExistingPath -Path $ClingDir -Description 'ClingDir'
}

$ReplMode = if ($UseCling) { 'OFF' } else { 'ON' }
$ClingMode = if ($UseCling) { 'ON' } else { 'OFF' }

$CMakeArgs = @(
    '-S', $CppInterOpSourceDir,
    '-B', $BuildDir,
    '-G', $Generator,
    '-A', $Platform,
    "-DCPPINTEROP_USE_REPL=$ReplMode",
    "-DCPPINTEROP_USE_CLING=$ClingMode",
    '-DCPPINTEROP_ENABLE_TESTING=OFF',
    '-DBUILD_SHARED_LIBS=ON',
    "-DLLVM_DIR=$LLVMDir",
    "-DClang_DIR=$ClangDir"
)

if ($UseCling) {
    $CMakeArgs += "-DCling_DIR=$ClingDir"
}

Write-Host 'Configure command:' -ForegroundColor Cyan
Write-Host ('cmake ' + ($CMakeArgs -join ' '))
& cmake @CMakeArgs
if ($LASTEXITCODE -ne 0) {
    throw "CMake configure failed with exit code $LASTEXITCODE."
}

$BuildArgs = @(
    '--build', $BuildDir,
    '--config', $Configuration,
    '--target', 'clangCppInterOp'
)

Write-Host 'Build command:' -ForegroundColor Cyan
Write-Host ('cmake ' + ($BuildArgs -join ' '))
& cmake @BuildArgs
if ($LASTEXITCODE -ne 0) {
    throw "CMake build failed with exit code $LASTEXITCODE."
}

$StageIncludeDir = Join-Path $LLVMStageRoot 'include\CppInterOp'
$StageLibDir = Join-Path $LLVMStageRoot ('lib\' + $Configuration)
$StageBinDir = Join-Path $LLVMStageRoot ('bin\' + $Configuration)
$StageClangLibDir = Join-Path $LLVMStageRoot 'lib\clang'

Ensure-Directory -Path $StageIncludeDir
Ensure-Directory -Path $StageLibDir
Ensure-Directory -Path $StageBinDir
Ensure-Directory -Path $StageClangLibDir

Copy-Item -Path (Join-Path $CppInterOpSourceDir 'include\CppInterOp\*.h') -Destination $StageIncludeDir -Force

$LibraryPath = Find-SingleArtifact -SearchRoot $BuildDir -FileNames @('clangCppInterOp.lib', 'libclangCppInterOp.a') -Description 'clangCppInterOp import library'
$RuntimePath = Find-SingleArtifact -SearchRoot $BuildDir -FileNames @('clangCppInterOp.dll', 'libclangCppInterOp.so', 'libclangCppInterOp.dylib') -Description 'clangCppInterOp runtime library'

Copy-Item -LiteralPath $LibraryPath -Destination $StageLibDir -Force
Copy-Item -LiteralPath $RuntimePath -Destination $StageBinDir -Force

$PdbPath = Get-ChildItem -Path $BuildDir -Recurse -File -Filter 'clangCppInterOp.pdb' | Select-Object -First 1
if ($PdbPath) {
    Copy-Item -LiteralPath $PdbPath.FullName -Destination $StageBinDir -Force
}

if ($LLVMInstallDir) {
    $LLVMClangResourceRoot = Join-Path $LLVMInstallDir 'lib\clang'
    if (Test-Path -LiteralPath $LLVMClangResourceRoot) {
        Get-ChildItem -LiteralPath $LLVMClangResourceRoot -Directory | ForEach-Object {
            $Destination = Join-Path $StageClangLibDir $_.Name
            if (Test-Path -LiteralPath $Destination) {
                Remove-Item -LiteralPath $Destination -Recurse -Force
            }
            Copy-Item -LiteralPath $_.FullName -Destination $Destination -Recurse -Force
        }
    }
}

Write-Host 'Staged files:' -ForegroundColor Green
Write-Host ('  headers -> ' + $StageIncludeDir)
Write-Host ('  libs    -> ' + $StageLibDir)
Write-Host ('  bins    -> ' + $StageBinDir)
