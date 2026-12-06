#pragma once
#include "I18n.h"
#include "Tailnet.h"
#include <windows.h>
#include <winhttp.h>
#include "Json.h"
#include <string>
#include <vector>
#include <optional>
#include <memory>
#include <stdexcept>

namespace panel {
struct Peer {
    std::wstring name, dns, url;
    std::optional<int> latencyMs;
    std::string networkPath;
    std::string deviceType = "laptop";
    bool viewing = false;
    bool operator==(const Peer &) const = default;
};
struct DirectAddress {
    std::wstring label, url, shareUrl;
};
struct Snapshot {
    std::wstring name, networkError, url;
    int displays = 0, connections = 0;
    bool reachable = false, login = false, remoteUnlock = false, writeFailed = false;
    bool hasVirtualDisplay = false, vddDriverInstalled = false;
    std::string virtualDisplayId;
    bool directEnabled = false;
    int directPort = 7444;
    std::wstring directError;
    std::vector<DirectAddress> directAddresses;
    std::string language = tv::i18n::detectSystemLanguage();
    std::string languagePreference = "system";
    std::string deviceType = tv::deviceType();
    std::string skippedUpdateVersion;
    std::string updateState = "idle";
    std::string updateCurrent, updateAvailable;
    double updateProgress = 0.0;
};
inline bool serviceInstalled() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm)
        return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    bool ok = false;
    if (svc) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        ok = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp),
                                  &needed) != FALSE;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return ok;
}
inline std::wstring wide(const std::string &str) {
    return tv::i18n::toWide(str);
}
using Internet = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
inline tv::JsonDoc request(HINTERNET connection, const wchar_t *path, std::string body = {}) {
    Internet req(WinHttpOpenRequest(connection, body.empty() ? L"GET" : L"POST", path, nullptr,
                                    WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0),
                 WinHttpCloseHandle);
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof redirects) ||
        !WinHttpSendRequest(req.get(), L"Origin: http://127.0.0.1:17581\r\nContent-Type: application/json\r\n",
                            -1, body.empty() ? nullptr : body.data(), DWORD(body.size()), DWORD(body.size()),
                            0) ||
        !WinHttpReceiveResponse(req.get(), nullptr))
        throw std::runtime_error("host unavailable");
    DWORD status = 0, size = sizeof status;
    if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status,
                             &size, nullptr) ||
        status != 200)
        throw std::runtime_error("host request failed");
    std::string response;
    char buffer[8192];
    DWORD count;
    do {
        if (!WinHttpReadData(req.get(), buffer, sizeof buffer, &count) ||
            response.size() + count > 2 * 1024 * 1024)
            throw std::runtime_error("invalid response");
        response.append(buffer, count);
    } while (count);
    auto doc = tv::JsonDoc::parse(response);
    if (!doc) throw std::runtime_error("invalid response");
    return doc;
}
inline Snapshot fetch(std::optional<bool> setting) {
    Snapshot s;
    s.writeFailed = setting.has_value();
    s.remoteUnlock = serviceInstalled();
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http)
            return s;
        WinHttpSetTimeouts(http.get(), 2000, 2000, 2000, 4000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn)
            return s;
        if (setting)
            try {
                auto body = tv::MutJsonDoc::object();
                body.root().set("launchAtLogin", *setting);
                request(conn.get(), L"/api/settings", body.dump());
                s.writeFailed = false;
            } catch (...) {
            }
        auto statusDoc = request(conn.get(), L"/api/status");
        auto status = statusDoc.root();
        s.language = tv::i18n::resolveLanguage(status.str("language", s.language));
        s.languagePreference = tv::i18n::normalizePreference(status.str("languagePreference", "system"));
        s.skippedUpdateVersion = status.str("skippedUpdateVersion");
        s.name = wide(status.str("name"));
        if (auto dt = status.str("deviceType"); !dt.empty()) s.deviceType = std::move(dt);
        s.url = wide(status.str("url"));
        s.networkError = wide(status.str("networkError"));
        auto displays = status["displays"];
        s.displays = int(displays.size());
        s.vddDriverInstalled = status.boolean("virtualDisplayDriverInstalled", false);
        displays.forEachArray([&](tv::JsonVal d) {
            if (!s.hasVirtualDisplay && d.isObject() && d.boolean("isVirtual", false)) {
                s.hasVirtualDisplay = true;
                s.virtualDisplayId = d.str("id", "virtual");
            }
        });
        s.connections = status.i32("connections", 0);
        s.login = status.boolean("launchAtLogin", false);
        s.remoteUnlock = status.boolean("remoteUnlock", s.remoteUnlock);
        if (auto d = status["direct"]; d.isObject()) {
            s.directEnabled = d.boolean("enabled", false);
            s.directPort = d.i32("port", 7444);
            s.directError = wide(d.str("error"));
            d["addresses"].forEachArray([&](tv::JsonVal a) {
                if (!a.isObject()) return;
                s.directAddresses.push_back({
                    wide(a.str("label")),
                    wide(a.str("url")),
                    wide(a.str("shareUrl")),
                });
            });
        }
        if (auto u = status["update"]; u.isObject()) {
            s.updateCurrent = u.str("current");
            s.updateState = u.str("state", "idle");
            s.updateAvailable = u.str("available");
            s.updateProgress = u.num("progress", 0.0);
        }
        s.reachable = true;
    } catch (...) {
    }
    return s;
}
inline bool postSettings(const std::string &payload) {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http)
            return false;
        WinHttpSetTimeouts(http.get(), 2000, 2000, 2000, 4000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn)
            return false;
        request(conn.get(), L"/api/settings", payload);
        return true;
    } catch (...) {
        return false;
    }
}
inline std::optional<std::wstring> createVirtualDisplay(int width = 1920, int height = 1080, bool hiDPI = false) {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http) return L"Host unavailable";
        WinHttpSetTimeouts(http.get(), 2000, 2000, 5000, 15000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn) return L"Host unavailable";
        auto body = tv::MutJsonDoc::object();
        body.root().set("width", width).set("height", height).set("hiDPI", hiDPI);
        request(conn.get(), L"/api/displays", body.dump());
        return std::nullopt;
    } catch (const std::exception &e) {
        return wide(e.what());
    }
}
inline std::optional<std::wstring> removeVirtualDisplay(const std::string &id = "virtual") {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http) return L"Host unavailable";
        WinHttpSetTimeouts(http.get(), 2000, 2000, 5000, 15000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn) return L"Host unavailable";
        std::wstring path = L"/api/displays/" + wide(id.empty() ? "virtual" : id);
        Internet req(WinHttpOpenRequest(conn.get(), L"DELETE", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0),
                     WinHttpCloseHandle);
        DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof redirects) ||
            !WinHttpSendRequest(req.get(), L"Origin: http://127.0.0.1:17581\r\n", -1, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.get(), nullptr))
            return L"Host unavailable";
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status,
                                 &size, nullptr) ||
            status != 200)
            return L"Could not remove virtual display";
        return std::nullopt;
    } catch (const std::exception &e) {
        return wide(e.what());
    }
}
inline std::optional<std::wstring> updateDirect(const std::string &payload) {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http)
            return L"Host unavailable";
        WinHttpSetTimeouts(http.get(), 2000, 2000, 2000, 4000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn)
            return L"Host unavailable";
        request(conn.get(), L"/api/direct", payload);
        return std::nullopt;
    } catch (const std::exception &e) {
        return wide(e.what());
    }
}
inline std::optional<tv::JsonDoc> fetchHostUpdateState() {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http) return std::nullopt;
        WinHttpSetTimeouts(http.get(), 1500, 1500, 1500, 3000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn) return std::nullopt;
        return request(conn.get(), L"/api/status");
    } catch (...) {
        return std::nullopt;
    }
}
inline std::optional<tv::JsonDoc> requestHostUpdateCheck(bool manual, bool &hostReachable) {
    hostReachable = false;
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http) return std::nullopt;
        WinHttpSetTimeouts(http.get(), 2000, 2000, 5000, 20000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn) return std::nullopt;
        auto body = tv::MutJsonDoc::object();
        body.root().set("manual", manual);
        auto doc = request(conn.get(), L"/api/update/check", body.dump());
        hostReachable = true;
        return doc;
    } catch (const std::exception &e) {
        if (std::string_view(e.what()) != "host unavailable") hostReachable = true;
        return std::nullopt;
    }
}
inline std::optional<tv::JsonDoc> startHostUpdateInstall(bool relaunchPanel, DWORD panelPid, bool &hostReachable) {
    hostReachable = false;
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http) return std::nullopt;
        WinHttpSetTimeouts(http.get(), 2000, 2000, 5000, 20000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn) return std::nullopt;
        auto body = tv::MutJsonDoc::object();
        body.root()
            .set("manual", true)
            .set("relaunchPanel", relaunchPanel)
            .set("panelPid", static_cast<uint64_t>(panelPid));
        auto doc = request(conn.get(), L"/api/update/install", body.dump());
        hostReachable = true;
        return doc;
    } catch (const std::exception &e) {
        if (std::string_view(e.what()) != "host unavailable") hostReachable = true;
        return std::nullopt;
    }
}
struct DiscoverResult {
    std::vector<Peer> peers;
    bool complete = true;
};
inline std::optional<DiscoverResult> discover(bool progressive = false, size_t seen = 0) {
    try {
        Internet http(WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0),
                      WinHttpCloseHandle);
        if (!http)
            return {};
        WinHttpSetTimeouts(http.get(), 2000, 2000, 2000, 30000);
        Internet conn(WinHttpConnect(http.get(), L"127.0.0.1", 17581, 0), WinHttpCloseHandle);
        if (!conn)
            return {};
        std::wstring path = progressive ? (L"/api/peers?progressive=1&seen=" + std::to_wstring(seen)) : L"/api/peers";
        Internet req(WinHttpOpenRequest(conn.get(), L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0),
                     WinHttpCloseHandle);
        DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof redirects) ||
            !WinHttpSendRequest(req.get(), L"Origin: http://127.0.0.1:17581\r\n", -1, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.get(), nullptr))
            return {};
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status,
                                 &size, nullptr) ||
            status != 200)
            return {};
        bool complete = true;
        wchar_t compBuf[16]{};
        DWORD compBytes = sizeof(compBuf);
        if (WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_CUSTOM, L"X-Discovery-Complete", compBuf, &compBytes, nullptr)) {
            complete = (std::wstring_view(compBuf) != L"0");
        }
        std::string response;
        char buffer[8192];
        DWORD count = 0;
        do {
            if (!WinHttpReadData(req.get(), buffer, sizeof buffer, &count) ||
                response.size() + count > 2 * 1024 * 1024)
                return {};
            response.append(buffer, count);
        } while (count);
        auto peersDoc = tv::JsonDoc::parse(response);
        if (!peersDoc)
            return {};
        DiscoverResult out;
        out.complete = complete;
        peersDoc.root().forEachArray([&](tv::JsonVal p) {
            auto dns = wide(p.str("dns"));
            if (dns.empty() ||
                dns.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") !=
                    dns.npos)
                return;
            std::optional<int> latencyMs;
            if (auto lat = p["latencyMs"]; lat.isInt()) latencyMs = lat.i32();
            auto urlStr = p.str("url");
            std::wstring url = urlStr.empty() ? (L"https://" + dns + L":7443") : wide(urlStr);
            std::string dtype = p.str("deviceType", "laptop") == "desktop" ? "desktop" : "laptop";
            bool viewing = p.boolean("viewing", false);
            out.peers.push_back({wide(p.str("name", p.str("dns"))), dns, std::move(url), latencyMs, p.str("networkPath"), std::move(dtype), viewing});
        });
        return out;
    } catch (...) {
        return {};
    }
}
} // namespace panel
