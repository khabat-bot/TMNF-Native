import CoreGraphics
import Foundation
import UIKit

// MARK: - Key model

/// What a catalog key does when pressed. Game keys send their scan code and
/// virtual key to the game; the keyboard action keys act on the on-screen
/// input layer instead.
enum TmnfKeyAction: Hashable {
    case gameKey
    /// Paste the clipboard text into the game (the keyboard's Paste key).
    case paste
    /// Close the on-screen keyboard (the keyboard's Done key).
    case done
    /// Toggle cursor mode (laptop-style touchpad and pointer dot).
    case cursorMode
    /// Open or close the on-screen keyboard.
    case typeKeyboard
    /// Hide or show the whole control overlay.
    case hideControls
}

/// A keyboard key that the on-screen controls can press.
///
/// The input layer knows only key names and the two Windows encodings that a
/// Win32 / DirectInput layer needs: the virtual-key code and the scan code.
/// It does not know the interpreter, the game loop or the renderer.
struct TmnfKey: Hashable {
    /// Stable catalog name, for example "F2", "Delete" or "ArrowLeft".
    let name: String
    /// Short text shown on an on-screen button, for example "Del".
    let label: String
    /// Windows virtual-key code (VK_*).
    let virtualKey: UInt16
    /// IBM PC set 1 scan code (the value DirectInput reports).
    let scanCode: UInt8
    /// True when the scan code needs the E0 prefix (arrows, Insert, Delete, ...).
    let extended: Bool
    /// Game key or keyboard action (Paste, Done).
    var action: TmnfKeyAction = .gameKey
}

extension Notification.Name {
    /// Posted when the keyboard's Done key (catalog or panel) is pressed, so
    /// the on-screen keyboard closes.
    static let onScreenKeyboardDone = Notification.Name("tmnf.input.keyboard.done")
}

/// Mouse buttons reported by cursor mode.
enum TmnfMouseButton: Hashable {
    case left
    case right
    case middle
}

/// Touchpad gesture for cursor mode. A drag moves the pointer by the finger
/// movement, in the direction the finger moved (the pointer never jumps to the
/// finger); a short, still touch is a tap. Pure math so tests can check it
/// without UIKit.
struct CursorTouchpad {
    /// Pointer speed multiplier for finger movement.
    var sensitivity: CGFloat = 1.6
    /// A touch that moved less than this is still a tap.
    let tapMoveLimit: CGFloat = 10
    /// A touch that lasted longer than this is not a tap.
    let tapTimeLimit: TimeInterval = 0.45

    private var lastPoint: CGPoint = .zero
    private var movedDistance: CGFloat = 0
    private var startTime: TimeInterval = 0
    private(set) var isActive = false

    mutating func began(at point: CGPoint, time: TimeInterval) {
        isActive = true
        lastPoint = point
        movedDistance = 0
        startTime = time
    }

    /// Normalized pointer delta for the finger movement since the last call
    /// (0...1 is the view size, same direction as the finger).
    mutating func dragDelta(to point: CGPoint, in size: CGSize) -> CGPoint? {
        guard isActive else { return nil }
        let width = max(1, size.width)
        let height = max(1, size.height)
        let dx = point.x - lastPoint.x
        let dy = point.y - lastPoint.y
        lastPoint = point
        movedDistance += hypot(dx, dy)
        return CGPoint(x: dx / width * sensitivity, y: dy / height * sensitivity)
    }

    /// True when the touch that began with `began` and ends at `point`/`time`
    /// was a tap (no real movement and short).
    func isTap(at point: CGPoint, time: TimeInterval) -> Bool {
        guard isActive else { return false }
        let travel = movedDistance + hypot(point.x - lastPoint.x, point.y - lastPoint.y)
        return travel < tapMoveLimit && (time - startTime) < tapTimeLimit
    }

    mutating func ended() {
        isActive = false
        movedDistance = 0
    }
}

// MARK: - Key catalog

/// Names, labels, virtual-key codes and scan codes for every key the controls
/// can use. `parse` turns short user text such as "F2", "Del" or "left" into a key.
enum TmnfKeyCatalog {
    private static func k(_ name: String, _ label: String, _ vk: UInt16, _ sc: UInt8, _ ext: Bool = false) -> TmnfKey {
        TmnfKey(name: name, label: label, virtualKey: vk, scanCode: sc, extended: ext)
    }

