import Foundation
import SwiftUI

// Game screen chrome rules and the persisted top bar switch.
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

extension Notification.Name {
    /// Posted on the main thread when the game screen chrome changes.
    static let gameChromeDidChange = Notification.Name("game.chrome.didChange")
}

/// Persists the top bar switch under `game.topBar.visible` (default true).
struct GameChromeStore {
    static let topBarKey = "game.topBar.visible"
    let defaults: UserDefaults
    let key: String

    init(defaults: UserDefaults = .standard, key: String = GameChromeStore.topBarKey) {
        self.defaults = defaults
        self.key = key
    }

    func loadTopBarVisible() -> Bool {
        if defaults.object(forKey: key) == nil { return true }
        return defaults.bool(forKey: key)
    }

    func saveTopBarVisible(_ visible: Bool) {
        defaults.set(visible, forKey: key)
    }
}

/// View model for the game screen chrome (top bar switch and menu state).
@MainActor
final class GameChromeModel: ObservableObject {
    @Published private(set) var topBarVisible: Bool
    @Published var isMenuOpen = false
    private let store: GameChromeStore

    init(defaults: UserDefaults = .standard, key: String = GameChromeStore.topBarKey) {
        let store = GameChromeStore(defaults: defaults, key: key)
        self.store = store
        self.topBarVisible = store.loadTopBarVisible()
    }

    func setTopBarVisible(_ visible: Bool) {
        guard visible != topBarVisible else { return }
        topBarVisible = visible
        store.saveTopBarVisible(visible)
        NotificationCenter.default.post(name: .gameChromeDidChange, object: nil)
    }

    func reload() {
        topBarVisible = store.loadTopBarVisible()
    }
}
