import AppKit
import Carbon

@MainActor
final class PlatformInputSession: NSObject {
    private let sessionID = UUID().uuidString
    private var display: CGDirectDisplayID
    private var bounds: CGRect
    private var keysDown: Set<CGKeyCode> = []
    private var buttonsDown: Set<CGMouseButton> = []
    private var pinchLocation: CGPoint?
    private var forwardedToDaemon = false
    private var lastPointerSeq: UInt64 = 0

    init(display: CGDirectDisplayID) {
        self.display = display
        bounds = CGDisplayBounds(display)
        super.init()
        NotificationCenter.default.addObserver(self, selector: #selector(updateBounds),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
    }

    @objc private func updateBounds(_ notification: Notification) {
        bounds = CGDisplayBounds(display)
    }

    func setDisplay(_ newDisplay: CGDirectDisplayID) {
        guard newDisplay != display else { return }
        releaseHeld()
        display = newDisplay
        bounds = CGDisplayBounds(newDisplay)
    }

    func releaseHeld() {
        if let pinchLocation { postMagnify(at: pinchLocation, phase: 4, amount: 0) }
        pinchLocation = nil
        for key in keysDown {
            let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false)
            if Self.modifierKeys.contains(key) { event?.type = .flagsChanged }
            event?.flags = []
            event?.post(tap: .cghidEventTap)
        }
        keysDown.removeAll()
        if !buttonsDown.isEmpty, let point = CGEvent(source: nil)?.location {
            for button in buttonsDown {
                let up: CGEventType = button == .left ? .leftMouseUp : button == .right ? .rightMouseUp : .otherMouseUp
                CGEvent(mouseEventSource: nil, mouseType: up, mouseCursorPosition: point, mouseButton: button)?.post(tap: .cghidEventTap)
            }
        }
        buttonsDown.removeAll()
        if forwardedToDaemon {
            forwardedToDaemon = false
            PrivilegedInputClient.shared.release(sessionID: sessionID)
        }
    }

    /// The session selects the display. Coordinates are normalized within its captured image.
    func handle(_ data: Data) {
        if IsSecureEventInputEnabled(),
           PrivilegedInputClient.shared.forward(sessionID: sessionID, display: display, data: data) {
            forwardedToDaemon = true
            return
        }
        handleDirect(data)
    }

    func handleDirect(_ data: Data) {
        guard let message = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
        switch message["type"] as? String {
        case "pointer":
            guard let point = point(from: message),
                  let action = message["action"] as? String else { return }
            let buttons = message["buttons"] as? Int ?? 0
            let seq: UInt64 = (message["seq"] as? Int).flatMap { $0 > 0 ? UInt64($0) : nil } ?? 0
            if seq > 0 {
                if action == "move" && buttons == 0 && seq <= lastPointerSeq { return }
                if seq > lastPointerSeq { lastPointerSeq = seq }
            }
            let button: CGMouseButton
            let type: CGEventType
            if action == "move" {
                if buttons & 1 != 0 { (button, type) = (.left, .leftMouseDragged) }
                else if buttons & 2 != 0 { (button, type) = (.right, .rightMouseDragged) }
                else if buttons & 4 != 0 { (button, type) = (.center, .otherMouseDragged) }
                else { (button, type) = (.left, .mouseMoved) }
            } else {
                guard action == "down" || action == "up" else { return }
                let down = action == "down"
                switch message["button"] as? Int {
                case 0: (button, type) = (.left, down ? .leftMouseDown : .leftMouseUp)
                case 1: (button, type) = (.center, down ? .otherMouseDown : .otherMouseUp)
                case 2: (button, type) = (.right, down ? .rightMouseDown : .rightMouseUp)
                default: return
                }
            }
            guard let event = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: point, mouseButton: button) else { return }
            if action != "move" {
                if action == "down" { buttonsDown.insert(button) } else { buttonsDown.remove(button) }
                event.setIntegerValueField(.mouseEventClickState, value: Int64(message["clickCount"] as? Int ?? 1))
            }
            event.flags = flags(from: message)
            event.post(tap: .cghidEventTap)

        case "magnify":
            guard let point = point(from: message),
                  let amount = message["amount"] as? Double, amount.isFinite else { return }
            switch message["phase"] as? String {
            case "begin":
                pinchLocation = point
                postMagnify(at: point, phase: 1, amount: 0)
            case "change" where pinchLocation != nil:
                pinchLocation = point
                postMagnify(at: point, phase: 2, amount: amount)
            case "end" where pinchLocation != nil:
                postMagnify(at: point, phase: 4, amount: 0)
                pinchLocation = nil
            default:
                return
            }

        case "wheel":
            guard let point = point(from: message),
                  let dx = message["dx"] as? Double, let dy = message["dy"] as? Double,
                  let event = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2,
                                      wheel1: wheelDelta(dy), wheel2: wheelDelta(dx), wheel3: 0) else { return }
            event.location = point
            event.flags = flags(from: message)
            event.post(tap: .cghidEventTap)