    static let arrowLeft = k("ArrowLeft", "◀", 0x25, 0x4B, true)
    static let arrowUp = k("ArrowUp", "▲", 0x26, 0x48, true)
    static let arrowRight = k("ArrowRight", "▶", 0x27, 0x4D, true)
    static let arrowDown = k("ArrowDown", "▼", 0x28, 0x50, true)
    static let escape = k("Escape", "Esc", 0x1B, 0x01)
    static let enter = k("Enter", "Enter", 0x0D, 0x1C)
    static let tab = k("Tab", "Tab", 0x09, 0x0F)
    static let space = k("Space", "Space", 0x20, 0x39)
    static let backspace = k("Backspace", "⌫", 0x08, 0x0E)
    static let delete = k("Delete", "Del", 0x2E, 0x53, true)
    static let f2 = k("F2", "F2", 0x71, 0x3C)
    /// The on-screen keyboard's Paste key: pastes the clipboard text.
    static let paste = TmnfKey(name: "Paste", label: "Paste", virtualKey: 0, scanCode: 0,
                               extended: false, action: .paste)
    /// The on-screen keyboard's Done key: closes the keyboard.
    static let done = TmnfKey(name: "Done", label: "Done", virtualKey: 0, scanCode: 0,
                              extended: false, action: .done)
    /// Cursor mode toggle (the Menu's Cursor action, addable as a key).
    static let cursorMode = TmnfKey(name: "Cursor", label: "Cursor", virtualKey: 0, scanCode: 0,
                                    extended: false, action: .cursorMode)
    /// On-screen keyboard toggle (the Menu's Type action, addable as a key).
    static let typeKey = TmnfKey(name: "Type", label: "Type", virtualKey: 0, scanCode: 0,
                                 extended: false, action: .typeKeyboard)
    /// Hide/show the whole control overlay (the Menu's Hide action).
    static let hideControls = TmnfKey(name: "Hide", label: "Hide", virtualKey: 0, scanCode: 0,
                                      extended: false, action: .hideControls)

