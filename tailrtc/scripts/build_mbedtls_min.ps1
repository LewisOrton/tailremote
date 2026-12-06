[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture = 'x64',
    [string]$InstallDir = $(if ($env:TAILRTC_MBEDTLS_PREFIX) { $env:TAILRTC_MBEDTLS_PREFIX } else { Join-Path (Split-Path $PSScriptRoot -Parent) '.deps\mbedtls-min' }),
    [string]$CacheDir = $(Join-Path (Split-Path $PSScriptRoot -Parent) '.deps\cache')
)
$ErrorActionPreference = 'Stop'

$tailrtcDir = Split-Path $PSScriptRoot -Parent
$configFile = Join-Path $tailrtcDir 'third_party\mbedtls_tailrtc_config.h'
if (!(Test-Path -LiteralPath $configFile)) {
    throw "Missing Mbed TLS config at $configFile"
}

$mbedVersion = '3.6.4'
$tarballName = "mbedtls-$mbedVersion.tar.bz2"
$mbedUrl = "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$mbedVersion/$tarballName"
$mbedSha256 = 'ec35b18a6c593cf98c3e30db8b98ff93e8940a8c4e690e66b41dfc011d678110'

$depsDir = Split-Path $CacheDir -Parent
$srcParent = Join-Path $depsDir 'src'
$srcDir = Join-Path $srcParent "mbedtls-$mbedVersion"
$buildDir = Join-Path $depsDir "build-mbedtls-$mbedVersion-$Architecture"
$stampFile = Join-Path $InstallDir '.tailrtc-mbedtls-stamp'

$configHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $configFile).Hash.ToLowerInvariant()
$scriptHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $PSCommandPath).Hash.ToLowerInvariant()
$expectedStamp = "${mbedVersion}:${mbedSha256}:${configHash}:${scriptHash}:windows-${Architecture}-mt"

if ((Test-Path -LiteralPath (Join-Path $InstallDir 'lib\mbedtls.lib')) -and
    (Test-Path -LiteralPath (Join-Path $InstallDir 'lib\mbedx509.lib')) -and
    (Test-Path -LiteralPath (Join-Path $InstallDir 'lib\mbedcrypto.lib')) -and
    (Test-Path -LiteralPath (Join-Path $InstallDir 'include\mbedtls\build_info.h')) -and
    (Test-Path -LiteralPath $stampFile) -and
    ((Get-Content -Raw -LiteralPath $stampFile).Trim() -eq $expectedStamp)) {
    Write-Output "Minimal Mbed TLS $mbedVersion is already up to date at $InstallDir"
    exit 0
}

New-Item -ItemType Directory -Force $CacheDir, $srcParent | Out-Null
$tarballPath = Join-Path $CacheDir $tarballName

if (Test-Path -LiteralPath $tarballPath) {
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $tarballPath).Hash.ToLowerInvariant()
    if ($actual -ne $mbedSha256) {
        Write-Warning "Cached tarball checksum mismatch; re-downloading..."
        Remove-Item -LiteralPath $tarballPath -Force
    }
}

if (!(Test-Path -LiteralPath $tarballPath)) {
    Write-Output "Downloading Mbed TLS $mbedVersion..."
    $tmpTar = "$tarballPath.tmp.$PID"
    & curl.exe -fLsS --retry 3 --retry-delay 2 -o $tmpTar $mbedUrl
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -LiteralPath $tmpTar -Force -ErrorAction SilentlyContinue
        throw "Failed to download $mbedUrl"
    }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $tmpTar).Hash.ToLowerInvariant()
    if ($actual -ne $mbedSha256) {
        Remove-Item -LiteralPath $tmpTar -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for $tarballName (expected $mbedSha256, got $actual)"
    }
    Move-Item -LiteralPath $tmpTar -Destination $tarballPath -Force
}

if (Test-Path -LiteralPath $srcDir) { Remove-Item -LiteralPath $srcDir -Recurse -Force }
if (Test-Path -LiteralPath $buildDir) { Remove-Item -LiteralPath $buildDir -Recurse -Force }

Write-Output "Extracting Mbed TLS $mbedVersion..."
& tar.exe -xjf $tarballPath -C $srcParent
if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath (Join-Path $srcDir 'CMakeLists.txt'))) {
    throw "Failed to extract $tarballPath"
}

Copy-Item -LiteralPath $configFile -Destination (Join-Path $srcDir 'include\mbedtls\mbedtls_config.h') -Force

$cFlags = '/O1 /Gy /Gw /GL /DNDEBUG'
Write-Output "Configuring minimal Mbed TLS $mbedVersion ($Architecture)..."
& cmake -S $srcDir -B $buildDir -A $Architecture `
    "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW" `
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded" `
    "-DCMAKE_INSTALL_PREFIX=$InstallDir" `
    "-DCMAKE_C_FLAGS_RELEASE=$cFlags" `
    "-DCMAKE_C_FLAGS_MINSIZEREL=$cFlags" `
    "-DCMAKE_STATIC_LINKER_FLAGS_RELEASE=/LTCG" `
    "-DCMAKE_STATIC_LINKER_FLAGS_MINSIZEREL=/LTCG" `
    "-DENABLE_TESTING=OFF" `
    "-DENABLE_PROGRAMS=OFF" `
    "-DUSE_STATIC_MBEDTLS_LIBRARY=ON" `
    "-DUSE_SHARED_MBEDTLS_LIBRARY=OFF" `
    "-DMBEDTLS_FATAL_WARNINGS=OFF"
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed for Mbed TLS' }

Write-Output "Building minimal Mbed TLS $mbedVersion..."
& cmake --build $buildDir --config MinSizeRel --parallel
if ($LASTEXITCODE -ne 0) { throw 'CMake build failed for Mbed TLS' }

if (Test-Path -LiteralPath $InstallDir) { Remove-Item -LiteralPath $InstallDir -Recurse -Force }
& cmake --install $buildDir --config MinSizeRel
if ($LASTEXITCODE -ne 0) { throw 'CMake install failed for Mbed TLS' }

Copy-Item -LiteralPath $configFile -Destination (Join-Path $InstallDir 'include\mbedtls\mbedtls_config.h') -Force
Set-Content -LiteralPath $stampFile -Value $expectedStamp -NoNewline
Remove-Item -LiteralPath $buildDir -Recurse -Force -ErrorAction SilentlyContinue

Write-Output "Installed minimal Mbed TLS $mbedVersion to $InstallDir"
Get-ChildItem (Join-Path $InstallDir 'lib\mbed*.lib') | Select-Object Name, Length | Format-Table -AutoSize
