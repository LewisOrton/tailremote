#include "WakeOnLAN.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <set>

#ifdef _WIN32
#include "I18n.h"
#include "Json.h"
#include "SettingsStore.h"
#include "Tailnet.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winhttp.h>
#include <ctime>
#endif

namespace tv::wol {
namespace {

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

#ifdef _WIN32
std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool isPrivateRFC1918(uint32_t addr) {
    const uint32_t a = (addr >> 24) & 0xFFu;
    const uint32_t b = (addr >> 16) & 0xFFu;
    return a == 10u || (a == 172u && b >= 16u && b <= 31u) || (a == 192u && b == 168u);
}

bool isExcludedIPv4(uint32_t addr) {
    const uint32_t a = (addr >> 24) & 0xFFu;
    const uint32_t b = (addr >> 16) & 0xFFu;
    if (a == 0u || a == 127u) return true;
    if (a == 169u && b == 254u) return true;
    if (a == 100u && b >= 64u && b <= 127u) return true; // Tailscale CGNAT
    if (a == 198u && (b == 18u || b == 19u)) return true;
    return false;
}

bool isExcludedAdapterText(const std::string& lower) {
    static constexpr const char* kExcluded[] = {
        "tailscale", "wintun", "wireguard", "zerotier", "tap-windows",
        "virtualbox", "vmware", "hyper-v", "vethernet", "loopback",
        "teredo", "isatap", "6to4", "bluetooth"
    };
    for (const char* needle : kExcluded) {
        if (lower.find(needle) != std::string::npos) return true;
    }
    return false;
}

struct WsaGuard {
    bool active = false;
    WsaGuard() {
        WSADATA data{};
        active = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~WsaGuard() {
        if (active) WSACleanup();
    }
};

struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

bool validDnsName(std::string_view dns) {
    return !dns.empty() &&
           dns.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") == std::string_view::npos;
}

bool relayWakeHttp(const std::string& dns, std::string_view mac, std::string_view broadcast,
                   std::string& viaOut, std::string& errOut) {
    if (!validDnsName(dns)) {
        errOut = "Invalid relay host name.";
        return false;
    }
    WinHttpHandle session{WinHttpOpen(L"TailRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    if (!session) {
        errOut = "Could not open WinHTTP session.";
        return false;
    }
    WinHttpSetTimeouts(session, 2000, 2000, 3000, 5000);
    std::wstring hostW(dns.begin(), dns.end());
    WinHttpHandle conn{WinHttpConnect(session, hostW.c_str(), 7443, 0)};
    if (!conn) {
        errOut = "Could not connect to relay peer.";
        return false;
    }
    WinHttpHandle req{WinHttpOpenRequest(conn, L"POST", L"/api/wake", nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE)};
    if (!req) {
        errOut = "Could not create relay request.";
        return false;
    }
    DWORD disable = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));

    auto bodyDoc = MutJsonDoc::object();
    bodyDoc.root().set("mac", mac);
    if (!broadcast.empty()) bodyDoc.root().set("broadcast", broadcast);
    std::string body = bodyDoc.dump();

