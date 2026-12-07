#include "Cli.h"
#include "Service.h"
#include "DirectNetwork.h"
#include "Tailnet.h"
#include "WinFs.h"
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include "Json.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <optional>
#include <thread>

namespace tv {
namespace {

struct Internet {
    HINTERNET h = nullptr;
    ~Internet() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void attachParentConsoleIfNeeded() {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    auto isRedirected = [](HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE) return false;
        DWORD t = GetFileType(h);
        return t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK;
    };
    const bool outRedir = isRedirected(out);
    const bool errRedir = isRedirected(err);
    if (outRedir && errRedir) return;
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        if (!outRedir) freopen_s(&f, "CONOUT$", "w", stdout);
        if (!errRedir) freopen_s(&f, "CONOUT$", "w", stderr);
    }
}

void printJson(const MutJsonDoc& doc) {
    auto s = doc.dump(true, true);
    std::fprintf(stdout, "%s\n", s.c_str());
    std::fflush(stdout);
}
void printJson(const JsonDoc& doc) {
    auto s = doc.dump(true, true);
    std::fprintf(stdout, "%s\n", s.c_str());
    std::fflush(stdout);
}

int fail(const std::string& msg, bool asJson) {
    if (asJson) {
        auto doc = MutJsonDoc::object();
        doc.root().set("error", msg);
        printJson(doc);
    } else {
        std::fprintf(stderr, "Error: %s\n", msg.c_str());
        std::fflush(stderr);
    }
    return 1;
}

struct HttpResult {
    DWORD status = 0;
    DWORD winHttpError = 0;
    std::string body;
};

bool isHostNotRunningError(DWORD err) {
    return err == ERROR_WINHTTP_CANNOT_CONNECT;
}

HttpResult localApi(const wchar_t* method, const wchar_t* path, const std::string& body = {}, int receiveTimeoutMs = 3000) {
    HttpResult res;
    Internet http{WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    if (!http) { res.winHttpError = GetLastError(); return res; }
    WinHttpSetTimeouts(http, 1500, 1500, 2000, receiveTimeoutMs);
    Internet conn{WinHttpConnect(http, L"127.0.0.1", 17581, 0)};
    if (!conn) { res.winHttpError = GetLastError(); return res; }
    Internet req{WinHttpOpenRequest(conn, method, path, nullptr, WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES, 0)};
    if (!req) { res.winHttpError = GetLastError(); return res; }
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));
    const wchar_t* headers = body.empty()
        ? L"Origin: http://127.0.0.1:17581\r\n"
        : L"Origin: http://127.0.0.1:17581\r\nContent-Type: application/json\r\n";
    if (!WinHttpSendRequest(req, headers, -1,
                            body.empty() ? nullptr : const_cast<char*>(body.data()),
                            DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        res.winHttpError = GetLastError();
        return res;
    }
    DWORD sz = sizeof(res.status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &res.status, &sz, nullptr);
    char buf[4096];
    DWORD n = 0;
    while (WinHttpReadData(req, buf, sizeof(buf), &n) && n) {
        res.body.append(buf, n);
        if (res.body.size() > 1024 * 1024) break;
    }
    return res;
}

std::optional<JsonDoc> fetchStatus() {
    auto res = localApi(L"GET", L"/api/status");
    if (res.status != 200) return std::nullopt;
    auto parsed = JsonDoc::parse(res.body);
    if (!parsed.isObject()) return std::nullopt;
    return parsed;
}

int emitStatus(const JsonDoc& statusDoc, bool asJson) {
    auto status = statusDoc.root();
    std::string url = status.str("url");
    std::string netErr = status.str("networkError");
    auto displays = status["displays"];
    auto directObj = status["direct"];
    const bool directEnabled = directObj.boolean("enabled", false);
    const std::string directErr = directObj.str("error");
    const bool directListening = directObj.boolean("listening", directEnabled && directErr.empty());
    const bool directReady = directEnabled && directListening && directErr.empty();

    std::vector<std::string> actions;
    if (url.empty() && !directReady) {
        if (directEnabled && !directErr.empty()) {
            actions.push_back(directErr);
        } else {
            actions.push_back(netErr.empty() ? "Connect Tailscale and enable HTTPS on your tailnet." : netErr);
        }
    }
    if (!displays.isArray() || displays.size() == 0) {
        actions.push_back("No active display detected. Connect or enable a display to share this PC.");
    }
    const bool ready = actions.empty();
    std::vector<std::string> hints;
    {
        std::vector<std::string> relayedRegions;
        bool anyRelayed = false;
        status["sessions"].forEachArray([&](JsonVal sess) {
            const std::string path = sess.str("networkPath");
            if (path.rfind("relay:", 0) == 0) {
                anyRelayed = true;
                std::string region = path.substr(6);
                if (!region.empty() &&
                    std::find(relayedRegions.begin(), relayedRegions.end(), region) == relayedRegions.end()) {
                    relayedRegions.push_back(std::move(region));
                }
            }
        });
        if (anyRelayed) {
            std::string derp = "DERP";
            if (!relayedRegions.empty()) {
                derp += " (";
                for (size_t i = 0; i < relayedRegions.size(); ++i) {
                    if (i > 0) derp += ", ";
                    derp += relayedRegions[i];
                }
                derp += ")";
            }
            hints.push_back("Active session is relayed via " + derp +
                            ". Run `tailscale netcheck` and check proxy bypass (Tailscale app, 100.64.0.0/10, fd7a:115c:a1e0::/48), IPv6, or router UPnP/NAT-PMP.");
        }
    }

    if (asJson) {
        MutJsonDoc enriched(statusDoc.mutCopyRaw());
        auto root = enriched.root();
        if (!netErr.empty()) {
            root.set("tailscaleError", netErr);
        }
        if (directReady) {
            root.erase("networkError");
        }
        root.set("running", true).set("ready", ready);
        auto arr = root.addArr("actionRequired");
        for (const auto& a : actions) arr.push(a);
        if (!hints.empty()) {
            auto h = root.addArr("hints");
            for (const auto& item : hints) h.push(item);
        }
        if (!actions.empty() || !hints.empty()) {
            root.set("helpUrl", "https://tailremote.com/SKILL.md");
        }
        printJson(enriched);
        return 0;
    }

    std::fprintf(stdout, "Device:   %s\n", status.str("name", "This PC").c_str());
    std::fprintf(stdout, "Status:   %s\n", ready ? "Ready" : "Action required");
    std::fprintf(stdout, "URL:      %s\n", url.empty() ? "(unavailable)" : url.c_str());
    if (directEnabled) {
        auto d = status["direct"];
        std::fprintf(stdout, "Direct:   enabled (port %d)\n", d.i32("port", int(DirectConfig::kDefaultPort)));
        d["urls"].forEachArray([](JsonVal u) {
            if (u.isString()) std::fprintf(stdout, "          %s\n", u.str().c_str());
        });
    }
    std::fprintf(stdout, "Displays: %zu\n", displays.size());
    std::fprintf(stdout, "Sessions: %d\n", status.i32("connections", 0));
    if (!actions.empty()) {
        std::fputs("\nAction required:\n", stdout);
        for (const auto& item : actions) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    if (!hints.empty()) {
        std::fputs("\nHints:\n", stdout);
        for (const auto& item : hints) {
            std::fprintf(stdout, "  - %s\n", item.c_str());
        }
    }
    std::fflush(stdout);
    return 0;
}

void printHelp() {
    std::fputs(
        "TailRemote - Remote desktop over Tailscale\n"
        "\n"
        "Usage:\n"
        "  tailremote start [--headless] [--json]   Launch host in background and wait until ready\n"
        "  tailremote stop [--json]                 Stop the running TailRemote host\n"
        "  tailremote open [--json]                 Open the TailRemote desktop window\n"
        "  tailremote url                           Print this device's HTTPS remote desktop URL\n"
        "  tailremote status [--json]               Show host status, URL, and displays\n"
        "  tailremote devices [--json]              List online TailRemote desktops on your Tailnet\n"
        "  tailremote direct on [--port N] [--json] Enable Direct Network (LAN / VPN) listener\n"
        "  tailremote direct off [--json]           Disable Direct Network listener\n"
        "  tailremote direct rotate-token [--json]  Generate a new Direct Network passcode\n"
        "  tailremote display add [--width W] [--height H] [--hidpi] [--json]\n"
        "                                           Create or resize the virtual display\n"
        "  tailremote display remove [--json]       Remove the virtual display\n"
        "  tailremote --help                        Show this help message\n"
        "\n"
        "Troubleshooting & agent guide: https://tailremote.com/SKILL.md\n",
        stdout);
    std::fflush(stdout);
}

bool launchAppDetached(const wchar_t* arg) {
    auto dir = executableDirectory();
    auto exe = fs::join(dir, L"TailRemote.exe");
    if (!fs::exists(exe)) return false;
    std::wstring cmd = L"\"" + exe + L"\"";
    if (arg && *arg) {
        cmd += L" ";
        cmd += arg;
    }
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    DWORD flags = DETACHED_PROCESS | CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, dir.c_str(), &si, &pi) &&
        !CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        flags, nullptr, dir.c_str(), &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool launchTrayDetached() {
    return launchAppDetached(L"--tray");
}

int runOpen(bool asJson) {
    auto exe = fs::join(executableDirectory(), L"TailRemote.exe");
    if (!fs::exists(exe)) {
        return fail("Could not locate TailRemote.exe", asJson);
    }
    if (!launchAppDetached(L"--open-panel")) {
        return fail("Could not open TailRemote window.", asJson);
    }
    if (asJson) {
        auto doc = MutJsonDoc::object();
        doc.root().set("opened", true);
        printJson(doc);
    } else {
        std::fputs("Opened TailRemote window.\n", stdout);
        std::fflush(stdout);
    }
    return 0;
}

void ensureTrayRunning() {
    if (FindWindowW(L"TailRemoteHost", nullptr)) return;
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\TailRemote.Tray")) {
        CloseHandle(m);
        return;
    }
    launchTrayDetached();
}

bool startWindowsServiceIfStopped(std::string& errOut) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS | SERVICE_START);
    bool canStart = (svc != nullptr);
    if (!svc) svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    bool queried = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                        sizeof(ssp), &needed) != FALSE;
    if (!queried || ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return false;
    }

    bool started = false;
    if (canStart) {
        started = StartServiceW(svc, 0, nullptr) != FALSE || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    }
    if (!started) {
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = L"sc.exe";
        sei.lpParameters = L"start TailRemote";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei)) {
            if (sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 15000);
                CloseHandle(sei.hProcess);
            }
            started = true;
        } else {
            DWORD e = GetLastError();
            errOut = (e == ERROR_CANCELLED)
                ? "Administrator approval was cancelled while starting the TailRemote service."
                : "Could not start the TailRemote service (administrator privileges required).";
        }
    }
    if (started) {
        for (int i = 0; i < 40; ++i) {
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                     sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_RUNNING) {
                break;
            }
            Sleep(250);
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return started;
}

