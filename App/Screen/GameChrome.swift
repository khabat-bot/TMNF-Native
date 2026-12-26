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
        case cursorMode
        case typeKeyboard
        case hideControls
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
        .cursorMode, .typeKeyboard, .hideControls,
        .editControls, .frameRate, .gameFiles, .steam,
        .log, .diagnostics, .sound, .toggleTopBar
    ]

    /// 0.16.27: the play screen has no fixed bottom input bar. Cursor, Type
    /// and Hide live in the Menu and can be added as normal on-screen keys.
    static let bottomInputBarVisible = false

    /// The labels of the Cursor, Type and Hide entries in the play Menu.
    static func inputMenuTitles(controlsHidden: Bool) -> [String] {
        ["Cursor", "Type", controlsHidden ? "Show controls" : "Hide controls"]
    }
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

/// Editor chrome rules. The editor's header and bar are SwiftUI overlays that
/// only take touches on their own controls, never over a control key, and a
/// panel can be collapsed so a control underneath can always be picked.
enum ControlEditorChrome {
    static let chromeBlocksControls = false
    static let collapsedBarHeight: CGFloat = 44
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
    static let editorPanelKey = "game.editor.panel"
    let defaults: UserDefaults
    let key: String
    let menuKey: String
    let topBarKey: String
    let editorPanelKey: String

    init(
        defaults: UserDefaults = .standard,
        key: String = GameChromeStore.topBarKey,
        menuKey: String = GameChromeStore.menuLayoutKey,
        topBarKey: String = GameChromeStore.topBarLayoutKey,
        editorPanelKey: String = GameChromeStore.editorPanelKey
    ) {
        self.defaults = defaults
        self.key = key
        self.menuKey = menuKey
        self.topBarKey = topBarKey
        self.editorPanelKey = editorPanelKey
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

    func loadEditorPanelCenter() -> NormalizedPoint {
        guard let data = defaults.data(forKey: editorPanelKey),
              let center = try? JSONDecoder().decode(NormalizedPoint.self, from: data) else {
            return NormalizedPoint(x: 0.5, y: 0.82)
        }
        return center
    }

    func saveEditorPanelCenter(_ center: NormalizedPoint) {
        if let data = try? JSONEncoder().encode(center) {
            defaults.set(data, forKey: editorPanelKey)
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
    @Published private(set) var editorPanelCenter: NormalizedPoint
    @Published var isMenuOpen = false

    private let store: GameChromeStore
    private var draftMenu: GameMenuLayout?
    private var draftTopBar: GameTopBarLayout?
    private var draftTopBarVisible: Bool?
    private var draftEditorPanel: NormalizedPoint?

    init(
        defaults: UserDefaults = .standard,
        key: String = GameChromeStore.topBarKey,
        menuKey: String = GameChromeStore.menuLayoutKey,
        topBarKey: String = GameChromeStore.topBarLayoutKey,
        editorPanelKey: String = GameChromeStore.editorPanelKey
    ) {
        let store = GameChromeStore(
            defaults: defaults,
            key: key,
            menuKey: menuKey,
            topBarKey: topBarKey,
            editorPanelKey: editorPanelKey
        )
        self.store = store
        self.topBarVisible = store.loadTopBarVisible()
        self.menuLayout = store.loadMenuLayout()
        self.topBarLayout = store.loadTopBarLayout()
        self.editorPanelCenter = store.loadEditorPanelCenter()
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

    // MARK: Editor panel position

    /// Moves the single editor panel. The caller passes the new normalized
    /// center computed from the drag translation, so it stays under the
    /// finger and never jumps.
    func moveEditorPanel(to center: NormalizedPoint) {
        editorPanelCenter = center.clamped()
        if draftEditorPanel == nil { store.saveEditorPanelCenter(editorPanelCenter) }
    }

    // MARK: Editor draft (Save / Cancel)

    /// Keeps a copy of the chrome layout so Cancel restores it.
    func beginEditing() {
        draftMenu = menuLayout
        draftTopBar = topBarLayout
        draftTopBarVisible = topBarVisible
        draftEditorPanel = editorPanelCenter
    }

    func commitEditing() {
        draftMenu = nil
        draftTopBar = nil
        draftTopBarVisible = nil
        draftEditorPanel = nil
        store.saveTopBarVisible(topBarVisible)
        store.saveMenuLayout(menuLayout)
        store.saveTopBarLayout(topBarLayout)
        store.saveEditorPanelCenter(editorPanelCenter)
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    func cancelEditing() {
        if let draftMenu { menuLayout = draftMenu }
        if let draftTopBar { topBarLayout = draftTopBar }
        if let draftTopBarVisible { topBarVisible = draftTopBarVisible }
        if let draftEditorPanel { editorPanelCenter = draftEditorPanel }
        draftMenu = nil
        draftTopBar = nil
        draftTopBarVisible = nil
        draftEditorPanel = nil
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    func reload() {
        topBarVisible = store.loadTopBarVisible()
        menuLayout = store.loadMenuLayout()
        topBarLayout = store.loadTopBarLayout()
        editorPanelCenter = store.loadEditorPanelCenter()
    }
}
