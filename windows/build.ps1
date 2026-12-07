[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture='x64',
    [string]$Version='1.0.1',
    [string]$Cache=(Join-Path $env:LOCALAPPDATA 'TailRemoteBuild'),
    [switch]$Tests
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
New-Item -ItemType Directory -Force $Cache | Out-Null
$Cache=(Resolve-Path $Cache).Path
function Fetch([string]$Url,[string]$File,[string]$Hash) {
    if ((Test-Path -LiteralPath $File) -and (Get-FileHash -LiteralPath $File).Hash -eq $Hash) { return }
    & curl.exe -fLsS --retry 2 $Url -o "$File.download"
    if ($LASTEXITCODE -ne 0 -or (Get-FileHash "$File.download").Hash -ne $Hash) { throw "Download or hash check failed for $Url" }
    Move-Item -LiteralPath "$File.download" -Destination $File -Force
}
$deps="$Cache/headers"
New-Item -ItemType Directory -Force $deps | Out-Null
Fetch 'https://raw.githubusercontent.com/ibireme/yyjson/0.13.0/src/yyjson.h' "$deps/yyjson.h" 'ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca'
Fetch 'https://raw.githubusercontent.com/ibireme/yyjson/0.13.0/src/yyjson.c' "$deps/yyjson.c" 'd2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e'
Fetch 'https://raw.githubusercontent.com/nayuki/QR-Code-generator/v1.8.0/c/qrcodegen.c' "$deps/qrcodegen.c" '300eff07ee25baaa7578f20284411638154716379437391e7e689c0e6ce81403'
Fetch 'https://raw.githubusercontent.com/nayuki/QR-Code-generator/v1.8.0/c/qrcodegen.h' "$deps/qrcodegen.h" 'e82df4bff37d18b5863b9e7486fe6bda1b6cda8c3b9ecebfec473907265cb589'

& "$root/tailrtc/scripts/build_mbedtls_min.ps1" -Architecture $Architecture | Out-Host
& "$PSScriptRoot/scripts/build_opus_min.ps1" -Architecture $Architecture | Out-Host

$build="$Cache/build-$Architecture"
$platform='x64'
$testing=if($Tests){'ON'}else{'OFF'}
& cmake -S "$root/windows" -B $build -A $platform "-DHEADER_ROOT=$deps" "-DTAILREMOTE_E2E=$testing" "-DTAILREMOTE_VERSION=$Version"
if($LASTEXITCODE -ne 0){throw 'CMake configure failed'}
& cmake --build $build --config Release --parallel
if($LASTEXITCODE -ne 0){throw 'Windows build failed'}
$out="$build/Release"
foreach($doc in @('LICENSE','THIRD_PARTY_LICENSES.md')){
    $docPath=Join-Path $root $doc
    if(Test-Path -LiteralPath $docPath){Copy-Item -LiteralPath $docPath -Destination $out -Force}
}
Write-Output $out
