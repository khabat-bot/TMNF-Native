import CoreGraphics
import Foundation

// Turns the on-screen input events (`GameInputDelegate` in App/Input) into the
// plain DirectInput and Win32 state the core reads (`App/Core/TMNFDInput8.h`,
// `App/Core/TMNFWin32.h`).
//
// The bridge never touches App/Core itself: it calls the C state hooks through
// `GameInputSink`, which tests replace with a fake. It only sends events while
// the game session reports running, and it releases every key, button and the
// pointer when the session stops.

/// The input state calls the game needs.
protocol GameInputSink: AnyObject {
    func setKey(dik: UInt8, down: Bool)
    func setMouseButton(_ button: TmnfMouseButton, down: Bool)
    func setPointer(nx: Float, ny: Float)
    func moveMouse(dx: Int32, dy: Int32)
    func releaseAll()

    // 0.16.24: Win32 keyboard, cursor and message state.
    func setWin32Key(vk: UInt16, dik: UInt8, extended: Bool, down: Bool)
    func sendWin32Char(_ value: UInt32)
    func setWin32Pointer(nx: Float, ny: Float)
    func setWin32MouseButton(_ button: TmnfMouseButton, down: Bool)
    func releaseWin32Input()
}

extension GameInputSink {
    func setWin32Key(vk: UInt16, dik: UInt8, extended: Bool, down: Bool) {}
    func sendWin32Char(_ value: UInt32) {}
    func setWin32Pointer(nx: Float, ny: Float) {}
    func setWin32MouseButton(_ button: TmnfMouseButton, down: Bool) {}
    func releaseWin32Input() {}
}

/// Production sink: the plain C input state from App/Core/TMNFDInput8.h and
/// the Win32 keyboard, cursor and message state from App/Core/TMNFWin32.h.
final class DirectInputSink: GameInputSink {
    func setKey(dik: UInt8, down: Bool) {
        tmnf_dinput8_set_key(dik, down ? 1 : 0)
    }

    func setMouseButton(_ button: TmnfMouseButton, down: Bool) {
        tmnf_dinput8_set_mouse_button(Self.index(of: button), down ? 1 : 0)
    }

    func setPointer(nx: Float, ny: Float) {
        tmnf_dinput8_set_pointer(nx, ny)
    }

    func moveMouse(dx: Int32, dy: Int32) {
        // DirectInput mouse axes are client pixels (the game client follows the
        // D3D9 display mode, 800x600 by default); the bridge counts 1000 units
        // across the client.
        let width = max(1.0, Double(tmnf_d3d9_client_width()))
        let height = max(1.0, Double(tmnf_d3d9_client_height()))
        let px = Int32((Double(dx) * width / 1000.0).rounded())
        let py = Int32((Double(dy) * height / 1000.0).rounded())
        tmnf_dinput8_move_mouse(px, py)
    }

    func releaseAll() {
        tmnf_dinput8_release_all()
    }

    func setWin32Key(vk: UInt16, dik: UInt8, extended: Bool, down: Bool) {
        tmnf_win32_input_key(UInt32(vk), UInt32(dik), extended ? 1 : 0, down ? 1 : 0)
    }

    func sendWin32Char(_ value: UInt32) {
        tmnf_win32_input_char(value)
    }

    func setWin32Pointer(nx: Float, ny: Float) {
        let cx = Double(min(1, max(0, nx)))
        let cy = Double(min(1, max(0, ny)))
        let width = max(1.0, Double(tmnf_d3d9_client_width()))
        let height = max(1.0, Double(tmnf_d3d9_client_height()))
        let x = Int32((cx * (width - 1.0)).rounded())
        let y = Int32((cy * (height - 1.0)).rounded())
        tmnf_win32_input_mouse_move(x, y)
    }

    func setWin32MouseButton(_ button: TmnfMouseButton, down: Bool) {
        tmnf_win32_input_mouse_button(UInt32(Self.index(of: button)), down ? 1 : 0)
    }