    static let all: [TmnfKey] = {
        var keys: [TmnfKey] = [
            arrowLeft, arrowUp, arrowRight, arrowDown,
            escape, enter, tab, space, backspace, delete,
            k("Insert", "Ins", 0x2D, 0x52, true),
            k("Home", "Home", 0x24, 0x47, true),
            k("End", "End", 0x23, 0x4F, true),
            k("PageUp", "PgUp", 0x21, 0x49, true),
            k("PageDown", "PgDn", 0x22, 0x51, true),
            k("ShiftLeft", "Shift", 0x10, 0x2A),
            k("ShiftRight", "Shift", 0x10, 0x36),
            k("ControlLeft", "Ctrl", 0x11, 0x1D),
            k("ControlRight", "Ctrl", 0x11, 0x1D, true),
            k("AltLeft", "Alt", 0x12, 0x38),
            k("AltRight", "Alt", 0x12, 0x38, true),
            k("CapsLock", "Caps", 0x14, 0x3A),
            k("Minus", "-", 0xBD, 0x0C),
            k("Equal", "=", 0xBB, 0x0D),
            k("BracketLeft", "[", 0xDB, 0x1A),
            k("BracketRight", "]", 0xDD, 0x1B),
            k("Backslash", "\\", 0xDC, 0x2B),
            k("Semicolon", ";", 0xBA, 0x27),
            k("Quote", "'", 0xDE, 0x28),
            k("Backquote", "`", 0xC0, 0x29),
            k("Comma", ",", 0xBC, 0x33),
            k("Period", ".", 0xBE, 0x34),
            k("Slash", "/", 0xBF, 0x35)
        ]

        // Function keys F1...F12 (VK 0x70...0x7B, scan 0x3B...0x44, 0x57, 0x58).
        for n in 1...12 {
            let vk = UInt16(0x70 + n - 1)
            let sc: UInt8 = n <= 10 ? UInt8(0x3B + n - 1) : (n == 11 ? 0x57 : 0x58)
            keys.append(k("F\(n)", "F\(n)", vk, sc))
        }

        // Letters, in scan-code order: QWERTY row, ASDF row, ZXCV row.
        let letterOrder = "QWERTYUIOPASDFGHJKLZXCVBNM"
        let letterScans: [UInt8] = [
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19,
            0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
            0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32
        ]
        for (i, scalar) in letterOrder.unicodeScalars.enumerated() where i < letterScans.count {
            let name = String(scalar)
            keys.append(k(name, name, UInt16(scalar.value), letterScans[i]))
        }

        // Digit row 1...0.
        let digitOrder = "1234567890"
        let digitScans: [UInt8] = [0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B]
        for (i, scalar) in digitOrder.unicodeScalars.enumerated() where i < digitScans.count {
            let name = String(scalar)
            keys.append(k(name, name, UInt16(scalar.value), digitScans[i]))
        }

        // Numpad.
        let numpad: [(String, String, UInt16, UInt8, Bool)] = [
            ("Numpad0", "Num0", 0x60, 0x52, false),
            ("Numpad1", "Num1", 0x61, 0x4F, false),
            ("Numpad2", "Num2", 0x62, 0x50, false),
            ("Numpad3", "Num3", 0x63, 0x51, false),
            ("Numpad4", "Num4", 0x64, 0x4B, false),
            ("Numpad5", "Num5", 0x65, 0x4C, false),
            ("Numpad6", "Num6", 0x66, 0x4D, false),
            ("Numpad7", "Num7", 0x67, 0x47, false),
            ("Numpad8", "Num8", 0x68, 0x48, false),
            ("Numpad9", "Num9", 0x69, 0x49, false),
            ("NumpadMultiply", "Num*", 0x6A, 0x37, false),
            ("NumpadAdd", "Num+", 0x6B, 0x4E, false),
            ("NumpadSubtract", "Num-", 0x6D, 0x4A, false),
            ("NumpadDecimal", "Num.", 0x6E, 0x53, false),
            ("NumpadDivide", "Num/", 0x6F, 0x35, true),
            ("NumpadEnter", "NumEnter", 0x0D, 0x1C, true)
        ]
        for item in numpad {
            keys.append(k(item.0, item.1, item.2, item.3, item.4))
        }

        // On-screen keyboard actions and the Cursor / Type / Hide controls are
        // in the catalog too, so they can be added as custom on-screen buttons
        // from the controls menu / key picker (Tab, Enter and Backspace are
        // already listed above).
        keys.append(contentsOf: [paste, done, cursorMode, typeKey, hideControls])
        return keys
    }()

    private static let byName: [String: TmnfKey] = {
        var table: [String: TmnfKey] = [:]
        for key in all where table[key.name] == nil {
            table[key.name] = key
        }
        return table
    }()

    private static let byVirtualKey: [UInt16: TmnfKey] = {
        var table: [UInt16: TmnfKey] = [:]
        for key in all where table[key.virtualKey] == nil {
            table[key.virtualKey] = key
        }
        return table
    }()

    private static let aliases: [String: String] = [
        "up": "ArrowUp", "arrowup": "ArrowUp", "↑": "ArrowUp",
        "down": "ArrowDown", "arrowdown": "ArrowDown", "↓": "ArrowDown",
        "left": "ArrowLeft", "arrowleft": "ArrowLeft", "←": "ArrowLeft",
        "right": "ArrowRight", "arrowright": "ArrowRight", "→": "ArrowRight",
        "enter": "Enter", "return": "Enter",
        "esc": "Escape", "escape": "Escape",
        "space": "Space", "spacebar": "Space",
        "tab": "Tab",
        "backspace": "Backspace", "bksp": "Backspace",
        "paste": "Paste",
        "done": "Done",
        "cursor": "Cursor",
        "type": "Type",
        "hide": "Hide",
        "delete": "Delete", "del": "Delete",
        "insert": "Insert", "ins": "Insert",
        "home": "Home", "end": "End",
        "pageup": "PageUp", "pgup": "PageUp",
        "pagedown": "PageDown", "pgdn": "PageDown",
        "shift": "ShiftLeft",
        "ctrl": "ControlLeft", "control": "ControlLeft",
        "alt": "AltLeft", "option": "AltLeft",
        "caps": "CapsLock", "capslock": "CapsLock",
        "numpadenter": "NumpadEnter",
        "minus": "Minus", "equal": "Equal", "comma": "Comma",
        "period": "Period", "slash": "Slash", "semicolon": "Semicolon",
        "quote": "Quote", "backquote": "Backquote",
        "bracketleft": "BracketLeft", "bracketright": "BracketRight",
        "backslash": "Backslash"
    ]

