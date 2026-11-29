$ErrorActionPreference = 'Stop'

# Edit these values once for your local machine, then run this wrapper script.
$Configuration = 'RelWithDebInfo'
$Generator = 'Visual Studio 17 2022'
$Platform = 'x64'

# Preferred: point to one LLVM install/build root that contains lib/cmake/llvm
# and, if you need resource-dir staging, lib/clang.
$LLVMInstallDir = 'D:\C++\LLVM21'

# Optional explicit overrides. Leave empty when LLVMInstallDir is enough.
$LLVMDir = 'D:\C++\LLVM21\lib\cmake\llvm'
$ClangDir = 'D:\C++\LLVM21\lib\cmake\clang'
$ClingDir = ''

# Optional override for the temporary CMake build directory.
$BuildDir = ''

# Set to $true to build against Cling instead of clang-repl.
$UseCling = $false

# Set to $true when you want the wrapper to clear the build directory first.
$CleanBuildDir = $false

$ScriptRootDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildScriptPath = Join-Path $ScriptRootDir 'BuildCppInterOp.ps1'

if (-not (Test-Path -LiteralPath $BuildScriptPath)) {
    throw "BuildCppInterOp.ps1 was not found next to this wrapper: $BuildScriptPath"
}

$Arguments = @{
    Configuration = $Configuration
    Generator = $Generator
    Platform = $Platform
}

if (-not [string]::IsNullOrWhiteSpace($LLVMInstallDir)) {
    $Arguments['LLVMInstallDir'] = $LLVMInstallDir
}
if (-not [string]::IsNullOrWhiteSpace($LLVMDir)) {
    $Arguments['LLVMDir'] = $LLVMDir
}
if (-not [string]::IsNullOrWhiteSpace($ClangDir)) {
    $Arguments['ClangDir'] = $ClangDir
}
if (-not [string]::IsNullOrWhiteSpace($ClingDir)) {
    $Arguments['ClingDir'] = $ClingDir
}
if (-not [string]::IsNullOrWhiteSpace($BuildDir)) {
    $Arguments['BuildDir'] = $BuildDir
}
if ($UseCling) {
    $Arguments['UseCling'] = $true
}
if ($CleanBuildDir) {
    $Arguments['CleanBuildDir'] = $true
}

Write-Host 'Invoking BuildCppInterOp.ps1 with configured defaults...' -ForegroundColor Cyan
& $BuildScriptPath @Arguments
