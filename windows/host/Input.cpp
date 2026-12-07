#include "Input.h"
#include "DesktopSync.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include "Json.h"

namespace tv {
namespace {
void syncDesktop(bool force = false) {
    thread_local auto lastSync = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (!force && lastSync.time_since_epoch().count() != 0 &&
        now - lastSync < std::chrono::milliseconds(500)) {
        return;
    }
    lastSync = now;
    syncThreadInputDesktop();
}
void sendInputs(UINT count, INPUT* events) {
    if (SendInput(count, events, sizeof(INPUT)) == 0) {
        syncDesktop(true);
        SendInput(count, events, sizeof(INPUT));
    }
}
void mouse(DWORD flags, LONG x = 0, LONG y = 0, DWORD wheel = 0) {
    INPUT e{};
    e.type = INPUT_MOUSE;
    e.mi = {x, y, wheel, flags, 0, 0};
    sendInputs(1, &e);
}
void key(WORD vk, bool up) {
    INPUT e{};
    e.type = INPUT_KEYBOARD;
    e.ki.wVk = vk;
    auto scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    e.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (scan >> 8 ? KEYEVENTF_EXTENDEDKEY : 0);
    sendInputs(1, &e);
}
WORD virtualKey(std::string_view code) {
    if (code.size() == 4 && code.starts_with("Key") && code[3] >= 'A' && code[3] <= 'Z') return WORD(code[3]);
    if (code.size() == 6 && code.starts_with("Digit") && code[5] >= '0' && code[5] <= '9') return WORD(code[5]);
    if (code.size() == 7 && code.starts_with("Numpad") && code[6] >= '0' && code[6] <= '9') return WORD(VK_NUMPAD0 + (code[6] - '0'));
    if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F') {
        int n = 0;
        bool ok = true;
        for (size_t i = 1; i < code.size(); ++i) {
            if (code[i] < '0' || code[i] > '9') { ok = false; break; }
            n = n * 10 + (code[i] - '0');
        }
        if (ok && n >= 1 && n <= 24) return WORD(VK_F1 + n - 1);
    }
    struct KeyEntry { std::string_view name; WORD vk; };
    static constexpr KeyEntry keys[] = {
        {"Enter",VK_RETURN},{"NumpadEnter",VK_RETURN},{"Space",VK_SPACE},{"Tab",VK_TAB},{"Escape",VK_ESCAPE},{"Backspace",VK_BACK},
        {"Delete",VK_DELETE},{"Insert",VK_INSERT},{"Home",VK_HOME},{"End",VK_END},{"PageUp",VK_PRIOR},{"PageDown",VK_NEXT},
        {"ArrowLeft",VK_LEFT},{"ArrowRight",VK_RIGHT},{"ArrowUp",VK_UP},{"ArrowDown",VK_DOWN},{"CapsLock",VK_CAPITAL},{"NumLock",VK_NUMLOCK},
        {"ShiftLeft",VK_LSHIFT},{"ShiftRight",VK_RSHIFT},{"ControlLeft",VK_LCONTROL},{"ControlRight",VK_RCONTROL},
        {"AltLeft",VK_LMENU},{"AltRight",VK_RMENU},{"MetaLeft",VK_LWIN},{"MetaRight",VK_RWIN},
        {"Comma",VK_OEM_COMMA},{"Period",VK_OEM_PERIOD},{"Slash",VK_OEM_2},{"Semicolon",VK_OEM_1},
        {"Quote",VK_OEM_7},{"BracketLeft",VK_OEM_4},{"BracketRight",VK_OEM_6},{"Backslash",VK_OEM_5},
        {"Minus",VK_OEM_MINUS},{"Equal",VK_OEM_PLUS},{"Backquote",VK_OEM_3},
        {"NumpadAdd",VK_ADD},{"NumpadSubtract",VK_SUBTRACT},{"NumpadMultiply",VK_MULTIPLY},
        {"NumpadDivide",VK_DIVIDE},{"NumpadDecimal",VK_DECIMAL}};
    for (const auto& entry : keys) {
        if (entry.name == code) return entry.vk;
    }
    return 0;
}
constexpr DWORD downFlags[] = {MOUSEEVENTF_LEFTDOWN,MOUSEEVENTF_MIDDLEDOWN,MOUSEEVENTF_RIGHTDOWN};
constexpr DWORD upFlags[] = {MOUSEEVENTF_LEFTUP,MOUSEEVENTF_MIDDLEUP,MOUSEEVENTF_RIGHTUP};
uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}
uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}
float readLEFloat(const uint8_t* p) {
    const uint32_t bits = readLE32(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}
LONG normCoord(double norm, LONG lo, LONG hi, int origin, int extent) {
    const double pixel = lo + std::clamp(norm, 0., 1.) * (hi - lo - 1);
    return LONG(std::clamp((pixel - GetSystemMetrics(origin)) * 65535. / std::max(1, GetSystemMetrics(extent) - 1), 0., 65535.));
}
}
void Input::receiveBinary(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    const uint8_t tag = data[0];
    std::lock_guard lock(mutex_);
    syncDesktop();
    switch (tag) {
    case 0x01: { // mousemove: type(u8=1), mods(u8), x(u16), y(u16), seq(u32)
        if (len != 10) return;
        const uint16_t xRaw = readLE16(data + 2);
        const uint16_t yRaw = readLE16(data + 4);
        const uint32_t seq = readLE32(data + 6);
        if (seq != 0) {
            if (hasPointerSeq_ && static_cast<int32_t>(seq - lastPointerSeq_) <= 0) return;
            lastPointerSeq_ = seq;
            hasPointerSeq_ = true;
        }
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            normCoord(static_cast<double>(xRaw) / 65535.0, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            normCoord(static_cast<double>(yRaw) / 65535.0, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        break;
    }
    case 0x02:   // mousedown: type(u8=2), mods(u8), button(u8), x(u16), y(u16), seq(u32)
    case 0x03: { // mouseup:   type(u8=3), mods(u8), button(u8), x(u16), y(u16), seq(u32)
        if (len != 11) return;
        const uint8_t button = data[2];
        if (button > 2) return;
        const uint16_t xRaw = readLE16(data + 3);
        const uint16_t yRaw = readLE16(data + 5);
        const uint32_t seq = readLE32(data + 7);
        if (seq != 0) {
            if (!hasPointerSeq_ || static_cast<int32_t>(seq - lastPointerSeq_) > 0) {
                lastPointerSeq_ = seq;
                hasPointerSeq_ = true;
            }
        }
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            normCoord(static_cast<double>(xRaw) / 65535.0, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            normCoord(static_cast<double>(yRaw) / 65535.0, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        const uint8_t mask = static_cast<uint8_t>(1u << button);
        if (tag == 0x02 && !(buttons_ & mask)) { buttons_ |= mask; mouse(downFlags[button]); }
        if (tag == 0x03 && (buttons_ & mask)) { buttons_ &= static_cast<uint8_t>(~mask); mouse(upFlags[button]); }
        break;
    }
    case 0x04: { // wheel: type(u8=4), mods(u8), flags(u8: bit0=pixel, bit1=hasCoords), x(u16), y(u16), dx(f32), dy(f32)
        if (len != 15) return;
        const uint8_t flags = data[2];
        const uint16_t xRaw = readLE16(data + 3);
        const uint16_t yRaw = readLE16(data + 5);
        const float dxRaw = readLEFloat(data + 7);
        const float dyRaw = readLEFloat(data + 11);
        if (!std::isfinite(dxRaw) || !std::isfinite(dyRaw)) return;
        if (flags & 0x02u) {
            mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                normCoord(static_cast<double>(xRaw) / 65535.0, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
                normCoord(static_cast<double>(yRaw) / 65535.0, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        }
        const auto dy = LONG(std::clamp(-static_cast<double>(dyRaw), -2000., 2000.));
        const auto dx = LONG(std::clamp(static_cast<double>(dxRaw), -2000., 2000.));
        if (dy) mouse(MOUSEEVENTF_WHEEL, 0, 0, dy);
        if (dx) mouse(MOUSEEVENTF_HWHEEL, 0, 0, dx);
        break;
    }
    case 0x05:   // keydown: type(u8=5), mods(u8), repeat(u8), codeLen(u8), utf8(code)
    case 0x06: { // keyup:   type(u8=6), mods(u8), repeat(u8), codeLen(u8), utf8(code)
        if (len < 4) return;
        const uint8_t codeLen = data[3];
        if (codeLen == 0 || len != static_cast<size_t>(4u + codeLen)) return;
        std::string_view code(reinterpret_cast<const char*>(data + 4), codeLen);
        const WORD vk = virtualKey(code);
        if (!vk || vk >= 256) return;
        const uint64_t bit = 1ULL << (vk & 63u);
        uint64_t& word = keys_[vk >> 6u];
        if (tag == 0x05) { key(vk, false); word |= bit; }
        if (tag == 0x06 && (word & bit)) { word &= ~bit; key(vk, true); }
        break;
    }
    default:
        break;
    }
}
void Input::receive(std::string_view message) {
    if (message.size() > 8192) return;
    auto doc = JsonDoc::parse(message);
    auto e = doc.root();
    if (!e.isObject()) return;
    std::lock_guard lock(mutex_);
    syncDesktop();
    auto type = e.str("type");
    auto action = e.str("action");
    if (type == "key") {
        WORD vk = virtualKey(e.str("code"));
        if (!vk || vk >= 256) return;
        const uint64_t bit = 1ULL << (vk & 63u);
        uint64_t& word = keys_[vk >> 6u];
        if (action == "down") { key(vk, false); word |= bit; }
        if (action == "up" && (word & bit)) { word &= ~bit; key(vk, true); }
    } else if (type == "text") {
        auto text = e.str("text");
        int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0);
        std::wstring chars(size, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), chars.data(), size);
        for (auto c : chars) {
            INPUT pair[2]{};
            for (auto& event : pair) { event.type = INPUT_KEYBOARD; event.ki.wScan = c; event.ki.dwFlags = KEYEVENTF_UNICODE; }
            pair[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            sendInputs(2, pair);
        }
    } else if (type == "pointer" || type == "wheel") {
        auto xv = e["x"], yv = e["y"];
        if (!xv.isNum() || !yv.isNum()) return;
        if (type == "pointer") {
            const int64_t rawSeq = e.i64("seq", 0);
            const uint32_t seq = rawSeq > 0 ? static_cast<uint32_t>(rawSeq) : 0;
            if (seq != 0) {
                if (action == "move" && hasPointerSeq_ && static_cast<int32_t>(seq - lastPointerSeq_) <= 0) return;
                if (!hasPointerSeq_ || static_cast<int32_t>(seq - lastPointerSeq_) > 0) {
                    lastPointerSeq_ = seq;
                    hasPointerSeq_ = true;
                }
            }
        }
        auto coord = [&](JsonVal v, LONG lo, LONG hi, int origin, int extent) {
            const double pixel = lo + std::clamp(v.num(), 0., 1.) * (hi - lo - 1);
            return LONG(std::clamp((pixel - GetSystemMetrics(origin)) * 65535. / std::max(1, GetSystemMetrics(extent)-1), 0., 65535.));
        };
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            coord(xv, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            coord(yv, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        if (type == "wheel") {
            auto dy = LONG(std::clamp(-e.num("dy", 0.), -2000., 2000.));
            auto dx = LONG(std::clamp(e.num("dx", 0.), -2000., 2000.));
            if (dy) mouse(MOUSEEVENTF_WHEEL, 0, 0, dy);
            if (dx) mouse(MOUSEEVENTF_HWHEEL, 0, 0, dx);
        } else {
            int64_t button = e.i64("button", 0);
            if (button < 0 || button > 2) return;
            unsigned btn = static_cast<unsigned>(button);
            const uint8_t mask = static_cast<uint8_t>(1u << btn);
            if (action == "down" && !(buttons_ & mask)) { buttons_ |= mask; mouse(downFlags[btn]); }
            if (action == "up" && (buttons_ & mask)) { buttons_ &= static_cast<uint8_t>(~mask); mouse(upFlags[btn]); }
        }
    }
}
void Input::release() {
    std::lock_guard lock(mutex_);
    for (unsigned w = 0; w < 4; ++w) {
        uint64_t bits = keys_[w];
        keys_[w] = 0;
        for (unsigned b = 0; bits; ++b, bits >>= 1u) {
            if (bits & 1ULL) key(static_cast<WORD>(w * 64u + b), true);
        }
    }
    for (unsigned btn = 0; btn < 3; ++btn) {
        if (buttons_ & (1u << btn)) mouse(upFlags[btn]);
    }
    buttons_ = 0;
}
}
