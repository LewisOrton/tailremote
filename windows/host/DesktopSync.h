#pragma once
#include <windows.h>
#include <string>

namespace tv {

inline std::wstring desktopObjectName(HDESK desk) {
    if (!desk) return {};
    DWORD needed = 0;
    GetUserObjectInformationW(desk, UOI_NAME, nullptr, 0, &needed);
    if (!needed) return {};
    std::wstring name(needed / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desk, UOI_NAME, name.data(), needed, &needed)) return {};
    if (!name.empty() && name.back() == L'\0') name.pop_back();
    return name;
}

// Switches the current thread to the active input desktop and retains ownership of
// the assigned HDESK until the thread switches away or exits (CloseDesktop fails
// while a handle is still assigned to a thread).
inline bool syncThreadInputDesktop() {
    struct Holder {
        HDESK owned = nullptr;
        ~Holder() {
            if (owned) CloseDesktop(owned);
        }
    };

    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP);
    if (!input) return false;

    HDESK current = GetThreadDesktop(GetCurrentThreadId());
    if (desktopObjectName(input) == desktopObjectName(current)) {
        CloseDesktop(input);
        return false;
    }

    if (!SetThreadDesktop(input)) {
        CloseDesktop(input);
        return false;
    }

    thread_local Holder holder;
    if (holder.owned && holder.owned != input) {
        CloseDesktop(holder.owned);
    }
    holder.owned = input;
    return true;
}

} // namespace tv
