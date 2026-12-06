[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture = 'x64',
    [string]$InstallDir = $(if ($env:TAILRTC_OPUS_PREFIX) { $env:TAILRTC_OPUS_PREFIX } else { Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'tailrtc\.deps\opus-min' }),
    [string]$CacheDir = $(Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'tailrtc\.deps\cache')
)
$ErrorActionPreference = 'Stop'

$opusVersion = '1.5.2'
$tarballName = "opus-$opusVersion.tar.gz"
$opusUrl = "https://downloads.xiph.org/releases/opus/$tarballName"
$opusSha256 = '65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1'

$depsDir = Split-Path $CacheDir -Parent
$srcParent = Join-Path $depsDir 'src'
$srcDir = Join-Path $srcParent "opus-$opusVersion"
$buildDir = Join-Path $depsDir "build-opus-celt-$opusVersion-$Architecture"
$stampFile = Join-Path $InstallDir '.tailrtc-opus-stamp'

$scriptHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $PSCommandPath).Hash.ToLowerInvariant()
$expectedStamp = "${opusVersion}:${opusSha256}:${scriptHash}:windows-${Architecture}-celt-enc-mt"

if ((Test-Path -LiteralPath (Join-Path $InstallDir 'lib\opus.lib')) -and
    (Test-Path -LiteralPath (Join-Path $InstallDir 'include\opus\tail_opus_celt.h')) -and
    (Test-Path -LiteralPath $stampFile) -and
    ((Get-Content -Raw -LiteralPath $stampFile).Trim() -eq $expectedStamp)) {
    Write-Output "Minimal CELT-only libopus $opusVersion is already up to date at $InstallDir"
    exit 0
}

New-Item -ItemType Directory -Force $CacheDir, $srcParent | Out-Null
$tarballPath = Join-Path $CacheDir $tarballName

if (Test-Path -LiteralPath $tarballPath) {
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $tarballPath).Hash.ToLowerInvariant()
    if ($actual -ne $opusSha256) {
        Write-Warning "Cached tarball checksum mismatch; re-downloading..."
        Remove-Item -LiteralPath $tarballPath -Force
    }
}

if (!(Test-Path -LiteralPath $tarballPath)) {
    Write-Output "Downloading libopus $opusVersion..."
    $tmpTar = "$tarballPath.tmp.$PID"
    & curl.exe -fLsS --retry 3 --retry-delay 2 -o $tmpTar $opusUrl
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -LiteralPath $tmpTar -Force -ErrorAction SilentlyContinue
        throw "Failed to download $opusUrl"
    }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $tmpTar).Hash.ToLowerInvariant()
    if ($actual -ne $opusSha256) {
        Remove-Item -LiteralPath $tmpTar -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for $tarballName (expected $opusSha256, got $actual)"
    }
    Move-Item -LiteralPath $tmpTar -Destination $tarballPath -Force
}

if (!(Test-Path -LiteralPath (Join-Path $srcDir 'celt\celt_encoder.c'))) {
    if (Test-Path -LiteralPath $srcDir) { Remove-Item -LiteralPath $srcDir -Recurse -Force }
    Write-Output "Extracting libopus $opusVersion..."
    & tar.exe -xzf $tarballPath -C $srcParent
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath (Join-Path $srcDir 'celt\celt_encoder.c'))) {
        throw "Failed to extract $tarballPath"
    }
}

if (Test-Path -LiteralPath $buildDir) { Remove-Item -LiteralPath $buildDir -Recurse -Force }
New-Item -ItemType Directory -Force $buildDir | Out-Null

# Write minimal RFC 6716 CELT-only 48 kHz stereo 20 ms Opus encoder wrapper
$wrapperHeader = @'
#ifndef TAIL_OPUS_CELT_H
#define TAIL_OPUS_CELT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TailOpusEnc TailOpusEnc;

/* Creates a 48 kHz stereo RFC 6716 CELT-only Opus encoder. */
TailOpusEnc *tail_opus_enc_create(int sample_rate, int channels, int bitrate_bps);

/* Encodes one 20 ms frame (960 samples/ch) of interleaved int16 PCM into a
 * standard RFC 6716 Opus packet (1-byte TOC 0xFC + CELT payload).
 * Returns encoded byte count (>0) on success, or <=0 on error. */
int tail_opus_enc_encode_i16(TailOpusEnc *enc, const int16_t *pcm, int frame_size,
                             uint8_t *out, int max_bytes);

void tail_opus_enc_destroy(TailOpusEnc *enc);

#ifdef __cplusplus
}
#endif

#endif /* TAIL_OPUS_CELT_H */
'@

$wrapperSource = @'
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "tail_opus_celt.h"
#include "celt.h"
#include "opus_defines.h"
#include <stdlib.h>
#include <string.h>

struct TailOpusEnc {
    CELTEncoder *celt;
    int channels;
    float pcm_buf[960 * 2];
};

TailOpusEnc *tail_opus_enc_create(int sample_rate, int channels, int bitrate_bps) {
    if (sample_rate != 48000 || channels != 2) return NULL;
    int sz = celt_encoder_get_size(channels);
    if (sz <= 0) return NULL;
    TailOpusEnc *enc = (TailOpusEnc *)calloc(1, sizeof(TailOpusEnc));
    if (!enc) return NULL;
    enc->celt = (CELTEncoder *)calloc(1, (size_t)sz);
    if (!enc->celt) {
        free(enc);
        return NULL;
    }
    enc->channels = channels;
    if (celt_encoder_init(enc->celt, sample_rate, channels, 0) != OPUS_OK) {
        free(enc->celt);
        free(enc);
        return NULL;
    }
    celt_encoder_ctl(enc->celt, CELT_SET_SIGNALLING(0));
    celt_encoder_ctl(enc->celt, CELT_SET_START_BAND(0));
    celt_encoder_ctl(enc->celt, CELT_SET_END_BAND(21));
    celt_encoder_ctl(enc->celt, OPUS_SET_VBR(1));
    celt_encoder_ctl(enc->celt, OPUS_SET_VBR_CONSTRAINT(1));
    celt_encoder_ctl(enc->celt, OPUS_SET_BITRATE(bitrate_bps > 0 ? bitrate_bps : 64000));
    celt_encoder_ctl(enc->celt, OPUS_SET_COMPLEXITY(5));
    return enc;
}