    std::wstring headers = L"Origin: https://" + hostW + L":7443\r\nContent-Type: application/json\r\n";
    if (!WinHttpSendRequest(req, headers.c_str(), DWORD(-1),
                            body.empty() ? nullptr : body.data(),
                            static_cast<DWORD>(body.size()),
                            static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        errOut = "Relay peer did not respond.";
        return false;
    }
    DWORD status = 0, len = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr);
    std::string respBody;
    char buf[2048];
    DWORD got = 0;
    while (WinHttpReadData(req, buf, sizeof(buf), &got) && got > 0) {
        respBody.append(buf, got);
        if (respBody.size() > 32768) break;
    }
    auto parsed = JsonDoc::parse(respBody);
    if (status != 200) {
        if (parsed.isObject()) {
            std::string e = parsed.root().str("error");
            if (!e.empty()) {
                errOut = std::move(e);
                return false;
            }
        }
        errOut = "Relay peer returned HTTP " + std::to_string(status) + ".";
        return false;
    }
    if (parsed.isObject()) {
        viaOut = parsed.root().str("via");
    }
    return true;
}
#endif

} // namespace

bool parseMac(std::string_view raw, std::array<uint8_t, 6>& out) {
    if (raw.size() != 17) return false;
    std::array<uint8_t, 6> bytes{};
    bool allZero = true;
    bool allFF = true;
    for (size_t i = 0; i < 6; ++i) {
        const size_t base = i * 3;
        if (i > 0 && raw[base - 1] != ':') return false;
        const int hi = hexNibble(raw[base]);
        const int lo = hexNibble(raw[base + 1]);
        if (hi < 0 || lo < 0) return false;
        const uint8_t b = static_cast<uint8_t>((hi << 4) | lo);
        bytes[i] = b;
        if (b != 0x00) allZero = false;
        if (b != 0xFF) allFF = false;
    }
    if (allZero || allFF) return false;
    out = bytes;
    return true;
}

std::string formatMac(const std::array<uint8_t, 6>& bytes) {
    char buf[18]{};
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
    return std::string(buf, 17);
}

std::optional<std::string> normalizeMac(std::string_view raw) {
    std::array<uint8_t, 6> bytes{};
    if (!parseMac(raw, bytes)) return std::nullopt;
    return formatMac(bytes);
}

bool buildMagicPacket(const std::array<uint8_t, 6>& macBytes, std::array<uint8_t, kMagicPacketLength>& out) {
    bool allZero = true;
    bool allFF = true;
    for (uint8_t b : macBytes) {
        if (b != 0x00) allZero = false;
        if (b != 0xFF) allFF = false;
    }
    if (allZero || allFF) return false;
    for (size_t i = 0; i < 6; ++i) out[i] = 0xFF;
    for (size_t r = 0; r < 16; ++r) {
        std::memcpy(out.data() + 6 + r * 6, macBytes.data(), 6);
    }
    return true;
}

bool buildMagicPacket(std::string_view mac, std::array<uint8_t, kMagicPacketLength>& out) {
    std::array<uint8_t, 6> bytes{};
    if (!parseMac(mac, bytes)) return false;
    return buildMagicPacket(bytes, out);
}

bool parseIPv4(std::string_view ip, uint32_t& outHostOrder) {
    if (ip.empty() || ip.size() > 15) return false;
    uint32_t parts[4]{};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos >= ip.size()) return false;
        size_t dot = (i < 3) ? ip.find('.', pos) : ip.size();
        if (dot == std::string_view::npos || dot == pos) return false;
        std::string_view seg = ip.substr(pos, dot - pos);
        if (seg.size() > 3) return false;
        if (seg.size() > 1 && seg[0] == '0') return false;
        uint32_t val = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            val = val * 10u + static_cast<uint32_t>(c - '0');
        }
        if (val > 255u) return false;
        parts[i] = val;
        pos = dot + 1;
    }
    if (pos != ip.size() + 1) return false;
    outHostOrder = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

std::string formatIPv4(uint32_t hostOrder) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  (hostOrder >> 24) & 0xFFu,
                  (hostOrder >> 16) & 0xFFu,
                  (hostOrder >> 8) & 0xFFu,
                  hostOrder & 0xFFu);
    return std::string(buf);
}

bool isValidBroadcastIPv4(std::string_view ip) {
    uint32_t addr = 0;
    if (!parseIPv4(ip, addr)) return false;
    if (addr == 0u) return false;
    if ((addr >> 24) == 127u) return false;
    return true;
}

bool isAllowedLocalBroadcast(std::string_view ip, const std::vector<LanInterface>& localLans) {
    if (!isValidBroadcastIPv4(ip)) return false;
    if (ip == "255.255.255.255") return true;
    for (const auto& iface : localLans) {
        if (iface.broadcast == ip) return true;
    }
    return false;
}

bool computeSubnet(uint32_t ipHostOrder, uint8_t prefixLength, uint32_t& networkOut, uint32_t& broadcastOut, std::string& cidrOut) {
    if (prefixLength < 1 || prefixLength > 30) return false;
    const uint32_t mask = ~0u << (32u - prefixLength);
    networkOut = ipHostOrder & mask;
    broadcastOut = networkOut | ~mask;
    cidrOut = formatIPv4(networkOut) + "/" + std::to_string(prefixLength);
    return true;
}

