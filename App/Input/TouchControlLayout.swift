import CoreGraphics
import Foundation

/// Limits for the on-screen buttons. Sizes are points on screen; the spec
/// stores them as a fraction of the view height so the layout works on other
/// devices.
enum TouchControlLimits {
    static let minSide: CGFloat = 36
    static let maxSide: CGFloat = 320
    static let minOpacity: CGFloat = 0.15
    static let maxOpacity: CGFloat = 1
    static let defaultSizeFraction: CGFloat = 0.16
    /// Touch margin around a button that still counts as a hit, in points.
    static let touchSlop: CGFloat = 8
}

/// One customizable on-screen button.
///
/// Positions and sizes are fractions of the view: `cx` and `cy` are the button
/// center (0...1), `size` is the side length divided by the view height.
struct TouchButtonSpec: Codable, Equatable, Identifiable {
    var id: String
    var label: String
    var keyName: String
    var cx: CGFloat
    var cy: CGFloat
    var size: CGFloat
    var opacity: CGFloat
    /// Tap-only buttons (menu keys) send a short press and release. Other
    /// buttons hold the key while a finger is on them.
    var tapOnly: Bool

    var key: TmnfKey? {
        TmnfKeyCatalog.key(named: keyName)
    }

    static func defaults() -> [TouchButtonSpec] {
        [
            // Driving keys at the bottom corners.
            TouchButtonSpec(id: "steerLeft", label: "◀", keyName: "ArrowLeft", cx: 0.075, cy: 0.82, size: 0.21, opacity: 1, tapOnly: false),
            TouchButtonSpec(id: "steerRight", label: "▶", keyName: "ArrowRight", cx: 0.215, cy: 0.82, size: 0.21, opacity: 1, tapOnly: false),
            TouchButtonSpec(id: "gas", label: "GAS", keyName: "ArrowUp", cx: 0.925, cy: 0.82, size: 0.21, opacity: 1, tapOnly: false),
            TouchButtonSpec(id: "brake", label: "BRAKE", keyName: "ArrowDown", cx: 0.80, cy: 0.86, size: 0.17, opacity: 1, tapOnly: false),
            // Menu keys at the top left.
            TouchButtonSpec(id: "menuF2", label: "F2", keyName: "F2", cx: 0.075, cy: 0.10, size: 0.13, opacity: 1, tapOnly: true),
            TouchButtonSpec(id: "menuEsc", label: "Esc", keyName: "Escape", cx: 0.175, cy: 0.10, size: 0.13, opacity: 1, tapOnly: true),
            TouchButtonSpec(id: "menuEnter", label: "Enter", keyName: "Enter", cx: 0.30, cy: 0.10, size: 0.15, opacity: 1, tapOnly: true),
            TouchButtonSpec(id: "menuDel", label: "Del", keyName: "Delete", cx: 0.425, cy: 0.10, size: 0.13, opacity: 1, tapOnly: true)
        ]
    }
}

/// Saves and loads the button layout in app-private storage (`UserDefaults` in
/// the app container, same place as the other settings). No files are shared
/// or exposed.
enum TouchControlStore {
    static let storageKey = "tmnf.native.input.touchButtons.v1"

    static func load() -> [TouchButtonSpec] {
        guard let data = UserDefaults.standard.data(forKey: storageKey),
              let list = try? JSONDecoder().decode([TouchButtonSpec].self, from: data),
              !list.isEmpty else {
            return TouchButtonSpec.defaults()
        }
        return list
    }

    static func save(_ list: [TouchButtonSpec]) {
        guard let data = try? JSONEncoder().encode(list) else { return }
        UserDefaults.standard.set(data, forKey: storageKey)
    }
}

/// Where the on-screen keyboard panel sits between the game top bar and the
/// bottom control bar. `x` and `y` (0...1) are fractions of the free travel
/// in each direction, so moving the panel never covers either bar; the
/// default is near the top, away from the bottom edge.
struct KeyboardPanelPosition: Codable, Equatable {
    var x: CGFloat
    var y: CGFloat

    static let defaultPosition = KeyboardPanelPosition(x: 0.5, y: 0.1)
    static let minX: CGFloat = 0
    static let maxX: CGFloat = 1
    static let minY: CGFloat = 0
    static let maxY: CGFloat = 1

    func clamped() -> KeyboardPanelPosition {
        let safeX = x.isFinite ? x : Self.defaultPosition.x
        let safeY = y.isFinite ? y : Self.defaultPosition.y
        return KeyboardPanelPosition(
            x: min(Self.maxX, max(Self.minX, safeX)),
            y: min(Self.maxY, max(Self.minY, safeY))
        )
    }
}

/// Persists the on-screen keyboard panel position in app-private storage.
enum KeyboardPanelStore {
    static let storageKey = "tmnf.native.input.keyboardPanel.v1"

    static func load(defaults: UserDefaults = .standard) -> KeyboardPanelPosition {
        guard let data = defaults.data(forKey: storageKey),
              let position = try? JSONDecoder().decode(KeyboardPanelPosition.self, from: data) else {
            return .defaultPosition
        }
        return position.clamped()
    }

    static func save(_ position: KeyboardPanelPosition, defaults: UserDefaults = .standard) {
        guard let data = try? JSONEncoder().encode(position.clamped()) else { return }
        defaults.set(data, forKey: storageKey)
    }
}

/// Layout rules for the on-screen keyboard panel key row.
enum KeyboardPanelLayout {
    /// 0.16.28: the key row never scrolls sideways. Every key is always
    /// visible at once: the five keys share the row width equally and their
    /// labels shrink to fit.
    static let keyRowScrollsSideways = false
    static let keyCount = 5
    static let keySpacing: CGFloat = 6

    /// Width one key gets in a row of `totalWidth` points, with no scrolling.
    static func keyWidth(totalWidth: CGFloat) -> CGFloat {
        let usable = max(1, totalWidth)
        return max(1, (usable - keySpacing * CGFloat(keyCount - 1)) / CGFloat(keyCount))
    }
}

/// Pure drag math for moving the keyboard panel. The translation is taken
/// from the panel's position when the drag started, so a zero translation
/// (finger down) never jumps and the panel follows the finger smoothly.
enum KeyboardPanelDrag {
    static func moved(
        from start: KeyboardPanelPosition,
        translation: CGSize,
        xRange: CGFloat,
        yRange: CGFloat
    ) -> KeyboardPanelPosition {
        let nx = start.x + translation.width / max(1, xRange)
        let ny = start.y + translation.height / max(1, yRange)
        return KeyboardPanelPosition(x: nx, y: ny).clamped()
    }
}
