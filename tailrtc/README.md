# TailRTC

**TailRTC** is a pure C11 WebRTC host engine for streaming a macOS or Windows desktop directly to standard browsers (Chrome, Safari, Firefox). It is not a general-purpose WebRTC SDK.

## Feature Set Comparison

| Capability | Stock `libwebrtc` (`WebRTC.framework`) | `TailRTC` (Pure C11 Host Engine) |
|---|---|---|
| Standard browser interop (Chrome / Safari / Firefox) | Yes | **Yes** (SDP BUNDLE, dual-stack IPv4/IPv6 ICE/STUN, DTLS 1.2 + `use_srtp`, SRTP/SRTCP, RTP/RTCP, SCTP/DCEP) |
| Hardware H.264 / HEVC video **send** (`VideoToolbox` / WMF) | Through C++ / Obj-C wrapper layers | **Direct zero-copy into pre-allocated 1024-slot C11 slab ring** |
| Weak-network repair & congestion control | Yes (NACK, RTX, PLI/FIR, TWCC/GCC, Pacer) | **Yes** (RFC 4585 NACK, RFC 4588 RTX, PLI/FIR, pure C11 TWCC/GCC Trendline BWE, token-bucket pacer) |
| System audio **send** (Opus) | Yes (`libopus`) | **Yes** (OS native `AudioToolbox` Opus + 64-slot priority audio ring bypassing video pacer + late renegotiation) |
| Reliable ordered DataChannel (`input` / clipboard) | Yes (`dcSCTP` + Abseil, C++20) | **Yes** (pure C11 SCTP-over-DTLS + RFC 8832 DCEP, up to 262 KiB fragmented messages, CRC-32C, SACK/fast-rtx/T3) |
| Tailscale-only transport enforcement | Application-level SDP filtering | **C engine enforced** (`100.64.0.0/10`, `::ffff:100.64.0.0/106`, `fd7a:115c:a1e0::/48`) |
| Video/audio **receive**, SW codecs (VP8/VP9/AV1), NetEq, AEC3 | Yes (multi-MB) | **No** (a remote desktop host does not decode remote video or cancel mic echo) |
| Multi-party SFU/MCU, Simulcast/SVC, TURN relay | Yes | **No** (point-to-point over Tailscale / LAN) |
| Native footprint | **~12 MB** (stock `WebRTC.framework`) | **~325 KB** minimal Mbed TLS 3.6.4 + ~176 KB `CTailRTC`/`libsrtp`; **448 KiB (459 KB)** total signed macOS `.dmg` |

## Architecture & Module Map

```text
tailrtc/
├── include/tailrtc.h        # Minimal portable C11 ABI (macOS Swift & Windows C++)
├── src/
│   ├── tailrtc.c            # Dual-stack UDP I/O thread, packet demux, pacing, NACK/RTX, renegotiation
│   ├── sdp.c                # Multi-m-section BUNDLE SDP offer parser & answer generator (RFC 8843)
│   ├── ice_stun.c           # Host ICE & STUN Binding (RFC 5389 IPv4/IPv6 XOR-MAPPED-ADDRESS, HMAC)
│   ├── dtls.c               # Mbed TLS 3.6.x DTLS 1.2 + RFC 5764 use_srtp exporter + WANT_WRITE buffer
│   ├── srtp_wrap.c          # Vendored libsrtp 2.8.0 wrapper (AES-GCM / AES-CM + HMAC-SHA1 via Mbed TLS)
│   ├── rtp_rtcp.c           # RFC 6184 H.264, RFC 7798 HEVC, RFC 4588 RTX, RFC 8285 playout-delay/TWCC, RTCP SR/NACK/PLI
│   ├── bwe.c                # Pure C11 TWCC feedback parser + Trendline GCC bandwidth estimator
│   ├── sctp.c               # Pure C11 SCTP-over-DTLS (RFC 4960/9260) + DCEP (RFC 8832)
│   └── slab.c               # Pre-allocated 4-byte-aligned 1024-slot lock-free SPSC TX slab ring
└── tests/                   # 7 standalone C11 unit & adversarial tests (ASan + UBSan + Release)
```

## Release Benchmark vs. `WebRTC M158`

Measured on Apple M3 Pro (`swift test -c release --filter MediaTransportTests`), driving both `M158` and `TailRTC` against the same black-box `libwebrtc` M158 receiver behind a seeded local UDP network-impairment proxy:

| Scenario | `WebRTC M158` | `TailRTC` (Pure C11) |
|---|---:|---:|
| Full 7-test suite wall time / CPU | 25.03 s (3.37u / 2.27s) | **20.76 s** (2.78u / 1.91s, **-17%**) |
| `[1]` H.264 720p30 Clean LAN (p50 / p95) | 15.1 / 23.6 ms (29.9 fps) | 18.4 / 34.9 ms (29.8 fps) |
| `[2]` HEVC 720p30 Clean LAN (p50 / p95) | 14.9 / **118.0 ms** (29.9 fps) | 16.8 / **25.6 ms** (30.4 fps, **4.6x lower p95**) |
| `[3]` 79.8 KiB DataChannel ordered delivery | 27.0 ms (`dcSCTP`) | **24.9 ms** (pure C11 SCTP) |
| `[4]` Late audio renegotiation (Opus 440/660 Hz) | Exact Goertzel match | **Exact Goertzel match** (native `AudioToolbox`) |
| `[5]` 3% loss + 80 ms RTT + keyframe burst | 59 frames decoded, 101 RTX, 0 PLI | **62 frames decoded, 74 RTX (-27%), 0 PLI** |
| `[6]` 20 -> 2 -> 10 Mbps step (distinct fps / queue drops) | 23.4 / 17.3 / 30.3 fps, 148 drops | **30.0 / 24.5 / 29.9 fps (+42% under congestion), 82 drops (-45%)** |
| `[7]` Sequential (3x) + Concurrent (2x) lifecycle | Pass | **Pass** |

## Building & Testing

Requires CMake 3.16+. Either build the minimal macOS 13.0 Mbed TLS 3.6.4 subset automatically (`./tailrtc/scripts/build_mbedtls_min.sh`) or fall back to Homebrew (`brew install mbedtls@3`):

```bash
# Debug + ASan + UBSan (-Wall -Wextra -Werror)
cmake -S tailrtc -B /tmp/tailrtc-dbg -DCMAKE_BUILD_TYPE=Debug -DTAILRTC_ENABLE_SANITIZERS=ON
cmake --build /tmp/tailrtc-dbg -j
for t in test_sdp test_stun test_rtp_packetizer test_dtls_srtp test_bwe test_sctp test_session; do
  UBSAN_OPTIONS=halt_on_error=1 "/tmp/tailrtc-dbg/$t"
done

# Release (-DNDEBUG -Wall -Wextra -Werror)
cmake -S tailrtc -B /tmp/tailrtc-rel -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/tailrtc-rel -j
for t in test_sdp test_stun test_rtp_packetizer test_dtls_srtp test_bwe test_sctp test_session; do
  "/tmp/tailrtc-rel/$t"
done
```
