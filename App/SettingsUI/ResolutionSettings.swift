import Foundation
import UIKit

/// View model for the Resolution sheet in the game menu.
@MainActor
final class ResolutionSettingsModel: ObservableObject {
    @Published private(set) var selected: GameResolutionOption
    let nativeSize: GameDisplayMode.Size
    let options: [GameResolutionOption] = GameResolutionOption.allCases

    private let store: GameResolutionStore

    init(
        defaults: UserDefaults = .standard,
        key: String = GameResolutionStore.storageKey,
        nativeSize: GameDisplayMode.Size? = nil
    ) {
        let store = GameResolutionStore(defaults: defaults, key: key)
        self.store = store
        if let nativeSize {
            self.nativeSize = nativeSize
        } else {
            let metrics = GameDisplayMode.deviceMetrics()
            self.nativeSize = GameDisplayMode.nativeSize(
                nativeBounds: metrics.bounds,
                isPad: metrics.isPad
            )
        }
        self.selected = store.load()
    }

    func label(for option: GameResolutionOption) -> String {
        option.label(native: nativeSize)
    }

    var selectedSize: GameDisplayMode.Size {
        selected.size(native: nativeSize)
    }

    var activeSummary: String {
        "Active: \(selectedSize.width) × \(selectedSize.height)"
    }

    /// Saves a new resolution choice. Returns true when it changed, so the
    /// caller can restart the game to apply it.
    @discardableResult
    func select(_ option: GameResolutionOption) -> Bool {
        guard option != selected else { return false }
        selected = option
        store.save(option)
        return true
    }

    func reload() {
        selected = store.load()
    }
}
