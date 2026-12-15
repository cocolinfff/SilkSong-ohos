#Requires -Version 5.1
<#
.SYNOPSIS
    Build libaaudio.so for OpenHarmony (aarch64-linux-ohos) from aaudio_shim.c.

.DESCRIPTION
    Compiles aaudio_shim.c with DevEco's OpenHarmony clang and links it
    against OHAudio (libohaudio.so), HiLog (libhilog_ndk.z.so) and pthread:

        -Wl,-soname,libaaudio.so
        -Wl,--no-undefined
        -lohaudio -lhilog_ndk.z -lpthread

    Output:  <this dir>\out\arm64-v8a\libaaudio.so

    After linking the script verifies with llvm-nm -D --defined-only that all
    27 AAudio* symbols resolved by Unity/FMOD from libunity.so are exported,
    and checks via llvm-readelf that DT_SONAME is libaaudio.so and that
    libohaudio.so / libhilog_ndk.z.so appear in DT_NEEDED.

.PARAMETER NdkRoot
    Path to the DevEco OpenHarmony NDK native directory.

.PARAMETER SkipVerify
    Build only; do not run the symbol/LDT checks.
#>
[CmdletBinding()]
param(
    [string]$NdkRoot = 'C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native',
    [switch]$SkipVerify
)

$ErrorActionPreference = 'Stop'

$Target   = 'aarch64-linux-ohos'
$Clang    = Join-Path $NdkRoot 'llvm\bin\clang.exe'
$LlvmNm   = Join-Path $NdkRoot 'llvm\bin\llvm-nm.exe'
$LlvmRead = Join-Path $NdkRoot 'llvm\bin\llvm-readelf.exe'
$Sysroot  = Join-Path $NdkRoot 'sysroot'
$Include  = Join-Path $Sysroot 'usr\include'
$LibDir   = Join-Path $Sysroot 'usr\lib\aarch64-linux-ohos'
$SrcDir   = $PSScriptRoot
$OutDir   = Join-Path $SrcDir 'out\arm64-v8a'
$OutPath  = Join-Path $OutDir 'libaaudio.so'
$SrcPath  = Join-Path $SrcDir 'aaudio_shim.c'

