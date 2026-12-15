<#
.SYNOPSIS
    Builds Unity.InputSystem.dll for the Android player (M2 prerequisite).

.DESCRIPTION
    The depot ships the desktop build of Unity.InputSystem. Its Android
    backend (AndroidGamepad, XboxOneGamepadAndroid, AndroidSupport) is
    compiled out, so the Android engine cannot see a gamepad. This script
    rebuilds the package from the verified 1.14.2 source for an Android
    player: UNITY_ANDROID + ENABLE_INPUT_SYSTEM, no UNITY_EDITOR.

    Compilation uses the host .NET SDK's Roslyn csc directly -- no Unity
    editor and no NuGet restore. References are:

      * the BCL and Unity.ugui from the staged Silksong Managed/ folder
        (mscorlib, netstandard, System.*, Mono.*, UnityEngine.UI);
      * every managed assembly from the Android player's
        Variations/il2cpp/Managed folder.

    Filename collisions are resolved first-wins (BCL before engine), which
    is the same order the proven device recipe uses (PackageCompiler.kt).

    Unity.InputSystem.ForUI is a separate assembly (nested asmdef under
    Plugins/InputForUI) and is deliberately not compiled here. It reads
    UnityEngine.UIElements internals that the player assemblies do not
    grant us access to; the depot's binary-compatible copy remains in use,
    exactly as in the proven on-device build.

    Output:
      build/m2-staging/inputsystem/out/Unity.InputSystem.dll   (1.0 MB)

.EXAMPLE
    pwsh -File scripts/m2_build_inputsystem.ps1
    pwsh -File scripts/m2_build_inputsystem.ps1 -Clean
#>
[CmdletBinding()]
param(
    # Repository root. Defaults to the parent of this script's directory.
    # (Resolved after binding: Windows PowerShell 5.1 does not expose
    # $PSScriptRoot while evaluating parameter defaults.)
    [string] $RepoRoot = '',

    # InputSystem source root (the directory holding the package's
    # Unity.InputSystem.asmdef).
    [string] $SourceRoot,

    # The Android player's Variations/il2cpp/Managed directory.
    [string] $EngineManaged,

    # The staged Silksong ..._Data/Managed directory.
    [string] $GameManaged,

    # Where Unity.InputSystem.dll is written.
    [string] $OutputDir,

    # Optional explicit Roslyn csc.dll. Autodetected from `dotnet --list-sdks`.
    [string] $CscPath,

    # Remove previous output, response file and log first.
    [switch] $Clean
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Fail([string] $Message) {
    Write-Host "error: $Message" -ForegroundColor Red
    exit 1
}

# --------------------------------------------------------------------------
# Paths
# --------------------------------------------------------------------------

if (-not $RepoRoot) { $RepoRoot = Split-Path -Parent $PSScriptRoot }
$RepoRoot = [IO.Path]::GetFullPath($RepoRoot)
if (-not $SourceRoot)  { $SourceRoot  = Join-Path $RepoRoot 'build\m2-staging\inputsystem\src\InputSystem' }
if (-not $EngineManaged) { $EngineManaged = Join-Path $RepoRoot 'build\m2-staging\unity-android\Variations\il2cpp\Managed' }
if (-not $GameManaged) { $GameManaged = Join-Path $RepoRoot 'build\m2-staging\game_data\Managed' }
if (-not $OutputDir)   { $OutputDir   = Join-Path $RepoRoot 'build\m2-staging\inputsystem\out' }

$StagingDir = Join-Path $RepoRoot 'build\m2-staging\inputsystem'
$ObjDir     = Join-Path $StagingDir 'obj'
$OutDll     = Join-Path $OutputDir 'Unity.InputSystem.dll'
$RspPath    = Join-Path $ObjDir 'inputsystem.rsp'
$LogPath    = Join-Path $ObjDir 'inputsystem.log'

foreach ($dir in @($SourceRoot, $EngineManaged, $GameManaged)) {
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) {
        Fail "missing input directory: $dir"
    }
}
if (-not (Test-Path -LiteralPath (Join-Path $SourceRoot 'Unity.InputSystem.asmdef'))) {
    Fail "not an Input System source root (no Unity.InputSystem.asmdef): $SourceRoot"
}

New-Item -ItemType Directory -Force -Path $OutputDir, $ObjDir | Out-Null
if ($Clean) {
    Remove-Item -LiteralPath $OutDll, $RspPath, $LogPath -Force -ErrorAction SilentlyContinue
}

# --------------------------------------------------------------------------
# Roslyn
# --------------------------------------------------------------------------