int runStart(bool asJson) {
    if (auto status = fetchStatus(); status && !status->root().str("url").empty()) {
        ensureTrayRunning();
        return emitStatus(*status, asJson);
    }

    auto exe = fs::join(executableDirectory(), L"TailRemote.exe");
    if (!fs::exists(exe)) {
        return fail("Could not locate TailRemote.exe", asJson);
    }
    if (serviceInstalled()) {
        std::string svcErr;
        startWindowsServiceIfStopped(svcErr);
        if (!svcErr.empty()) return fail(svcErr, asJson);
    }
    if (!launchTrayDetached()) {
        return fail("Could not launch TailRemote.exe", asJson);
    }

    std::optional<JsonDoc> lastStatus;
    for (int i = 0; i < 60; ++i) {
        if (auto status = fetchStatus()) {
            const bool done = !status->root().str("url").empty() || !status->root().str("networkError").empty();
            lastStatus = std::move(status);
            if (done) return emitStatus(*lastStatus, asJson);
        }
        Sleep(250);
    }
    if (lastStatus) return emitStatus(*lastStatus, asJson);
    return fail("Timed out waiting for TailRemote host on 127.0.0.1:17581.", asJson);
}

bool stopWindowsServiceIfRunning(bool& attempted, std::string& errOut) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS | SERVICE_STOP);
    bool canStop = (svc != nullptr);
    if (!svc) svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    bool running = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                        sizeof(ssp), &needed) &&
                   ssp.dwCurrentState != SERVICE_STOPPED;
    if (!running) {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return false;
    }
    attempted = true;
    bool stopRequested = false;
    if (canStop) {
        SERVICE_STATUS st{};
        stopRequested = ControlService(svc, SERVICE_CONTROL_STOP, &st) != FALSE;
    }
    if (!stopRequested) {
        wchar_t sysDir[MAX_PATH]{};
        GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
        auto scExe = fs::join(sysDir, L"sc.exe");
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = scExe.c_str();
        sei.lpParameters = L"stop TailRemote";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei)) {
            if (sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 8000);
                CloseHandle(sei.hProcess);
            }
            stopRequested = true;
        } else {
            errOut = "TailRemote is running as a Windows service. Run from an elevated terminal or approve UAC to stop it.";
        }
    }
    bool stopped = false;
    if (stopRequested) {
        for (int i = 0; i < 40; ++i) {
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                     sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_STOPPED) {
                stopped = true;
                break;
            }
            Sleep(200);
        }
        if (!stopped && errOut.empty())
            errOut = "Timed out waiting for TailRemote Windows service to stop.";
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return stopped;
}