    func releaseWin32Input() {
        tmnf_win32_input_release_all()
    }

    /// DIMOFS button byte: left 0, right 1, middle 2.
    static func index(of button: TmnfMouseButton) -> Int32 {
        switch button {
        case .left: return 0
        case .right: return 1
        case .middle: return 2
        }
    }
}

/// Feeds `GameInputDelegate` events to a `GameInputSink`.
///
/// Key events use the IBM PC set 1 scan code and the Windows virtual-key
/// code; extended keys (arrows, Insert, Delete, ...) set the 0x80 bit, the way
/// DirectInput reports them. Pointer positions arrive normalized 0...1 in the
/// view that shows the game; the bridge maps them through the aspect-fit game
/// frame into the 800x600 client so a tap lands on the menu item the user
/// sees, then sends the DirectInput pointer, relative mouse delta, Win32
/// cursor position and message state. All calls happen on the main thread.
@MainActor
final class GameInputBridge: GameInputDelegate {
    private let sink: GameInputSink
    private let isRunning: () -> Bool
    private let log: (String) -> Void
    private var loggedEvents = 0
    private var lastPointer: CGPoint?
    private var heldKeys = Set<UInt8>()
    private var textReleaseTokens: [UInt8: UInt64] = [:]
    private var nextTextReleaseToken: UInt64 = 0

    /// Size of the view that shows the game (points, full screen), reported
    /// by the input layer so taps map through the aspect-fit game frame.
    var viewSize = CGSize(width: 800, height: 600)
    /// The game's window client area (GetClientRect and the menu's coordinate
    /// space). It follows the active D3D9 device, so a resolution changed in
    /// the game's own options updates the pointer mapping too.
    var clientSize: CGSize {
        let w = tmnf_d3d9_client_width()
        let h = tmnf_d3d9_client_height()
        return CGSize(width: CGFloat(w == 0 ? 800 : w), height: CGFloat(h == 0 ? 600 : h))
    }
    /// How many normalized units make one relative mouse unit (0...1 is one
    /// client width, so 1000 units across the width).
    private let relativeScale: CGFloat = 1000
    /// A text character is held for this long, so the game frame loop sees it.
    private let textTapSeconds: TimeInterval = 0.06
    /// Input events logged into the phone log (the path the game layer sees).
    private let maxLoggedEvents = 240

    init(
        sink: GameInputSink,
        isRunning: @escaping () -> Bool,
        log: @escaping (String) -> Void = { _ in }
    ) {
        self.sink = sink
        self.isRunning = isRunning
        self.log = log
    }

    // MARK: Mapping

    /// Maps a point normalized in the game view (0...1, origin top-left) to
    /// the game client area (0...clientSize). The 800x600 game frame is
    /// presented aspect fit in the view (the same fit the Metal presenter
    /// uses), so the menu item under the finger is the one that gets hit.
    static func clientPoint(
        viewPoint: CGPoint,
        viewSize: CGSize,
        clientSize: CGSize
    ) -> CGPoint {
        guard viewSize.width > 0, viewSize.height > 0,
              clientSize.width > 0, clientSize.height > 0 else { return .zero }
        let frameAspect = clientSize.width / clientSize.height
        let viewAspect = viewSize.width / viewSize.height
        var frameW = viewSize.width
        var frameH = viewSize.height
        var frameX: CGFloat = 0
        var frameY: CGFloat = 0
        if viewAspect > frameAspect {
            frameW = viewSize.height * frameAspect
            frameX = (viewSize.width - frameW) / 2
        } else {
            frameH = viewSize.width / frameAspect
            frameY = (viewSize.height - frameH) / 2
        }
        let px = min(1, max(0, viewPoint.x)) * viewSize.width
        let py = min(1, max(0, viewPoint.y)) * viewSize.height
        let x = (px - frameX) / frameW * clientSize.width
        let y = (py - frameY) / frameH * clientSize.height
        return CGPoint(
            x: min(clientSize.width, max(0, x)),
            y: min(clientSize.height, max(0, y))
        )
    }

