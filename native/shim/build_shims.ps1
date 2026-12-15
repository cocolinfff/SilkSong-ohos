#Requires -Version 5.1
<#
.SYNOPSIS
    Build the OpenHarmony shim libraries that satisfy Unity 6000.0.61f1
    ARM64 libunity.so's 118 missing dynamic symbols.

.DESCRIPTION
    Compiles four shared libraries with DevEco's OpenHarmony clang:

        libbionic_shim.so    (13 bionic/libc symbols + _ZTH15gDeferredAction)
        liblog_shim.so       (4 liblog symbols -> HiLog)
        libandroid_shim.so   (33 libandroid symbols)
        libmediandk_shim.so  (67 mediandk/AImage/AHardwareBuffer symbols)

    Output goes to  <this dir>\out\arm64-v8a\.
    After building it verifies every expected symbol with
    llvm-nm -D --defined-only and fails if any are missing.

.PARAMETER NdkRoot
    Path to the DevEco OpenHarmony NDK native directory.

.PARAMETER SkipVerify
    Build only; do not run the symbol coverage check.
#>
[CmdletBinding()]
param(
    [string]$NdkRoot = 'C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native',
    [switch]$SkipVerify
)

$ErrorActionPreference = 'Stop'

$Target  = 'aarch64-linux-ohos'
$Clang   = Join-Path $NdkRoot 'llvm\bin\clang.exe'
$LlvmNm  = Join-Path $NdkRoot 'llvm\bin\llvm-nm.exe'
$Sysroot = Join-Path $NdkRoot 'sysroot'
$Include = Join-Path $Sysroot 'usr\include'
$LibDir  = Join-Path $Sysroot 'usr\lib\aarch64-linux-ohos'
$SrcDir  = $PSScriptRoot
$OutDir  = Join-Path $SrcDir 'out\arm64-v8a'

