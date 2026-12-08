import Darwin
import Foundation

struct LANInterface: Equatable, Sendable {
    let name: String
    let mac: String
    let ip: String
    let broadcast: String
    let subnet: String

    var dictionary: [String: Any] {
        [
            "mac": mac,
            "ip": ip,
            "broadcast": broadcast,
            "subnet": subnet
        ]
    }

    init(name: String = "", mac: String, ip: String, broadcast: String, subnet: String) {
        self.name = name
        self.mac = mac
        self.ip = ip
        self.broadcast = broadcast
        self.subnet = subnet
    }

    init?(dictionary dict: [String: Any]) {
        guard let rawMAC = dict["mac"] as? String,
              let mac = WakeOnLAN.normalizeMAC(rawMAC),
              let ip = dict["ip"] as? String, WakeOnLAN.parseIPv4(ip) != nil,
              let broadcast = dict["broadcast"] as? String, WakeOnLAN.isValidBroadcastIPv4(broadcast) else {
            return nil
        }
        let subnet = (dict["subnet"] as? String) ?? ""
        if !subnet.isEmpty && WakeOnLAN.parseCIDR(subnet) == nil {
            return nil
        }
        self.name = (dict["name"] as? String) ?? ""
        self.mac = mac
        self.ip = ip
        self.broadcast = broadcast
        self.subnet = subnet
    }
}

struct CachedPeerWOL: Equatable, Sendable {
    let id: String
    let name: String
    let dns: String
    let deviceType: String?
    let mac: String
    let ip: String
    let broadcast: String
    let subnet: String
    let lan: [LANInterface]
    let updatedAt: TimeInterval

    var dictionary: [String: Any] {
        var dict: [String: Any] = [
            "name": name,
            "dns": dns,
            "mac": mac,
            "ip": ip,
            "broadcast": broadcast,
            "subnet": subnet,
            "lan": lan.map(\.dictionary),
            "updatedAt": updatedAt
        ]
        if let deviceType, !deviceType.isEmpty {
            dict["deviceType"] = deviceType
        }
        return dict
    }

    init(
        id: String,
        name: String,
        dns: String,
        deviceType: String?,
        mac: String,
        ip: String,
        broadcast: String,
        subnet: String,
        lan: [LANInterface],
        updatedAt: TimeInterval = Date().timeIntervalSince1970
    ) {
        self.id = id
        self.name = name
        self.dns = dns
        self.deviceType = deviceType
        self.mac = mac
        self.ip = ip
        self.broadcast = broadcast
        self.subnet = subnet
        self.lan = lan
        self.updatedAt = updatedAt
    }

    init?(id: String, dictionary dict: [String: Any]) {
        guard let name = dict["name"] as? String, !name.isEmpty,
              let rawMAC = dict["mac"] as? String,
              let mac = WakeOnLAN.normalizeMAC(rawMAC) else {
            return nil
        }
        let dns = (dict["dns"] as? String) ?? ""
        let deviceType = dict["deviceType"] as? String
        let ip = (dict["ip"] as? String) ?? ""
        let broadcast = (dict["broadcast"] as? String) ?? ""
        let subnet = (dict["subnet"] as? String) ?? ""
        let rawLAN = (dict["lan"] as? [[String: Any]]) ?? []
        var parsedLAN = rawLAN.compactMap(LANInterface.init(dictionary:))
        if parsedLAN.isEmpty,
           WakeOnLAN.parseIPv4(ip) != nil,
           WakeOnLAN.isValidBroadcastIPv4(broadcast) {
            parsedLAN = [LANInterface(mac: mac, ip: ip, broadcast: broadcast, subnet: subnet)]
        }
        let updatedAt = JSONObject.double(dict, "updatedAt") ?? 0
        self.init(
            id: id,
            name: name,
            dns: dns,
            deviceType: deviceType,
            mac: mac,
            ip: ip,
            broadcast: broadcast,
            subnet: subnet,
            lan: parsedLAN,
            updatedAt: updatedAt
        )
    }
}

struct WakeResult: Equatable, Sendable {
    let mac: String
    let via: String
    let relayed: Bool
}

enum WakeOnLAN {
    static let magicPacketLength = 102
    static let wolPort: UInt16 = 9

    typealias RelaySender = @Sendable (_ peerURL: URL, _ mac: String, _ broadcast: String?) async throws -> String