bool parseCIDR(std::string_view cidr, uint32_t& networkOut, uint32_t& maskOut, uint8_t& prefixOut) {
    const size_t slash = cidr.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= cidr.size()) return false;
    uint32_t ip = 0;
    if (!parseIPv4(cidr.substr(0, slash), ip)) return false;
    std::string_view pStr = cidr.substr(slash + 1);
    unsigned int prefix = 0;
    auto [end, ec] = std::from_chars(pStr.data(), pStr.data() + pStr.size(), prefix);
    if (ec != std::errc{} || end != pStr.data() + pStr.size() || prefix < 1 || prefix > 30) return false;
    maskOut = ~0u << (32u - prefix);
    networkOut = ip & maskOut;
    prefixOut = static_cast<uint8_t>(prefix);
    return true;
}

bool ipInSubnet(std::string_view ip, std::string_view cidr) {
    uint32_t addr = 0, net = 0, mask = 0;
    uint8_t prefix = 0;
    if (!parseIPv4(ip, addr) || !parseCIDR(cidr, net, mask, prefix)) return false;
    return (addr & mask) == net;
}

bool subnetsMatch(std::string_view a, std::string_view b) {
    uint32_t netA = 0, maskA = 0, netB = 0, maskB = 0;
    uint8_t prefA = 0, prefB = 0;
    if (!parseCIDR(a, netA, maskA, prefA) || !parseCIDR(b, netB, maskB, prefB)) return false;
    return netA == netB && prefA == prefB;
}

bool matchesSubnet(const std::vector<LanInterface>& interfaces, std::string_view subnet, std::string_view ip) {
    if (!subnet.empty()) {
        for (const auto& iface : interfaces) {
            if (!iface.subnet.empty() && subnetsMatch(iface.subnet, subnet)) return true;
            if (ipInSubnet(iface.ip, subnet)) return true;
        }
    }
    if (!ip.empty()) {
        for (const auto& iface : interfaces) {
            if (!iface.subnet.empty() && ipInSubnet(ip, iface.subnet)) return true;
        }
    }
    return false;
}

std::vector<LanInterface> resolveInterfaces(std::string_view query, const CachedPeerWol* cached) {
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.front()))) query.remove_prefix(1);
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.back()))) query.remove_suffix(1);
    if (auto explicitMac = normalizeMac(query)) {
        if (cached) {
            for (const auto& iface : cached->lan) {
                if (iface.mac == *explicitMac) return {iface};
            }
        }
        return {};
    }
    return cached ? cached->lan : std::vector<LanInterface>{};
}

#ifdef _WIN32

std::vector<LanInterface> activeLanInterfaces() {
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16384;
    std::vector<uint8_t> buf(size);
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                     reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    }
    if (ret != NO_ERROR) return {};

    struct Ranked {
        LanInterface iface;
        int rank;
    };
    std::vector<Ranked> items;
    std::set<std::string> seen;

    for (auto* adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) continue;
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || adapter->IfType == IF_TYPE_TUNNEL) continue;
        if (adapter->PhysicalAddressLength != 6) continue;

        std::array<uint8_t, 6> macBytes{};
        std::memcpy(macBytes.data(), adapter->PhysicalAddress, 6);
        if ((macBytes[0] & 0x01u) != 0u) continue; // multicast
        std::string mac = formatMac(macBytes);
        std::array<uint8_t, 6> check{};
        if (!parseMac(mac, check)) continue;

        std::string friendly = adapter->FriendlyName ? i18n::toUtf8(adapter->FriendlyName) : "";
        std::string desc = adapter->Description ? i18n::toUtf8(adapter->Description) : "";
        if (isExcludedAdapterText(toLowerAscii(friendly)) || isExcludedAdapterText(toLowerAscii(desc))) continue;

        const bool physicalLan = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD || adapter->IfType == IF_TYPE_IEEE80211);

        for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            const uint32_t ipHost = ntohl(sin->sin_addr.s_addr);
            if (isExcludedIPv4(ipHost)) continue;

            uint32_t net = 0, bcast = 0;
            std::string cidr;
            if (!computeSubnet(ipHost, ua->OnLinkPrefixLength, net, bcast, cidr)) continue;

            std::string ipStr = formatIPv4(ipHost);
            std::string bcastStr = formatIPv4(bcast);
            std::string key = mac + "|" + ipStr;
            if (!seen.insert(key).second) continue;

            const bool isPriv = isPrivateRFC1918(ipHost);
            int rank = 3;
            if (physicalLan && isPriv) rank = 0;
            else if (physicalLan) rank = 1;
            else if (isPriv) rank = 2;

            items.push_back({LanInterface{friendly, mac, std::move(ipStr), std::move(bcastStr), std::move(cidr)}, rank});
        }
    }

    std::sort(items.begin(), items.end(), [](const Ranked& a, const Ranked& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.iface.name != b.iface.name) return a.iface.name < b.iface.name;
        return a.iface.ip < b.iface.ip;
    });

    std::vector<LanInterface> out;
    out.reserve(items.size());
    for (auto& item : items) out.push_back(std::move(item.iface));
    return out;
}

