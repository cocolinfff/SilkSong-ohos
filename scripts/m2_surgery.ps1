<#
.SYNOPSIS
  M2 depot surgery — verify the read-only Steam Linux depot, stage a working
  copy, and retarget Unity data for the HarmonyOS/Android player.

.DESCRIPTION
  Stages `Hollow Knight Silksong_Data` from the official Steam Linux depot
  (app 1030300 / depot 1030303) and runs the vendored `bundle-surgery` tool
  over the staged copy:

    * globalgamemanagers  -> m_GraphicsAPIs = [21 Vulkan]
                          -> BuildSettings.m_Version = Unity version
                          -> SerializedFile version = Unity version (no-op when clean)
    * StreamingAssets/aa  -> every *.bundle: shaders reduced to their Vulkan
                             slice, inner BuildTarget retargeted Linux64->Android
    * catalog.bin         -> reported (optionally repointed with -CatalogRoot)
    * Managed/*.dll       -> SHA-256 inventory written beside the staging root

  The Steam depot is treated as strictly read-only: nothing is ever written
  under -DepotRoot. All mutation happens under -StagingRoot.

  `bundle-surgery` needs NO Android player built-in resources: it reads and
  rewrites the shipped bundles in place using the local AssetsTools.NET class
  database (classdata.tpk next to the tool). `cache\Payload.gz` is therefore
  not extracted here.

.PARAMETER DepotRoot
  Read-only Linux depot root (contains UnityPlayer.so and the *_Data dir).

.PARAMETER StagingRoot
  Writable staging root on D:.

.PARAMETER ToolDir
  Built bundle-surgery output dir. Defaults to <StagingRoot>\tools\bundle-surgery.

.PARAMETER BuildTool
  Build BundleSurgery.csproj into -ToolDir before running.

.PARAMETER GameDataDir
  Staged copy of *_Data. Defaults to <StagingRoot>\game_data.

.PARAMETER RetargetOutDir
  Out-of-place retarget destination. When omitted the staged copy is retargeted
  in place (recommended: the staged copy is disposable and re-stageable).

.PARAMETER CatalogRoot
  Absolute content root to stamp into catalog.bin. Omit to leave the runtime
  token in place (the Android runtime supplies it).

.PARAMETER VerifyOnly
  Verify the depot and tool, then stop before copying or retargeting.

.PARAMETER SkipCopy
  Reuse an existing -GameDataDir instead of copying from the depot.

.PARAMETER SkipRetarget
  Stage only; do not run bundle-surgery.

.PARAMETER ExpectedUnityVersion
  Unity version every input is stamped with. Default 6000.0.61f1.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\m2_surgery.ps1 -VerifyOnly

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\m2_surgery.ps1 -BuildTool
#>
[CmdletBinding()]
param(
    [string]$DepotRoot     = 'C:\Program Files (x86)\Steam\steamapps\content\app_1030300\depot_1030303',
    [string]$StagingRoot   = 'D:\SilkSong-Neon\build\m2-staging',
    [string]$ToolDir       = '',
    [string]$ToolProject   = 'D:\SilkSong-Neon\refs\SilksongAndroid\tools\bundle-surgery\BundleSurgery.csproj',
    [string]$GameDataDir   = '',
    [string]$RetargetOutDir = '',
    [string]$CatalogRoot   = '',
    [string]$ExpectedUnityVersion = '6000.0.61f1',
    [double]$FreeSpaceMarginGB = 5,
    [switch]$BuildTool,
    [switch]$VerifyOnly,
    [switch]$SkipCopy,
    [switch]$SkipRetarget
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not $ToolDir)     { $ToolDir     = Join-Path $StagingRoot 'tools\bundle-surgery' }
if (-not $GameDataDir) { $GameDataDir = Join-Path $StagingRoot 'game_data' }

$ToolExe = Join-Path $ToolDir 'BundleSurgery.exe'
$report  = [ordered]@{
    startedUtc        = (Get-Date).ToUniversalTime().ToString('o')
    depotRoot         = $DepotRoot
    stagingRoot       = $StagingRoot
    gameDataDir       = $GameDataDir
    retargetOutDir    = $RetargetOutDir
    expectedUnity     = $ExpectedUnityVersion
    unityVersionFound = $null
    depot             = [ordered]@{}
    tool              = [ordered]@{}
    staging           = [ordered]@{}
    retarget          = [ordered]@{}
    catalog           = [ordered]@{}
    managed           = [ordered]@{}
    builtinResourcesRequired = $false
}

function Write-Step([string]$Text) { Write-Host "==> $Text" -ForegroundColor Cyan }
function Write-Ok([string]$Text)   { Write-Host "    OK  $Text" -ForegroundColor Green }
function Write-Warn2([string]$Text) { Write-Host "    !!  $Text" -ForegroundColor Yellow }
function Fail([string]$Text) { Write-Host "    XX  $Text" -ForegroundColor Red; exit 1 }

function Get-FreeGB([string]$Path) {
    $root   = [System.IO.Path]::GetPathRoot([System.IO.Path]::GetFullPath($Path))
    $letter = $root.Substring(0, 1)
    $drive  = Get-PSDrive -Name $letter -ErrorAction Stop
    return [Math]::Round($drive.Free / 1GB, 2)
}

function Get-TreeStats([string]$Path) {
    $files = Get-ChildItem -LiteralPath $Path -Recurse -File -Force -ErrorAction Stop
    $sum   = ($files | Measure-Object -Property Length -Sum).Sum
    if ($null -eq $sum) { $sum = 0 }
    return [pscustomobject]@{
        Count = @($files).Count
        Bytes = [int64]$sum
        GB    = [Math]::Round($sum / 1GB, 3)
    }
}

function Invoke-Tool {
    param([string[]]$ToolArgs, [string]$Label)
    Write-Host "    > bundle-surgery $($ToolArgs -join ' ')"
    # bundle-surgery writes its progress to stderr by design. PowerShell 5.1
    # turns redirected native stderr into NativeCommandError records, which a
    # Stop-preference treats as fatal even on exit 0. Run it out-of-pipeline
    # with redirected streams instead: exit code and text stay unambiguous.
    $outFile = [System.IO.Path]::GetTempFileName()
    $errFile = [System.IO.Path]::GetTempFileName()
    try {
        $quoted = @($ToolArgs | ForEach-Object {
            if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
        })
        $p = Start-Process -FilePath $ToolExe -ArgumentList $quoted -NoNewWindow -PassThru -Wait `
                -RedirectStandardOutput $outFile -RedirectStandardError $errFile
        $lines = @()
        if (Test-Path -LiteralPath $outFile) { $lines += @(Get-Content -LiteralPath $outFile) }
        if (Test-Path -LiteralPath $errFile) { $lines += @(Get-Content -LiteralPath $errFile) }
        foreach ($l in $lines) { if ("$l".Trim().Length -gt 0) { Write-Host "      $l" -ForegroundColor DarkGray } }
        if ($p.ExitCode -ne 0) { Fail "$Label failed (exit $($p.ExitCode))" }
        return $lines
    } finally {
        Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
    }
}

# ---------------------------------------------------------------- 1. verify ---
Write-Step "Verifying read-only Linux depot"
if (-not (Test-Path -LiteralPath $DepotRoot)) { Fail "depot root not found: $DepotRoot" }

$unityPlayer   = Join-Path $DepotRoot 'UnityPlayer.so'
$dataDir       = Join-Path $DepotRoot 'Hollow Knight Silksong_Data'
$managedDir    = Join-Path $dataDir 'Managed'
$ggm           = Join-Path $dataDir 'globalgamemanagers'
$aaDir         = Join-Path $dataDir 'StreamingAssets\aa'
$linuxAADir    = Join-Path $aaDir 'StandaloneLinux64'
$catalogBin    = Join-Path $aaDir 'catalog.bin'
$settingsJson  = Join-Path $aaDir 'settings.json'

$required = @{
    'UnityPlayer.so'            = $unityPlayer
    'Data dir'                  = $dataDir
    'Managed/'                  = $managedDir
    'globalgamemanagers'        = $ggm
    'aa/StandaloneLinux64/'     = $linuxAADir
    'aa/catalog.bin'            = $catalogBin
    'aa/settings.json'          = $settingsJson
}
foreach ($k in $required.Keys) {
    if (Test-Path -LiteralPath $required[$k]) { Write-Ok $k }
    else { Fail "missing $k -> $($required[$k])" }
}

$managedDlls   = @(Get-ChildItem -LiteralPath $managedDir -File -Filter '*.dll')
$bundleFiles   = @(Get-ChildItem -LiteralPath $linuxAADir -Recurse -File -Filter '*.bundle')
$dataStats     = Get-TreeStats $dataDir
$bundleStats   = Get-TreeStats $linuxAADir

Write-Ok ("Managed DLLs: {0}" -f $managedDlls.Count)
Write-Ok ("AA bundles: {0} ({1} GB)" -f $bundleFiles.Count, $bundleStats.GB)
Write-Ok ("Data tree: {0} files, {1} GB" -f $dataStats.Count, $dataStats.GB)

$report.depot.unityPlayerBytes = (Get-Item -LiteralPath $unityPlayer).Length
$report.depot.dataFiles        = $dataStats.Count
$report.depot.dataGB           = $dataStats.GB
$report.depot.managedDlls      = $managedDlls.Count
$report.depot.bundles          = $bundleFiles.Count
$report.depot.bundleGB         = $bundleStats.GB

# Unity version: scan globalgamemanagers (authoritative serialized metadata)
# and UnityPlayer.so (player build stamp).
function Find-UnityVersion([string]$Path) {
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    $text  = [System.Text.Encoding]::ASCII.GetString($bytes)
    $m = [regex]::Matches($text, '6000\.0\.\d+f\d+')
    if ($m.Count -gt 0) { return ($m | ForEach-Object { $_.Value } | Select-Object -Unique) }
    return @()
}
$ggmVersions  = @(Find-UnityVersion $ggm)
$soVersions   = @(Find-UnityVersion $unityPlayer)
$allVersions  = @($ggmVersions + $soVersions | Select-Object -Unique)
Write-Ok ("globalgamemanagers Unity: {0}" -f ($(if ($ggmVersions.Count) { $ggmVersions -join ', ' } else { '<none>' })))
Write-Ok ("UnityPlayer.so Unity:     {0}" -f ($(if ($soVersions.Count)  { $soVersions  -join ', ' } else { '<none>' })))
$report.unityVersionFound = $allVersions
if ($allVersions -notcontains $ExpectedUnityVersion) {
    Fail "expected Unity $ExpectedUnityVersion not found (saw: $($allVersions -join ', '))"
}
Write-Ok "Unity version matches $ExpectedUnityVersion"

# --------------------------------------------------------------- 2. tool -----
Write-Step "Checking bundle-surgery tool"
if ($BuildTool) {
    if (-not (Test-Path -LiteralPath $ToolProject)) { Fail "tool project not found: $ToolProject" }
    New-Item -ItemType Directory -Force -Path $ToolDir | Out-Null
    $objDir = Join-Path $StagingRoot 'obj'
    New-Item -ItemType Directory -Force -Path $objDir | Out-Null
    Write-Host "    > dotnet build -c Release -o `"$ToolDir`""
    $buildLog = & dotnet build $ToolProject -c Release -o $ToolDir `
        -p:BaseIntermediateOutputPath="$objDir\" -v minimal 2>&1 | ForEach-Object { "$_" }
    $buildCode = $LASTEXITCODE
    foreach ($l in $buildLog) { Write-Host "      $l" -ForegroundColor DarkGray }
    if ($buildCode -ne 0) { Fail "dotnet build failed (exit $buildCode)" }
    Write-Ok "built BundleSurgery -> $ToolDir"
}
if (-not (Test-Path -LiteralPath $ToolExe)) {
    Fail "bundle-surgery not built: $ToolExe (re-run with -BuildTool)"
}
if (-not (Test-Path -LiteralPath (Join-Path $ToolDir 'classdata.tpk'))) {
    Fail "classdata.tpk missing next to tool: $ToolDir"
}
$toolVer = (Get-Item -LiteralPath $ToolExe).VersionInfo.FileVersion
Write-Ok ("tool present: {0}" -f $ToolExe)
$report.tool.path        = $ToolExe
$report.tool.fileVersion = $toolVer

if ($VerifyOnly) {
    Write-Step "Verify-only: stopping before copy/retarget"
    $report.finishedUtc = (Get-Date).ToUniversalTime().ToString('o')
    $reportPath = Join-Path $StagingRoot 'm2_surgery_report.json'
    New-Item -ItemType Directory -Force -Path $StagingRoot | Out-Null
    ($report | ConvertTo-Json -Depth 8) | Set-Content -LiteralPath $reportPath -Encoding UTF8
    Write-Ok "report -> $reportPath"
    exit 0
}

# ----------------------------------------------------------- 3. disk check ---
Write-Step "Checking free space on staging volume"
$needGB = $dataStats.GB * $(if ($RetargetOutDir) { 2 } else { 1 }) + $FreeSpaceMarginGB
$freeGB = Get-FreeGB $StagingRoot
Write-Ok ("free {0} GB, need ~{1} GB (data {2} GB x{3} + {4} GB margin)" -f `
    $freeGB, [Math]::Round($needGB, 2), $dataStats.GB, $(if ($RetargetOutDir) { 2 } else { 1 }), $FreeSpaceMarginGB)
if ($freeGB -lt $needGB) { Fail "not enough free space on staging volume ($freeGB GB < $needGB GB)" }
$report.staging.freeGBBefore = $freeGB

# ------------------------------------------------------------- 4. staging ----
if (-not $SkipCopy) {
    Write-Step "Staging working copy (read-only source -> $GameDataDir)"
    if (Test-Path -LiteralPath $GameDataDir) {
        Write-Warn2 "destination exists; refreshing with robocopy (source is authoritative)"
    }
    New-Item -ItemType Directory -Force -Path $GameDataDir | Out-Null
    $rc = @($dataDir, $GameDataDir, '/E', '/COPY:DAT', '/R:1', '/W:1',
            '/NFL', '/NDL', '/NP', '/MT:16', '/NJH', '/NJS')
    & robocopy @rc | Out-Null
    $rcCode = $LASTEXITCODE
    if ($rcCode -ge 8) { Fail "robocopy failed (exit $rcCode)" }
    Write-Ok ("robocopy exit {0} (0-7 = success)" -f $rcCode)
} else {
    Write-Step "Reusing existing staged copy ($GameDataDir)"
    if (-not (Test-Path -LiteralPath $GameDataDir)) { Fail "-SkipCopy set but $GameDataDir does not exist" }
}
$stagedStats = Get-TreeStats $GameDataDir
Write-Ok ("staged: {0} files, {1} GB" -f $stagedStats.Count, $stagedStats.GB)
$report.staging.gameDataFiles = $stagedStats.Count
$report.staging.gameDataGB    = $stagedStats.GB

$stagedGGM     = Join-Path $GameDataDir 'globalgamemanagers'
$stagedAA      = Join-Path $GameDataDir 'StreamingAssets\aa'
$stagedLinuxAA = Join-Path $stagedAA 'StandaloneLinux64'
$stagedCatalog = Join-Path $stagedAA 'catalog.bin'
foreach ($p in @($stagedGGM, $stagedLinuxAA, $stagedCatalog)) {
    if (-not (Test-Path -LiteralPath $p)) { Fail "staged copy incomplete, missing: $p" }
}

# Backup the non-bundle files we mutate (cheap, makes the staged copy reversible).
function Backup-Once([string]$Path) {
    $bak = "$Path.m2-orig"
    if (-not (Test-Path -LiteralPath $bak)) {
        Copy-Item -LiteralPath $Path -Destination $bak -Force
        Write-Ok "backup -> $bak"
    }
}

# ------------------------------------------------------- 5. retargeting ------
if (-not $SkipRetarget) {
    Write-Step "Patching globalgamemanagers (PlayerSettings/build settings)"
    Backup-Once $stagedGGM
    Invoke-Tool @('set-unity-version', $stagedGGM, $ExpectedUnityVersion) 'set-unity-version' | Out-Null
    Invoke-Tool @('set-build-version', $stagedGGM, $ExpectedUnityVersion) 'set-build-version' | Out-Null
    Invoke-Tool @('set-graphics-apis', $stagedGGM, '21') 'set-graphics-apis' | Out-Null
    $report.retarget.graphicsApis = @(21)
    $report.retarget.buildVersion = $ExpectedUnityVersion

    Write-Step "Retargeting Addressables bundles (Linux64 -> Android, Vulkan-only shaders)"
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    if ($RetargetOutDir) {
        # Out-of-place: mirror the staged aa tree, then retarget the mirror.
        New-Item -ItemType Directory -Force -Path $RetargetOutDir | Out-Null
        $srcAA = Join-Path $GameDataDir 'StreamingAssets\aa'
        $dstAA = $RetargetOutDir
        Write-Host "    > robocopy $srcAA $dstAA /E ..."
        $rc2 = @($srcAA, $dstAA, '/E', '/COPY:DAT', '/R:1', '/W:1',
                 '/NFL', '/NDL', '/NP', '/MT:16', '/NJH', '/NJS')
        & robocopy @rc2 | Out-Null
        if ($LASTEXITCODE -ge 8) { Fail "robocopy (aa mirror) failed (exit $LASTEXITCODE)" }
        $srcBundles = $stagedLinuxAA
        $dstBundles = Join-Path $dstAA 'StandaloneLinux64'
    } else {
        $srcBundles = $stagedLinuxAA
        $dstBundles = $stagedLinuxAA
    }
    $retargetOut = Invoke-Tool @('retarget-tree', $srcBundles, $dstBundles) 'retarget-tree'
    $sw.Stop()
    $report.retarget.elapsedSec = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
    $report.retarget.inPlace    = -not [bool]$RetargetOutDir
    $report.retarget.source     = $srcBundles
    $report.retarget.output     = $dstBundles
    $summaryLine = $retargetOut | Where-Object { $_ -match 'retargeted,' } | Select-Object -Last 1
    if ($summaryLine) { $report.retarget.summary = $summaryLine.Trim() }
    $report.retarget.outputStats = (Get-TreeStats $dstBundles)

    $outStats = Get-TreeStats $dstBundles
    Write-Ok ("retargeted tree: {0} files, {1} GB in {2}s" -f `
        $outStats.Count, $outStats.GB, $report.retarget.elapsedSec)
} else {
    Write-Step "SkipRetarget: leaving staged bundles untouched"
}

# ---------------------------------------------------------------- 6. catalog --
Write-Step "Inspecting Addressables catalog"
$token = '{UnityEngine.AddressableAssets.Addressables.RuntimePath}'
$catBytes = [System.IO.File]::ReadAllBytes($stagedCatalog)
$catText  = [System.Text.Encoding]::ASCII.GetString($catBytes)
$occ = ([regex]::Matches($catText, [regex]::Escape($token))).Count
$report.catalog.path = $stagedCatalog
$report.catalog.bytes = $catBytes.Length
$report.catalog.runtimePathTokenCount = $occ
Write-Ok ("catalog.bin: {0} bytes, runtime-path token x{1}" -f $catBytes.Length, $occ)
if ($CatalogRoot) {
    Backup-Once $stagedCatalog
    Invoke-Tool @('patch-catalog-path', $stagedCatalog, $stagedCatalog, $CatalogRoot) 'patch-catalog-path' | Out-Null
    $report.catalog.patchedTo = $CatalogRoot
} else {
    Write-Ok "catalog left with runtime token (Android runtime supplies the content root)"
}

# ---------------------------------------------------------------- 7. managed --
Write-Step "Writing Managed/ inventory"
$stagedManaged = Join-Path $GameDataDir 'Managed'
$inv = foreach ($d in @(Get-ChildItem -LiteralPath $stagedManaged -File -Filter '*.dll' | Sort-Object Name)) {
    [pscustomobject]@{
        name   = $d.Name
        bytes  = $d.Length
        sha256 = (Get-FileHash -LiteralPath $d.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}
$invPath = Join-Path $StagingRoot 'managed_inventory.json'
$inv | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $invPath -Encoding UTF8
Write-Ok ("{0} DLLs -> {1}" -f @($inv).Count, $invPath)
$report.managed.count   = @($inv).Count
$report.managed.totalGB = [Math]::Round((($inv | Measure-Object -Property bytes -Sum).Sum) / 1GB, 4)
$report.managed.inventory = $invPath

# ---------------------------------------------------------------- 8. report --
$report.staging.freeGBAfter = Get-FreeGB $StagingRoot
$report.finishedUtc = (Get-Date).ToUniversalTime().ToString('o')
New-Item -ItemType Directory -Force -Path $StagingRoot | Out-Null
$reportPath = Join-Path $StagingRoot 'm2_surgery_report.json'
($report | ConvertTo-Json -Depth 8) | Set-Content -LiteralPath $reportPath -Encoding UTF8

Write-Step "Done"
Write-Host ("    staged root : {0}" -f $GameDataDir)
Write-Host ("    report      : {0}" -f $reportPath)
Write-Host ("    inventory   : {0}" -f $invPath)
exit 0
