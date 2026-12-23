import Foundation

/// Display frame rate cap options stored in app-private `UserDefaults`.
///
/// The raw value is written to `tmnf.display.fpsCap`: `30`, `60`, `90`, `120`,
/// or `0` for uncapped. Missing or unrecognized values fall back to `60`.
enum FpsCap: Int, CaseIterable, Identifiable, Sendable {
    case fps30 = 30
    case fps60 = 60
    case fps90 = 90
    case fps120 = 120
    case uncapped = 0

    static let defaultCap: FpsCap = .fps60
    static let storageKey = "tmnf.display.fpsCap"

    var id: Int { rawValue }

    var label: String {
        switch self {
        case .fps30: return "30 FPS"
        case .fps60: return "60 FPS"
        case .fps90: return "90 FPS"
        case .fps120: return "120 FPS"
        case .uncapped: return "Uncapped"
        }
    }

    var framesPerSecond: Int? {
        self == .uncapped ? nil : rawValue
    }

    /// `MTKView.preferredFramesPerSecond` value: the cap, or 0 for no limit
    /// (the display's own refresh rate).
    var mtkPreferredFramesPerSecond: Int {
        framesPerSecond ?? 0
    }
}

extension Notification.Name {
    /// Posted on the main thread when the user picks a new FPS cap.
    static let fpsCapDidChange = Notification.Name("tmnf.display.fpsCapDidChange")
}

/// Persists the selected `FpsCap` in `UserDefaults`.
struct FpsCapStore {
    let defaults: UserDefaults
    let key: String

    init(defaults: UserDefaults = .standard, key: String = FpsCap.storageKey) {
        self.defaults = defaults
        self.key = key
    }

    func load() -> FpsCap {
        // Check object presence so an unset key returns 60 FPS instead of 0 (uncapped).
        guard let raw = defaults.object(forKey: key) as? Int else {
            return .defaultCap
        }
        return FpsCap(rawValue: raw) ?? .defaultCap
    }

    func save(_ cap: FpsCap) {
        defaults.set(cap.rawValue, forKey: key)
    }
}

/// View model for the FPS cap setting sheet on the game screen.
@MainActor
final class FpsCapSettingsModel: ObservableObject {
    @Published private(set) var selected: FpsCap
    let versionLine: String

    private let store: FpsCapStore

    init(
        defaults: UserDefaults = .standard,
        key: String = FpsCap.storageKey,
        bundle: Bundle = .main
    ) {
        let store = FpsCapStore(defaults: defaults, key: key)
        self.store = store
        self.selected = store.load()
        let short = bundle.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = bundle.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        self.versionLine = "\(short) (\(build))"
    }

    func select(_ cap: FpsCap) {
        selected = cap
        store.save(cap)
        NotificationCenter.default.post(name: .fpsCapDidChange, object: nil)
    }

    func reload() {
        selected = store.load()
    }
}
