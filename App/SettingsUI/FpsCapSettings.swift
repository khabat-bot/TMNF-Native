import Foundation
import UIKit

/// Display frame rate cap options stored in app-private `UserDefaults`.
///
/// The raw value is written to `tmnf.display.fpsCap`: `30`, `60`, `120`,
/// or `0` for uncapped. Missing or unrecognized values fall back to `60`,
/// and a saved `90` (a retired option) also loads as `60`.
///
/// iPhone ProMotion displays support 24, 30, 40, 48, 60, 80 and 120 Hz (not
/// 90), so 90 FPS was removed. Every cap is clamped to the display's maximum.
enum FpsCap: Int, CaseIterable, Identifiable, Sendable {
    case fps30 = 30
    case fps60 = 60
    case fps120 = 120
    case uncapped = 0

    static let defaultCap: FpsCap = .fps60
    static let storageKey = "tmnf.display.fpsCap"
    /// The retired 90 FPS raw value, mapped back to 60 on load.
    static let retiredFps90RawValue = 90

    var id: Int { rawValue }

    var label: String {
        switch self {
        case .fps30: return "30 FPS"
        case .fps60: return "60 FPS"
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

    /// The frame rate range to ask from the display link on a display that
    /// supports up to `displayMax` Hz.
    ///
    /// 30, 60 and 120 ask for exactly that rate; Uncapped asks for the
    /// display maximum (120 Hz on ProMotion). Every request is clamped to
    /// `displayMax` (Low Power Mode caps the display at 60).
    func frameRange(displayMax: Int) -> FpsFrameRange {
        let maxRate = Float(max(1, displayMax))
        switch self {
        case .fps30:
            return FpsFrameRange.clamped(minimum: 30, maximum: 30, preferred: 30, displayMax: maxRate)
        case .fps60:
            return FpsFrameRange.clamped(minimum: 60, maximum: 60, preferred: 60, displayMax: maxRate)
        case .fps120:
            return FpsFrameRange.clamped(minimum: 120, maximum: 120, preferred: 120, displayMax: maxRate)
        case .uncapped:
            return FpsFrameRange.clamped(minimum: 120, maximum: 120, preferred: 120, displayMax: maxRate)
        }
    }

    /// Short text of the cap that is really active on a display with
    /// `displayMax` Hz, for example "120 Hz" or "80-120 Hz".
    func activeDescription(displayMax: Int) -> String {
        let range = frameRange(displayMax: displayMax)
        if range.minimum == range.maximum {
            return "\(Int(range.preferred)) Hz"
        }
        return "\(Int(range.minimum))-\(Int(range.maximum)) Hz"
    }
}

/// Frame rate range asked from `CADisplayLink.preferredFrameRateRange`.
struct FpsFrameRange: Equatable, Sendable {
    let minimum: Float
    let maximum: Float
    let preferred: Float

    /// Clamps the request to `displayMax`, keeping minimum <= preferred <= maximum.
    static func clamped(minimum: Float, maximum: Float, preferred: Float, displayMax: Float) -> FpsFrameRange {
        let upper = min(maximum, displayMax)
        let lower = min(minimum, upper)
        let want = min(max(preferred, lower), upper)
        return FpsFrameRange(minimum: lower, maximum: upper, preferred: want)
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
        // The 90 FPS option was retired; a saved 90 loads as 60 so nobody is stuck.
        if raw == FpsCap.retiredFps90RawValue {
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
    /// The display's maximum refresh rate in Hz. Low Power Mode reports 60.
    let displayMaxFramesPerSecond: Int

    private let store: FpsCapStore

    init(
        defaults: UserDefaults = .standard,
        key: String = FpsCap.storageKey,
        bundle: Bundle = .main,
        displayMaxFramesPerSecond: Int? = nil
    ) {
        let store = FpsCapStore(defaults: defaults, key: key)
        self.store = store
        self.selected = store.load()
        let short = bundle.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = bundle.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        self.versionLine = "\(short) (\(build))"
        self.displayMaxFramesPerSecond = max(1, displayMaxFramesPerSecond ?? UIScreen.main.maximumFramesPerSecond)
    }

    /// The cap the selected option really allows on this display, for
    /// example "120 Hz" or "80-120 Hz".
    var activeCapText: String {
        selected.activeDescription(displayMax: displayMaxFramesPerSecond)
    }

    /// One line for the sheet: the active cap and the display maximum.
    var activeSummary: String {
        "Active cap: \(activeCapText) · Display max: \(displayMaxFramesPerSecond) Hz"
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
