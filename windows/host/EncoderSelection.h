#pragma once

#include <algorithm>
#include <tuple>
#include <vector>

namespace tv {

struct EncoderMetrics {
    double latencyP95Ms = 0.0;
    double avgFrameMs = 0.0;
    double bufferedFramesP95 = 0.0;
    bool onCaptureGpu = true;
};

// Returns true when an encoder sustains real-time throughput at `fps` with at most
// 1 frame of MFT pipeline buffering (normal for async hardware MFTs).
inline bool isEncoderHealthy(const EncoderMetrics& m, int fps) {
    const double framePeriodMs = 1000.0 / std::max(1, fps);
    return m.avgFrameMs < framePeriodMs && m.bufferedFramesP95 <= 1.05;
}

// Only probe fallback (non-capture) GPUs when no capture-GPU hardware encoder is healthy,
// since cross-GPU encoding requires a synchronous CPU staging readback + PCIe upload per frame.
inline bool shouldProbeFallbackGpus(const std::vector<EncoderMetrics>& captureCandidates, int fps) {
    return std::none_of(captureCandidates.begin(), captureCandidates.end(),
                        [fps](const EncoderMetrics& m) { return m.onCaptureGpu && isEncoderHealthy(m, fps); });
}

// Strict weak ordering key (lower is better):
//   Tier 0: healthy capture-GPU encoder (zero-copy GPU-to-GPU)
//   Tier 1: healthy cross-GPU encoder (only chosen if capture GPU has no healthy encoder)
//   Tier 2: degraded capture-GPU encoder (avoids CPU readback if cross-GPU is also degraded)
//   Tier 3: degraded cross-GPU encoder
inline std::tuple<int, double, double> encoderRankKey(const EncoderMetrics& m, int fps) {
    const bool healthy = isEncoderHealthy(m, fps);
    int tier = 3;
    if (m.onCaptureGpu && healthy) tier = 0;
    else if (!m.onCaptureGpu && healthy) tier = 1;
    else if (m.onCaptureGpu) tier = 2;
    return {tier, m.latencyP95Ms, m.avgFrameMs};
}

inline bool encoderCandidateBetter(const EncoderMetrics& a, const EncoderMetrics& b, int fps) {
    return encoderRankKey(a, fps) < encoderRankKey(b, fps);
}

} // namespace tv
