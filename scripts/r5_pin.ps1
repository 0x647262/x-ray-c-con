<#
.SYNOPSIS
    P0-01 reproduction manifest: pins the R5 implementation tree and its
    comparison inputs so another developer can rebuild the same binary and
    confirm the same source revisions and configuration hashes.

.DESCRIPTION
    Emits, to stdout and optionally to -OutFile:
      - git HEAD commit and working-tree cleanliness
      - MSBuild/toolset version actually available on this machine
      - the ReleaseR5-AVX2|x64 compiler settings, parsed (not hardcoded) from
        src/Layers/xrRenderPC_R5/xrRender_R5.vcxproj
      - a shader corpus digest over the r3/ and shared/ trees resolved from
        -GamedataRoot, matching the search order in
        src/Layers/xrRenderVK/vkShaderCompiler.cpp:56-67
      - a game configuration digest over the cfg_save output at -ConfigFile
      - pipeline-cache state (cold/warm) under -AppDataRoot

    All three data-collection parameters are optional so the script can run
    as a read-only smoke test with no game install present; each section
    reports "not provided" and is skipped rather than failing the run.

.PARAMETER GamedataRoot
    Path to the deployed gamedata directory (the folder that contains a
    "shaders\" subfolder, i.e. what the engine's $game_data$ alias points at).

.PARAMETER ConfigFile
    Path to an .ltx file produced by the engine's "cfg_save <name>" console
    command (src/xrEngine/xr_ioc_cmd.cpp:1048, CCC_SaveCFG).

.PARAMETER AppDataRoot
    Path to the engine's $app_data_root$ directory (the "appdata\" folder
    beside the game executable). Pipeline cache lives at
    <AppDataRoot>\shaders_cache\vk\pipeline.cache
    (src/Layers/xrRenderVK/vkPipeline.cpp:606,654).

.PARAMETER OutFile
    Optional path to also write the manifest text to, in addition to stdout.

.NOTES
    PowerShell 5.1 and pwsh (7+) compatible. Single file, no modules.
#>
[CmdletBinding()]
param(
    [string]$GamedataRoot,
    [string]$ConfigFile,
    [string]$AppDataRoot,
    [string]$OutFile
)

$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path -Parent $PSScriptRoot
$Lines = New-Object System.Collections.Generic.List[string]

function Add-Line([string]$text = '') {
    $Lines.Add($text) | Out-Null
}

# ---------------------------------------------------------------------------
# 1. git HEAD + working-tree state
# ---------------------------------------------------------------------------
Add-Line '=== git ==='
$gitHead = 'UNKNOWN'
$gitStatus = @()
try {
    Push-Location $RepoRoot
    $gitHead = (& git rev-parse HEAD 2>$null)
    if (-not $gitHead) { $gitHead = 'UNKNOWN (git rev-parse failed)' }
    $gitStatus = @(& git status --porcelain 2>$null)
}
catch {
    $gitHead = "UNKNOWN (git not found: $($_.Exception.Message))"
}
finally {
    Pop-Location
}
Add-Line "HEAD: $gitHead"
if ($gitStatus.Count -gt 0) {
    Add-Line "WORKING TREE: DIRTY ($($gitStatus.Count) entries) *** this run's digests are NOT reproducible from HEAD alone ***"
    foreach ($l in $gitStatus) { Add-Line "  $l" }
}
else {
    Add-Line 'WORKING TREE: clean'
}
Add-Line ''

# ---------------------------------------------------------------------------
# 2. MSBuild / toolset version
# ---------------------------------------------------------------------------
Add-Line '=== toolset ==='
$msbuildExe = $null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path $vswhere) {
    $vsInstallPath = & $vswhere -latest -prerelease -products * -requires Microsoft.Component.MSBuild -property installationPath 2>$null
    if ($vsInstallPath) {
        $vsInstallPath = @($vsInstallPath)[0]
        $candidates = @(
            (Join-Path $vsInstallPath 'MSBuild\Current\Bin\MSBuild.exe'),
            (Join-Path $vsInstallPath 'MSBuild\Current\Bin\amd64\MSBuild.exe')
        )
        foreach ($c in $candidates) { if (Test-Path $c) { $msbuildExe = $c; break } }
        $vsVersion = & $vswhere -latest -prerelease -products * -requires Microsoft.Component.MSBuild -property catalog_productDisplayVersion 2>$null
        if ($vsVersion) { Add-Line "Visual Studio: $vsVersion (via vswhere, $vsInstallPath)" }
    }
    if (-not $msbuildExe) { Add-Line 'vswhere found but no VS install with MSBuild component located' }
}
else {
    Add-Line "vswhere not found at standard path ($vswhere)"
}
if (-not $msbuildExe) {
    $cmd = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { $msbuildExe = $cmd.Source }
}
if ($msbuildExe) {
    $verOut = & $msbuildExe -version -nologo 2>$null
    $msbuildVersion = @($verOut) | Select-Object -Last 1
    Add-Line "MSBuild: $msbuildVersion ($msbuildExe)"
}
else {
    Add-Line 'MSBuild: NOT FOUND (neither vswhere nor PATH resolved it) -- record toolset manually'
}
Add-Line ''

