import AppKit
import Foundation
import UniformTypeIdentifiers

/// Manages bidirectional clipboard sync and tokenized file transfers on macOS.
@MainActor
final class PlatformTransfer {
    struct DownloadEntry {
        let url: URL
        let name: String
        let size: Int64
    }

    static let maxClipboardTextBytes = 2 * 1024 * 1024
    private static let clipboardFileTTL: TimeInterval = 24 * 60 * 60
    private var timer: Timer?
    private var lastChangeCount = NSPasteboard.general.changeCount
    private var downloads: [String: DownloadEntry] = [:]
    private var downloadOrder: [String] = []
    var onClipboardEvent: ((String) -> Void)?

    func setWatching(_ active: Bool) {
        if active {
            Self.pruneOldClipboardFiles()
            guard timer == nil else { return }
            lastChangeCount = NSPasteboard.general.changeCount
            timer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
                Task { @MainActor in self?.pollPasteboard() }
            }
        } else {
            timer?.invalidate()
            timer = nil
        }
    }

    func clipboardText() -> String {
        guard let text = NSPasteboard.general.string(forType: .string),
              text.utf8.count <= Self.maxClipboardTextBytes else { return "" }
        return text
    }

    func setClipboardText(_ text: String) throws {
        try setClipboardContent(text: text, html: nil)
    }

    func setClipboardContent(text: String?, html: String?) throws {
        let textBytes = text?.utf8.count ?? 0
        let htmlBytes = html?.utf8.count ?? 0
        guard textBytes <= Self.maxClipboardTextBytes,
              htmlBytes <= Self.maxClipboardTextBytes,
              textBytes + htmlBytes <= Self.maxClipboardTextBytes else {
            throw PlatformError("Clipboard content exceeds 2 MB limit.", status: 413)
        }
        let pb = NSPasteboard.general
        pb.clearContents()
        if let html, !html.isEmpty {
            pb.setString(html, forType: .html)
        }
        if let text, !text.isEmpty {
            pb.setString(text, forType: .string)
        } else if (html == nil || html?.isEmpty == true), let text {
            pb.setString(text, forType: .string)
        }
        lastChangeCount = pb.changeCount
    }

    func setClipboardFiles(_ filenames: [String]) throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("TailRemoteClipboard", isDirectory: true)
        var urls: [URL] = []
        for name in filenames {
            guard !name.isEmpty, name != ".", name != "..",
                  !name.contains("/"), !name.contains("\\"),
                  URL(fileURLWithPath: name).lastPathComponent == name else { continue }
            let url = dir.appendingPathComponent(name)
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir), !isDir.boolValue {
                urls.append(url)
            }
        }
        guard !urls.isEmpty else {
            throw PlatformError("No valid clipboard files.", status: 400)
        }
        let pb = NSPasteboard.general
        pb.clearContents()
        // For a single PNG/JPEG screenshot, also place image representation so chat/design apps paste inline.
        if urls.count == 1,
           ["png", "jpg", "jpeg", "webp", "gif"].contains(urls[0].pathExtension.lowercased()),
           let image = NSImage(contentsOf: urls[0]) {
            pb.writeObjects([image, urls[0] as NSURL])
        } else {
            pb.writeObjects(urls.map { $0 as NSURL })
        }
        lastChangeCount = pb.changeCount
    }

    func createUploadFile(filename rawName: String, destination: String) throws -> (url: URL, handle: FileHandle) {
        let sanitized = Self.sanitizeFilename(rawName)
        let dir: URL
        switch destination {
        case "desktop":
            dir = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask)[0]
        case "clipboard":
            dir = FileManager.default.temporaryDirectory.appendingPathComponent("TailRemoteClipboard", isDirectory: true)
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            Self.pruneOldClipboardFiles()
        default:
            dir = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask)[0]
        }
        return try Self.createExclusiveFile(in: dir, filename: sanitized)
    }

    func download(for token: String) -> DownloadEntry? {
        downloads[token]
    }

    static func htmlContainsMedia(_ html: String) -> Bool {
        html.range(
            of: #"<(?:img|svg|picture|canvas|video|object)\b|data:image/"#,
            options: [.regularExpression, .caseInsensitive]
        ) != nil
    }

    func pollPasteboard() {
        let pb = NSPasteboard.general
        let current = pb.changeCount
        guard current != lastChangeCount else { return }
        lastChangeCount = current

        // Check for copied file URL first (Finder ⌘C).
        if let urls = pb.readObjects(forClasses: [NSURL.self], options: [.urlReadingFileURLsOnly: true]) as? [URL],
           let first = urls.first {
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: first.path, isDirectory: &isDir), !isDir.boolValue,
               let attrs = try? FileManager.default.attributesOfItem(atPath: first.path),
               let size = attrs[.size] as? Int64, size > 0 {
                let token = UUID().uuidString
                let entry = DownloadEntry(url: first, name: first.lastPathComponent, size: size)
                // Keep at most 8 recent download tokens in strict FIFO order.
                while downloadOrder.count >= 8 {
                    let oldest = downloadOrder.removeFirst()
                    downloads.removeValue(forKey: oldest)
                }
                downloads[token] = entry
                downloadOrder.append(token)
                emit(["type": "clipboard-file", "name": entry.name, "size": entry.size, "token": token])
                return
            }
        }

        // Preserve images, rich HTML containing media, and non-text clipboards without downgrading to plain text.
        let types = pb.types ?? []
        let hasImageOrAttachment = types.contains { type in
            type == .png || type == .tiff || type == .pdf || type == .rtfd ||
            UTType(type.rawValue)?.conforms(to: .image) == true
        }
        let htmlHasMedia = !hasImageOrAttachment && (pb.string(forType: .html).map(Self.htmlContainsMedia) == true)
        let text = pb.string(forType: .string)
        let hasNonEmptyText = text.map { !$0.isEmpty } ?? false
        if hasImageOrAttachment || htmlHasMedia || (!types.isEmpty && !hasNonEmptyText) {
            emit(["type": "clipboard-rich"])
            return
        }

        // Otherwise check plain text (up to 2 MB).
        if let text, !text.isEmpty, text.utf8.count <= Self.maxClipboardTextBytes {
            if text.utf8.count <= 64 * 1024 {
                emit(["type": "clipboard-text", "text": text])
            } else {
                emit(["type": "clipboard-text", "fetch": true])
            }
        }
    }

    private func emit(_ payload: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: payload),
              let json = String(data: data, encoding: .utf8) else { return }
        onClipboardEvent?(json)
    }

    private static func pruneOldClipboardFiles() {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("TailRemoteClipboard", isDirectory: true)
        guard let items = try? FileManager.default.contentsOfDirectory(
            at: dir, includingPropertiesForKeys: [.contentModificationDateKey], options: .skipsHiddenFiles
        ) else { return }
        let cutoff = Date().addingTimeInterval(-clipboardFileTTL)
        for url in items {
            let mtime = (try? url.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            if mtime < cutoff {
                try? FileManager.default.removeItem(at: url)
            }
        }
    }

    private static func sanitizeFilename(_ raw: String) -> String {
        let decoded = raw.removingPercentEncoding ?? raw
        let base = URL(fileURLWithPath: decoded).lastPathComponent
            .replacingOccurrences(of: "/", with: "_")
            .replacingOccurrences(of: ":", with: "_")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        if base.isEmpty || base == "." || base == ".." {
            return "file-\(Int(Date().timeIntervalSince1970))"
        }
        return base
    }

    private static func createExclusiveFile(in directory: URL, filename: String) throws -> (url: URL, handle: FileHandle) {
        func tryOpen(_ candidate: URL) throws -> FileHandle? {
            let fd = Darwin.open(candidate.path, O_WRONLY | O_CREAT | O_EXCL, 0o644)
            if fd >= 0 {
                return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
            }
            if errno == EEXIST { return nil }
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }

        let initial = directory.appendingPathComponent(filename)
        if let handle = try tryOpen(initial) { return (initial, handle) }

        let ext = initial.pathExtension
        let stem = ext.isEmpty ? filename : String(filename.dropLast(ext.count + 1))
        for i in 1...999 {
            let nextName = ext.isEmpty ? "\(stem) (\(i))" : "\(stem) (\(i)).\(ext)"
            let next = directory.appendingPathComponent(nextName)
            if let handle = try tryOpen(next) { return (next, handle) }
        }
        let fallback = directory.appendingPathComponent("\(UUID().uuidString)-\(filename)")
        guard let handle = try tryOpen(fallback) else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(EEXIST))
        }
        return (fallback, handle)
    }
}
