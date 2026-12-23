import CoreGraphics
import Foundation

// Turns the on-screen input events (`GameInputDelegate` in App/Input) into the
// plain DirectInput state the Win32 core reads (`App/Core/TMNFDInput8.h`).
//
// The bridge never touches App/Core itself: it calls the C state hooks through
// `GameInputSink`, which tests replace with a fake. It only sends events while
// the game session reports running, and it releases every key, button and the
// pointer when the session stops.

/// The DirectInput state calls the game needs.
protocol GameInputSink: AnyObject {
    func setKey(dik: UInt8, down: Bool)
    func setMouseButton(_ button: TmnfMouseButton, down: Bool)
    func setPointer(nx: Float, ny: Float)
    func moveMouse(dx: Int32, dy: Int32)
    func releaseAll()
}

/// Production sink: the plain C input state from App/Core/TMNFDInput8.h.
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
        tmnf_dinput8_move_mouse(dx, dy)
    }

    func releaseAll() {
        tmnf_dinput8_release_all()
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
/// Key events use the IBM PC set 1 scan code; extended keys (arrows, Insert,
/// Delete, ...) set the 0x80 bit, the way DirectInput reports them. Pointer
/// positions are normalized 0...1 with the origin top-left; a drag also sends
/// the relative mouse delta. All calls happen on the main thread.
@MainActor
final class GameInputBridge: GameInputDelegate {
    private let sink: GameInputSink
    private let isRunning: () -> Bool
    private let log: (String) -> Void
    private var loggedEvents = 0
    private var lastPointer: CGPoint?

    /// How many normalized units make one relative mouse unit (0...1 is one
    /// screen width, so 1000 units across the width).
    private let relativeScale: CGFloat = 1000
    /// A text character is held for this long, so the game frame loop sees it.
    private let textTapSeconds: TimeInterval = 0.06

    init(
        sink: GameInputSink,
        isRunning: @escaping () -> Bool,
        log: @escaping (String) -> Void = { _ in }
    ) {
        self.sink = sink
        self.isRunning = isRunning
        self.log = log
    }

    // MARK: Keys

    /// DirectInput key code: set 1 scan code, with 0x80 for E0 keys.
    static func dik(for key: TmnfKey) -> UInt8 {
        key.scanCode | (key.extended ? 0x80 : 0)
    }

    func inputKeyDown(_ key: TmnfKey) {
        guard isRunning() else { return }
        sink.setKey(dik: Self.dik(for: key), down: true)
        note("key down \(key.name) dik=\(String(format: "0x%02X", Self.dik(for: key)))")
    }

    func inputKeyUp(_ key: TmnfKey) {
        guard isRunning() else { return }
        sink.setKey(dik: Self.dik(for: key), down: false)
        note("key up \(key.name) dik=\(String(format: "0x%02X", Self.dik(for: key)))")
    }

    /// Printable text: each character becomes a short key press. Characters
    /// with no DirectInput key are logged and skipped.
    func inputText(_ text: String) {
        guard isRunning() else { return }
        for character in text {
            guard let key = Self.key(for: character) else {
                note("text \"\(character)\" has no key")
                continue
            }
            let dik = Self.dik(for: key)
            sink.setKey(dik: dik, down: true)
            note("text \(key.name) down dik=\(String(format: "0x%02X", dik))")
            DispatchQueue.main.asyncAfter(deadline: .now() + textTapSeconds) { [weak self] in
                guard let self, self.isRunning() else { return }
                self.sink.setKey(dik: dik, down: false)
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

    // MARK: Pointer and mouse

    func inputPointerMove(to position: CGPoint) {
        guard isRunning() else {
            lastPointer = position
            return
        }
        let clamped = CGPoint(x: min(1, max(0, position.x)), y: min(1, max(0, position.y)))
        sink.setPointer(nx: Float(clamped.x), ny: Float(clamped.y))
        if let last = lastPointer {
            let dx = Int32(((clamped.x - last.x) * relativeScale).rounded())
            let dy = Int32(((clamped.y - last.y) * relativeScale).rounded())
            if dx != 0 || dy != 0 {
                sink.moveMouse(dx: dx, dy: dy)
                note("pointer \(format(clamped)) move \(dx),\(dy)")
            }
        } else {
            note("pointer \(format(clamped))")
        }
        lastPointer = clamped
    }

    func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool) {
        guard isRunning() else { return }
        sink.setMouseButton(button, down: isDown)
        note("mouse \(buttonName(button)) \(isDown ? "down" : "up")")
    }

    // MARK: Release

    /// Releases every key, every mouse button and forgets the pointer.
    func inputReleaseAll() {
        sink.releaseAll()
        lastPointer = nil
        note("released all")
    }

    /// Releases the input state when the game session ends.
    func releaseAll() {
        inputReleaseAll()
    }

    // MARK: Helpers

    private func note(_ line: String) {
        guard loggedEvents < 24 else { return }
        loggedEvents += 1
        log("[input] \(line)")
    }

    private func format(_ point: CGPoint) -> String {
        String(format: "%.2f,%.2f", point.x, point.y)
    }

    private func buttonName(_ button: TmnfMouseButton) -> String {
        switch button {
        case .left: return "left"
        case .right: return "right"
        case .middle: return "middle"
        }
    }
}