# ---------------------------------------------------------------------------
# 3. ReleaseR5-AVX2|x64 compiler settings, parsed from the vcxproj
# ---------------------------------------------------------------------------
Add-Line '=== ReleaseR5-AVX2|x64 compiler settings (src/Layers/xrRenderPC_R5/xrRender_R5.vcxproj) ==='
$vcxprojPath = Join-Path $RepoRoot 'src\Layers\xrRenderPC_R5\xrRender_R5.vcxproj'
if (-not (Test-Path $vcxprojPath)) {
    Add-Line "NOT FOUND: $vcxprojPath"
}
else {
    $configToken = 'ReleaseR5-AVX2|x64'
    [xml]$vcxml = Get-Content $vcxprojPath -Raw

    # ponytail: assumes settings live directly under Project/ItemDefinitionGroup
    # (true today - one unconditioned group, config-specific overrides carried
    # on individual child elements' Condition attributes). If the project is
    # ever restructured into one ItemDefinitionGroup per Condition, this needs
    # a matching update.
    function Get-VcxValue($container, [string]$childName, [string]$configToken) {
        if ($null -eq $container) { return $null }
        $nodes = @($container.$childName)
        if ($nodes.Count -eq 0 -or $null -eq $nodes[0]) { return $null }
        $fallback = $null
        foreach ($n in $nodes) {
            if ($n -is [string]) { $fallback = $n; continue }
            $cond = $n.Condition
            if ([string]::IsNullOrEmpty($cond)) { $fallback = $n.'#text'; continue }
            if ($cond -like "*=='$configToken'*") { return $n.'#text' }
        }
        return $fallback
    }

    $idgList = @($vcxml.Project.ItemDefinitionGroup)
    $clNode = $null
    $linkNode = $null
    foreach ($idg in $idgList) {
        if ($null -ne $idg.ClCompile -and $null -eq $clNode) { $clNode = $idg.ClCompile }
        if ($null -ne $idg.Link -and $null -eq $linkNode) { $linkNode = $idg.Link }
    }

    $toolsetGroup = @($vcxml.Project.PropertyGroup) | Where-Object { $_.Label -eq 'Configuration' } | Select-Object -First 1
    $platformToolset = if ($toolsetGroup) { $toolsetGroup.PlatformToolset } else { $null }

    Add-Line "PlatformToolset:               $platformToolset"
    Add-Line "Optimization:                  $(Get-VcxValue $clNode 'Optimization' $configToken)"
    Add-Line "WholeProgramOptimization:      $(Get-VcxValue $clNode 'WholeProgramOptimization' $configToken)"
    Add-Line "EnableEnhancedInstructionSet:  $(Get-VcxValue $clNode 'EnableEnhancedInstructionSet' $configToken)"
    Add-Line "EnableFiberSafeOptimizations:  $(Get-VcxValue $clNode 'EnableFiberSafeOptimizations' $configToken)"
    Add-Line "LanguageStandard:              $(Get-VcxValue $clNode 'LanguageStandard' $configToken)"
    Add-Line "AdditionalOptions (ClCompile): $(Get-VcxValue $clNode 'AdditionalOptions' $configToken)"
    Add-Line "PreprocessorDefinitions:       $(Get-VcxValue $clNode 'PreprocessorDefinitions' $configToken)"
    Add-Line "UndefinePreprocessorDefinitions: $(Get-VcxValue $clNode 'UndefinePreprocessorDefinitions' $configToken)"
    Add-Line "LinkTimeCodeGeneration:        $(Get-VcxValue $linkNode 'LinkTimeCodeGeneration' $configToken)"
}
Add-Line ''

