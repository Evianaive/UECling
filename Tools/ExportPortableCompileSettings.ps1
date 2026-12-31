[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$EngineRoot,

    [Parameter(Mandatory)]
    [string]$BuildPluginRoot,

    [Parameter(Mandatory)]
    [string]$OutputDirectory
)

$ErrorActionPreference = 'Stop'

$engineDirectory = (Get-Item -LiteralPath (Join-Path $EngineRoot 'Engine')).FullName
$pluginDirectory = (Get-Item -LiteralPath $BuildPluginRoot).FullName
$moduleSettings = Get-Content -LiteralPath (Join-Path $pluginDirectory 'ModuleBuildInfos.json') -Raw |
    ConvertFrom-Json -AsHashtable
$generatedHeaderSettings = Get-Content -LiteralPath (Join-Path $pluginDirectory 'GeneratedHeaderPaths.txt')
$globalDefines = Get-Item -LiteralPath (Join-Path $pluginDirectory 'Source/BuildGlobalDefines.h')

if (-not $moduleSettings.Modules -or $moduleSettings.Platform -ne 'Win64' -or
    $moduleSettings.Configuration -ne 'Development' -or $globalDefines.Length -eq 0) {
    throw 'Expected nonempty Development Win64 Editor compile settings exported by UBT and UHT.'
}
if (Test-Path -LiteralPath $OutputDirectory) {
    throw "OutputDirectory already exists: $OutputDirectory"
}

function ConvertTo-PortablePath([string]$Path) {
    if (-not [IO.Path]::IsPathFullyQualified($Path)) {
        throw "Expected an absolute UBT or UHT path: '$Path'"
    }
    $absolute = [IO.Path]::GetFullPath($Path)
    foreach ($base in @(
        @{ Path = $pluginDirectory; Token = '$(PluginDir)' }
        @{ Path = $engineDirectory; Token = '$(EngineDir)' }
    )) {
        $relative = [IO.Path]::GetRelativePath($base.Path, $absolute).Replace('\', '/')
        if (-not [IO.Path]::IsPathRooted($relative) -and $relative -ne '..' -and -not $relative.StartsWith('../')) {
            if ($relative -eq '.') { $relative = '' }
            return "$($base.Token)/$relative"
        }
    }
}

$modules = [ordered]@{}
$omittedModules = [System.Collections.Generic.List[string]]::new()
foreach ($entry in $moduleSettings.Modules.GetEnumerator()) {
    $directory = ConvertTo-PortablePath $entry.Value.Directory
    if (-not $directory) {
        $omittedModules.Add($entry.Key)
        continue
    }
    $module = [ordered]@{
        Name = $entry.Value.Name
        Directory = $directory
        PublicDefinitions = @($entry.Value.PublicDefinitions)
    }
    foreach ($field in @('PublicIncludePaths', 'PublicSystemIncludePaths')) {
        $module[$field] = @(
            foreach ($include in $entry.Value[$field]) {
                $portable = ConvertTo-PortablePath $include
                if (-not $portable) {
                    throw "Module '$($entry.Key)' refers to a host-only path in $($field): $include"
                }
                $portable
            }
        )
    }
    $modules.Add($entry.Key, $module)
}

foreach ($required in @('Core', 'CoreUObject', 'ClingRuntime')) {
    if (-not $modules.Contains($required)) {
        throw "Missing required module: $required"
    }
}

$omittedGeneratedHeaders = 0
$generatedHeaders = @(
    foreach ($line in $generatedHeaderSettings) {
        $path = $line.Trim()
        if (-not $path) { continue }
        $portable = ConvertTo-PortablePath $path
        if ($portable) {
            $portable
        } else {
            $omittedGeneratedHeaders++
        }
    }
)
if (-not $generatedHeaders.Count -or -not ($generatedHeaders -like '$(EngineDir)/*/CoreUObject/UHT')) {
    throw 'Missing CoreUObject generated header directory in the exported settings.'
}

$settings = [ordered]@{ Modules = $modules } | ConvertTo-Json -Depth 7
$output = [IO.Path]::GetFullPath($OutputDirectory)
[void][IO.Directory]::CreateDirectory((Join-Path $output 'Source'))
Set-Content -LiteralPath (Join-Path $output 'ModuleBuildInfos.json') -Value $settings -Encoding utf8NoBOM
Set-Content -LiteralPath (Join-Path $output 'GeneratedHeaderPaths.txt') -Value $generatedHeaders -Encoding utf8NoBOM
Copy-Item -LiteralPath $globalDefines.FullName -Destination (Join-Path $output 'Source/BuildGlobalDefines.h')
[pscustomobject]@{
    output_directory = $output
    modules = $modules.Count
    omitted_modules = $omittedModules.ToArray()
    generated_header_directories = $generatedHeaders.Count
    omitted_generated_header_directories = $omittedGeneratedHeaders
}
