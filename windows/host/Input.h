#pragma once
#include "Desktop.h"
#include <cstdint>
#include <mutex>
#include <string_view>

namespace tv {
class Input {
public:
    explicit Input(RECT bounds) : bounds_(bounds) {}
    void setBounds(RECT bounds) { std::lock_guard lock(mutex_); bounds_ = bounds; }
    void receive(std::string_view message);
    void receiveBinary(const uint8_t* data, size_t len);
    void release();
private:
    RECT bounds_;
    std::mutex mutex_;
    uint64_t keys_[4]{};
    uint8_t buttons_ = 0;
    uint32_t lastPointerSeq_ = 0;
    bool hasPointerSeq_ = false;
};
}