    static func key(named name: String) -> TmnfKey? {
        byName[name]
    }

    static func key(virtualKey: UInt16) -> TmnfKey? {
        byVirtualKey[virtualKey]
    }

    /// Parses short user text: "F2", "Del", "Esc", "Enter", "left", "a", "7",
    /// or an exact catalog name such as "ArrowLeft" or "Numpad5".
    static func parse(_ raw: String) -> TmnfKey? {
        let text = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !text.isEmpty else { return nil }
        if let direct = byName[text] { return direct }
        let lower = text.lowercased()
        if let lowerKey = byName[lower] { return lowerKey }
        if let name = aliases[lower], let key = byName[name] { return key }
        if lower.hasPrefix("f"), let n = Int(lower.dropFirst()), n >= 1, n <= 12 {
            return byName["F\(n)"]
        }
        if text.count == 1, let key = byName[text.uppercased()] {
            return key
        }
        return nil
    }
}

// MARK: - Delegate and router

/// Receives input events from the on-screen controls.
///
/// Every method is called on the main thread. The input layer never calls the
/// interpreter or the renderer directly; the game layer implements this
/// protocol (or sets the closures on `GameInputRouter`) and turns the events
/// into Win32 messages, key state or DirectInput state.
protocol GameInputDelegate: AnyObject {
    /// A key went down. A key that two fingers hold sends `inputKeyDown` once.
    func inputKeyDown(_ key: TmnfKey)
    /// A key went up. Sent only when the last finger on the key lifts.
    func inputKeyUp(_ key: TmnfKey)
    /// Printable text from the on-screen keyboard, one string per change
    /// (use one WM_CHAR per character).
    func inputText(_ text: String)
    /// New pointer position for cursor mode, normalized 0...1 in the game
    /// view, origin top-left.
    func inputPointerMove(to position: CGPoint)
    /// A mouse button went down or up at the current pointer position.
    func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool)
    /// All held keys and buttons were released (mode change, view removed).
    func inputReleaseAll()
}

extension GameInputDelegate {
    func inputKeyDown(_ key: TmnfKey) {}
    func inputKeyUp(_ key: TmnfKey) {}
    func inputText(_ text: String) {}
    func inputPointerMove(to position: CGPoint) {}
    func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool) {}
    func inputReleaseAll() {}
}

/// Collects input from the touch controls, the on-screen keyboard and cursor
/// mode and forwards it to one delegate or to closures.
///
/// The router keeps a small amount of state that the game layer can read at
/// any time: `heldKeys`, `pointerPosition` and `isDown(_:)`. All calls happen
/// on the main thread.
final class GameInputRouter {
    weak var delegate: GameInputDelegate?

    /// Closure alternatives to `delegate`. Set only the ones you need.
    var onKeyDown: ((TmnfKey) -> Void)?
    var onKeyUp: ((TmnfKey) -> Void)?
    var onText: ((String) -> Void)?
    var onPointerMove: ((CGPoint) -> Void)?
    var onMouseButton: ((TmnfMouseButton, Bool) -> Void)?
    /// Action keys that act on the input model (Cursor, Type, Hide).
    var onActionKey: ((TmnfKey) -> Void)?

    private var holdCounts: [TmnfKey: Int] = [:]
    private(set) var heldKeys: Set<TmnfKey> = []
    private var buttonsDown: [TmnfMouseButton: Bool] = [:]
    private(set) var pointerPosition = CGPoint(x: 0.5, y: 0.5)

