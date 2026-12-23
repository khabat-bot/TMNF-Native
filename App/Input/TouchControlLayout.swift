import CoreGraphics
import Foundation

/// Limits for the on-screen buttons. Sizes are points on screen; the spec
/// stores them as a fraction of the view height so the layout works on other
/// devices.
enum TouchControlLimits {
    static let minSide: CGFloat = 36
    static let maxSide: CGFloat = 220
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
