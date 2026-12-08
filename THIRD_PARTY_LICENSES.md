# Third-Party Licenses

TailRemote is licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)** (see [LICENSE](LICENSE)).

TailRemote incorporates or links against the following third-party open-source components:

| Component | Platform | License | Source |
|---|---|---|---|
| **Mbed TLS** | macOS, Windows | Apache-2.0 OR GPL-2.0-or-later | https://github.com/Mbed-TLS/mbedtls |
| **Opus (`libopus`)** | Windows | BSD-3-Clause | https://github.com/xiph/opus |
| **QR Code generator (`qrcodegen`)** | Windows | MIT | https://github.com/nayuki/QR-Code-generator |

### Optional Runtime Downloads (Not Bundled)

- **Virtual Display Driver** (Windows, MIT, https://github.com/VirtualDrivers/Virtual-Display-Driver): optionally downloaded and installed on demand when the user enables virtual displays.

### Test & Benchmark Dependencies (Not Bundled in Releases)

- **WebRTC (`stasel/WebRTC` & `RTCAudioDeviceSupport`)** (macOS tests only, BSD-3-Clause, https://github.com/stasel/WebRTC): used solely by `MediaTransportTests` as a reference receiver (see [macos/Sources/RTCAudioDeviceSupport/LICENSE](macos/Sources/RTCAudioDeviceSupport/LICENSE)).