int runStop(bool asJson) {
    int stopped = 0;
    bool serviceAttempted = false;
    std::string serviceErr;
    if (stopWindowsServiceIfRunning(serviceAttempted, serviceErr)) {
        stopped = 1;
    } else if (serviceAttempted && !serviceErr.empty()) {
        return fail(serviceErr, asJson);
    }
    if (HWND wnd = FindWindowW(L"TailRemoteHost", nullptr)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(wnd, &pid);
        HANDLE proc = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        PostMessageW(wnd, WM_CLOSE, 0, 0);
        if (proc) {
            WaitForSingleObject(proc, 4000);
            CloseHandle(proc);
        } else {
            for (int i = 0; i < 40 && IsWindow(wnd); ++i) Sleep(100);
        }
        stopped = 1;
    }
    if (asJson) {
        auto doc = MutJsonDoc::object();
        doc.root().set("stopped", stopped > 0).set("count", stopped);
        printJson(doc);
    } else {
        std::fputs(stopped > 0 ? "Stopped TailRemote.\n" : "TailRemote is not running.\n", stdout);
        std::fflush(stdout);
    }
    return 0;
}

int runUrl() {
    auto status = fetchStatus();
    if (!status) {
        std::fputs("TailRemote is not running. Run `tailremote start` first.\n", stderr);
        return 1;
    }
    auto url = status->root().str("url");
    if (url.empty()) {
        auto reason = status->root().str("networkError");
        std::fprintf(stderr, "%s\n", reason.empty() ? "Tailscale HTTPS URL is not ready yet." : reason.c_str());
        return 1;
    }
    std::fprintf(stdout, "%s\n", url.c_str());
    std::fflush(stdout);
    return 0;
}

