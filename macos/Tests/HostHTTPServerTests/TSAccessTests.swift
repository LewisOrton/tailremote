import Foundation
import XCTest
@testable import TailRemote

final class TSAccessTests: XCTestCase {
    private var tempDir: URL!

    override func setUpWithError() throws {
        tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("TSAccessTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        if let tempDir {
            try? FileManager.default.removeItem(at: tempDir)
        }
    }

    private func makeScript(named name: String, body: String) throws -> String {
        let url = tempDir.appendingPathComponent(name)
        try Data(body.utf8).write(to: url)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
        return url.path
    }

    func testResolveExecutableSkipsStaleWrapperAndBrokenSymlink() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/Tailscale").path
        let staleWrapper = try makeScript(
            named: "stale-tailscale",
            body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n"
        )
        let brokenSymlink = tempDir.appendingPathComponent("broken-link").path
        try FileManager.default.createSymbolicLink(atPath: brokenSymlink, withDestinationPath: missingTarget)

        let exit126Wrapper = try makeScript(
            named: "denied-tailscale",
            body: "#!/bin/sh\nexit 126\n"
        )
        let workingCLI = try makeScript(
            named: "working-tailscale",
            body: "#!/bin/sh\necho '1.98.1'\nexit 0\n"
        )

        let resolved = try TSAccess.resolveExecutable(candidates: [
            staleWrapper,
            brokenSymlink,
            exit126Wrapper,
            workingCLI
        ])
        XCTAssertEqual(resolved, workingCLI)
    }

    func testResolveExecutableThrowsInstallMessageWhenOnlyStaleWrapperExists() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/Tailscale").path
        let staleWrapper = try makeScript(
            named: "stale-tailscale",
            body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n"
        )

        XCTAssertThrowsError(try TSAccess.resolveExecutable(candidates: [staleWrapper])) { error in
            XCTAssertTrue(error.localizedDescription.contains("Install and connect Tailscale"))
        }
    }

    func testAITroubleshootPromptFormatAndRedaction() {
        let zhPrompt = AITroubleshoot.buildPrompt(
            context: "Direct Network",
            error: "bind failed for http://192.168.1.2:7444/?token=secret123&foo=bar",
            status: "token=anotherSecret port=7444",
            langCode: "zh-Hans",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(zhPrompt.hasPrefix("参考 https://tailremote.com/SKILL.md 排查以下问题："))
        XCTAssertTrue(zhPrompt.contains("平台: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(zhPrompt.contains("版本: 1.2.3"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted>&foo=bar"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted> port=7444"))
        XCTAssertFalse(zhPrompt.contains("secret123"))
        XCTAssertFalse(zhPrompt.contains("anotherSecret"))

        let enPrompt = AITroubleshoot.buildPrompt(
            context: "Tailscale host setup",
            error: "exit code 127",
            status: "offline",
            langCode: "en",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(enPrompt.hasPrefix("Troubleshoot this issue using https://tailremote.com/SKILL.md:"))
        XCTAssertTrue(enPrompt.contains("Platform: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(enPrompt.contains("Version: 1.2.3"))
        XCTAssertTrue(enPrompt.contains("Error: exit code 127"))
    }

    func testValidateStatusOfflineSelfWithValidIPAndDNSThrowsReconnecting() throws {
        let json = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "mac.tail12345.ts.net.",
            "OS": "macOS",
            "Online": false,
            "TailscaleIPs": ["100.64.0.1"]
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(json.utf8))) { error in
            guard let accessError = error as? TSAccess.AccessError else {
                return XCTFail("Expected TSAccess.AccessError, got \(error)")
            }
            XCTAssertEqual(accessError, .reconnecting)
            XCTAssertTrue(accessError.isTransient)
            XCTAssertEqual(accessError.localizedDescription, "Tailscale is reconnecting...")
            XCTAssertFalse(accessError.localizedDescription.contains("A Tailscale address and DNS name are required for HTTPS."))
            XCTAssertTrue(AITroubleshoot.isSimpleTailscalePrerequisite(accessError.localizedDescription))
        }
    }

    func testValidateStatusMissingIPOrDNSThrowsHTTPSConfigError() throws {
        let missingIP = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "mac.tail12345.ts.net.",
            "OS": "macOS",
            "Online": true,
            "TailscaleIPs": []
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(missingIP.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "A Tailscale address and DNS name are required for HTTPS.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }

        let missingDNS = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "",
            "OS": "macOS",
            "Online": true,
            "TailscaleIPs": ["100.64.0.1"]
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(missingDNS.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "A Tailscale address and DNS name are required for HTTPS.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }
    }

    func testValidateStatusStartingBackendIsTransientReconnecting() throws {
        let starting = #"{"BackendState":"Starting"}"#
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(starting.utf8))) { error in
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
            XCTAssertTrue(TSAccess.isTransientError(error))
        }

        let stopped = #"{"BackendState":"Stopped"}"#
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(stopped.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "Connect to Tailscale.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }
    }

    func testConnectWithGraceRecoversSilentlyOnSingleTransientFailureWhileConnected() async throws {
        let expected = TSAccess(
            url: URL(string: "https://mac.tail12345.ts.net:7443")!,
            addresses: ["100.64.0.1"],
            peers: []
        )
        var attempts = 0
        var sleeps: [Duration] = []

        let result = try await TSAccess.connectWithGrace(
            wasConnected: true,
            graceDelay: .milliseconds(5),
            connect: {
                attempts += 1
                if attempts == 1 {
                    throw TSAccess.AccessError.reconnecting
                }
                return expected
            },
            sleep: { duration in
                sleeps.append(duration)
            }
        )

        XCTAssertEqual(attempts, 2)
        XCTAssertEqual(sleeps, [.milliseconds(5)])
        XCTAssertEqual(result.url, expected.url)
        XCTAssertEqual(result.addresses, expected.addresses)
    }

    func testConnectWithGraceSurfacesErrorOnConsecutiveTransientFailures() async {
        var attempts = 0
        var sleeps: [Duration] = []

        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    attempts += 1
                    throw TSAccess.AccessError.reconnecting
                },
                sleep: { duration in
                    sleeps.append(duration)
                }
            )
            XCTFail("Expected consecutive transient failures to throw")
        } catch {
            XCTAssertEqual(attempts, 2)
            XCTAssertEqual(sleeps, [.milliseconds(5)])
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
        }
    }

    func testConnectWithGraceDoesNotRetryWhenDisconnectedOrNonTransient() async {
        var disconnectedAttempts = 0
        var disconnectedSleeps = 0
        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: false,
                graceDelay: .milliseconds(5),
                connect: {
                    disconnectedAttempts += 1
                    throw TSAccess.AccessError.reconnecting
                },
                sleep: { _ in disconnectedSleeps += 1 }
            )
            XCTFail("Expected error when not previously connected")
        } catch {
            XCTAssertEqual(disconnectedAttempts, 1)
            XCTAssertEqual(disconnectedSleeps, 0)
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
        }

        var nonTransientAttempts = 0
        var nonTransientSleeps = 0
        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    nonTransientAttempts += 1
                    throw TSAccess.AccessError("Connect to Tailscale.")
                },
                sleep: { _ in nonTransientSleeps += 1 }
            )
            XCTFail("Expected non-transient error to throw immediately")
        } catch {
            XCTAssertEqual(nonTransientAttempts, 1)
            XCTAssertEqual(nonTransientSleeps, 0)
            XCTAssertEqual(error.localizedDescription, "Connect to Tailscale.")
        }
    }
}