    // MARK: Keys

    /// DirectInput key code: set 1 scan code, with 0x80 for E0 keys.
    static func dik(for key: TmnfKey) -> UInt8 {
        key.scanCode | (key.extended ? 0x80 : 0)
    }

    func inputKeyDown(_ key: TmnfKey) {
        guard isRunning() else { return }
        let dik = Self.dik(for: key)
        cancelTextRelease(for: dik)
        heldKeys.insert(dik)
        sink.setKey(dik: dik, down: true)
        sink.setWin32Key(vk: key.virtualKey, dik: dik, extended: key.extended, down: true)
        if let ch = Self.char(for: key) {
            sink.sendWin32Char(ch)
        }
        note("key down \(key.name) dik=\(String(format: "0x%02X", dik))")
        note("key \(key.name) vk=0x\(String(key.virtualKey, radix: 16, uppercase: true))")
    }

    func inputKeyUp(_ key: TmnfKey) {
        guard isRunning() else { return }
        let dik = Self.dik(for: key)
        cancelTextRelease(for: dik)
        heldKeys.remove(dik)
        sink.setKey(dik: dik, down: false)
        sink.setWin32Key(vk: key.virtualKey, dik: dik, extended: key.extended, down: false)
        note("key up \(key.name) dik=\(String(format: "0x%02X", dik))")
    }

    /// Printable text: each character becomes a short key press and a Win32
    /// character message. Characters with no DirectInput key still send their
    /// character and are logged.
    func inputText(_ text: String) {
        guard isRunning() else { return }
        for character in text {
            let value = Self.charValue(for: character)
            if let value = value {
                sink.sendWin32Char(value)
            }
            guard let key = Self.key(for: character) else {
                note("text \"\(character)\" has no key")
                continue
            }
            let dik = Self.dik(for: key)
            nextTextReleaseToken &+= 1
            let token = nextTextReleaseToken
            textReleaseTokens[dik] = token
            sink.setKey(dik: dik, down: true)
            sink.setWin32Key(vk: key.virtualKey, dik: dik, extended: key.extended, down: true)
            note("text \(key.name) down dik=\(String(format: "0x%02X", dik)) char=\(String(format: "0x%02X", value ?? 0))")
            DispatchQueue.main.asyncAfter(deadline: .now() + textTapSeconds) { [weak self] in
                guard let self, self.isRunning(), self.textReleaseTokens[dik] == token else { return }
                self.textReleaseTokens.removeValue(forKey: dik)
                if self.heldKeys.contains(dik) { return }
                self.sink.setKey(dik: dik, down: false)
                self.sink.setWin32Key(vk: key.virtualKey, dik: dik, extended: key.extended, down: false)
            }
        }
    }

    /// DirectInput key for one character of typed text.
    static func key(for character: Character) -> TmnfKey? {
        let text = String(character)
        if text == " " { return TmnfKeyCatalog.space }
        if text == "\n" { return TmnfKeyCatalog.enter }
        if text == "\t" { return TmnfKeyCatalog.tab }
        if let scalar = text.uppercased().first,
           let key = TmnfKeyCatalog.key(named: String(scalar)) {
            return key
        }
        let names: [Character: String] = [
            "-": "Minus", "=": "Equal", ",": "Comma", ".": "Period",
            "/": "Slash", ";": "Semicolon", "'": "Quote", "`": "Backquote",
            "[": "BracketLeft", "]": "BracketRight", "\\": "Backslash"
        ]
        if let name = names[character] {
            return TmnfKeyCatalog.key(named: name)
        }
        return nil
    }