int runStatus(bool asJson) {
    auto status = fetchStatus();
    if (!status) {
        if (asJson) {
            auto doc = MutJsonDoc::object();
            doc.root().set("running", false).set("ready", false)
                .addArr("actionRequired").push("Run `tailremote start` to launch the host.");
            printJson(doc);
            return 1;
        }
        std::fputs("TailRemote is not running. Run `tailremote start` to launch it.\n", stderr);
        return 1;
    }
    return emitStatus(*status, asJson);
}

int runDevices(bool asJson) {
    auto res = readTailnet();
    if (!res.ok()) {
        return fail(res.error.empty() ? "Could not query Tailscale." : res.error, asJson);
    }
    auto found = availableDesktops(res.net.peers);
    if (asJson) {
        auto doc = MutJsonDoc::object();
        auto devices = doc.root().addArr("devices");
        for (const auto& peer : found) {
            if (peer.dns.empty()) continue;
            auto row = devices.pushObj();
            row.set("id", peer.id.empty() ? peer.dns : peer.id)
               .set("name", peer.name.empty() ? peer.dns : peer.name)
               .set("online", true)
               .set("os", peer.os)
               .set("url", "https://" + peer.dns + ":7443");
            if (peer.latencyMs) row.set("latencyMs", *peer.latencyMs);
            if (!peer.networkPath.empty()) row.set("networkPath", peer.networkPath);
        }
        printJson(doc);
        return 0;
    }
    bool any = false;
    for (const auto& peer : found) {
        if (peer.dns.empty()) continue;
        any = true;
        std::fprintf(stdout, "%s\tonline\thttps://%s:7443\n",
                     peer.name.empty() ? "Unknown" : peer.name.c_str(), peer.dns.c_str());
    }
    if (!any) {
        std::fputs("No other TailRemote devices online.\n", stdout);
    }
    std::fflush(stdout);
    return 0;
}