    private static let relaySession: URLSession = {
        let config = URLSessionConfiguration.ephemeral
        config.connectionProxyDictionary = [:]
        return URLSession(configuration: config)
    }()

    // MARK: - MAC Parsing & Magic Packet

    static func parseMAC(_ raw: String) -> [UInt8]? {
        let bytes = Array(raw.utf8)
        guard bytes.count == 17 else { return nil }
        var mac = [UInt8](repeating: 0, count: 6)
        for i in 0..<6 {
            let base = i * 3
            if i > 0 && bytes[base - 1] != UInt8(ascii: ":") {
                return nil
            }
            guard let hi = hexNibble(bytes[base]), let lo = hexNibble(bytes[base + 1]) else {
                return nil
            }
            mac[i] = (hi << 4) | lo
        }
        if mac.allSatisfy({ $0 == 0x00 }) || mac.allSatisfy({ $0 == 0xFF }) {
            return nil
        }
        return mac
    }

    static func normalizeMAC(_ raw: String) -> String? {
        guard let bytes = parseMAC(raw) else { return nil }
        return formatMAC(bytes)
    }

    static func formatMAC(_ bytes: [UInt8]) -> String {
        bytes.map { String(format: "%02X", $0) }.joined(separator: ":")
    }

    static func magicPacket(macBytes: [UInt8]) -> Data? {
        guard macBytes.count == 6 else { return nil }
        var packet = Data(capacity: magicPacketLength)
        packet.append(contentsOf: repeatElement(UInt8(0xFF), count: 6))
        for _ in 0..<16 {
            packet.append(contentsOf: macBytes)
        }
        return packet
    }

    static func magicPacket(mac: String) -> Data? {
        guard let bytes = parseMAC(mac) else { return nil }
        return magicPacket(macBytes: bytes)
    }

    private static func hexNibble(_ c: UInt8) -> UInt8? {
        switch c {
        case UInt8(ascii: "0")...UInt8(ascii: "9"):
            return c - UInt8(ascii: "0")
        case UInt8(ascii: "a")...UInt8(ascii: "f"):
            return c - UInt8(ascii: "a") + 10
        case UInt8(ascii: "A")...UInt8(ascii: "F"):
            return c - UInt8(ascii: "A") + 10
        default:
            return nil
        }
    }

    // MARK: - IPv4 & Subnet Helpers

    static func parseIPv4(_ ip: String) -> UInt32? {
        var addr = in_addr()
        guard inet_pton(AF_INET, ip, &addr) == 1 else { return nil }
        return UInt32(bigEndian: addr.s_addr)
    }

    static func formatIPv4(_ addr: UInt32) -> String {
        "\((addr >> 24) & 0xFF).\((addr >> 16) & 0xFF).\((addr >> 8) & 0xFF).\(addr & 0xFF)"
    }

    static func isValidBroadcastIPv4(_ ip: String) -> Bool {
        guard let addr = parseIPv4(ip) else { return false }
        if addr == 0 { return false }
        if (addr >> 24) == 127 { return false }
        return true
    }

    static func isAllowedLocalBroadcast(_ ip: String, localLANs: [LANInterface]) -> Bool {
        guard isValidBroadcastIPv4(ip) else { return false }
        if ip == "255.255.255.255" { return true }
        return localLANs.contains { $0.broadcast == ip }
    }

    static func prefixLength(forMask mask: UInt32) -> Int? {
        let count = mask.nonzeroBitCount
        guard (1...30).contains(count) else { return nil }
        let expected: UInt32 = ~UInt32(0) << UInt32(32 - count)
        guard mask == expected else { return nil }
        return count
    }

    static func computeSubnet(ip: UInt32, mask: UInt32) -> (network: UInt32, broadcast: UInt32, prefixLength: Int, cidr: String)? {
        guard let prefix = prefixLength(forMask: mask) else { return nil }
        let network = ip & mask
        let broadcast = network | ~mask
        return (network, broadcast, prefix, "\(formatIPv4(network))/\(prefix)")
    }

    static func parseCIDR(_ cidr: String) -> (network: UInt32, mask: UInt32, prefixLength: Int)? {
        let parts = cidr.split(separator: "/", omittingEmptySubsequences: false)
        guard parts.count == 2,
              let ip = parseIPv4(String(parts[0])),
              let prefix = Int(parts[1]),
              (1...30).contains(prefix) else {
            return nil
        }
        let mask: UInt32 = ~UInt32(0) << UInt32(32 - prefix)
        return (ip & mask, mask, prefix)
    }

