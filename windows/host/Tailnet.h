#pragma once
#include "Json.h"
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
namespace tv {
struct TailnetTransientError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
std::string tailscale(std::wstring args);
struct TailnetPeer {
    std::string id, name, dns, os, curAddr, relay, url, deviceType;
    bool active = false;
    bool viewing = false;
    std::optional<int> latencyMs;
    std::string networkPath;
    std::vector<std::string> ips;
    std::string activeNetworkPath() const;
};
struct Tailnet {
    std::string authority, ip, error;
    std::vector<std::string> selfIps;
    std::vector<std::string> certDomains;
    std::vector<TailnetPeer> peers;
};
Tailnet readTailnet();
std::vector<TailnetPeer> availableDesktops(
    const std::vector<TailnetPeer>& peers,
    std::function<void(const std::vector<TailnetPeer>&)> onPartial = nullptr);
bool reverseActive(const std::string& dns, bool switchDirection);
std::string deviceName();
std::string deviceType();
bool launchAtLogin();
void ensureDefaultLaunchAtLogin();
std::string languagePreference();
std::string resolvedLanguage();
std::string skippedUpdateVersion();
void saveSettings(JsonVal);
void configureServe(const Tailnet&);
std::filesystem::path executableDirectory();
}
