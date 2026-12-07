#include "Tailnet.h"
#include <windows.h>
#include <shlobj.h>
#include <thread>

namespace tv {
namespace {
struct Handle {
    HANDLE h = nullptr;
    ~Handle(){ if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
}
std::filesystem::path executableDirectory() {
    std::wstring path(32768, L'\0');
    auto n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n == path.size()) throw std::runtime_error("Cannot resolve executable directory");
    path.resize(n);
    return std::filesystem::path(path).parent_path();
}
std::string tailscale(std::wstring args) {
    PWSTR programFiles = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &programFiles)))
        throw std::runtime_error("Cannot locate Program Files");
    auto exe = std::filesystem::path(programFiles) / L"Tailscale" / L"tailscale.exe";
    CoTaskMemFree(programFiles);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.h, &writer.h, &sa, 0)) throw std::runtime_error("Cannot create Tailscale pipe");
    SetHandleInformation(reader.h, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    Handle discard{CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    si.hStdError = discard.h;
    si.hStdOutput = writer.h;
    PROCESS_INFORMATION pi{};
    auto cmd = L"\"" + exe.wstring() + L"\" " + args;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        throw std::runtime_error("Install Tailscale for Windows");
    Handle proc{pi.hProcess}, thread{pi.hThread};
    CloseHandle(writer.h); writer.h = nullptr;
    std::string output;
    auto end = GetTickCount64() + 8000;
    for (;;) {
        DWORD available = 0, read = 0;
        if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available) {
            char buf[8192];
            if (!ReadFile(reader.h, buf, std::min<DWORD>(available, sizeof(buf)), &read, nullptr)) break;
            output.append(buf, read);
        } else if (WaitForSingleObject(proc.h, 20) == WAIT_OBJECT_0) {
            // Output can arrive between PeekNamedPipe and the process exiting.
            if (!PeekNamedPipe(reader.h, nullptr, 0, nullptr, &available, nullptr) || !available) break;
        }
        if (GetTickCount64() > end || output.size() > 4 * 1024 * 1024) {
            TerminateProcess(proc.h, 1);
            throw TailnetTransientError("Tailscale timed out");
        }
    }
    WaitForSingleObject(proc.h, 1000);
    DWORD status = 1; GetExitCodeProcess(proc.h, &status);
    if (status) throw TailnetTransientError("Tailscale command failed");
    return output;
}
std::string TailnetPeer::activeNetworkPath() const {
    auto trim = [](const std::string& s) -> std::string {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    if (!trim(curAddr).empty()) return "direct";
    if (active) {
        if (auto r = trim(relay); !r.empty()) return "relay:" + r;
    }
    return {};
}
Tailnet readTailnet() {
    Tailnet result;
    auto stateDoc = JsonDoc::parse(tailscale(L"status --json"));
    auto state = stateDoc.root();
    const std::string backendState = state.isObject() ? state.str("BackendState") : std::string{};
    if (backendState == "Starting") throw TailnetTransientError("Tailscale is reconnecting...");
    if (backendState != "Running") throw std::runtime_error("Connect to Tailscale");
    auto self = state["Self"];
    std::string dns = self.str("DNSName");
    if (dns.ends_with('.')) dns.pop_back();
    if (dns.empty()) throw std::runtime_error("Tailscale DNS unavailable");
    result.authority = dns + ":7443";
    self["TailscaleIPs"].forEachArray([&](JsonVal item) {
        auto ip = item.str();
        if (ip.empty()) return;
        result.selfIps.push_back(ip);
        if (result.ip.empty() && ip.find(':') == std::string::npos) result.ip = std::move(ip);
    });
    if (result.ip.empty()) throw std::runtime_error("Tailscale IPv4 unavailable");
    if (!self.boolean("Online", true)) throw TailnetTransientError("Tailscale is reconnecting...");
    state["CertDomains"].forEachArray([&](JsonVal item) {
        auto domain = item.str();
        if (!domain.empty()) result.certDomains.push_back(std::move(domain));
    });
    state["Peer"].forEachObject([&](std::string_view, JsonVal node) {
        if (!node.boolean("Online", false)) return;
        auto name = node.str("DNSName");
        if (name.ends_with('.')) name.pop_back();
        TailnetPeer peer;
        peer.id = node.str("ID");
        peer.name = node.str("HostName", name);
        peer.dns = name;
        peer.os = node.str("OS");
        peer.curAddr = node.str("CurAddr");
        peer.relay = node.str("Relay");
        peer.active = node.boolean("Active", false);
        node["TailscaleIPs"].forEachArray([&](JsonVal ip) {
            if (ip.isString()) peer.ips.push_back(ip.str());
        });
        result.peers.push_back(std::move(peer));
    });
    return result;
}
void configureServe(const Tailnet& net) {
    auto configDoc = JsonDoc::parse(tailscale(L"serve status --json"));
    auto config = configDoc.root();
    if (config["AllowFunnel"][net.authority].boolean(false))
        throw std::runtime_error("Port 7443 has public Funnel access enabled");
    const std::string target = "http://127.0.0.1:17581";
    if (auto webEntry = config["Web"][net.authority]; webEntry.isObject()) {
        if (webEntry["Handlers"]["/"].str("Proxy") == target) return;
        throw std::runtime_error("Tailscale port 7443 is already in use");
    }
    if (config["TCP"].contains("7443")) throw std::runtime_error("Port 7443 is occupied");
    if (net.certDomains.empty())
        throw std::runtime_error("Enable MagicDNS and HTTPS Certificates in your Tailscale Admin Console (https://login.tailscale.com/admin/dns).");
    tailscale(L"serve --bg --https=7443 http://127.0.0.1:17581");
}
}