    static func ipInSubnet(_ ip: String, cidr: String) -> Bool {
        guard let addr = parseIPv4(ip), let parsed = parseCIDR(cidr) else { return false }
        return (addr & parsed.mask) == parsed.network
    }

    static func subnetsMatch(_ lhs: String, _ rhs: String) -> Bool {
        guard let a = parseCIDR(lhs), let b = parseCIDR(rhs) else { return false }
        return a.network == b.network && a.prefixLength == b.prefixLength
    }

    static func interfacesShareSubnet(_ a: [LANInterface], _ b: [LANInterface]) -> LANInterface? {
        for target in b {
            for local in a {
                if !target.subnet.isEmpty && !local.subnet.isEmpty && subnetsMatch(local.subnet, target.subnet) {
                    return target
                }
                if !local.subnet.isEmpty && ipInSubnet(target.ip, cidr: local.subnet) {
                    return target
                }
                if !target.subnet.isEmpty && ipInSubnet(local.ip, cidr: target.subnet) {
                    return target
                }
            }
        }
        return nil
    }

    static func matchesSubnet(interfaces: [LANInterface], subnet: String?, ip: String? = nil) -> Bool {
        if let subnet, !subnet.isEmpty {
            if interfaces.contains(where: { !$0.subnet.isEmpty && subnetsMatch($0.subnet, subnet) }) {
                return true
            }
            if interfaces.contains(where: { ipInSubnet($0.ip, cidr: subnet) }) {
                return true
            }
        }
        if let ip, !ip.isEmpty {
            if interfaces.contains(where: { !$0.subnet.isEmpty && ipInSubnet(ip, cidr: $0.subnet) }) {
                return true
            }
        }
        return false
    }

    // MARK: - Active LAN Interface Discovery (macOS)

    static func activeLANInterfaces() -> [LANInterface] {
        var pointer: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&pointer) == 0, let first = pointer else { return [] }
        defer { freeifaddrs(first) }

        var macByName: [String: String] = [:]
        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let current = cursor {
            defer { cursor = current.pointee.ifa_next }
            guard let addr = current.pointee.ifa_addr,
                  addr.pointee.sa_family == UInt8(AF_LINK) else { continue }
            let name = String(cString: current.pointee.ifa_name)
            guard !isExcludedInterfaceName(name) else { continue }
            let sdl = UnsafeRawPointer(addr).assumingMemoryBound(to: sockaddr_dl.self).pointee
            guard sdl.sdl_alen == 6 else { continue }
            let nlen = Int(sdl.sdl_nlen)
            let rawBytes = withUnsafeBytes(of: sdl.sdl_data) { buf -> [UInt8] in
                guard nlen + 6 <= buf.count else { return [] }
                return Array(buf[nlen..<(nlen + 6)])
            }
            guard rawBytes.count == 6 else { continue }
            // Skip all-zero, broadcast, and multicast MACs.
            if rawBytes.allSatisfy({ $0 == 0x00 }) || rawBytes.allSatisfy({ $0 == 0xFF }) || (rawBytes[0] & 0x01) != 0 {
                continue
            }
            macByName[name] = formatMAC(rawBytes)
        }

        var seen = Set<String>()
        var results: [LANInterface] = []
        cursor = first
        while let current = cursor {
            defer { cursor = current.pointee.ifa_next }
            let flags = Int32(current.pointee.ifa_flags)
            guard (flags & IFF_UP) != 0,
                  (flags & IFF_RUNNING) != 0,
                  (flags & IFF_LOOPBACK) == 0,
                  (flags & IFF_POINTOPOINT) == 0,
                  let addr = current.pointee.ifa_addr,
                  addr.pointee.sa_family == UInt8(AF_INET),
                  let maskAddr = current.pointee.ifa_netmask,
                  maskAddr.pointee.sa_family == UInt8(AF_INET) else { continue }

            let name = String(cString: current.pointee.ifa_name)
            guard !isExcludedInterfaceName(name), let mac = macByName[name] else { continue }

            let sin = UnsafeRawPointer(addr).assumingMemoryBound(to: sockaddr_in.self).pointee
            let maskSin = UnsafeRawPointer(maskAddr).assumingMemoryBound(to: sockaddr_in.self).pointee
            let ipVal = UInt32(bigEndian: sin.sin_addr.s_addr)
            let maskVal = UInt32(bigEndian: maskSin.sin_addr.s_addr)
            guard !isExcludedIPv4(ipVal),
                  let sub = computeSubnet(ip: ipVal, mask: maskVal) else { continue }

            let ipStr = formatIPv4(ipVal)
            let bcastStr = formatIPv4(sub.broadcast)
            let dedupKey = "\(mac)|\(ipStr)"
            guard seen.insert(dedupKey).inserted else { continue }
            results.append(LANInterface(name: name, mac: mac, ip: ipStr, broadcast: bcastStr, subnet: sub.cidr))
        }

