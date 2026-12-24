import Foundation
import SwiftUI

// Game screen chrome rules and the persisted chrome layout.
//
// Play mode shows only what playing needs: the status, Start/Stop and the
// Menu button. Everything else (edit controls, FPS, game files, Steam, log,
// diagnostics, sound, top bar toggle) lives behind that one Menu.

/// What the play screen shows. Kept as pure values so tests can check the
/// play/menu split without rendering SwiftUI.
enum GamePlayChrome {
    enum PlayItem: String, Equatable {
        case status
        case startStop
        case menu
    }

    enum MenuAction: String, CaseIterable, Equatable {
        case editControls
        case frameRate
        case gameFiles
        case steam
        case log
        case diagnostics
        case sound
        case toggleTopBar
    }

    /// The menu is always present; the rest of the top bar only when the
    /// user keeps the top bar switch on.
    static func playItems(topBarVisible: Bool) -> [PlayItem] {
        topBarVisible ? [.status, .startStop, .menu] : [.menu]
    }

    /// Everything that is never drawn on the play area; it lives in the menu.
    static let menuActions: [MenuAction] = [
        .editControls, .frameRate, .gameFiles, .steam,
        .log, .diagnostics, .sound, .toggleTopBar
    ]
}

/// Normalized center (0...1 of the play area, origin top-left).
struct NormalizedPoint: Codable, Equatable {
    var x: CGFloat
    var y: CGFloat

    func clamped() -> NormalizedPoint {
        NormalizedPoint(x: min(1, max(0, x)), y: min(1, max(0, y)))
    }
}

/// Where the Menu button sits and how big/faded it is. Normalized like the
/// on-screen key controls so it moves with the same drag gesture.
struct GameMenuLayout: Codable, Equatable {
    var center: NormalizedPoint
    /// Button side as a fraction of the play area's smaller side.
    var size: CGFloat
    var opacity: CGFloat

    static let defaultLayout = GameMenuLayout(
        center: NormalizedPoint(x: 0.90, y: 0.10),
        size: 0.13,
        opacity: 0.95
    )

    static let minSize: CGFloat = 0.08
    static let maxSize: CGFloat = 0.24
    static let minOpacity: CGFloat = 0.35
    static let maxOpacity: CGFloat = 1.0
}

/// Where the top bar (status + Start/Stop) sits when it is enabled.
struct GameTopBarLayout: Codable, Equatable {
    var center: NormalizedPoint

    static let defaultLayout = GameTopBarLayout(
        center: NormalizedPoint(x: 0.50, y: 0.085)
    )
}

/// Positions of the two editor chrome views (the small top header and the
/// compact bottom panel). Both can be dragged by the user and the place is
/// saved, so a control under them can always be reached by moving the view.
struct EditorChromeLayout: Codable, Equatable {
    var headerCenter: NormalizedPoint
    var panelCenter: NormalizedPoint

    static let defaultLayout = EditorChromeLayout(
        headerCenter: NormalizedPoint(x: 0.5, y: 0.07),
        panelCenter: NormalizedPoint(x: 0.5, y: 0.86)
    )
}

/// Size rules for the editor chrome. The views are deliberately compact so
/// they cover the smallest possible part of the play area.
enum EditorChromeMetrics {
    static let headerSize = CGSize(width: 210, height: 44)
    static let panelSize = CGSize(width: 300, height: 176)
    static let collapsedSize = CGSize(width: 108, height: 36)
    static let maxSmallArea = CGSize(width: 340, height: 200)

    static func frame(center: NormalizedPoint, size: CGSize, in area: CGSize) -> CGRect {
        CGRect(
            x: center.x * area.width - size.width / 2,
            y: center.y * area.height - size.height / 2,
            width: size.width,
            height: size.height
        )
    }

    static func covers(point: CGPoint, center: NormalizedPoint, size: CGSize, in area: CGSize) -> Bool {
        frame(center: center, size: size, in: area).contains(point)
    }