bool sendMagicPacket(std::string_view mac, std::string_view broadcast, std::string* errOut, int* statusOut) {
    std::array<uint8_t, kMagicPacketLength> packet{};
    if (!buildMagicPacket(mac, packet)) {
        if (errOut) *errOut = "Invalid MAC address. Expected XX:XX:XX:XX:XX:XX.";
        if (statusOut) *statusOut = 400;
        return false;
    }

    const auto localLans = activeLanInterfaces();
    std::vector<std::string> targets;
    if (!broadcast.empty()) {
        if (!isAllowedLocalBroadcast(broadcast, localLans)) {
            if (errOut) *errOut = "Broadcast address must match a local LAN broadcast address or 255.255.255.255.";
            if (statusOut) *statusOut = 400;
            return false;
        }
        targets.emplace_back(broadcast);
    } else {
        for (const auto& iface : localLans) {
            if (std::find(targets.begin(), targets.end(), iface.broadcast) == targets.end()) {
                targets.push_back(iface.broadcast);
            }
        }
    }
    if (std::find(targets.begin(), targets.end(), "255.255.255.255") == targets.end()) {
        targets.emplace_back("255.255.255.255");
    }

    WsaGuard wsa;
    if (!wsa.active) {
        if (errOut) *errOut = "Winsock initialization failed.";
        return false;
    }

    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        if (errOut) *errOut = "Could not create UDP socket.";
        return false;
    }

    BOOL enable = TRUE;
    if (::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&enable), sizeof(enable)) != 0) {
        ::closesocket(sock);
        if (errOut) *errOut = "Could not enable UDP broadcast.";
        return false;
    }

    int sentCount = 0;
    for (const auto& target : targets) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(kWolPort);
        if (::InetPtonA(AF_INET, target.c_str(), &dst.sin_addr) != 1) continue;
        int sent = ::sendto(sock, reinterpret_cast<const char*>(packet.data()),
                            static_cast<int>(packet.size()), 0,
                            reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        if (sent == static_cast<int>(packet.size())) {
            ++sentCount;
        }
    }
    ::closesocket(sock);

    if (sentCount == 0) {
        if (errOut) *errOut = "Could not send Wake-on-LAN packet.";
        return false;
    }
    return true;
}

std::vector<CachedPeerWol> loadCachedPeers() {
    std::vector<CachedPeerWol> out;
    auto doc = settings::read();
    auto map = doc["wolPeers"];
    if (!map.isObject()) return out;

    map.forEachObject([&](std::string_view key, JsonVal val) {
        if (!val.isObject()) return;
        std::string name = val.str("name");
        auto normMac = normalizeMac(val.str("mac"));
        if (name.empty() || !normMac) return;

        CachedPeerWol entry;
        entry.id = std::string(key);
        entry.name = std::move(name);
        entry.dns = val.str("dns");
        entry.deviceType = val.str("deviceType", "laptop");
        entry.mac = *normMac;
        entry.ip = val.str("ip");
        entry.broadcast = val.str("broadcast");
        entry.subnet = val.str("subnet");
        entry.updatedAt = val.i64("updatedAt", 0);

        val["lan"].forEachArray([&](JsonVal item) {
            if (!item.isObject()) return;
            auto m = normalizeMac(item.str("mac"));
            std::string ip = item.str("ip");
            std::string bcast = item.str("broadcast");
            std::string sub = item.str("subnet");
            uint32_t dummy = 0;
            if (!m || !parseIPv4(ip, dummy) || !isValidBroadcastIPv4(bcast)) return;
            entry.lan.push_back(LanInterface{"", *m, std::move(ip), std::move(bcast), std::move(sub)});
        });
        if (entry.lan.empty()) {
            uint32_t dummy = 0;
            if (parseIPv4(entry.ip, dummy) && isValidBroadcastIPv4(entry.broadcast)) {
                entry.lan.push_back(LanInterface{"", entry.mac, entry.ip, entry.broadcast, entry.subnet});
            }
        }
        out.push_back(std::move(entry));
    });
    return out;
}