    /// WM_CHAR value for one typed character (0x0D for Return).
    static func charValue(for character: Character) -> UInt32? {
        if character == "\n" || character == "\r" { return 0x0D }
        if character == "\t" { return 0x09 }
        guard character.unicodeScalars.count == 1,
              let scalar = character.unicodeScalars.first else { return nil }
        return (scalar.value >= 0x20 && scalar.value <= 0x7E) ? scalar.value : nil
    }

    /// WM_CHAR value of a printable on-screen key (letters, digits, space and
    /// punctuation), so text boxes receive the character too.
    static func char(for key: TmnfKey) -> UInt32? {
        if key.name == "Space" { return 0x20 }
        let punctuation: [String: UInt32] = [
            "Minus": 0x2D, "Equal": 0x3D, "Comma": 0x2C, "Period": 0x2E,
            "Slash": 0x2F, "Semicolon": 0x3B, "Quote": 0x27, "Backquote": 0x60,
            "BracketLeft": 0x5B, "BracketRight": 0x5D, "Backslash": 0x5C
        ]
        if let value = punctuation[key.name] { return value }
        if key.name.count == 1,
           let scalar = key.name.unicodeScalars.first,
           scalar.value >= 0x21, scalar.value <= 0x7E {
            return scalar.value
        }
        return nil
    }

    // MARK: Pointer and mouse

    func inputPointerMove(to position: CGPoint) {
        guard isRunning() else {
            lastPointer = nil
            return
        }
        let clamped = CGPoint(x: min(1, max(0, position.x)), y: min(1, max(0, position.y)))
        let client = Self.clientPoint(viewPoint: clamped, viewSize: viewSize, clientSize: clientSize)
        let nx = Float(client.x / clientSize.width)
        let ny = Float(client.y / clientSize.height)
        sink.setPointer(nx: nx, ny: ny)
        sink.setWin32Pointer(nx: nx, ny: ny)
        // The game cursor starts at the client center; the first move sends
        // the delta from there so relative DirectInput movement lands on the
        // tapped point too.
        let previous = lastPointer ?? CGPoint(x: 0.5, y: 0.5)
        let dx = Int32(((CGFloat(nx) - previous.x) * relativeScale).rounded())
        let dy = Int32(((CGFloat(ny) - previous.y) * relativeScale).rounded())
        if dx != 0 || dy != 0 {
            sink.moveMouse(dx: dx, dy: dy)
            note("pointer \(format(clamped)) move \(dx),\(dy)")
        } else {
            note("pointer \(format(clamped))")
        }
        note("client \(clientText(client))")
        lastPointer = CGPoint(x: CGFloat(nx), y: CGFloat(ny))
    }

    func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool) {
        guard isRunning() else { return }
        sink.setMouseButton(button, down: isDown)
        sink.setWin32MouseButton(button, down: isDown)
        note("mouse \(buttonName(button)) \(isDown ? "down" : "up")")
    }

    // MARK: Release

    /// Releases every key, every mouse button and forgets the pointer.
    func inputReleaseAll() {
        textReleaseTokens.removeAll()
        heldKeys.removeAll()
        sink.releaseAll()
        sink.releaseWin32Input()
        lastPointer = nil
        note("released all")
    }

    /// Releases the input state when the game session ends.
    func releaseAll() {
        inputReleaseAll()
    }

    // MARK: Helpers

    private func cancelTextRelease(for dik: UInt8) {
        textReleaseTokens.removeValue(forKey: dik)
    }

    private func note(_ line: String) {
        guard loggedEvents < maxLoggedEvents else { return }
        loggedEvents += 1
        log("[input] \(line)")
    }

    private func format(_ point: CGPoint) -> String {
        String(format: "%.2f,%.2f", point.x, point.y)
    }

    private func clientText(_ point: CGPoint) -> String {
        "\(Int(point.x.rounded())),\(Int(point.y.rounded()))"
    }

    private func buttonName(_ button: TmnfMouseButton) -> String {
        switch button {
        case .left: return "left"
        case .right: return "right"
        case .middle: return "middle"
        }
    }
}
