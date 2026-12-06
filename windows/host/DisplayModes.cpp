#include "DisplayModes.h"
#include "VirtualDisplay.h"
#include <algorithm>
#include <set>
#include <stdexcept>

namespace tv::modes {
namespace {
constexpr auto records = L"Software\\TailRemote\\TemporaryDisplayModes";
struct Mode {
    DWORD width, height, hz, bits, orientation, flags;
    bool operator==(const Mode&) const = default;
};
struct Record { Mode original, applied; };
Mode signature(const DEVMODEW& m) {
    return {m.dmPelsWidth,m.dmPelsHeight,m.dmDisplayFrequency,m.dmBitsPerPel,m.dmDisplayOrientation,m.dmDisplayFlags};
}
DEVMODEW current(const Display& d) {
    DEVMODEW m{};
    m.dmSize = sizeof(m);
    if (!EnumDisplaySettingsExW(d.name.c_str(), ENUM_CURRENT_SETTINGS, &m, 0))
        throw std::runtime_error("Display is no longer available");
    return m;
}
std::wstring identity(const Display& d) {
    DISPLAY_DEVICEW monitor{};
    monitor.cb = sizeof(monitor);
    if (!EnumDisplayDevicesW(d.name.c_str(),0,&monitor,EDD_GET_DEVICE_INTERFACE_NAME)) return {};
    return monitor.DeviceID;
}
bool read(const std::wstring& id, Record& rec) {
    DWORD size=sizeof(rec);
    return !id.empty() && RegGetValueW(HKEY_CURRENT_USER,records,id.c_str(),RRF_RT_REG_BINARY,nullptr,&rec,&size)==ERROR_SUCCESS && size==sizeof(rec);
}
void save(const std::wstring& id,const Record& rec) {
    if (RegSetKeyValueW(HKEY_CURRENT_USER,records,id.c_str(),REG_BINARY,&rec,sizeof(rec))!=ERROR_SUCCESS)
        throw std::runtime_error("Could not save original display mode");
}
void forget(const std::wstring& id) {
    RegDeleteKeyValueW(HKEY_CURRENT_USER,records,id.c_str());
}
template<class F> void enumerate(const Display& d,F visit) {
    DEVMODEW m{};
    m.dmSize=sizeof(m);
    for (DWORD i=0; EnumDisplaySettingsExW(d.name.c_str(),i,&m,0); ++i) visit(m);
}
bool compatible(const DEVMODEW& m,const DEVMODEW& active) {
    return m.dmBitsPerPel==active.dmBitsPerPel && m.dmDisplayOrientation==active.dmDisplayOrientation &&
           m.dmDisplayFlags==active.dmDisplayFlags && (m.dmDisplayFrequency==active.dmDisplayFrequency ||
           m.dmDisplayFrequency>=std::min<DWORD>(active.dmDisplayFrequency>1 ? active.dmDisplayFrequency : 60,60));
}
bool apply(const Display& d,DEVMODEW mode) {
    // Change only the mode, preserving the monitor's place in the extended desktop.
    mode.dmFields=DM_PELSWIDTH|DM_PELSHEIGHT|DM_DISPLAYFREQUENCY|DM_BITSPERPEL|DM_DISPLAYFLAGS;
    return ChangeDisplaySettingsExW(d.name.c_str(),&mode,nullptr,CDS_TEST,nullptr)==DISP_CHANGE_SUCCESSFUL &&
        ChangeDisplaySettingsExW(d.name.c_str(),&mode,nullptr,0,nullptr)==DISP_CHANGE_SUCCESSFUL;
}
}
void writeRow(MutJsonVal out, const Display& d) {
    const int w=d.bounds.right-d.bounds.left,h=d.bounds.bottom-d.bounds.top;
    const bool isVirt = vdd::isVirtualOutput(d.name);
    Record rec{};
    const bool saved = !isVirt && read(identity(d),rec) && signature(current(d))==rec.applied;
    out.set("id", d.id)
       .set("name", isVirt ? std::string("Virtual Display") : d.id)
       .set("width", MulDiv(w, 96, d.dpi))
       .set("height", MulDiv(h, 96, d.dpi))
       .set("pixelWidth", w)
       .set("pixelHeight", h)
       .set("refreshRate", d.refreshRate)
       .set("primary", d.primary)
       .set("isVirtual", isVirt)
       .set("canRestore", saved)
       .set("gpu", d.gpu)
       .set("hdr", d.hdr);
}
void writeChoices(MutJsonVal outArr, const Display& d) {
    const auto active=current(d);
    std::set<std::pair<int,int>,std::greater<>> sizes;
    enumerate(d,[&](auto& m){if(compatible(m,active)) sizes.emplace(m.dmPelsWidth,m.dmPelsHeight);});
    for(auto [w,h]:sizes) outArr.pushObj().set("width", w).set("height", h);
}
bool change(const Display& d,int w,int h) {
    auto active=current(d);
    auto before=signature(active);
    if(before.width==DWORD(w) && before.height==DWORD(h)) return true;
    DEVMODEW target{};
    enumerate(d,[&](auto& m){
        int preferred = active.dmDisplayFrequency>1 ? int(active.dmDisplayFrequency) : 60;
        if(m.dmPelsWidth==DWORD(w) && m.dmPelsHeight==DWORD(h) && compatible(m,active) &&
           (!target.dmSize || std::abs(int(m.dmDisplayFrequency)-preferred)<std::abs(int(target.dmDisplayFrequency)-preferred))) target=m;
    });
    if(!target.dmSize) return false;
    auto id=identity(d);
    if(id.empty()) throw std::runtime_error("Could not identify physical monitor");
    Record previous{};
    bool owned=read(id,previous) && previous.applied==before;
    Record next{owned ? previous.original : before,signature(target)};
    save(id,next);
    if(!apply(d,target)) {
        if(owned) save(id,previous); else forget(id);
        return false;
    }
    if(next.original==next.applied) forget(id);
    return true;
}
bool restore(const Display& d) {
    auto id=identity(d);
    Record rec{};
    if(!read(id,rec)) return true;
    if(signature(current(d))!=rec.applied) {forget(id);return true;}
    DEVMODEW target{};
    enumerate(d,[&](auto& m){if(signature(m)==rec.original) target=m;});
    if(!target.dmSize || !apply(d,target)) return false;
    forget(id);
    return true;
}
}