void cacheOnlinePeers(const std::vector<TailnetPeer>& peers) {
    bool any = false;
    for (const auto& p : peers) {
        if (p.available && !p.lan.empty()) {
            any = true;
            break;
        }
    }
    if (!any) return;

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    settings::update([&](MutJsonVal root) {
        auto map = root.ensureObj("wolPeers");
        for (const auto& p : peers) {
            if (!p.available || p.lan.empty()) continue;
            const std::string key = p.id.empty() ? p.dns : p.id;
            if (key.empty()) continue;
            const auto& primary = p.lan.front();
            auto entry = map.addObj(key.c_str());
            entry.set("name", p.name.empty() ? p.dns : p.name)
                 .set("dns", p.dns)
                 .set("deviceType", p.deviceType.empty() ? "laptop" : p.deviceType)
                 .set("mac", primary.mac)
                 .set("ip", primary.ip)
                 .set("broadcast", primary.broadcast)
                 .set("subnet", primary.subnet)
                 .set("updatedAt", now);
            auto arr = entry.addArr("lan");
            for (const auto& iface : p.lan) {
                auto row = arr.pushObj();
                row.set("mac", iface.mac)
                   .set("ip", iface.ip)
                   .set("broadcast", iface.broadcast)
                   .set("subnet", iface.subnet);
            }
        }
    });
}

std::optional<CachedPeerWol> findCachedPeer(std::string_view query) {
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.front()))) query.remove_prefix(1);
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.back()))) query.remove_suffix(1);
    if (query.empty()) return std::nullopt;

    auto peers = loadCachedPeers();
    const std::string lower = toLowerAscii(query);

    if (auto normMac = normalizeMac(query)) {
        for (const auto& p : peers) {
            if (p.mac == *normMac) return p;
            for (const auto& l : p.lan) {
                if (l.mac == *normMac) return p;
            }
        }
    }
    for (const auto& p : peers) {
        if (toLowerAscii(p.id) == lower) return p;
    }
    for (const auto& p : peers) {
        if (toLowerAscii(p.name) == lower) return p;
    }
    for (const auto& p : peers) {
        if (toLowerAscii(p.dns) == lower) return p;
    }
    for (const auto& p : peers) {
        auto dot = p.dns.find('.');
        std::string shortDns = dot == std::string::npos ? p.dns : p.dns.substr(0, dot);
        if (!shortDns.empty() && toLowerAscii(shortDns) == lower) return p;
    }
    for (const auto& p : peers) {
        if (toLowerAscii(p.name).find(lower) != std::string::npos ||
            toLowerAscii(p.dns).find(lower) != std::string::npos) {
            return p;
        }
    }
    return std::nullopt;
}

