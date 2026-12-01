[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ProjectFile,
    [Parameter(Mandatory)][string]$EngineBuildVersion,
    [Parameter(Mandatory)][string]$Generation,
    [Parameter(Mandatory)][string[]]$Dll,
    [string]$CatalogExport = 'UEClingGetScriptCatalog',
    [switch]$RetireOnIdle,
    [switch]$StageOnly
)

$ErrorActionPreference = 'Stop'
$generationPattern = '^[A-Za-z0-9][A-Za-z0-9._-]{0,79}$'
$dllPattern = '^[A-Za-z0-9][A-Za-z0-9._-]{0,99}\.dll$'
$exportPattern = '^[A-Za-z_][A-Za-z0-9_]{0,95}$'

function Test-GenerationName([string]$Name) {
    $Name -cmatch $generationPattern -and !$Name.EndsWith('.')
}

function Read-Json([string]$Path) {
    if ([IO.File]::Exists($Path)) {
        try { Get-Content -Raw -LiteralPath $Path | ConvertFrom-Json }
        catch { return $null }
    }
}

function Save-Json([string]$Path, $Value) {
    $json = $Value | ConvertTo-Json -Depth 7
    [IO.File]::WriteAllText($Path, $json + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
}

if (!(Test-GenerationName $Generation) -or $CatalogExport -cnotmatch $exportPattern) {
    throw 'Invalid script cache generation ID or catalog export name.'
}
$uproject = Get-Item -LiteralPath $ProjectFile
if ($uproject.PSIsContainer -or $uproject.Extension -ine '.uproject') {
    throw 'ProjectFile must be a .uproject file.'
}
$engine = Read-Json (Get-Item -LiteralPath $EngineBuildVersion).FullName
if (!$engine -or $engine.Changelist -le 0) {
    throw 'EngineBuildVersion must identify an installed engine changelist.'
}
if (!$Dll.Count -or $Dll.Count -gt 256) {
    throw 'Provide between 1 and 256 script DLLs.'
}
$sources = @($Dll | ForEach-Object { Get-Item -LiteralPath $_ })
$names = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($source in $sources) {
    if ($source.PSIsContainer -or $source.Name -inotmatch $dllPattern -or !$names.Add($source.Name)) {
        throw "Invalid or duplicate script DLL filename: $($source.Name)"
    }
}

$root = [IO.Path]::GetFullPath((Join-Path $uproject.DirectoryName 'Saved/UECling/ScriptCache'))
$null = [IO.Directory]::CreateDirectory($root)
$activePath = Join-Path $root 'active.json'
$generationPath = Join-Path $root $Generation
$lockPath = Join-Path $root 'publish.lock'

function Read-ValidGeneration([string]$Id) {
    if (!(Test-GenerationName $Id)) { return }
    $folder = Join-Path $root $Id
    $cache = Read-Json (Join-Path $folder 'manifest.json')
    if (!$cache -or $cache.version -ne 1 -or $cache.id -cne $Id -or
        $cache.engine_changelist -ne $engine.Changelist -or $cache.project -cne $uproject.BaseName -or
        $cache.platform -cne 'Win64' -or !$cache.dlls.Count -or $cache.dlls.Count -gt 256) {
        return
    }
    $retirePolicy = $cache.PSObject.Properties['retire_on_idle']
    if ($retirePolicy -and $retirePolicy.Value -isnot [bool]) { return }
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($item in $cache.dlls) {
        if ($item.file -inotmatch $dllPattern -or !$seen.Add($item.file) -or
            $item.export -cnotmatch $exportPattern -or $item.sha1 -cnotmatch '^[A-F0-9]{40}$') {
            return
        }
        $file = Join-Path $folder $item.file
        if (![IO.File]::Exists($file) -or (Get-FileHash -Algorithm SHA1 -LiteralPath $file).Hash -cne $item.sha1) {
            return
        }
    }
    return $cache
}

$lock = [IO.File]::Open($lockPath, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
$nonce = [Guid]::NewGuid().ToString('N')
$pending = Join-Path $root ".publish-$nonce"
$indexTemp = Join-Path $root ".active-$nonce.json"
$indexBackup = Join-Path $root ".backup-$nonce.json"
$replaced = $false
try {
    $oldIndex = Read-Json $activePath
    $lastGood = Read-Json (Join-Path $root 'last-good.json')
    $previous = ''
    $candidates = @()
    if ($lastGood.version -eq 1) { $candidates += [string]$lastGood.generation }
    if ($oldIndex.version -eq 1) {
        $candidates += [string]$oldIndex.current, [string]$oldIndex.previous
    }
    foreach ($candidate in ($candidates | Select-Object -Unique)) {
        if ($candidate -ine $Generation -and (Read-ValidGeneration $candidate)) {
            $previous = $candidate
            break
        }
    }

    $records = @(foreach ($source in $sources) {
        $row = [ordered]@{
            file = $source.Name
            export = $CatalogExport
            sha1 = (Get-FileHash -Algorithm SHA1 -LiteralPath $source.FullName).Hash
        }
        $pdb = [IO.Path]::ChangeExtension($source.FullName, '.pdb')
        if ([IO.File]::Exists($pdb)) {
            $row.pdb = [IO.Path]::GetFileName($pdb)
            $row.pdb_sha1 = (Get-FileHash -Algorithm SHA1 -LiteralPath $pdb).Hash
        }
        $row
    })

    if ([IO.Directory]::Exists($generationPath)) {
        $existing = Read-ValidGeneration $Generation
        if (!$existing -or $existing.dlls.Count -ne $records.Count -or
            [bool]$existing.retire_on_idle -ne [bool]$RetireOnIdle) {
            throw "Existing generation is incomplete or different: $Generation"
        }
        for ($i = 0; $i -lt $records.Count; $i++) {
            $old = $existing.dlls[$i]
            $new = $records[$i]
            if ($old.file -cne $new.file -or $old.export -cne $new.export -or $old.sha1 -cne $new.sha1 -or
                $old.pdb -cne $new.pdb -or $old.pdb_sha1 -cne $new.pdb_sha1) {
                throw "Existing generation has a different manifest: $Generation"
            }
            if ($new.pdb -and (Get-FileHash -Algorithm SHA1 -LiteralPath (Join-Path $generationPath $new.pdb)).Hash -cne $new.pdb_sha1) {
                throw "Existing generation has a different PDB: $Generation"
            }
        }
    }
    else {
        $null = [IO.Directory]::CreateDirectory($pending)
        for ($i = 0; $i -lt $records.Count; $i++) {
            $record = $records[$i]
            $source = $sources[$i].FullName
            $target = Join-Path $pending $record.file
            [IO.File]::Copy($source, $target)
            if ((Get-FileHash -Algorithm SHA1 -LiteralPath $target).Hash -cne $record.sha1) {
                throw "DLL changed during publication: $source"
            }
            if ($record.pdb) {
                $symbols = Join-Path $pending $record.pdb
                [IO.File]::Copy([IO.Path]::ChangeExtension($source, '.pdb'), $symbols)
                if ((Get-FileHash -Algorithm SHA1 -LiteralPath $symbols).Hash -cne $record.pdb_sha1) {
                    throw "PDB changed during publication: $source"
                }
            }
        }
        $manifest = [ordered]@{
            version = 1
            id = $Generation
            engine_changelist = [int64]$engine.Changelist
            platform = 'Win64'
            project = $uproject.BaseName
            dlls = $records
        }
        # Opt in only for synchronous DLLs that keep no code references after a call.
        if ($RetireOnIdle) { $manifest.retire_on_idle = $true }
        Save-Json (Join-Path $pending 'manifest.json') $manifest
        [IO.Directory]::Move($pending, $generationPath)
    }

    if ($StageOnly) {
        [pscustomobject]@{generation=$Generation; manifest=(Join-Path $generationPath 'manifest.json')}
        return
    }

    if ($oldIndex.version -ne 1 -or $oldIndex.current -cne $Generation) {
        Save-Json $indexTemp ([ordered]@{version = 1; current = $Generation; previous = $previous})
        if ([IO.File]::Exists($activePath)) {
            [IO.File]::Replace($indexTemp, $activePath, $indexBackup)
            $replaced = $true
        }
        else {
            [IO.File]::Move($indexTemp, $activePath)
        }
    }
    else { $previous = [string]$oldIndex.previous }

    [pscustomobject]@{generation=$Generation; previous=$previous; index=$activePath; manifest=(Join-Path $generationPath 'manifest.json')}
}
finally {
    try {
        if ([IO.File]::Exists($indexBackup)) {
            if ($replaced) { [IO.File]::Delete($indexBackup) }
            elseif (![IO.File]::Exists($activePath)) { [IO.File]::Move($indexBackup, $activePath) }
        }
        if ([IO.File]::Exists($indexTemp)) { [IO.File]::Delete($indexTemp) }
        if ([IO.Directory]::Exists($pending) -and [IO.Path]::GetDirectoryName($pending) -eq $root) {
            [IO.Directory]::Delete($pending, $true)
        }
    }
    finally { $lock.Dispose() }
}
