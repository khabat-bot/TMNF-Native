import Foundation

// App-private switch for the performance overlay on the game screen. It is
// stored in the same UserDefaults domain as the FPS cap and posts a
// notification when it changes, so the screen updates without a restart.

extension Notification.Name {
    /// Posted on the main thread when the performance overlay switch changes.
    static let perfOverlayDidChange = Notification.Name("perf.overlay.didChange")
}

/// Persists the overlay switch under `perf.overlay.enabled` (default false).
struct PerfOverlayStore {
    static let storageKey = "perf.overlay.enabled"
    let defaults: UserDefaults
    let key: String

    init(defaults: UserDefaults = .standard, key: String = PerfOverlayStore.storageKey) {
        self.defaults = defaults
        self.key = key
    }

    func load() -> Bool {
        defaults.bool(forKey: key)
    }

    func save(_ enabled: Bool) {
        defaults.set(enabled, forKey: key)
    }
}

/// View model for the performance overlay switch in the FPS sheet.
@MainActor
final class PerfOverlaySettingsModel: ObservableObject {
    @Published private(set) var isEnabled: Bool
    private let store: PerfOverlayStore

    init(defaults: UserDefaults = .standard, key: String = PerfOverlayStore.storageKey) {
        let store = PerfOverlayStore(defaults: defaults, key: key)
        self.store = store
        self.isEnabled = store.load()
    }

    func setEnabled(_ enabled: Bool) {
        guard enabled != isEnabled else { return }
        isEnabled = enabled
        store.save(enabled)
        NotificationCenter.default.post(name: .perfOverlayDidChange, object: nil)
    }

    func reload() {
        isEnabled = store.load()
    }
}