WakeResult wakeTarget(
    std::string_view mac,
    std::string_view broadcast,
    std::string_view subnet,
    std::string_view targetIp,
    const std::vector<TailnetPeer>& onlinePeers,
    std::string_view localDeviceName) {
    WakeResult result;
    auto norm = normalizeMac(mac);
    if (!norm) {
        result.error = "Invalid MAC address. Expected XX:XX:XX:XX:XX:XX.";
        result.httpStatus = 400;
        return result;
    }
    if (!broadcast.empty() && !isValidBroadcastIPv4(broadcast)) {
        result.error = "Invalid broadcast IPv4 address.";
        result.httpStatus = 400;
        return result;
    }

    const auto localLANs = activeLanInterfaces();
    const bool hasTargetSubnet = !subnet.empty() || !targetIp.empty();
    if (!hasTargetSubnet || matchesSubnet(localLANs, subnet, targetIp)) {
        std::string err;
        int status = 500;
        if (!sendMagicPacket(*norm, broadcast, &err, &status)) {
            result.error = err.empty() ? "Could not send Wake-on-LAN packet." : err;
            result.httpStatus = status;
            return result;
        }
        result.ok = true;
        result.relayed = false;
        result.mac = *norm;
        result.via = localDeviceName.empty() ? "This PC" : std::string(localDeviceName);
        result.httpStatus = 200;
        return result;
    }

    std::string lastErr;
    for (const auto& peer : onlinePeers) {
        if (!peer.available || peer.dns.empty()) continue;
        if (!matchesSubnet(peer.lan, subnet, targetIp)) continue;
        std::string via;
        std::string err;
        if (relayWakeHttp(peer.dns, *norm, broadcast, via, err)) {
            result.ok = true;
            result.relayed = true;
            result.mac = *norm;
            result.via = via.empty() ? (peer.name.empty() ? peer.dns : peer.name) : via;
            result.httpStatus = 200;
            return result;
        }
        lastErr = std::move(err);
    }

    if (!lastErr.empty()) {
        result.error = lastErr;
        result.httpStatus = 502;
        return result;
    }
    std::string label = !subnet.empty() ? std::string(subnet) : std::string(targetIp);
    result.error = "Not on " + label + " and no online TailRemote peer on that LAN is available to relay Wake-on-LAN.";
    result.httpStatus = 409;
    return result;
}

WakeResult wakeInterfaces(
    const std::vector<LanInterface>& interfaces,
    std::string_view broadcastOverride,
    const std::vector<TailnetPeer>& onlinePeers,
    std::string_view localDeviceName) {
    WakeResult result;
    if (interfaces.empty()) {
        result.error = "No cached LAN interfaces available for Wake-on-LAN.";
        result.httpStatus = 404;
        return result;
    }
    if (!broadcastOverride.empty() && !isValidBroadcastIPv4(broadcastOverride)) {
        result.error = "Invalid broadcast IPv4 address.";
        result.httpStatus = 400;
        return result;
    }

    const auto localLANs = activeLanInterfaces();
    // 1. Prefer any cached interface on a LAN subnet we are directly attached to.
    for (const auto& iface : interfaces) {
        if (matchesSubnet(localLANs, iface.subnet, iface.ip)) {
            const std::string_view bcast = !broadcastOverride.empty() ? broadcastOverride : std::string_view(iface.broadcast);
            std::string err;
            int status = 500;
            if (!sendMagicPacket(iface.mac, bcast, &err, &status)) {
                result.error = err.empty() ? "Could not send Wake-on-LAN packet." : err;
                result.httpStatus = status;
                return result;
            }
            result.ok = true;
            result.relayed = false;
            result.mac = iface.mac;
            result.via = localDeviceName.empty() ? "This PC" : std::string(localDeviceName);
            result.httpStatus = 200;
            return result;
        }
    }

    // 2. Otherwise, relay via any online TailRemote peer sharing a subnet with any cached interface.
    std::string lastErr;
    for (const auto& iface : interfaces) {
        const std::string_view bcast = !broadcastOverride.empty() ? broadcastOverride : std::string_view(iface.broadcast);
        for (const auto& peer : onlinePeers) {
            if (!peer.available || peer.dns.empty()) continue;
            if (!matchesSubnet(peer.lan, iface.subnet, iface.ip)) continue;
            std::string via;
            std::string err;
            if (relayWakeHttp(peer.dns, iface.mac, bcast, via, err)) {
                result.ok = true;
                result.relayed = true;
                result.mac = iface.mac;
                result.via = via.empty() ? (peer.name.empty() ? peer.dns : peer.name) : via;
                result.httpStatus = 200;
                return result;
            }
            lastErr = std::move(err);
        }
    }

    if (!lastErr.empty()) {
        result.error = lastErr;
        result.httpStatus = 502;
        return result;
    }
    std::string subnets;
    for (size_t i = 0; i < interfaces.size(); ++i) {
        if (i > 0) subnets += ", ";
        subnets += !interfaces[i].subnet.empty() ? interfaces[i].subnet : interfaces[i].ip;
    }
    result.error = "Not on " + subnets + " and no online TailRemote peer on that LAN is available to relay Wake-on-LAN.";
    result.httpStatus = 409;
    return result;
}

#endif

} // namespace tv::wol