foreach ($p in @($Clang, $LlvmNm, $LlvmRead)) {
    if (-not (Test-Path -LiteralPath $p)) {
        throw "OpenHarmony tool not found: $p"
    }
}
if (-not (Test-Path -LiteralPath $Include)) {
    throw "OpenHarmony sysroot include dir not found: $Include"
}
if (-not (Test-Path -LiteralPath $LibDir)) {
    throw "OpenHarmony sysroot lib dir not found: $LibDir"
}
if (-not (Test-Path -LiteralPath $SrcPath)) {
    throw "source file not found: $SrcPath"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# ---------------------------------------------------------------------
# Compile + link
# ---------------------------------------------------------------------
$ClangArgs = @(
    "--target=$Target",
    "--sysroot=$Sysroot",
    '-fPIC',
    '-O2',
    '-Wall',
    '-Wextra',
    '-Wno-unused-parameter',
    '-shared',
    '-fvisibility=default',
    '-I', $Include,
    '-L', $LibDir,
    '-Wl,-soname,libaaudio.so',
    '-Wl,--no-undefined',
    '-Wl,--build-id=sha1',
    '-o', $OutPath,
    $SrcPath,
    '-lohaudio',
    '-lhilog_ndk.z',
    '-lpthread'
)

Write-Host "==> [libaaudio.so] compiling aaudio_shim.c"
& $Clang @ClangArgs
if ($LASTEXITCODE -ne 0) {
    throw "compilation failed for aaudio_shim.c (clang exit $LASTEXITCODE)"
}
if (-not (Test-Path -LiteralPath $OutPath)) {
    throw "expected output missing: $OutPath"
}
Write-Host "    ok -> $OutPath"

if ($SkipVerify) {
    Write-Host "Build complete (verification skipped)."
    return
}

# ---------------------------------------------------------------------
# Symbols Unity's FMOD AAudio backend resolves via dlsym("libaaudio.so")
# (audited from libunity.so's string table; see docs/M3_AUDIO_DESIGN.md)
# ---------------------------------------------------------------------
$ExpectedSymbols = @(
    'AAudio_createStreamBuilder',
    'AAudioStreamBuilder_delete',
    'AAudioStreamBuilder_openStream',
    'AAudioStreamBuilder_setBufferCapacityInFrames',
    'AAudioStreamBuilder_setChannelCount',
    'AAudioStreamBuilder_setDataCallback',
    'AAudioStreamBuilder_setDeviceId',
    'AAudioStreamBuilder_setDirection',
    'AAudioStreamBuilder_setErrorCallback',
    'AAudioStreamBuilder_setFormat',
    'AAudioStreamBuilder_setFramesPerDataCallback',
    'AAudioStreamBuilder_setPerformanceMode',
    'AAudioStreamBuilder_setSampleRate',
    'AAudioStreamBuilder_setSessionId',
    'AAudioStreamBuilder_setSharingMode',
    'AAudioStream_close',
    'AAudioStream_getBufferCapacityInFrames',
    'AAudioStream_getBufferSizeInFrames',
    'AAudioStream_getDeviceId',
    'AAudioStream_getFramesPerBurst',
    'AAudioStream_getSessionId',
    'AAudioStream_getXRunCount',
    'AAudioStream_isMMapUsed',
    'AAudioStream_requestStart',
    'AAudioStream_requestStop',
    'AAudioStream_setBufferSizeInFrames',
    'AAudioStream_waitForStateChange'
)

$exported = New-Object 'System.Collections.Generic.HashSet[string]'
$lines = & $LlvmNm '-D' '--defined-only' $OutPath
if ($LASTEXITCODE -ne 0) {
    throw "llvm-nm failed for $OutPath (exit $LASTEXITCODE)"
}
$exportCount = 0
foreach ($line in $lines) {
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    $fields = $line.Trim() -split '\s+'
    if ($fields.Count -ge 3) {
        [void]$exported.Add($fields[$fields.Count - 1])
        $exportCount++
    }
}

$missing = @()
foreach ($sym in $ExpectedSymbols) {
    if (-not $exported.Contains($sym)) {
        $missing += $sym
    }
}

# ---------------------------------------------------------------------
# ELF dynamic-section checks: SONAME and DT_NEEDED
# ---------------------------------------------------------------------
$dynOut = & $LlvmRead '-d' $OutPath
if ($LASTEXITCODE -ne 0) {
    throw "llvm-readelf failed for $OutPath (exit $LASTEXITCODE)"
}

$soname = ''
$needed = @()
foreach ($line in $dynOut) {
    if ($line -match '\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]') {
        $soname = $Matches[1]
    }
    elseif ($line -match '\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]') {
        $needed += $Matches[1]
    }
}

$requiredNeeded = @('libohaudio.so', 'libhilog_ndk.z.so')
$missingNeeded = @()
foreach ($n in $requiredNeeded) {
    if ($needed -notcontains $n) {
        $missingNeeded += $n
    }
}
$sonameOk = ($soname -eq 'libaaudio.so')

# ---------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------
$total   = $ExpectedSymbols.Count
$covered = $total - $missing.Count

Write-Host ''
Write-Host '================ AAudio shim verification ================'
Write-Host ("  Output:                {0}" -f $OutPath)
Write-Host ("  SONAME:                {0} {1}" -f $soname, $(if ($sonameOk) { '(OK)' } else { '(MISMATCH)' }))
Write-Host ("  DT_NEEDED:             {0}" -f ($needed -join ', '))
Write-Host ("  Exported symbols:      {0}" -f $exportCount)
Write-Host ("  Unity AAudio required: {0}" -f $total)
Write-Host ("  Covered:               {0}" -f $covered)
Write-Host ("  Missing:               {0}" -f $missing.Count)
if ($missing.Count -gt 0) {
    Write-Host '  --- missing ---'
    foreach ($sym in $missing) {
        Write-Host ("    {0}" -f $sym)
    }
}
if ($missingNeeded.Count -gt 0) {
    Write-Host ("  Missing DT_NEEDED:     {0}" -f ($missingNeeded -join ', '))
}
Write-Host '=========================================================='

$reportPath = Join-Path $OutDir 'aaudio_symbol_coverage.txt'
$report = @()
$report += "AAudio coverage: $covered/$total"
$report += "SONAME: $soname"
$report += "DT_NEEDED: $($needed -join ', ')"
$report += "Exported symbols: $exportCount"
$report += ''
$report += ($ExpectedSymbols | ForEach-Object {
    $state = if ($exported.Contains($_)) { 'OK     ' } else { 'MISSING' }
    "  $state $_"
})
Set-Content -LiteralPath $reportPath -Value $report -Encoding UTF8
Write-Host "Report written to $reportPath"

if ($missing.Count -gt 0) {
    throw "AAudio symbol coverage incomplete: $covered/$total ($($missing.Count) missing)"
}
if (-not $sonameOk) {
    throw "SONAME mismatch: expected libaaudio.so, got '$soname'"
}
if ($missingNeeded.Count -gt 0) {
    throw "DT_NEEDED missing: $($missingNeeded -join ', ')"
}

Write-Host "SUCCESS: $total/$total AAudio symbols exported, SONAME=libaaudio.so, DT_NEEDED validated."