    /// Delay between the down and the up of a tap or a click. A frame loop
    /// that polls key state needs at least one frame with the key down; slow
    /// frames (a level load or a heavy race frame) can take 100 ms or more,
    /// so the hold is long enough to span a couple of frames.
    var tapHoldTime: TimeInterval = 0.18

    func isDown(_ key: TmnfKey) -> Bool {
        holdCounts[key, default: 0] > 0
    }

    func isDown(_ button: TmnfMouseButton) -> Bool {
        buttonsDown[button] ?? false
    }

    // MARK: Keys

    func keyDown(_ key: TmnfKey) {
        switch key.action {
        case .paste:
            pasteClipboard()
            return
        case .done:
            NotificationCenter.default.post(name: .onScreenKeyboardDone, object: nil)
            return
        case .cursorMode, .typeKeyboard, .hideControls:
            onActionKey?(key)
            return
        case .gameKey:
            break
        }
        let count = holdCounts[key, default: 0]
        holdCounts[key] = count + 1
        guard count == 0 else { return }
        heldKeys.insert(key)
        delegate?.inputKeyDown(key)
        onKeyDown?(key)
    }

    /// True when the key holds its state while a finger stays on the button
    /// (game keys); keyboard action keys (Paste, Done) act once on press.
    func isHoldable(_ key: TmnfKey) -> Bool {
        key.action == .gameKey
    }

    private func pasteClipboard() {
        guard let pasted = UIPasteboard.general.string, !pasted.isEmpty else { return }
        let singleLine = pasted
            .replacingOccurrences(of: "\r", with: "")
            .replacingOccurrences(of: "\n", with: " ")
        sendText(singleLine)
    }

    func keyUp(_ key: TmnfKey) {
        guard let count = holdCounts[key], count > 0 else { return }
        if count > 1 {
            holdCounts[key] = count - 1
            return
        }
        holdCounts.removeValue(forKey: key)
        heldKeys.remove(key)
        delegate?.inputKeyUp(key)
        onKeyUp?(key)
    }

    /// Press and release a key after `hold` seconds.
    func tap(_ key: TmnfKey, hold: TimeInterval? = nil) {
        keyDown(key)
        let delay = hold ?? tapHoldTime
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            self?.keyUp(key)
        }
    }

    /// Send printable text (one string per keyboard change).
    func sendText(_ text: String) {
        guard !text.isEmpty else { return }
        delegate?.inputText(text)
        onText?(text)
    }

    // MARK: Pointer and mouse buttons

    /// Move the pointer by a normalized delta.
    func movePointer(dx: CGFloat, dy: CGFloat) {
        setPointer(CGPoint(x: pointerPosition.x + dx, y: pointerPosition.y + dy))
    }

    /// Set the pointer to a normalized position (0...1 on both axes).
    func setPointer(_ position: CGPoint) {
        let clamped = CGPoint(
            x: min(1, max(0, position.x)),
            y: min(1, max(0, position.y))
        )
        pointerPosition = clamped
        delegate?.inputPointerMove(to: clamped)
        onPointerMove?(clamped)
    }

    func setMouseButton(_ button: TmnfMouseButton, down: Bool) {
        guard isDown(button) != down else { return }
        buttonsDown[button] = down
        delegate?.inputMouseButton(button, isDown: down)
        onMouseButton?(button, down)
    }

    /// Press and release a mouse button at the current pointer position.
    func click(_ button: TmnfMouseButton = .left, hold: TimeInterval? = nil) {
        setMouseButton(button, down: true)
        let delay = hold ?? tapHoldTime
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            self?.setMouseButton(button, down: false)
        }
    }

    // MARK: Release

    /// Release every held key and mouse button. Use this when a menu opens,
    /// the mode changes or the game view goes away.
    func releaseAll() {
        let keys = heldKeys
        let downButtons = buttonsDown.filter { $0.value }.map { $0.key }
        holdCounts.removeAll()
        heldKeys.removeAll()
        for key in keys {
            delegate?.inputKeyUp(key)
            onKeyUp?(key)
        }
        for button in downButtons {
            buttonsDown[button] = false
            delegate?.inputMouseButton(button, isDown: false)
            onMouseButton?(button, false)
        }
        delegate?.inputReleaseAll()
    }
}