# ---------------------------------------------------------------------------
# 4. Shader corpus digest (r3/ + shared/ under -GamedataRoot, per
#    vkShaderCompiler.cpp:56-67's search order)
# ---------------------------------------------------------------------------
Add-Line '=== shader corpus digest ==='
if (-not $GamedataRoot) {
    Add-Line '-GamedataRoot not provided, skipped'
}
else {
    $trees = @(
        @{ Label = 'r3'; Path = (Join-Path $GamedataRoot 'shaders\r3') },
        @{ Label = 'shared'; Path = (Join-Path $GamedataRoot 'shaders\shared') }
    )
    $entries = New-Object System.Collections.Generic.List[object]
    foreach ($t in $trees) {
        if (-not (Test-Path $t.Path)) {
            Add-Line "$($t.Label): NOT FOUND ($($t.Path))"
            continue
        }
        $root = (Resolve-Path $t.Path).Path
        $files = Get-ChildItem -Path $root -Recurse -File
        Add-Line "$($t.Label): $($files.Count) files ($root)"
        foreach ($f in $files) {
            $rel = $f.FullName.Substring($root.Length).TrimStart('\', '/')
            $rel = $rel.Replace('\', '/').ToLowerInvariant()
            $key = "$($t.Label)/$rel"
            $entries.Add([pscustomobject]@{ Key = $key; File = $f.FullName }) | Out-Null
        }
    }
    if ($entries.Count -eq 0) {
        Add-Line 'no files found under either tree, no digest computed'
    }
    else {
        # ponytail: [string]::CompareOrdinal keeps ordering locale-independent
        # (Sort-Object's default string comparer is culture-aware).
        $sortedArr = $entries.ToArray()
        [System.Array]::Sort($sortedArr, [System.Comparison[object]]{ param($a, $b) [string]::CompareOrdinal($a.Key, $b.Key) })
        $sorted = $sortedArr
        $sb = New-Object System.Text.StringBuilder
        foreach ($e in $sorted) {
            $h = (Get-FileHash -Path $e.File -Algorithm SHA256).Hash
            [void]$sb.Append($h)
        }
        $sha256 = [System.Security.Cryptography.SHA256]::Create()
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($sb.ToString())
        $digestBytes = $sha256.ComputeHash($bytes)
        $digest = ([System.BitConverter]::ToString($digestBytes)).Replace('-', '')
        Add-Line "files hashed: $($sorted.Count)"
        Add-Line "corpus SHA-256: $digest"
    }
}
Add-Line ''

# ---------------------------------------------------------------------------
# 5. Game configuration digest (cfg_save output)
# ---------------------------------------------------------------------------
Add-Line '=== game configuration digest ==='
if (-not $ConfigFile) {
    Add-Line '-ConfigFile not provided, skipped'
}
elseif (-not (Test-Path $ConfigFile)) {
    Add-Line "NOT FOUND: $ConfigFile"
}
else {
    $cfgHash = (Get-FileHash -Path $ConfigFile -Algorithm SHA256).Hash
    Add-Line "file: $ConfigFile"
    Add-Line "SHA-256: $cfgHash"
}
Add-Line ''

# ---------------------------------------------------------------------------
# 6. Pipeline-cache state (cold vs warm)
# ---------------------------------------------------------------------------
Add-Line '=== pipeline cache state ==='
if (-not $AppDataRoot) {
    Add-Line '-AppDataRoot not provided, skipped'
}
else {
    $cachePath = Join-Path $AppDataRoot 'shaders_cache\vk\pipeline.cache'
    if (Test-Path $cachePath) {
        $item = Get-Item $cachePath
        Add-Line "file: $cachePath"
        Add-Line "size: $($item.Length) bytes"
        Add-Line "mtime: $($item.LastWriteTimeUtc.ToString('o')) UTC"
        Add-Line 'state: WARM'
    }
    else {
        Add-Line "file: $cachePath (absent)"
        Add-Line 'state: COLD'
    }
}
Add-Line ''

# ---------------------------------------------------------------------------
# emit
# ---------------------------------------------------------------------------
$report = $Lines -join "`r`n"
Write-Output $report
if ($OutFile) {
    Set-Content -Path $OutFile -Value $report -Encoding UTF8
    Write-Output "(also written to $OutFile)"
}