if (-not $CscPath) {
    $dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
    if (-not $dotnet) { Fail 'dotnet is not on PATH (install the .NET SDK)' }

    $sdkLines = & dotnet --list-sdks 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $sdkLines) { Fail 'dotnet --list-sdks returned nothing' }

    $candidates = foreach ($line in $sdkLines) {
        # "10.0.103 [C:\Program Files\dotnet\sdk]"
        if ($line -match '^(?<ver>[0-9][^\s]*)\s+\[(?<root>.+)\]$') {
            $verText = $Matches['ver']
            $sdkRoot = $Matches['root']
            $candidate = Join-Path (Join-Path $sdkRoot $verText) 'Roslyn\bincore\csc.dll'
            if (Test-Path -LiteralPath $candidate -PathType Leaf) {
                $numeric = ($verText -split '-', 2)[0]
                [pscustomobject]@{
                    Version = [version]$numeric
                    Path    = (Resolve-Path -LiteralPath $candidate).Path
                }
            }
        }
    }
    $newest = $candidates | Sort-Object -Property Version -Descending | Select-Object -First 1
    if (-not $newest) { Fail 'no Roslyn csc.dll found under any dotnet SDK' }
    $CscPath = $newest.Path
}
$CscPath = (Resolve-Path -LiteralPath $CscPath).Path
Write-Host "roslyn:  $CscPath"

# --------------------------------------------------------------------------
# References: BCL first, then the Android engine (first name wins)
# --------------------------------------------------------------------------

$refs = New-Object 'System.Collections.Generic.List[string]'
$seen = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)

function Add-Reference([string] $Path) {
    $leaf = [IO.Path]::GetFileName($Path)
    # The assembly being built is not a reference to itself; the depot has a
    # desktop copy and leaving it in makes every type collide with its twin.
    if ($leaf -ieq 'Unity.InputSystem.dll' -or $leaf -ieq 'Unity.InputSystem.ForUI.dll') { return }
    if ($seen.Add($leaf)) { $refs.Add([IO.Path]::GetFullPath($Path)) }
}

# The class library and Unity.ugui (the asmdef's only package reference).
# System.* is the BCL proper; Mono.* carries the Mono.Posix facades some
# engine assemblies type through on a desktop-shaped class library.
$bclPattern = '^(mscorlib|netstandard|UnityEngine\.UI|System(\..*)?|Mono(\..*)?)\.dll$'
Get-ChildItem -LiteralPath $GameManaged -File |
    Where-Object { $_.Name -match $bclPattern } |
    Sort-Object -Property Name |
    ForEach-Object { Add-Reference $_.FullName }

# The Android engine assemblies. BCL names already present win because Add-Reference
# keeps the first occurrence.
Get-ChildItem -LiteralPath $EngineManaged -File -Filter '*.dll' |
    Sort-Object -Property Name |
    ForEach-Object { Add-Reference $_.FullName }

if ($refs.Count -eq 0) { Fail 'no reference assemblies found' }
if (-not ($refs | Where-Object { [IO.Path]::GetFileName($_) -ieq 'mscorlib.dll' })) {
    Fail "no mscorlib.dll in the reference set (looked in $GameManaged)"
}
if (-not ($refs | Where-Object { [IO.Path]::GetFileName($_) -ieq 'UnityEngine.CoreModule.dll' })) {
    Fail "no Android engine assemblies in the reference set (looked in $EngineManaged)"
}

# --------------------------------------------------------------------------
# Sources: everything under the asmdef, minus nested assembly trees
# --------------------------------------------------------------------------

$rootAsmdef = [IO.Path]::GetFullPath((Join-Path $SourceRoot 'Unity.InputSystem.asmdef'))
$nestedDirs = @(
    Get-ChildItem -LiteralPath $SourceRoot -Recurse -File -Filter '*.asmdef' |
        Where-Object { [IO.Path]::GetFullPath($_.FullName) -ne $rootAsmdef } |
        ForEach-Object { $_.DirectoryName + [IO.Path]::DirectorySeparatorChar }
)

$sources = @(
    Get-ChildItem -LiteralPath $SourceRoot -Recurse -File -Filter '*.cs' |
        Where-Object {
            $full = [IO.Path]::GetFullPath($_.FullName)
            $excluded = $false
            foreach ($nested in $nestedDirs) {
                if ($full.StartsWith($nested, [StringComparison]::OrdinalIgnoreCase)) {
                    $excluded = $true
                    break
                }
            }
            -not $excluded
        } |
        Sort-Object -Property FullName |
        ForEach-Object { $_.FullName }
)
if ($sources.Count -eq 0) { Fail "no C# sources under $SourceRoot" }

# --------------------------------------------------------------------------
# Defines: Unity's Android player set + the asmdef's versionDefines
# --------------------------------------------------------------------------

