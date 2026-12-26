#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace tv {

bool stylusSupported();

struct PenFrame {
    uint8_t phase = 0;
    bool barrel = false;
    bool eraser = false;
    bool hasHoverTilt = false;
    bool hasRoll = false;
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t pressure = 0;
    int16_t tiltX = 0;
    int16_t tiltY = 0;
    uint16_t azimuth = 0;
    uint16_t roll = 0;
    uint32_t seq = 0;
};

bool decodePenFrame(const uint8_t* data, size_t len, PenFrame& out);

class Stylus {
public:
    using PenSink = void (*)(void* ctx, const POINTER_TYPE_INFO& info);

    struct ApiHooks {
        void* ctx = nullptr;
        HANDLE (*create)(void* ctx, POINTER_INPUT_TYPE type, ULONG maxCount, ULONG mode) = nullptr;
        BOOL (*inject)(void* ctx, HANDLE device, const POINTER_TYPE_INFO* info, UINT32 count) = nullptr;
        void (*destroy)(void* ctx, HANDLE device) = nullptr;
        DWORD (*lastError)(void* ctx) = nullptr;
        bool (*syncDesktop)(void* ctx) = nullptr;
    };

    explicit Stylus(PenSink sink = nullptr, void* sinkCtx = nullptr, DWORD inactivityTimeoutMs = 1500)
        : sink_(sink),
          sinkCtx_(sinkCtx),
          inactivityTimeoutNs_(static_cast<uint64_t>(inactivityTimeoutMs) * 1000000ULL) {}
    ~Stylus();

    Stylus(const Stylus&) = delete;
    Stylus& operator=(const Stylus&) = delete;

    void setPenSink(PenSink sink, void* sinkCtx = nullptr);
    void setApiHooks(const ApiHooks* hooks);
    void setInactivityTimeoutMs(DWORD timeoutMs);

    void notifyDesktopChanged();
    void handle(const uint8_t* data, size_t len, const RECT& bounds);
    void leaveProximity();
    void release();

    bool inRangeForTest() const;
    bool inContactForTest() const;

private:
    static VOID CALLBACK onTimerCallback(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer);

    HANDLE createDeviceLocked();
    bool emitLocked(const POINTER_TYPE_INFO& info);
    void destroyDeviceLocked();
    void leaveProximityLocked();
    void releaseLocked();
    void armTimerLocked();
    void disarmTimerLocked();

    mutable std::mutex mu_;
    PenSink sink_ = nullptr;
    void* sinkCtx_ = nullptr;
    ApiHooks hooks_{};
    bool hasHooks_ = false;
    HANDLE device_ = nullptr;
    std::wstring deviceDesktop_;
    PTP_TIMER timer_ = nullptr;
    uint64_t inactivityTimeoutNs_ = 1500ULL * 1000000ULL;
    uint64_t lastActivityNs_ = 0;
    bool timerArmed_ = false;
    bool closing_ = false;
    POINT lastPt_{};
    uint32_t lastSeq_ = 0;
    bool hasSeq_ = false;
    bool inRange_ = false;
    bool inContact_ = false;
    bool currentEraser_ = false;
};

} // namespace tv