if (-not (Test-Path -LiteralPath $Clang)) {
    throw "OpenHarmony clang not found: $Clang"
}
if (-not (Test-Path -LiteralPath $Include)) {
    throw "OpenHarmony sysroot include dir not found: $Include"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# ---------------------------------------------------------------------
# Common compiler/linker flags
# ---------------------------------------------------------------------
$CommonFlags = @(
    "--target=$Target",
    "--sysroot=$Sysroot",
    '-fPIC',
    '-O2',
    '-Wall',
    '-Wextra',
    '-Wno-unused-parameter',
    '-shared',
    '-fvisibility=default',
    '-Wl,--no-undefined',
    '-Wl,--build-id=sha1',
    '-I', $Include,
    '-L', $LibDir
)

$Libraries = @(
    [pscustomobject]@{ Name = 'libbionic_shim.so';   Source = 'bionic_shim.c';   ExtraLibs = @() },
    [pscustomobject]@{ Name = 'liblog_shim.so';      Source = 'log_shim.c';      ExtraLibs = @('-lhilog_ndk.z') },
    [pscustomobject]@{ Name = 'libandroid_shim.so';  Source = 'android_shim.c';  ExtraLibs = @('-lnative_window', '-lnative_vsync') },
    [pscustomobject]@{ Name = 'libmediandk_shim.so'; Source = 'mediandk_shim.c'; ExtraLibs = @('-lnative_media_vdec', '-lnative_media_avdemuxer', '-lnative_media_avsource', '-lnative_media_core', '-lnative_media_codecbase', '-lhilog_ndk.z') }
)

# ---------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------
$built = @()
foreach ($lib in $Libraries) {
    $srcPath = Join-Path $SrcDir $lib.Source
    $outPath = Join-Path $OutDir $lib.Name

    if (-not (Test-Path -LiteralPath $srcPath)) {
        throw "source file not found: $srcPath"
    }

    $arguments = @()
    $arguments += $CommonFlags
    $arguments += "-Wl,-soname,$($lib.Name)"
    $arguments += $lib.ExtraLibs
    $arguments += @('-o', $outPath, $srcPath)

    Write-Host "==> [$($lib.Name)] compiling $($lib.Source)"
    & $Clang @arguments
    if ($LASTEXITCODE -ne 0) {
        throw "compilation failed for $($lib.Source) (clang exit $LASTEXITCODE)"
    }
    if (-not (Test-Path -LiteralPath $outPath)) {
        throw "expected output missing: $outPath"
    }
    $built += $outPath
    Write-Host "    ok -> $outPath"
}

if ($SkipVerify) {
    Write-Host "Build complete (verification skipped)."
    return
}

# ---------------------------------------------------------------------
# Symbol verification: all 118 missing symbols from SYMBOL_GAP_REPORT.md
# ---------------------------------------------------------------------
$ExpectedSymbols = @(
    # --- other / mediandk (67) ---
    'AHardwareBuffer_describe'
    'AHardwareBuffer_release'
    'AImageReader_acquireLatestImage'
    'AImageReader_delete'
    'AImageReader_getWindow'
    'AImageReader_newWithUsage'
    'AImageReader_setBufferRemovedListener'
    'AImageReader_setImageListener'
    'AImage_delete'
    'AImage_deleteAsync'
    'AImage_getHardwareBuffer'
    'AImage_getTimestamp'
    'AImage_getWidth'
    'AMEDIAFORMAT_KEY_CHANNEL_COUNT'
    'AMEDIAFORMAT_KEY_COLOR_FORMAT'
    'AMEDIAFORMAT_KEY_COLOR_RANGE'
    'AMEDIAFORMAT_KEY_COLOR_STANDARD'
    'AMEDIAFORMAT_KEY_DURATION'
    'AMEDIAFORMAT_KEY_ENCODER_DELAY'
    'AMEDIAFORMAT_KEY_FRAME_RATE'
    'AMEDIAFORMAT_KEY_HEIGHT'
    'AMEDIAFORMAT_KEY_LANGUAGE'
    'AMEDIAFORMAT_KEY_MIME'
    'AMEDIAFORMAT_KEY_ROTATION'
    'AMEDIAFORMAT_KEY_SAMPLE_RATE'
    'AMEDIAFORMAT_KEY_SLICE_HEIGHT'
    'AMEDIAFORMAT_KEY_STRIDE'
    'AMEDIAFORMAT_KEY_WIDTH'
    'AMediaCodec_configure'
    'AMediaCodec_createDecoderByType'
    'AMediaCodec_delete'
    'AMediaCodec_dequeueInputBuffer'
    'AMediaCodec_dequeueOutputBuffer'
    'AMediaCodec_flush'
    'AMediaCodec_getInputBuffer'
    'AMediaCodec_getOutputBuffer'
    'AMediaCodec_getOutputFormat'
    'AMediaCodec_queueInputBuffer'
    'AMediaCodec_releaseOutputBuffer'
    'AMediaCodec_setOutputSurface'
    'AMediaCodec_start'
    'AMediaCodec_stop'
    'AMediaDataSource_delete'
    'AMediaDataSource_new'
    'AMediaDataSource_setClose'
    'AMediaDataSource_setGetSize'
    'AMediaDataSource_setReadAt'
    'AMediaDataSource_setUserdata'
    'AMediaExtractor_advance'
    'AMediaExtractor_delete'
    'AMediaExtractor_getSampleTime'
    'AMediaExtractor_getSampleTrackIndex'
    'AMediaExtractor_getTrackCount'
    'AMediaExtractor_getTrackFormat'
    'AMediaExtractor_new'
    'AMediaExtractor_readSampleData'
    'AMediaExtractor_seekTo'
    'AMediaExtractor_selectTrack'
    'AMediaExtractor_setDataSource'
    'AMediaExtractor_setDataSourceCustom'
    'AMediaExtractor_setDataSourceFd'
    'AMediaFormat_delete'
    'AMediaFormat_getFloat'
    'AMediaFormat_getInt32'
    'AMediaFormat_getInt64'
    'AMediaFormat_getString'
    'AMediaFormat_setInt32'
    # --- libandroid (33) ---
    'AChoreographer_getInstance'
    'AChoreographer_postFrameCallback'
    'AChoreographer_postFrameCallback64'
    'ALooper_acquire'
    'ALooper_addFd'
    'ALooper_forThread'
    'ALooper_pollOnce'
    'ALooper_prepare'
    'ALooper_release'
    'ALooper_removeFd'
    'ALooper_wake'
    'ANativeWindow_acquire'
    'ANativeWindow_fromSurface'
    'ANativeWindow_getHeight'
    'ANativeWindow_getWidth'
    'ANativeWindow_release'
    'ANativeWindow_setBuffersGeometry'
    'ANativeWindow_toSurface'
    'ASensorEventQueue_disableSensor'
    'ASensorEventQueue_enableSensor'
    'ASensorEventQueue_getEvents'
    'ASensorEventQueue_hasEvents'
    'ASensorEventQueue_setEventRate'
    'ASensorManager_createEventQueue'
    'ASensorManager_destroyEventQueue'
    'ASensorManager_getDefaultSensor'
    'ASensorManager_getInstance'
    'ASensorManager_getSensorList'
    'ASensor_getMinDelay'
    'ASensor_getName'
    'ASensor_getResolution'
    'ASensor_getType'
    'ASensor_getVendor'
    # --- bionic/libc (13) ---
    '__FD_ISSET_chk'
    '__FD_SET_chk'
    '__assert2'
    '__errno'
    '__gnu_strerror_r'
    '__register_atfork'
    '__sF'
    '__system_property_find'
    '__system_property_get'
    '__system_property_read'
    'android_set_abort_message'
    'strtoll_l'
    'strtoull_l'
    # --- liblog (4) ---
    '__android_log_buf_write'
    '__android_log_print'
    '__android_log_vprint'
    '__android_log_write'
    # --- C++ ABI (1) ---
    '_ZTH15gDeferredAction'
)

$exported = New-Object 'System.Collections.Generic.HashSet[string]'
$perLib = @{}

foreach ($so in $built) {
    $lines = & $LlvmNm '-D' '--defined-only' $so
    if ($LASTEXITCODE -ne 0) {
        throw "llvm-nm failed for $so (exit $LASTEXITCODE)"
    }
    $count = 0
    foreach ($line in $lines) {
        if ([string]::IsNullOrWhiteSpace($line)) { continue }
        $fields = $line.Trim() -split '\s+'
        if ($fields.Count -ge 3) {
            $name = $fields[$fields.Count - 1]
            [void]$exported.Add($name)
            $count++
        }
    }
    $perLib[(Split-Path -Leaf $so)] = $count
}

$missing = @()
foreach ($sym in $ExpectedSymbols) {
    if (-not $exported.Contains($sym)) {
        $missing += $sym
    }
}

$total   = $ExpectedSymbols.Count
$covered = $total - $missing.Count

Write-Host ''
Write-Host '================ Symbol coverage ================'
foreach ($key in ($perLib.Keys | Sort-Object)) {
    Write-Host ("  {0,-24} {1,4} exported symbols" -f $key, $perLib[$key])
}
Write-Host '------------------------------------------------'
Write-Host ("  Required (SYMBOL_GAP_REPORT.md): {0}" -f $total)
Write-Host ("  Covered:                         {0}" -f $covered)
Write-Host ("  Missing:                         {0}" -f $missing.Count)
if ($missing.Count -gt 0) {
    Write-Host '  --- missing ---'
    foreach ($sym in $missing) {
        Write-Host ("    {0}" -f $sym)
    }
}
Write-Host '================================================'

$reportPath = Join-Path $OutDir 'symbol_coverage.txt'
$report = @()
$report += "Symbol coverage: $covered/$total"
$report += ''
$report += ($ExpectedSymbols | ForEach-Object {
    $state = if ($exported.Contains($_)) { 'OK     ' } else { 'MISSING' }
    "  $state $_"
})
Set-Content -LiteralPath $reportPath -Value $report -Encoding UTF8
Write-Host "Report written to $reportPath"

if ($missing.Count -gt 0) {
    throw "symbol coverage incomplete: $covered/$total ($($missing.Count) missing)"
}

Write-Host "SUCCESS: all $total/$total symbols exported across $($built.Count) libraries."