std::optional<int> parseIntStrict(std::string_view s) {
    if (s.empty()) return std::nullopt;
    int v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::optional<int> intFlag(const std::string& name, const std::vector<std::string>& args) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == name) {
            return parseIntStrict(args[i + 1]);
        }
    }
    return std::nullopt;
}

int runDirect(const std::vector<std::string>& args, bool asJson) {
    if (args.size() < 3) {
        return fail("Usage: tailremote direct on [--port N] | off | rotate-token [--json]", asJson);
    }
    const std::string& action = args[2];
    auto payloadDoc = MutJsonDoc::object();
    std::optional<bool> setEnabled;
    std::optional<int> setPort;
    bool rotateToken = false;
    if (action == "on") {
        setEnabled = true;
        payloadDoc.root().set("enabled", true);
        if (auto port = intFlag("--port", args)) {
            setPort = *port;
            payloadDoc.root().set("port", *port);
        }
    } else if (action == "off") {
        setEnabled = false;
        payloadDoc.root().set("enabled", false);
    } else if (action == "rotate-token") {
        rotateToken = true;
        payloadDoc.root().set("rotateToken", true);
    } else {
        return fail("Unknown direct subcommand: " + action, asJson);
    }

    auto res = localApi(L"POST", L"/api/direct", payloadDoc.dump(), 10000);
    if (res.status == 0) {
        if (!isHostNotRunningError(res.winHttpError)) {
            return fail(res.winHttpError == ERROR_WINHTTP_TIMEOUT
                            ? "Timed out waiting for TailRemote host to update Direct Network settings."
                            : ("Could not communicate with TailRemote host (WinHTTP error " +
                               std::to_string(res.winHttpError) + ")."),
                        asJson);
        }
        DirectConfig cfg = loadDirectConfig();
        if (setEnabled) cfg.enabled = *setEnabled;
        if (setPort) {
            if (!isValidDirectPort(*setPort))
                return fail("Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", asJson);
            cfg.port = static_cast<uint16_t>(*setPort);
        }
        if (rotateToken || (cfg.enabled && cfg.token.empty())) {
            std::string tokErr;
            cfg.token = generateDirectToken(&tokErr);
            if (cfg.token.empty()) return fail(tokErr.empty() ? "Failed to generate random token" : tokErr, asJson);
        }
        std::string saveErr;
        if (!saveDirectConfig(cfg, &saveErr)) {
            return fail(saveErr.empty() ? "Could not save Direct Network settings." : saveErr, asJson);
        }
        auto obj = directStatusDoc(cfg, "", true);
        obj.root().set("hostRunning", false);
        if (asJson) {
            printJson(obj);
        } else {
            std::fprintf(stdout, "Direct Network %s (port %d; starts on next `tailremote start`).\n",
                         cfg.enabled ? "enabled" : "disabled", cfg.port);
            if (cfg.enabled && !cfg.token.empty()) {
                auto ifaces = listDirectInterfaces();
                if (!ifaces.empty()) {
                    auto u = directShareURL(ifaces.front().address, cfg.port, cfg.token);
                    std::fprintf(stdout, "URL: %s\n", u.c_str());
                }
            }
            std::fflush(stdout);
        }
        return 0;
    }

    auto parsed = JsonDoc::parse(res.body);
    if (res.status != 200 || !parsed.isObject()) {
        std::string err = parsed.isObject() ? parsed.root().str("error") : "";
        return fail(err.empty() ? "Could not update Direct Network settings." : err, asJson);
    }
    if (asJson) {
        printJson(parsed);
    } else {
        bool enabled = parsed.root().boolean("enabled", false);
        int port = parsed.root().i32("port", int(DirectConfig::kDefaultPort));
        std::fprintf(stdout, "Direct Network: %s (port %d)\n", enabled ? "enabled" : "disabled", port);
        if (enabled) {
            parsed["urls"].forEachArray([](JsonVal u) {
                if (u.isString()) std::fprintf(stdout, "  %s\n", u.str().c_str());
            });
        }
        std::fflush(stdout);
    }
    return 0;
}
int runDisplay(const std::vector<std::string>& args, bool asJson) {
    if (args.size() < 3) {
        return fail("Usage: tailremote display <add|remove> [--width W] [--height H] [--hidpi] [--json]", asJson);
    }
    const auto& action = args[2];
    if (action == "remove") {
        auto res = localApi(L"DELETE", L"/api/displays/virtual", {}, 15000);
        if (res.status == 0) {
            return fail("TailRemote is not running. Run `tailremote start` first.", asJson);
        }
        auto parsed = JsonDoc::parse(res.body);
        if (res.status != 200) {
            std::string err = parsed.isObject() ? parsed.root().str("error") : "";
            return fail(err.empty() ? "Could not remove virtual display." : err, asJson);
        }
        if (asJson) {
            auto doc = MutJsonDoc::object();
            doc.root().set("removed", true);
            printJson(doc);
        } else {
            std::fputs("Removed virtual display.\n", stdout);
            std::fflush(stdout);
        }
        return 0;
    }
    if (action != "add") {
        return fail("Unknown display action `" + action + "`. Expected `add` or `remove`.", asJson);
    }

    int width = 1920, height = 1080;
    bool hiDPI = false;
    for (size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--json") continue;
        if (args[i] == "--hidpi") { hiDPI = true; continue; }
        if ((args[i] == "--width" || args[i] == "--height") && i + 1 < args.size()) {
            const bool isW = (args[i] == "--width");
            int val = parseIntStrict(args[++i]).value_or(0);
            if (val < 640 || val > 32768) {
                return fail("Invalid display dimension. Expected an integer between 640 and 32768.", asJson);
            }
            if (isW) width = val; else height = val;
        } else {
            return fail("Unknown option `" + args[i] + "`.", asJson);
        }
    }

    auto payloadDoc = MutJsonDoc::object();
    payloadDoc.root().set("width", width).set("height", height).set("hiDPI", hiDPI);
    auto res = localApi(L"POST", L"/api/displays", payloadDoc.dump(), 15000);
    if (res.status == 0) {
        return fail("TailRemote is not running. Run `tailremote start` first.", asJson);
    }
    auto parsed = JsonDoc::parse(res.body);
    if (res.status != 200 || !parsed.isObject()) {
        std::string err = parsed.isObject() ? parsed.root().str("error") : "";
        return fail(err.empty() ? "Could not create virtual display." : err, asJson);
    }
    if (asJson) {
        printJson(parsed);
    } else {
        std::fprintf(stdout, "Virtual display ready: %dx%d (%dx%d px)\n",
                     parsed.root().i32("width", width), parsed.root().i32("height", height),
                     parsed.root().i32("pixelWidth", width), parsed.root().i32("pixelHeight", height));
        std::fflush(stdout);
    }
    return 0;
}
} // namespace

