import AppKit
import Foundation

/// Agent- and script-friendly CLI entrypoint embedded inside the TailRemote binary.
/// Invoked when the executable receives a known subcommand (e.g. `tailremote status --json`).
enum TailRemoteCLI {
    private static let subcommands: Set<String> = [
        "start", "stop", "open", "url", "status", "devices", "display", "direct", "help", "--help", "-h"
    ]

    static func shouldHandle(_ args: [String]) -> Bool {
        guard args.count >= 2 else { return false }
        let first = args[1]
        if first == "--daemon" || first == "--headless" || first.hasPrefix("-psn_") {
            return false
        }
        return subcommands.contains(first)
    }

    static func run(_ args: [String]) -> Never {
        let cmd = args[1]
        let rest = Array(args.dropFirst(2))
        let asJSON = rest.contains("--json")

        let code: Int32
        switch cmd {
        case "help", "--help", "-h":
            printHelp()
            code = 0
        case "start":
            code = runStart(args: rest, asJSON: asJSON)
        case "stop":
            code = runStop(asJSON: asJSON)
        case "open":
            code = runOpen(asJSON: asJSON)
        case "url":
            code = runURL()
        case "status":
            code = runStatus(asJSON: asJSON)
        case "devices":
            code = runDevices(asJSON: asJSON)
        case "display":
            code = runDisplay(args: rest, asJSON: asJSON)
        case "direct":
            code = runDirect(args: rest, asJSON: asJSON)
        default:
            printHelp()
            code = 2
        }
        exit(code)
    }

    private static func printHelp() {
        print("""
        TailRemote — Remote desktop over Tailscale

        Usage:
          tailremote start [--headless] [--json]   Launch host in background and wait until ready
          tailremote open [--json]                 Open the TailRemote desktop window
          tailremote stop [--json]                 Stop the running TailRemote host
          tailremote url                           Print this device's HTTPS remote desktop URL
          tailremote status [--json]               Show host status, URL, permissions, and displays
          tailremote devices [--json]              List online TailRemote desktops on your Tailnet
          tailremote display add --width W --height H [--hidpi] [--json]
                                                   Create a virtual display
          tailremote display remove [--json]       Remove the virtual display
          tailremote direct on [--port N] [--json] Enable Direct Network (LAN / VPN) listener
          tailremote direct off [--json]           Disable Direct Network listener
          tailremote direct rotate-token [--json]  Generate a new Direct Network access token
          tailremote --help                        Show this help message

        Troubleshooting & agent guide: https://tailremote.com/SKILL.md
        """)
    }

    // MARK: - Commands

    private static func runStart(args: [String], asJSON: Bool) -> Int32 {
        if let status = fetchStatus(), status["url"] as? String != nil {
            return emitStatus(status, asJSON: asJSON)
        }

        let appURL = resolveAppBundleURL()
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        // Always launch headless from CLI unless explicitly omitted? CLI start defaults to headless
        // so agents and scripts never steal window focus.
        proc.arguments = ["-g", "-a", appURL.path, "--args", "--headless"]
        do {
            try proc.run()
            proc.waitUntilExit()
        } catch {
            return fail("Could not launch TailRemote: \(error.localizedDescription)", asJSON: asJSON)
        }

        // Wait up to 15 seconds for HTTP server + Tailscale Serve URL to become ready.
        var lastStatus: [String: Any]?
        for _ in 0..<60 {
            if let status = fetchStatus() {
                lastStatus = status
                if let url = status["url"] as? String, !url.isEmpty {
                    return emitStatus(status, asJSON: asJSON)
                }
                if let err = status["networkError"] as? String, !err.isEmpty {
                    return emitStatus(status, asJSON: asJSON)
                }
            }
            Thread.sleep(forTimeInterval: 0.25)
        }
        if let lastStatus {
            return emitStatus(lastStatus, asJSON: asJSON)
        }
        return fail("Timed out waiting for TailRemote host on 127.0.0.1:17581.", asJSON: asJSON)
    }