    /// Keeps a dragged view fully inside the play area.
    static func clampCenter(_ center: NormalizedPoint, size: CGSize, in area: CGSize) -> NormalizedPoint {
        guard area.width > 0, area.height > 0, size.width > 0, size.height > 0 else {
            return center.clamped()
        }
        let halfW = size.width / 2 / area.width
        let halfH = size.height / 2 / area.height
        return NormalizedPoint(
            x: min(1 - halfW, max(halfW, center.x)),
            y: min(1 - halfH, max(halfH, center.y))
        )
    }

    static func isSmall(_ size: CGSize) -> Bool {
        size.width <= maxSmallArea.width && size.height <= maxSmallArea.height
    }
}

/// Editor chrome rules. The editor's header and bar are small, movable
/// overlays that only take touches on their own controls, never over a
/// control key, and a panel can be collapsed so a control underneath can
/// always be picked.
enum ControlEditorChrome {
    static let chromeBlocksControls = false
    static let collapsedBarHeight: CGFloat = 36
}

extension Notification.Name {
    /// Posted on the main thread when the game screen chrome changes.
    static let gameChromeDidChange = Notification.Name("game.chrome.didChange")
}

/// Persists the top bar switch under `game.topBar.visible` (default true) and
/// the chrome layout under `game.menu.layout` / `game.topBar.layout`.
struct GameChromeStore {
    static let topBarKey = "game.topBar.visible"
    static let menuLayoutKey = "game.menu.layout"
    static let topBarLayoutKey = "game.topBar.layout"
    static let editorChromeKey = "game.editor.chrome"
    let defaults: UserDefaults
    let key: String
    let menuKey: String
    let topBarKey: String
    let editorChromeKey: String

    init(
        defaults: UserDefaults = .standard,
        key: String = GameChromeStore.topBarKey,
        menuKey: String = GameChromeStore.menuLayoutKey,
        topBarKey: String = GameChromeStore.topBarLayoutKey,
        editorChromeKey: String = GameChromeStore.editorChromeKey
    ) {
        self.defaults = defaults
        self.key = key
        self.menuKey = menuKey
        self.topBarKey = topBarKey
        self.editorChromeKey = editorChromeKey
    }

    func loadTopBarVisible() -> Bool {
        if defaults.object(forKey: key) == nil { return true }
        return defaults.bool(forKey: key)
    }

    func saveTopBarVisible(_ visible: Bool) {
        defaults.set(visible, forKey: key)
    }

    func loadMenuLayout() -> GameMenuLayout {
        guard let data = defaults.data(forKey: menuKey),
              let layout = try? JSONDecoder().decode(GameMenuLayout.self, from: data) else {
            return .defaultLayout
        }
        return layout
    }

    func saveMenuLayout(_ layout: GameMenuLayout) {
        if let data = try? JSONEncoder().encode(layout) {
            defaults.set(data, forKey: menuKey)
        }
    }

    func loadTopBarLayout() -> GameTopBarLayout {
        guard let data = defaults.data(forKey: topBarKey),
              let layout = try? JSONDecoder().decode(GameTopBarLayout.self, from: data) else {
            return .defaultLayout
        }
        return layout
    }

    func saveTopBarLayout(_ layout: GameTopBarLayout) {
        if let data = try? JSONEncoder().encode(layout) {
            defaults.set(data, forKey: topBarKey)
        }
    }

    func loadEditorChrome() -> EditorChromeLayout {
        guard let data = defaults.data(forKey: editorChromeKey),
              let layout = try? JSONDecoder().decode(EditorChromeLayout.self, from: data) else {
            return .defaultLayout
        }
        return layout
    }

    func saveEditorChrome(_ layout: EditorChromeLayout) {
        if let data = try? JSONEncoder().encode(layout) {
            defaults.set(data, forKey: editorChromeKey)
        }
    }
}

/// View model for the game screen chrome: top bar switch, menu position and
/// size, top bar position, and the editor draft (Save applies, Cancel
/// restores).
@MainActor
final class GameChromeModel: ObservableObject {
    @Published private(set) var topBarVisible: Bool
    @Published private(set) var menuLayout: GameMenuLayout
    @Published private(set) var topBarLayout: GameTopBarLayout
    @Published private(set) var editorChrome: EditorChromeLayout
    @Published var isMenuOpen = false