std::vector<std::string> commandLineArgs() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> out;
    if (argv) {
        out.reserve(argc);
        for (int i = 0; i < argc; ++i) out.push_back(utf8(argv[i]));
        LocalFree(argv);
    }
    return out;
}

bool isCliCommand(const std::vector<std::string>& args) {
    if (args.size() < 2) return false;
    const auto& cmd = args[1];
    return cmd == "start" || cmd == "stop" || cmd == "open" || cmd == "url" || cmd == "status" ||
           cmd == "devices" || cmd == "direct" || cmd == "display" || cmd == "help" || cmd == "--help" || cmd == "-h";
}

int runCli(const std::vector<std::string>& args, bool attachConsole) {
    if (attachConsole) attachParentConsoleIfNeeded();
    SetConsoleOutputCP(CP_UTF8);
    if (args.size() < 2) {
        printHelp();
        return 0;
    }
    const auto& cmd = args[1];
    bool asJson = std::find(args.begin() + 2, args.end(), "--json") != args.end();
    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        printHelp();
        return 0;
    }
    if (cmd == "start") return runStart(asJson);
    if (cmd == "stop") return runStop(asJson);
    if (cmd == "open") return runOpen(asJson);
    if (cmd == "url") return runUrl();
    if (cmd == "status") return runStatus(asJson);
    if (cmd == "devices") return runDevices(asJson);
    if (cmd == "direct") return runDirect(args, asJson);
    if (cmd == "display") return runDisplay(args, asJson);
    printHelp();
    return 2;
}
} // namespace tv
