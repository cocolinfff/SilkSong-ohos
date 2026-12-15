param(
    [string]$Proxy = "",
    [string]$CacheDir = "D:\SilkSong-Neon\cache"
)

$ErrorActionPreference = "Stop"

$UnityVersion = "6000.0.61f1"
$Changeset = "74a0adb02c31"
$ExpectedMd5 = "0bf2ccdd763b2099183c20d6ee3f6023"
$Url = "https://download.unity3d.com/download_unity/$Changeset/MacEditorTargetInstaller/UnitySetup-Android-Support-for-Editor-$UnityVersion.pkg"

New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null
$PkgPath = Join-Path $CacheDir "android-support-$UnityVersion.pkg"
$ExtractDir = Join-Path $CacheDir "android-player-$UnityVersion"

if (-not (Test-Path $PkgPath)) {
    Write-Host "[1/3] Downloading Unity $UnityVersion Android Support pkg (~644 MiB)..."
    $gitCurl = "C:\Program Files\Git\mingw64\bin\curl.exe"
    $curlBin = if (Test-Path $gitCurl) { $gitCurl } else { "curl.exe" }
    $curlArgs = @("-fL", "--http1.1", "-C", "-", "--retry", "5", "--retry-delay", "3", "-o", "$PkgPath.part")
    if ($Proxy -ne "") {
        $curlArgs += @("-x", $Proxy)
    }
    $curlArgs += $Url
    & $curlBin @curlArgs
    if ($LASTEXITCODE -ne 0) {
        throw "curl download failed with exit code $LASTEXITCODE"
    }
    Move-Item -Force "$PkgPath.part" $PkgPath
}

$ActualMd5 = (Get-FileHash -Algorithm MD5 $PkgPath).Hash.ToLower()
Write-Host "[2/3] MD5 = $ActualMd5 (expected $ExpectedMd5)"
if ($ActualMd5 -ne $ExpectedMd5) {
    throw "MD5 mismatch! Check network/proxy (Unity redirects CN IPs to unitychina.cn which 404s Unity 6)."
}

Write-Host "[3/3] Extracting arm64-v8a libunity.so / libmain.so via Windows bsdtar..."
$TmpXar = Join-Path $CacheDir "xar_tmp"
New-Item -ItemType Directory -Force -Path $TmpXar, $ExtractDir | Out-Null
& tar.exe -xf $PkgPath -C $TmpXar

$Payload = Get-ChildItem -Path $TmpXar -Recurse -Filter "Payload" | Sort-Object Length -Descending | Select-Object -First 1
if (-not $Payload) { throw "Payload not found inside pkg" }

& tar.exe -xf $Payload.FullName -C $ExtractDir "*Variations/il2cpp/Release/Libs/arm64-v8a/*" "*Variations/il2cpp/Release/StaticLibs/arm64-v8a/*"

Write-Host "Done! Extracted files:"
Get-ChildItem -Path $ExtractDir -Recurse -File | ForEach-Object { Write-Host "  $($_.FullName) ($([math]::Round($_.Length/1MB, 2)) MB)" }
