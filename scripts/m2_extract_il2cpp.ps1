<#
.SYNOPSIS
    Extract only the two M2 input trees from the Unity 6000.0.61f1 Linux
    editor tarball and verify the three pinned SHA-256 digests.

.DESCRIPTION
    The tarball is a .tar.xz (~4.4 GB) and xz cannot seek, so extraction
    decompresses from the front. Only members under

        Editor/Data/il2cpp
        Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux

    are written out. Windows' bsdtar (C:\Windows\System32\tar.exe) is used
    rather than GNU tar: it handles .tar.xz and member filtering natively.

    If all three pinned files already exist with the expected digests the
    extraction is skipped, so reruns are cheap. -Force re-extracts anyway.

    Exit codes: 0 all three digests match; 1 extraction failure; 2 digest
    mismatch or missing file; 3 bad usage / tool missing.

.PARAMETER Archive
    Path to Unity-6000.0.61f1.tar.xz.

.PARAMETER Dest
    Root to extract into. The tree below it is Editor\Data\...

.PARAMETER Force
    Re-extract even when the digests already pass.
#>
[CmdletBinding()]
param(
    [string]$Archive = 'D:\SilkSong-Neon\Unity-6000.0.61f1.tar.xz',
    [string]$Dest    = 'D:\SilkSong-Neon\cache\unity-editor-6000.0.61f1',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$Tar = 'C:\Windows\System32\tar.exe'

# Members we want, as names relative to the archive root (no leading slash).
# A bsdtar pattern that matches a directory also matches everything below it.
$Trees = @(
    'Editor/Data/il2cpp',
    'Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux'
)

# Pinned digests from docs/M2_PIPELINE_PLAN.md section 4.2.
$Pinned = [ordered]@{
    'Editor/Data/il2cpp/build/deploy/il2cpp.dll' =
        '1dce82179954a6edbeb9c71cc20f05f2de3e22690c31078ee7acaa85aad0a1fe'
    'Editor/Data/il2cpp/libil2cpp/il2cpp-config.h' =
        '50c73a112814ed24a9c36c067f5f0bc4fc906657bdb4d185335a15be28e2cd6d'
    'Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux/mscorlib.dll' =
        'ac34797a4113d642776394e192cededc7de5b781761de8fac3725a75aa783e9b'
}

function Test-Pinned {
    param([switch]$Quiet)
    $ok = $true
    foreach ($rel in $Pinned.Keys) {
        $path = Join-Path $Dest ($rel -replace '/', '\')
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            if (-not $Quiet) { Write-Host "MISSING  $rel" }
            $ok = $false
            continue
        }
        $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -eq $Pinned[$rel]) {
            if (-not $Quiet) { Write-Host "OK       $rel" }
        } else {
            if (-not $Quiet) {
                Write-Host "MISMATCH $rel"
                Write-Host "         expected $($Pinned[$rel])"
                Write-Host "         actual   $actual"
            }
            $ok = $false
        }
    }
    return $ok
}

if (-not (Test-Path -LiteralPath $Tar -PathType Leaf)) {
    Write-Error "bsdtar not found at $Tar"
    exit 3
}
if (-not (Test-Path -LiteralPath $Archive -PathType Leaf)) {
    Write-Error "archive not found: $Archive"
    exit 3
}

if (-not $Force -and (Test-Pinned -Quiet)) {
    Write-Host "All pinned digests already match under $Dest - skipping extraction."
    Test-Pinned | Out-Null
    exit 0
}

New-Item -ItemType Directory -Path $Dest -Force | Out-Null

$archiveSize = (Get-Item -LiteralPath $Archive).Length
Write-Host ("Extracting {0:N0} bytes from {1}" -f $archiveSize, $Archive)
Write-Host ("  -> {0}" -f $Dest)
$sw = [Diagnostics.Stopwatch]::StartNew()

# -x extract, -f archive, -k keep existing files (partial rerun safety),
# --no-same-owner avoids Windows permission noise. bsdtar auto-detects xz.
$tarArgs = @(
    '-x', '-f', $Archive, '-C', $Dest,
    '-k', '--no-same-owner'
) + $Trees

& $Tar @tarArgs
$tarExit = $LASTEXITCODE
$sw.Stop()
Write-Host ("tar exit {0} after {1:N1}s" -f $tarExit, $sw.Elapsed.TotalSeconds)

if ($tarExit -ne 0) {
    Write-Host "Extraction failed (tar exit $tarExit). If a member was missing,"
    Write-Host "the archive may be truncated; re-fetch it and rerun."
    exit 1
}

foreach ($rel in $Pinned.Keys) {
    $path = Join-Path $Dest ($rel -replace '/', '\')
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        Write-Host "MISSING  $rel"
    }
}

Write-Host ''
Write-Host 'SHA-256 verification:'
if (Test-Pinned) {
    Write-Host 'PASS - all 3 pinned digests match.'
    exit 0
} else {
    Write-Host 'FAIL - digest mismatch or missing file.'
    exit 2
}
