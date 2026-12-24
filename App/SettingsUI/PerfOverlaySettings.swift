import Foundation
import SwiftUI

// App-private switch and position for the performance readout on the game
// screen. They are stored in the same UserDefaults domain as the FPS cap and
// post a notification when they change, so the screen updates without a
// restart.

extension Notification.Name {
    /// Posted on the main thread when the performance overlay settings change.
    static let perfOverlayDidChange = Notification.Name("perf.overlay.didChange")
}

/// Corner where the FPS readout sits on the game screen.
enum PerfOverlayPosition: String, CaseIterable, Identifiable {
    case topLeft
    case topRight
    case bottomLeft
    case bottomRight

    var id: String { rawValue }

    var label: String {
        switch self {
        case .topLeft: return "Top left"
        case .topRight: return "Top right"
        case .bottomLeft: return "Bottom left"
        case .bottomRight: return "Bottom right"
        }
    }

    var alignment: Alignment {
        switch self {
        case .topLeft: return .topLeading
        case .topRight: return .topTrailing
        case .bottomLeft: return .bottomLeading
        case .bottomRight: return .bottomTrailing
        }
    }

    /// Padding on the edge the readout sits against (clear of the safe area
    /// and the top bar).
    var edgePadding: EdgeInsets {
        switch self {
        case .topLeft: return EdgeInsets(top: 40, leading: 12, bottom: 0, trailing: 0)
        case .topRight: return EdgeInsets(top: 40, leading: 0, bottom: 0, trailing: 12)
        case .bottomLeft: return EdgeInsets(top: 0, leading: 12, bottom: 16, trailing: 0)
        case .bottomRight: return EdgeInsets(top: 0, leading: 0, bottom: 16, trailing: 12)
        }
    }
}

/// Persists the overlay switch under `perf.overlay.enabled` (default false)
/// and the readout corner under `perf.overlay.position` (default top left).
struct PerfOverlayStore {
    static let storageKey = "perf.overlay.enabled"
    static let positionKey = "perf.overlay.position"
    let defaults: UserDefaults
    let key: String
    let positionKey: String

    init(
        defaults: UserDefaults = .standard,
        key: String = PerfOverlayStore.storageKey,
        positionKey: String = PerfOverlayStore.positionKey
    ) {
        self.defaults = defaults
        self.key = key
        self.positionKey = positionKey
    }

    func load() -> Bool {
        defaults.bool(forKey: key)
    }

    func save(_ enabled: Bool) {
        defaults.set(enabled, forKey: key)
    }

    func loadPosition() -> PerfOverlayPosition {
        let raw = defaults.string(forKey: positionKey) ?? ""
        return PerfOverlayPosition(rawValue: raw) ?? .topLeft
    }

    func savePosition(_ position: PerfOverlayPosition) {
        defaults.set(position.rawValue, forKey: positionKey)
    }
}

/// View model for the performance overlay switch and position.
@MainActor
final class PerfOverlaySettingsModel: ObservableObject {
    @Published private(set) var isEnabled: Bool
    @Published private(set) var position: PerfOverlayPosition
    private let store: PerfOverlayStore

    init(
        defaults: UserDefaults = .standard,
        key: String = PerfOverlayStore.storageKey,
        positionKey: String = PerfOverlayStore.positionKey
    ) {
        let store = PerfOverlayStore(defaults: defaults, key: key, positionKey: positionKey)
        self.store = store
        self.isEnabled = store.load()
        self.position = store.loadPosition()
    }

    func setEnabled(_ enabled: Bool) {
        guard enabled != isEnabled else { return }
        isEnabled = enabled
        store.save(enabled)
        NotificationCenter.default.post(name: .perfOverlayDidChange, object: nil)
    }

    func setPosition(_ position: PerfOverlayPosition) {
        guard position != self.position else { return }
        self.position = position
        store.savePosition(position)
        NotificationCenter.default.post(name: .perfOverlayDidChange, object: nil)
    }

    func reload() {
        isEnabled = store.load()
        position = store.loadPosition()
    }
}