        return results.sorted { lhs, rhs in
            let lRank = sortRank(lhs)
            let rRank = sortRank(rhs)
            if lRank != rRank { return lRank < rRank }
            if lhs.name != rhs.name { return lhs.name < rhs.name }
            return lhs.ip < rhs.ip
        }
    }

    private static func isExcludedInterfaceName(_ name: String) -> Bool {
        let excludedPrefixes = ["lo", "utun", "awdl", "llw", "anpi", "bridge", "wg", "zt", "tun", "tap", "gif", "stf", "ipsec", "ppp", "feth", "vmenet", "ap"]
        return excludedPrefixes.contains { name.hasPrefix($0) }
    }

    private static func isExcludedIPv4(_ addr: UInt32) -> Bool {
        let a = (addr >> 24) & 0xFF
        let b = (addr >> 16) & 0xFF
        if a == 0 || a == 127 { return true }
        if a == 169 && b == 254 { return true }
        if a == 100 && (64...127).contains(b) { return true } // Tailscale CGNAT
        if a == 198 && (b == 18 || b == 19) { return true }
        return false
    }

    private static func isPrivateRFC1918(_ ip: String) -> Bool {
        guard let addr = parseIPv4(ip) else { return false }
        let a = (addr >> 24) & 0xFF
        let b = (addr >> 16) & 0xFF
        return a == 10 || (a == 172 && (16...31).contains(b)) || (a == 192 && b == 168)
    }

    private static func sortRank(_ iface: LANInterface) -> Int {
        let isEn = iface.name.hasPrefix("en")
        let isPriv = isPrivateRFC1918(iface.ip)
        if isEn && isPriv { return 0 }
        if isEn { return 1 }
        if isPriv { return 2 }
        return 3
    }

    // MARK: - UDP Magic Packet Transmission

    static func sendMagicPacket(mac: String, broadcast: String? = nil, localLANs: [LANInterface]? = nil) throws {
        guard let packet = magicPacket(mac: mac) else {
            throw PlatformError("Invalid MAC address. Expected XX:XX:XX:XX:XX:XX.", status: 400)
        }
        let activeLANs = localLANs ?? activeLANInterfaces()
        var targets: [String] = []
        if let broadcast, !broadcast.isEmpty {
            guard isAllowedLocalBroadcast(broadcast, localLANs: activeLANs) else {
                throw PlatformError("Broadcast address must match a local LAN broadcast address or 255.255.255.255.", status: 400)
            }
            targets.append(broadcast)
        } else {
            for iface in activeLANs {
                if !targets.contains(iface.broadcast) {
                    targets.append(iface.broadcast)
                }
            }
        }
        if !targets.contains("255.255.255.255") {
            targets.append("255.255.255.255")
        }

        let fd = Darwin.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
        guard fd >= 0 else {
            throw PlatformError("Could not create UDP socket: \(String(cString: strerror(errno)))", status: 500)
        }
        defer { Darwin.close(fd) }

        var enable: Int32 = 1
        guard setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &enable, socklen_t(MemoryLayout<Int32>.size)) == 0 else {
            throw PlatformError("Could not enable UDP broadcast: \(String(cString: strerror(errno)))", status: 500)
        }

        var sentCount = 0
        var lastError: Int32 = 0
        for target in targets {
            var dst = sockaddr_in()
            dst.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            dst.sin_family = sa_family_t(AF_INET)
            dst.sin_port = wolPort.bigEndian
            guard inet_pton(AF_INET, target, &dst.sin_addr) == 1 else { continue }

            let sent = packet.withUnsafeBytes { rawBuf -> ssize_t in
                guard let base = rawBuf.baseAddress else { return -1 }
                return withUnsafePointer(to: &dst) { dstPtr in
                    dstPtr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sockPtr in
                        Darwin.sendto(fd, base, packet.count, 0, sockPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
            }
            if sent == packet.count {
                sentCount += 1
            } else {
                lastError = errno
            }
        }

        guard sentCount > 0 else {
            let reason = lastError != 0 ? String(cString: strerror(lastError)) : "UDP send failed"
            throw PlatformError("Could not send Wake-on-LAN packet: \(reason)", status: 500)
        }
    }

    // MARK: - Local vs Relay Routing

    static func relayWake(to peerURL: URL, mac: String, broadcast: String?) async throws -> String {
        var req = URLRequest(
            url: peerURL.appendingPathComponent("api/wake"),
            cachePolicy: .reloadIgnoringLocalCacheData,
            timeoutInterval: 5
        )
        req.httpMethod = "POST"
        req.setValue(peerURL.absoluteString, forHTTPHeaderField: "Origin")
        req.setValue("application/json", forHTTPHeaderField: "Content-Type")
        var payload: [String: Any] = ["mac": mac]
        if let broadcast, !broadcast.isEmpty {
            payload["broadcast"] = broadcast
        }
        req.httpBody = try JSONSerialization.data(withJSONObject: payload)
        let (data, response) = try await relaySession.data(for: req)
        let code = (response as? HTTPURLResponse)?.statusCode ?? 0
        guard code == 200 else {
            let msg = (try? JSONObject.decode(data))?["error"] as? String
            throw PlatformError(msg ?? "Relay host returned HTTP \(code).", status: 502)
        }
        if let dict = try? JSONObject.decode(data), let via = dict["via"] as? String, !via.isEmpty {
            return via
        }
        return peerURL.host ?? "peer"
    }

    static func wake(
        mac: String,
        broadcast: String?,
        subnet: String?,
        targetIP: String? = nil,
        onlinePeers: [DesktopPeer],
        localDeviceName: String,
        localLANs: [LANInterface]? = nil,
        localSender: (_ mac: String, _ broadcast: String?) throws -> Void = { mac, bcast in
            try sendMagicPacket(mac: mac, broadcast: bcast)
        },
        relaySender: RelaySender = relayWake
    ) async throws -> WakeResult {
        guard let normalized = normalizeMAC(mac) else {
            throw PlatformError("Invalid MAC address. Expected XX:XX:XX:XX:XX:XX.", status: 400)
        }
        if let broadcast, !broadcast.isEmpty, !isValidBroadcastIPv4(broadcast) {
            throw PlatformError("Invalid broadcast IPv4 address.", status: 400)
        }

        let currentLANs = localLANs ?? activeLANInterfaces()
        let hasTargetSubnet = (subnet?.isEmpty == false) || (targetIP?.isEmpty == false)

        if !hasTargetSubnet || matchesSubnet(interfaces: currentLANs, subnet: subnet, ip: targetIP) {
            try localSender(normalized, broadcast)
            return WakeResult(mac: normalized, via: localDeviceName, relayed: false)
        }

        let relayCandidates = onlinePeers.filter { peer in
            peer.available && peer.url != nil && matchesSubnet(interfaces: peer.lan, subnet: subnet, ip: targetIP)
        }

        var lastRelayError: Error?
        for candidate in relayCandidates {
            guard let url = candidate.url else { continue }
            do {
                let via = try await relaySender(url, normalized, broadcast)
                return WakeResult(mac: normalized, via: via.isEmpty ? candidate.name : via, relayed: true)
            } catch {
                lastRelayError = error
            }
        }

        if let lastRelayError {
            throw lastRelayError
        }
        let subnetLabel = subnet ?? targetIP ?? "target LAN"
        throw PlatformError("Not on \(subnetLabel) and no online TailRemote peer on that LAN is available to relay Wake-on-LAN.", status: 409)
    }

    static func wakeInterfaces(
        _ interfaces: [LANInterface],
        broadcastOverride: String? = nil,
        onlinePeers: [DesktopPeer],
        localDeviceName: String,
        localLANs: [LANInterface]? = nil,
        localSender: (_ mac: String, _ broadcast: String?) throws -> Void = { mac, bcast in
            try sendMagicPacket(mac: mac, broadcast: bcast)
        },
        relaySender: RelaySender = relayWake
    ) async throws -> WakeResult {
        guard !interfaces.isEmpty else {
            throw PlatformError("No cached LAN interfaces available for Wake-on-LAN.", status: 404)
        }
        if let broadcastOverride, !broadcastOverride.isEmpty, !isValidBroadcastIPv4(broadcastOverride) {
            throw PlatformError("Invalid broadcast IPv4 address.", status: 400)
        }

        let currentLANs = localLANs ?? activeLANInterfaces()

        // 1. Prefer any cached interface on a LAN subnet we are directly attached to.
        for iface in interfaces {
            if matchesSubnet(interfaces: currentLANs, subnet: iface.subnet, ip: iface.ip) {
                let bcast = (broadcastOverride?.isEmpty == false) ? broadcastOverride : iface.broadcast
                try localSender(iface.mac, bcast)
                return WakeResult(mac: iface.mac, via: localDeviceName, relayed: false)
            }
        }

        // 2. Otherwise, relay via any online TailRemote peer sharing a subnet with any cached interface.
        var lastRelayError: Error?
        for iface in interfaces {
            let candidates = onlinePeers.filter { peer in
                peer.available && peer.url != nil && matchesSubnet(interfaces: peer.lan, subnet: iface.subnet, ip: iface.ip)
            }
            for candidate in candidates {
                guard let url = candidate.url else { continue }
                let bcast = (broadcastOverride?.isEmpty == false) ? broadcastOverride : iface.broadcast
                do {
                    let via = try await relaySender(url, iface.mac, bcast)
                    return WakeResult(mac: iface.mac, via: via.isEmpty ? candidate.name : via, relayed: true)
                } catch {
                    lastRelayError = error
                }
            }
        }

        if let lastRelayError {
            throw lastRelayError
        }
        let subnets = interfaces.map { $0.subnet.isEmpty ? $0.ip : $0.subnet }.joined(separator: ", ")
        throw PlatformError("Not on \(subnets) and no online TailRemote peer on that LAN is available to relay Wake-on-LAN.", status: 409)
    }

    static func resolveInterfaces(for query: String, cached: CachedPeerWOL?) -> [LANInterface] {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        if let explicitMAC = normalizeMAC(trimmed) {
            if let cached, let matched = cached.lan.first(where: { $0.mac == explicitMAC }) {
                return [matched]
            }
            return []
        }
        return cached?.lan ?? []
    }

    // MARK: - Persistent Peer Cache (SettingsStore)

    static func loadCachedPeers(from url: URL = SettingsStore.defaultURL) -> [String: CachedPeerWOL] {
        guard let raw = SettingsStore.readDictionary(from: url)["wolPeers"] as? [String: Any] else {
            return [:]
        }
        var out: [String: CachedPeerWOL] = [:]
        for (id, value) in raw {
            if let dict = value as? [String: Any], let entry = CachedPeerWOL(id: id, dictionary: dict) {
                out[id] = entry
            }
        }
        return out
    }

    static func cacheOnlinePeers(_ peers: [DesktopPeer], to url: URL = SettingsStore.defaultURL) {
        let updates = peers.filter { $0.available && !$0.lan.isEmpty }
        guard !updates.isEmpty else { return }
        let now = Date().timeIntervalSince1970
        try? SettingsStore.update(at: url) { root in
            var map = (root["wolPeers"] as? [String: Any]) ?? [:]
            for peer in updates {
                guard let primary = peer.lan.first else { continue }
                let entry = CachedPeerWOL(
                    id: peer.id,
                    name: peer.name,
                    dns: peer.url?.host ?? "",
                    deviceType: peer.deviceType,
                    mac: primary.mac,
                    ip: primary.ip,
                    broadcast: primary.broadcast,
                    subnet: primary.subnet,
                    lan: peer.lan,
                    updatedAt: now
                )
                map[peer.id] = entry.dictionary
            }
            root["wolPeers"] = map
        }
    }

    static func findCachedPeer(matching query: String, from url: URL = SettingsStore.defaultURL) -> CachedPeerWOL? {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let peers = Array(loadCachedPeers(from: url).values)
        let lower = trimmed.lowercased()
        if let mac = normalizeMAC(trimmed) {
            return peers.first(where: { $0.mac == mac || $0.lan.contains(where: { $0.mac == mac }) })
        }
        if let exactID = peers.first(where: { $0.id.lowercased() == lower }) { return exactID }
        if let exactName = peers.first(where: { $0.name.lowercased() == lower }) { return exactName }
        if let exactDNS = peers.first(where: { $0.dns.lowercased() == lower }) { return exactDNS }
        if let shortDNS = peers.first(where: { $0.dns.split(separator: ".").first?.lowercased() == lower }) { return shortDNS }
        return peers.first(where: { $0.name.lowercased().contains(lower) || $0.dns.lowercased().contains(lower) })
    }
}