int tail_opus_enc_encode_i16(TailOpusEnc *enc, const int16_t *pcm, int frame_size,
                             uint8_t *out, int max_bytes) {
    if (!enc || !enc->celt || !pcm || !out || frame_size != 960 || max_bytes < 4) return -1;
    const int n = frame_size * enc->channels;
    for (int i = 0; i < n; ++i) {
        enc->pcm_buf[i] = (float)pcm[i] * (1.0f / 32768.0f);
    }
    int ret = celt_encode_with_ec(enc->celt, enc->pcm_buf, frame_size, out + 1, max_bytes - 1, NULL);
    if (ret < 0) return ret;
    /* RFC 6716 TOC: config 31 (CELT-only, FB 48 kHz, 20 ms), stereo=1, code=0 */
    out[0] = 0xFC;
    return ret + 1;
}

void tail_opus_enc_destroy(TailOpusEnc *enc) {
    if (!enc) return;
    free(enc->celt);
    free(enc);
}
'@

$cmakeLists = @"
cmake_minimum_required(VERSION 3.24)
project(opus_celt_min C)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)

set(OPUS_SRC "$($srcDir -replace '\\', '/')")

add_library(opus STATIC
    "`${OPUS_SRC}/celt/bands.c"
    "`${OPUS_SRC}/celt/celt.c"
    "`${OPUS_SRC}/celt/celt_encoder.c"
    "`${OPUS_SRC}/celt/celt_lpc.c"
    "`${OPUS_SRC}/celt/cwrs.c"
    "`${OPUS_SRC}/celt/entcode.c"
    "`${OPUS_SRC}/celt/entdec.c"
    "`${OPUS_SRC}/celt/entenc.c"
    "`${OPUS_SRC}/celt/kiss_fft.c"
    "`${OPUS_SRC}/celt/laplace.c"
    "`${OPUS_SRC}/celt/mathops.c"
    "`${OPUS_SRC}/celt/mdct.c"
    "`${OPUS_SRC}/celt/modes.c"
    "`${OPUS_SRC}/celt/pitch.c"
    "`${OPUS_SRC}/celt/quant_bands.c"
    "`${OPUS_SRC}/celt/rate.c"
    "`${OPUS_SRC}/celt/vq.c"
    "`${CMAKE_CURRENT_SOURCE_DIR}/tail_opus_celt.c"
)

target_include_directories(opus PRIVATE
    "`${OPUS_SRC}/include"
    "`${OPUS_SRC}/celt"
    "`${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_definitions(opus PRIVATE
    OPUS_BUILD=1
    USE_ALLOCA=1
    HAVE_LRINT=1
    HAVE_LRINTF=1
    PACKAGE_VERSION="$opusVersion"
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(opus PRIVATE /O1 /Gy /Gw /GL /DNDEBUG /wd4244 /wd4305 /wd4018 /wd4267)
    set_target_properties(opus PROPERTIES STATIC_LIBRARY_OPTIONS "/LTCG")
endif()
"@

Set-Content -LiteralPath (Join-Path $buildDir 'tail_opus_celt.h') -Value $wrapperHeader -Encoding UTF8
Set-Content -LiteralPath (Join-Path $buildDir 'tail_opus_celt.c') -Value $wrapperSource -Encoding UTF8
Set-Content -LiteralPath (Join-Path $buildDir 'CMakeLists.txt') -Value $cmakeLists -Encoding UTF8

$cmakeBuild = Join-Path $buildDir 'out'
Write-Output "Configuring minimal CELT-only libopus $opusVersion ($Architecture)..."
& cmake -S $buildDir -B $cmakeBuild -A $Architecture -DCMAKE_POLICY_DEFAULT_CMP0091=NEW
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed for CELT-only libopus' }

Write-Output "Building minimal CELT-only libopus $opusVersion..."
& cmake --build $cmakeBuild --config Release --parallel
if ($LASTEXITCODE -ne 0) { throw 'CMake build failed for CELT-only libopus' }

if (Test-Path -LiteralPath $InstallDir) { Remove-Item -LiteralPath $InstallDir -Recurse -Force }
New-Item -ItemType Directory -Force (Join-Path $InstallDir 'include\opus'), (Join-Path $InstallDir 'lib') | Out-Null
Copy-Item -LiteralPath (Join-Path $buildDir 'tail_opus_celt.h') -Destination (Join-Path $InstallDir 'include\opus\tail_opus_celt.h') -Force
Copy-Item -LiteralPath (Join-Path $cmakeBuild 'Release\opus.lib') -Destination (Join-Path $InstallDir 'lib\opus.lib') -Force

Set-Content -LiteralPath $stampFile -Value $expectedStamp -NoNewline
Remove-Item -LiteralPath $buildDir -Recurse -Force -ErrorAction SilentlyContinue

Write-Output "Installed minimal CELT-only libopus $opusVersion to $InstallDir"
Get-ChildItem (Join-Path $InstallDir 'lib\opus.lib') | Select-Object Name, Length | Format-Table -AutoSize