    private static func runOpen(asJSON: Bool) -> Int32 {
        let appURL = resolveAppBundleURL()
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        proc.arguments = ["-a", appURL.path]
        do {
            try proc.run()
            proc.waitUntilExit()
        } catch {
            return fail("Could not open TailRemote window: \(error.localizedDescription)", asJSON: asJSON)
        }
        guard proc.terminationStatus == 0 else {
            return fail("Could not open TailRemote window.", asJSON: asJSON)
        }
        if asJSON {
            printJSON(["opened": true])
        } else {
            print("Opened TailRemote window.")
        }
        return 0
    }

    private static func runStop(asJSON: Bool) -> Int32 {
        let running = NSRunningApplication.runningApplications(withBundleIdentifier: "com.reddawn.tailremote")
        let myPID = ProcessInfo.processInfo.processIdentifier
        var stopped = 0
        for app in running where app.processIdentifier != myPID {
            if app.terminate() { stopped += 1 }
        }
        if asJSON {
            printJSON(["stopped": stopped > 0, "count": stopped])
        } else {
            print(stopped > 0 ? "Stopped TailRemote." : "TailRemote is not running.")
        }
        return 0
    }

    private static func runURL() -> Int32 {
        guard let status = fetchStatus() else {
            fputs("TailRemote is not running. Run `tailremote start` first.\n", stderr)
            return 1
        }
        guard let url = status["url"] as? String, !url.isEmpty else {
            let reason = (status["networkError"] as? String) ?? "Tailscale HTTPS URL is not ready yet."
            fputs("\(reason)\n", stderr)
            return 1
        }
        print(url)
        return 0
    }

    private static func runStatus(asJSON: Bool) -> Int32 {
        guard let status = fetchStatus() else {
            if asJSON {
                printJSON([
                    "running": false,
                    "ready": false,
                    "actionRequired": ["Run `tailremote start` to launch the host."]
                ])
                return 1
            }
            fputs("TailRemote is not running. Run `tailremote start` to launch it.\n", stderr)
            return 1
        }
        return emitStatus(status, asJSON: asJSON)
    }

    private static func runDevices(asJSON: Bool) -> Int32 {
        let sem = DispatchSemaphore(value: 0)
        var discovered: [[String: Any]] = []
        var failure: String?

        Task {
            do {
                let nodes = try await TSAccess.peers()
                let peers = try await PeerDiscovery.discover(recent: [:])
                let byID = Dictionary(uniqueKeysWithValues: nodes.map { ($0.ID, $0) })
                discovered = peers.map { peer in
                    let node = byID[peer.id]
                    var row: [String: Any] = [
                        "id": peer.id,
                        "name": peer.name,
                        "online": peer.available,
                        "os": node?.OS ?? ""
                    ]
                    if let url = node?.url?.absoluteString {
                        row["url"] = url
                    }
                    if let ms = peer.latencyMs {
                        row["latencyMs"] = ms
                    }
                    if let path = peer.networkPath {
                        row["networkPath"] = path
                    }
                    return row
                }
            } catch {
                failure = error.localizedDescription
            }
            sem.signal()
        }
        sem.wait()

        if let failure {
            return fail(failure, asJSON: asJSON)
        }
        if asJSON {
            printJSON(["devices": discovered])
            return 0
        }
        if discovered.isEmpty {
            print("No other TailRemote devices online.")
            return 0
        }
        for device in discovered {
            let name = device["name"] as? String ?? "Unknown"
            let online = (device["online"] as? Bool) == true ? "online" : "offline"
            let url = device["url"] as? String ?? ""
            print("\(name)\t\(online)\t\(url)")
        }
        return 0
    }