$defines = New-Object 'System.Collections.Generic.List[string]'
foreach ($d in @(
    'UNITY_ANDROID', 'UNITY_ANDROID_API', 'ENABLE_INPUT_SYSTEM',
    'UNITY_INPUT_SYSTEM_ENABLE_UI',
    'UNITY_INPUT_SYSTEM_ENABLE_PHYSICS',
    'UNITY_INPUT_SYSTEM_ENABLE_PHYSICS2D',
    'UNITY_INPUT_SYSTEM_ENABLE_XR',
    'UNITY_INPUT_SYSTEM_ENABLE_VR',
    'UNITY_INPUT_SYSTEM_ENABLE_ANALYTICS',
    'HAS_SET_LOCAL_POSITION_AND_ROTATION',
    'UNITY_INPUT_SYSTEM_PROJECT_WIDE_ACTIONS',
    'UNITY_INPUT_SYSTEM_INPUT_ACTIONS_EDITOR_AUTO_SAVE_ON_FOCUS_LOST',
    'UNITY_INPUT_SYSTEM_PLATFORM_SCROLL_DELTA',
    'UNITY_INPUT_SYSTEM_INPUT_MODULE_SCROLL_DELTA',
    'UNITY_INPUT_SYSTEM_SENDPOINTERHOVERTOPARENT',
    'ENABLE_VR', 'ENABLE_XR', 'ENABLE_MONO',
    'NET_STANDARD_2_1', 'NET_STANDARD'
)) { $defines.Add($d) }

# UNITY_2017_1_OR_NEWER .. UNITY_6000_0_OR_NEWER, as Unity emits them.
foreach ($year in 2017..2023) {
    foreach ($stream in 1..3) { $defines.Add("UNITY_${year}_${stream}_OR_NEWER") }
    $defines.Add("UNITY_${year}_OR_NEWER")
}
$defines.Add('UNITY_6000_0_OR_NEWER')
$defines.Add('UNITY_6000_OR_NEWER')

# --------------------------------------------------------------------------
# Response file (thousands of paths, so not a command line)
# --------------------------------------------------------------------------

$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add('-target:library')
$lines.Add("-out:`"$OutDll`"")
$lines.Add('-optimize+')
$lines.Add('-nostdlib+')
$lines.Add('-unsafe+')          # the asmdef sets allowUnsafeCode
$lines.Add('-langversion:9.0')
$lines.Add('-deterministic+')
$lines.Add('-nowarn:0169,0414,0649,3021,0067')
$lines.Add('-define:' + ($defines -join ';'))
foreach ($r in $refs) { $lines.Add("-reference:`"$r`"") }
foreach ($s in $sources) { $lines.Add("`"$s`"") }
[IO.File]::WriteAllLines($RspPath, $lines, (New-Object System.Text.UTF8Encoding($false)))

Write-Host ("sources: {0} in InputSystem, {1} nested asmdef tree(s) excluded" -f $sources.Count, $nestedDirs.Count)
Write-Host ("refs:    {0} assemblies ({1} from the Android player)" -f $refs.Count,
    @($refs | Where-Object { $_.StartsWith([IO.Path]::GetFullPath($EngineManaged), [StringComparison]::OrdinalIgnoreCase) }).Count)

# --------------------------------------------------------------------------
# Compile
# --------------------------------------------------------------------------

Write-Host 'compiling Unity.InputSystem.dll ...'
$compilerOutput = & dotnet $CscPath '-noconfig' '-nologo' "@$RspPath" 2>&1
$code = $LASTEXITCODE
$compilerLines = @($compilerOutput)
[IO.File]::WriteAllLines($LogPath, [string[]]$compilerLines, (New-Object System.Text.UTF8Encoding($false)))
foreach ($line in $compilerLines) { Write-Host $line }

if ($code -ne 0 -or -not (Test-Path -LiteralPath $OutDll -PathType Leaf)) {
    $errors = @($compilerLines | Where-Object { $_ -match 'error CS\d+' })
    $detail = if ($errors.Count -gt 0) { $errors[0] } else { "csc exited $code" }
    Fail "the Input System did not compile ($($errors.Count) error(s)): $detail"
}

$size = (Get-Item -LiteralPath $OutDll).Length
if ($size -le 0) { Fail "csc produced an empty $OutDll" }

# --------------------------------------------------------------------------
# Verify the Android backend actually made it into the assembly
# --------------------------------------------------------------------------

$ascii = [System.Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($OutDll))
foreach ($marker in @('AndroidGamepad', 'XboxOneGamepadAndroid', 'AndroidSupport')) {
    if ($ascii.IndexOf($marker, [StringComparison]::Ordinal) -lt 0) {
        Fail "compiled assembly has no '$marker' -- the Android backend was not compiled in"
    }
}
foreach ($marker in @('LinuxSupport', 'SDLDeviceBuilder')) {
    if ($ascii.IndexOf($marker, [StringComparison]::Ordinal) -ge 0) {
        Fail "compiled assembly still contains '$marker' -- this is not an Android build"
    }
}

Write-Host ("ok:      {0} ({1:N0} bytes)" -f $OutDll, $size) -ForegroundColor Green
Write-Host '         AndroidGamepad / XboxOneGamepadAndroid / AndroidSupport present'
Write-Host '         LinuxSupport / SDLDeviceBuilder absent'
Write-Host '         Unity.InputSystem.ForUI left as the depot copy (separate asmdef; engine internals)'