    private let store: GameChromeStore
    private var draftMenu: GameMenuLayout?
    private var draftTopBar: GameTopBarLayout?
    private var draftTopBarVisible: Bool?
    private var draftEditorChrome: EditorChromeLayout?

    init(
        defaults: UserDefaults = .standard,
        key: String = GameChromeStore.topBarKey,
        menuKey: String = GameChromeStore.menuLayoutKey,
        topBarKey: String = GameChromeStore.topBarLayoutKey,
        editorChromeKey: String = GameChromeStore.editorChromeKey
    ) {
        let store = GameChromeStore(
            defaults: defaults,
            key: key,
            menuKey: menuKey,
            topBarKey: topBarKey,
            editorChromeKey: editorChromeKey
        )
        self.store = store
        self.topBarVisible = store.loadTopBarVisible()
        self.menuLayout = store.loadMenuLayout()
        self.topBarLayout = store.loadTopBarLayout()
        self.editorChrome = store.loadEditorChrome()
    }

    // MARK: Top bar switch

    func setTopBarVisible(_ visible: Bool) {
        guard visible != topBarVisible else { return }
        topBarVisible = visible
        if draftTopBarVisible == nil {
            store.saveTopBarVisible(visible)
        } else {
            draftTopBarVisible = visible
        }
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    // MARK: Menu button layout

    func moveMenu(to center: NormalizedPoint) {
        menuLayout.center = center.clamped()
        if draftMenu == nil { store.saveMenuLayout(menuLayout) }
    }

    func setMenuSize(_ size: CGFloat) {
        let value = max(GameMenuLayout.minSize, min(GameMenuLayout.maxSize, size))
        menuLayout.size = value
        if draftMenu == nil { store.saveMenuLayout(menuLayout) }
    }

    func setMenuOpacity(_ opacity: CGFloat) {
        let value = max(GameMenuLayout.minOpacity, min(GameMenuLayout.maxOpacity, opacity))
        menuLayout.opacity = value
        if draftMenu == nil { store.saveMenuLayout(menuLayout) }
    }

    // MARK: Top bar layout

    func moveTopBar(to center: NormalizedPoint) {
        topBarLayout.center = center.clamped()
        if draftTopBar == nil { store.saveTopBarLayout(topBarLayout) }
    }

    // MARK: Editor chrome (movable header and bottom panel)

    func moveEditorHeader(to center: NormalizedPoint) {
        editorChrome.headerCenter = center.clamped()
        if draftEditorChrome == nil { store.saveEditorChrome(editorChrome) }
    }

    func moveEditorPanel(to center: NormalizedPoint) {
        editorChrome.panelCenter = center.clamped()
        if draftEditorChrome == nil { store.saveEditorChrome(editorChrome) }
    }

    // MARK: Editor draft (Save / Cancel)

    /// Keeps a copy of the chrome layout so Cancel restores it.
    func beginEditing() {
        draftMenu = menuLayout
        draftTopBar = topBarLayout
        draftTopBarVisible = topBarVisible
        draftEditorChrome = editorChrome
    }

    func commitEditing() {
        draftMenu = nil
        draftTopBar = nil
        draftTopBarVisible = nil
        draftEditorChrome = nil
        store.saveTopBarVisible(topBarVisible)
        store.saveMenuLayout(menuLayout)
        store.saveTopBarLayout(topBarLayout)
        store.saveEditorChrome(editorChrome)
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    func cancelEditing() {
        if let draftMenu { menuLayout = draftMenu }
        if let draftTopBar { topBarLayout = draftTopBar }
        if let draftTopBarVisible { topBarVisible = draftTopBarVisible }
        if let draftEditorChrome { editorChrome = draftEditorChrome }
        draftMenu = nil
        draftTopBar = nil
        draftTopBarVisible = nil
        draftEditorChrome = nil
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    func reload() {
        topBarVisible = store.loadTopBarVisible()
        menuLayout = store.loadMenuLayout()
        topBarLayout = store.loadTopBarLayout()
        editorChrome = store.loadEditorChrome()
    }
}