    private static func runDisplay(args: [String], asJSON: Bool) -> Int32 {
        guard let action = args.first else {
            return fail("Usage: tailremote display add --width W --height H [--hidpi] | remove", asJSON: asJSON)
        }
        switch action {
        case "add":
            let width = intFlag("--width", in: args) ?? 1920
            let height = intFlag("--height", in: args) ?? 1080
            let hiDPI = args.contains("--hidpi")
            let body: [String: Any] = ["width": width, "height": height, "hiDPI": hiDPI]
            let result = localRequest(method: "POST", path: "/api/displays", body: body)
            guard case .response(let code, let data) = result, code == 200, let data,
                  let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
                if case .transportError(let msg) = result { return fail(msg, asJSON: asJSON) }
                if case .response(_, let data) = result, let err = extractError(data) { return fail(err, asJSON: asJSON) }
                return fail("Could not create virtual display.", asJSON: asJSON)
            }
            if asJSON {
                printJSON(obj)
            } else {
                let w = obj["width"] as? Int ?? width
                let h = obj["height"] as? Int ?? height
                let pw = obj["pixelWidth"] as? Int ?? w
                let ph = obj["pixelHeight"] as? Int ?? h
                print("Created virtual display: \(w)×\(h) (\(pw)×\(ph) px)")
            }
            return 0

        case "remove":
            guard let status = fetchStatus(),
                  let displays = status["displays"] as? [[String: Any]],
                  let virtual = displays.first(where: { ($0["isVirtual"] as? Bool) == true }),
                  let id = virtual["id"] as? String else {
                return fail("No virtual display is active.", asJSON: asJSON)
            }
            let result = localRequest(method: "DELETE", path: "/api/displays/\(id)", body: nil)
            guard case .response(let code, _) = result, code == 200 else {
                if case .transportError(let msg) = result { return fail(msg, asJSON: asJSON) }
                if case .response(_, let data) = result, let err = extractError(data) { return fail(err, asJSON: asJSON) }
                return fail("Could not remove virtual display.", asJSON: asJSON)
            }
            if asJSON {
                printJSON(["removed": true, "id": id])
            } else {
                print("Removed virtual display.")
            }
            return 0

        default:
            return fail("Unknown display subcommand: \(action)", asJSON: asJSON)
        }
    }

    private static func runDirect(args: [String], asJSON: Bool) -> Int32 {
        guard let action = args.first else {
            return fail("Usage: tailremote direct on [--port N] | off | rotate-token [--json]", asJSON: asJSON)
        }
        var payload: [String: Any] = [:]
        switch action {
        case "on":
            payload["enabled"] = true
            if let port = intFlag("--port", in: args) {
                payload["port"] = port
            }
        case "off":
            payload["enabled"] = false
        case "rotate-token":
            payload["rotateToken"] = true
        default:
            return fail("Unknown direct subcommand: \(action)", asJSON: asJSON)
        }

        let result = localRequest(method: "POST", path: "/api/direct", body: payload, timeout: 10)
        switch result {
        case .notRunning:
            // Host is not running; persist directly to settings.json for next launch.
            var cfg = SettingsStore.loadDirectNetwork()
            if let enabled = payload["enabled"] as? Bool { cfg.enabled = enabled }
            if let port = payload["port"] as? Int {
                guard (1024...65535).contains(port), port != Int(TSAccess.localPort), port != TSAccess.remotePort else {
                    return fail("Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", asJSON: asJSON)
                }
                cfg.port = UInt16(port)
            }
            if (payload["rotateToken"] as? Bool) == true || (cfg.enabled && cfg.token.isEmpty) {
                cfg.token = DirectNetworkConfig.generateToken()
            }
            do {
                try SettingsStore.saveDirectNetwork(cfg)
            } catch {
                return fail(error.localizedDescription, asJSON: asJSON)
            }
            let ifaces = DirectNetwork.interfaces()
            let urls = ifaces.map { DirectNetwork.shareURL(ip: $0.address, port: cfg.port, token: cfg.token) }
            if asJSON {
                printJSON([
                    "enabled": cfg.enabled,
                    "port": Int(cfg.port),
                    "token": cfg.token,
                    "urls": urls,
                    "hostRunning": false
                ])
            } else {
                print("Direct Network \(cfg.enabled ? "enabled" : "disabled") (port \(cfg.port); starts on next `tailremote start`).")
                if cfg.enabled, let first = urls.first { print("URL: \(first)") }
            }
            return 0
        case .transportError(let message):
            return fail(message, asJSON: asJSON)
        case .response(let code, let data):
            guard code == 200, let data,
                  let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
                return fail(extractError(data) ?? "Could not update Direct Network settings.", asJSON: asJSON)
            }
            if asJSON {
                printJSON(obj)
            } else {
                let enabled = (obj["enabled"] as? Bool) == true
                let port = obj["port"] as? Int ?? Int(DirectNetworkConfig.defaultPort)
                print("Direct Network: \(enabled ? "enabled" : "disabled") (port \(port))")
                if enabled, let urls = obj["urls"] as? [String] {
                    for u in urls { print("  \(u)") }
                }
            }
            return 0
        }
    }

    // MARK: - Helpers

    private static func emitStatus(_ status: [String: Any], asJSON: Bool) -> Int32 {
        let screenRecording = (status["screenRecording"] as? Bool) == true
        let accessibility = (status["accessibility"] as? Bool) == true
        let url = status["url"] as? String
        let networkError = status["networkError"] as? String
        let displays = status["displays"] as? [[String: Any]] ?? []
        let direct = status["direct"] as? [String: Any]
        let directEnabled = (direct?["enabled"] as? Bool) == true
        let directURLs = direct?["urls"] as? [String] ?? []
        let directPort = direct?["port"] as? Int ?? Int(DirectNetworkConfig.defaultPort)

        var actions: [String] = []
        if !screenRecording {
            actions.append("Enable Screen Recording for TailRemote in System Settings → Privacy & Security → Screen Recording.")
        }
        if !accessibility {
            actions.append("Enable Accessibility for TailRemote in System Settings → Privacy & Security → Accessibility.")
        }
        let tailscaleReady = url?.isEmpty == false && networkError == nil
        let directReady = directEnabled && direct?["listening"] as? Bool == true && !directURLs.isEmpty && direct?["error"] == nil
        if !tailscaleReady && !directReady {
            actions.append((direct?["error"] as? String) ?? networkError ?? "Connect Tailscale and enable HTTPS on your tailnet, or enable Direct Network (`tailremote direct on`).")
        }
        if displays.isEmpty {
            actions.append("No display detected. Run `tailremote display add --width 1920 --height 1080 --hidpi` to create a virtual display.")
        }

        let ready = actions.isEmpty
        var hints: [String] = []
        if let sessions = status["sessions"] as? [[String: Any]] {
            let relayedRegions = Array(Set(sessions.compactMap { sess -> String? in
                guard let path = sess["networkPath"] as? String, path.hasPrefix("relay:") else { return nil }
                return String(path.dropFirst(6)).trimmingCharacters(in: .whitespacesAndNewlines)
            })).sorted()
            if !relayedRegions.isEmpty {
                let label = relayedRegions.compactMap { $0.isEmpty ? nil : $0 }.joined(separator: ", ")
                let derp = label.isEmpty ? "DERP" : "DERP (\(label))"
                hints.append("Active session is relayed via \(derp). Run `tailscale netcheck` and check proxy bypass (Tailscale app, 100.64.0.0/10, fd7a:115c:a1e0::/48), IPv6, or router UPnP/NAT-PMP.")
            }
        }
        if asJSON {
            var enriched = status
            if let networkError, !networkError.isEmpty {
                enriched["tailscaleError"] = networkError
            }
            if directReady { enriched.removeValue(forKey: "networkError") }
            enriched["running"] = true
            enriched["ready"] = ready
            enriched["actionRequired"] = actions
            if !hints.isEmpty {
                enriched["hints"] = hints
            }
            if !actions.isEmpty || !hints.isEmpty {
                enriched["helpUrl"] = "https://tailremote.com/SKILL.md"
            }
            printJSON(enriched)
            return 0
        }

        let name = status["name"] as? String ?? "Mac"
        print("Device:   \(name)")
        print("Status:   \(ready ? "Ready" : "Action required")")
        print("URL:      \(url ?? "(unavailable)")")
        if directEnabled {
            print("Direct:   enabled (port \(directPort))")
            for u in directURLs {
                print("          \(u)")
            }
        } else {
            print("Direct:   disabled")
        }
        print("Displays: \(displays.count)")
        print("Sessions: \(status["connections"] as? Int ?? 0)")
        if !actions.isEmpty {
            print("\nAction required:")
            for item in actions {
                print("  - \(item)")
            }
        }
        if !hints.isEmpty {
            print("\nHints:")
            for item in hints {
                print("  - \(item)")
            }
        }
        return 0
    }

    private enum LocalRequestResult {
        case response(Int, Data?)
        case notRunning
        case transportError(String)
    }

    private static func fetchStatus() -> [String: Any]? {
        guard case .response(let code, let data) = localRequest(method: "GET", path: "/api/status", body: nil),
              code == 200, let data else { return nil }
        return try? JSONSerialization.jsonObject(with: data) as? [String: Any]
    }

    private static func localRequest(method: String, path: String, body: [String: Any]?, timeout: TimeInterval = 5) -> LocalRequestResult {
        guard let url = URL(string: "http://127.0.0.1:17581\(path)") else { return .transportError("Invalid local API URL.") }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: timeout)
        req.httpMethod = method
        if method != "GET" && method != "HEAD" {
            req.setValue("http://127.0.0.1:17581", forHTTPHeaderField: "Origin")
        }
        if let body, let encoded = try? JSONSerialization.data(withJSONObject: body) {
            req.httpBody = encoded
            req.setValue("application/json", forHTTPHeaderField: "Content-Type")
        }
        let sem = DispatchSemaphore(value: 0)
        var result: LocalRequestResult = .transportError("Could not reach local TailRemote host.")
        URLSession.shared.dataTask(with: req) { data, response, error in
            if let http = response as? HTTPURLResponse {
                result = .response(http.statusCode, data)
            } else if let urlErr = error as? URLError, urlErr.code == .cannotConnectToHost {
                result = .notRunning
            } else {
                result = .transportError(error?.localizedDescription ?? "Could not reach local TailRemote host.")
            }
            sem.signal()
        }.resume()
        sem.wait()
        return result
    }

    private static func resolveAppBundleURL() -> URL {
        // Walk up from Contents/MacOS/TailRemote to TailRemote.app using the real executable path
        // (CommandLine.arguments[0] is bare "tailremote" when invoked through a PATH symlink).
        if let exec = Bundle.main.executableURL?.resolvingSymlinksInPath() {
            let bundle = exec.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            if bundle.pathExtension == "app" {
                return bundle
            }
        }
        let bundleURL = Bundle.main.bundleURL.resolvingSymlinksInPath()
        if bundleURL.pathExtension == "app" {
            return bundleURL
        }
        let systemApp = URL(fileURLWithPath: "/Applications/TailRemote.app")
        if FileManager.default.fileExists(atPath: systemApp.path) {
            return systemApp
        }
        return FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Applications/TailRemote.app")
    }

    private static func intFlag(_ flag: String, in args: [String]) -> Int? {
        guard let idx = args.firstIndex(of: flag), idx + 1 < args.count else { return nil }
        return Int(args[idx + 1])
    }

    private static func extractError(_ data: Data?) -> String? {
        guard let data,
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let err = obj["error"] as? String else { return nil }
        return err
    }

    private static func fail(_ message: String, asJSON: Bool) -> Int32 {
        if asJSON {
            printJSON(["error": message])
        } else {
            fputs("Error: \(message)\n", stderr)
        }
        return 1
    }

    private static func printJSON(_ obj: Any) {
        if let data = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys]),
           let text = String(data: data, encoding: .utf8) {
            print(text)
        }
    }
}