        case "key":
            guard let code = message["code"] as? String, let key = Self.keyCodes[code],
                  let action = message["action"] as? String, action == "down" || action == "up",
                  let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: action == "down") else { return }
            if action == "down" { keysDown.insert(key) } else { keysDown.remove(key) }
            if Self.modifierKeys.contains(key) { event.type = .flagsChanged }
            event.flags = flags(from: message)
            if message["repeat"] as? Bool == true { event.setIntegerValueField(.keyboardEventAutorepeat, value: 1) }
            event.post(tap: .cghidEventTap)

        case "text":
            guard let text = message["text"] as? String else { return }
            for character in text {
                let units = Array(String(character).utf16)
                for down in [true, false] {
                    guard let event = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: down) else { return }
                    event.flags = []
                    event.keyboardSetUnicodeString(stringLength: units.count, unicodeString: units)
                    event.post(tap: .cghidEventTap)
                }
            }
        default:
            return
        }
    }

    private func postMagnify(at point: CGPoint, phase: Int64, amount: Double) {
        // CoreGraphics gesture fields used by WebKit's macOS event tests.
        guard let event = CGEvent(source: nil) else { return }
        event.type = CGEventType(rawValue: 29)!
        event.location = point
        event.setIntegerValueField(CGEventField(rawValue: 110)!, value: 8)
        event.setIntegerValueField(CGEventField(rawValue: 132)!, value: phase)
        event.setDoubleValueField(CGEventField(rawValue: 113)!, value: amount)
        event.post(tap: .cghidEventTap)
    }

    private func point(from message: [String: Any]) -> CGPoint? {
        guard let x = message["x"] as? Double, let y = message["y"] as? Double else { return nil }
        // Quartz takes global points with a top-left origin, even on a Retina screen.
        guard !bounds.isEmpty else { return nil }
        return CGPoint(x: bounds.minX + min(max(x, 0), 1) * (bounds.width - 1),
                       y: bounds.minY + min(max(y, 0), 1) * (bounds.height - 1))
    }

    private func wheelDelta(_ webDelta: Double) -> Int32 {
        // DOM deltas increase down/right. Quartz wheel deltas increase up/left.
        Int32(min(max(-webDelta.rounded(), Double(Int32.min)), Double(Int32.max)))
    }

    private func flags(from message: [String: Any]) -> CGEventFlags {
        let bits = message["modifiers"] as? Int ?? 0
        var flags: CGEventFlags = []
        if bits & 1 != 0 { flags.insert(.maskShift) }
        if bits & 2 != 0 { flags.insert(.maskControl) }
        if bits & 4 != 0 { flags.insert(.maskAlternate) }
        if bits & 8 != 0 { flags.insert(.maskCommand) }
        if bits & 16 != 0 { flags.insert(.maskAlphaShift) }
        return flags
    }

    private static let modifierKeys: Set<CGKeyCode> = Set(0x36...0x3F)

    // DOM physical key codes mapped to HIToolbox's virtual hardware codes (Events.h).
    private static let keyCodes: [String: CGKeyCode] = [
        "KeyA":0x00, "KeyS":0x01, "KeyD":0x02, "KeyF":0x03, "KeyH":0x04, "KeyG":0x05,
        "KeyZ":0x06, "KeyX":0x07, "KeyC":0x08, "KeyV":0x09, "IntlBackslash":0x0A,
        "KeyB":0x0B, "KeyQ":0x0C, "KeyW":0x0D, "KeyE":0x0E, "KeyR":0x0F, "KeyY":0x10,
        "KeyT":0x11, "Digit1":0x12, "Digit2":0x13, "Digit3":0x14, "Digit4":0x15,
        "Digit6":0x16, "Digit5":0x17, "Equal":0x18, "Digit9":0x19, "Digit7":0x1A,
        "Minus":0x1B, "Digit8":0x1C, "Digit0":0x1D, "BracketRight":0x1E, "KeyO":0x1F,
        "KeyU":0x20, "BracketLeft":0x21, "KeyI":0x22, "KeyP":0x23, "Enter":0x24,
        "KeyL":0x25, "KeyJ":0x26, "Quote":0x27, "KeyK":0x28, "Semicolon":0x29,
        "Backslash":0x2A, "Comma":0x2B, "Slash":0x2C, "KeyN":0x2D, "KeyM":0x2E,
        "Period":0x2F, "Tab":0x30, "Space":0x31, "Backquote":0x32, "Backspace":0x33,
        "Escape":0x35, "MetaRight":0x36, "MetaLeft":0x37, "ShiftLeft":0x38, "CapsLock":0x39,
        "AltLeft":0x3A, "ControlLeft":0x3B, "ShiftRight":0x3C, "AltRight":0x3D,
        "ControlRight":0x3E, "Fn":0x3F, "F17":0x40, "NumpadDecimal":0x41,
        "NumpadMultiply":0x43, "NumpadAdd":0x45, "NumLock":0x47, "AudioVolumeUp":0x48,
        "AudioVolumeDown":0x49, "AudioVolumeMute":0x4A, "NumpadDivide":0x4B,
        "NumpadEnter":0x4C, "NumpadSubtract":0x4E, "F18":0x4F, "F19":0x50,
        "NumpadEqual":0x51, "Numpad0":0x52, "Numpad1":0x53, "Numpad2":0x54,
        "Numpad3":0x55, "Numpad4":0x56, "Numpad5":0x57, "Numpad6":0x58,
        "Numpad7":0x59, "F20":0x5A, "Numpad8":0x5B, "Numpad9":0x5C, "IntlYen":0x5D,
        "IntlRo":0x5E, "NumpadComma":0x5F, "F5":0x60, "F6":0x61, "F7":0x62,
        "F3":0x63, "F8":0x64, "F9":0x65, "Lang2":0x66, "F11":0x67, "Lang1":0x68,
        "F13":0x69, "F16":0x6A, "F14":0x6B, "F10":0x6D, "F12":0x6F, "F15":0x71,
        "Insert":0x72, "Help":0x72, "Home":0x73, "PageUp":0x74, "Delete":0x75,
        "F4":0x76, "End":0x77, "F2":0x78, "PageDown":0x79, "F1":0x7A, "ArrowLeft":0x7B,
        "ArrowRight":0x7C, "ArrowDown":0x7D, "ArrowUp":0x7E,
    ]
}
