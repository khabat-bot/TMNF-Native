import CoreGraphics
import Foundation
import UIKit

/// 0.16.59: the display mode the emulated Direct3D device advertises.
///
/// The game used to boot at a fixed 800x600 4:3 mode and with an all-zero
/// adapter identifier, which made TmForever.exe pick its lowest quality tier
/// and low-resolution textures. We now report the device's native landscape
/// mode with even dimensions as Direct3D 9 requires (the game's own options
/// can still change its resolution through D3D9 Reset), plus a PC2 High GPU in
/// the emulator, and delete the game's generated Default.SystemConfig.Gbx
/// when that signature changes so the game regenerates its config for the new
/// display mode and texture/shader quality (the same approach as the browser
/// port). The separate app Resolution menu was removed: TmForever saved its
/// old native mode there and refused to start at other sizes.
enum GameDisplayMode {
    static let signatureKey = "tmnf.graphics.signature"
    /* 0.16.60/0.16.61: bump so the game regenerates its display config now
     * that the device exposes depth-stencil shadow textures and cube render
     * targets, and again after the broken 0.16.60 depth-surface check. */
    static let signatureSuffix = "pc2:v4"

    struct Size: Equatable, Hashable {
        var width: UInt32
        var height: UInt32
    }

    /// Portrait-native screen bounds and tablet flag (main thread only).
    static func deviceMetrics() -> (bounds: CGSize, isPad: Bool) {
        let work: () -> (CGSize, Bool) = {
            (UIScreen.main.nativeBounds.size, UIDevice.current.userInterfaceIdiom == .pad)
        }
        if Thread.isMainThread { return work() }
        return DispatchQueue.main.sync(execute: work)
    }

    /// Landscape native resolution for a device screen, with even dimensions
    /// as Direct3D 9 requires. Falls back to 800x600 when the bounds are
    /// unusable (for example in a synthetic test run with no screen).
    static func nativeSize(nativeBounds: CGSize, isPad: Bool = false) -> Size {
        _ = isPad
        let longSide = max(nativeBounds.width, nativeBounds.height)
        let shortSide = min(nativeBounds.width, nativeBounds.height)
        guard longSide >= 320, shortSide >= 200 else { return Size(width: 800, height: 600) }
        // Direct3D 9 display modes accepted by the emulator stop at 4096.
        var w = UInt32(max(320, longSide.rounded(.toNearestOrAwayFromZero))) & ~1
        var h = UInt32(max(200, shortSide.rounded(.toNearestOrAwayFromZero))) & ~1
        if w > 4096 || h > 4096 {
            let scale = min(4096.0 / Double(w), 4096.0 / Double(h))
            w = UInt32((Double(w) * scale).rounded(.down)) & ~1
            h = UInt32((Double(h) * scale).rounded(.down)) & ~1
        }
        if w < 320 { w = 320 }
        if h < 200 { h = 200 }
        return Size(width: w, height: h)
    }

    /// The resolution selected in the app's Resolution menu, resolved against
    /// this device's native landscape size.
    static func selectedSize(defaults: UserDefaults = .standard,
                             native: Size) -> Size {
        let option = GameResolutionStore(defaults: defaults).load()
        return option.size(native: native)
    }

    /// Signature of the current graphics configuration. Changing it makes the
    /// game regenerate Config/Default.SystemConfig.Gbx (texture/shader quality
    /// and display mode) on the next launch.
    static func signature(for size: Size) -> String {
        "\(size.width)x\(size.height):\(signatureSuffix)"
    }

    /// Removes the game's generated system config file, if present, so the
    /// game writes a fresh one for the reported display mode and GPU tier.
    @discardableResult
    static func invalidateSystemConfig(gameRoot: URL) -> Bool {
        let fm = FileManager.default
        let configDir = gameRoot.appendingPathComponent("Config", isDirectory: true)
        guard let items = try? fm.contentsOfDirectory(
            at: configDir,
            includingPropertiesForKeys: nil,
            options: [.skipsHiddenFiles]
        ) else { return false }
        var removed = false
        for item in items where item.lastPathComponent.lowercased() == "default.systemconfig.gbx" {
            if (try? fm.removeItem(at: item)) != nil { removed = true }
        }
        return removed
    }

    /// Sets the display mode for the coming game run and regenerates the
    /// game's graphics config when the resolution or GPU tier changed. Always
    /// uses the native landscape resolution; the game's own options can lower
    /// it with D3D9 Reset.
    @discardableResult
    static func prepare(gameRoot: URL, defaults: UserDefaults = .standard) -> Size {
        let metrics = deviceMetrics()
        let native = nativeSize(nativeBounds: metrics.bounds, isPad: metrics.isPad)
        let size = native
        tmnf_d3d9_set_display_mode(size.width, size.height)
        let sig = signature(for: size)
        if defaults.string(forKey: signatureKey) != sig {
            invalidateSystemConfig(gameRoot: gameRoot)
            defaults.set(sig, forKey: signatureKey)
        }
        return size
    }
}

/// Resolution choices offered in the app menu. `native` uses the device
/// screen's landscape resolution; the other cases are fixed sizes the
/// renderer scales to fit the screen without changing aspect.
enum GameResolutionOption: String, CaseIterable, Identifiable, Sendable {
    case native
    case res1920x1080 = "1920x1080"
    case res1600x900 = "1600x900"
    case res1366x768 = "1366x768"
    case res1280x720 = "1280x720"
    case res1280x800 = "1280x800"
    case res1024x768 = "1024x768"
    case res800x600 = "800x600"

    static let defaultOption: GameResolutionOption = .native

    var id: String { rawValue }

    var fixedSize: GameDisplayMode.Size? {
        switch self {
        case .native: return nil
        case .res1920x1080: return .init(width: 1920, height: 1080)
        case .res1600x900: return .init(width: 1600, height: 900)
        case .res1366x768: return .init(width: 1366, height: 768)
        case .res1280x720: return .init(width: 1280, height: 720)
        case .res1280x800: return .init(width: 1280, height: 800)
        case .res1024x768: return .init(width: 1024, height: 768)
        case .res800x600: return .init(width: 800, height: 600)
        }
    }

    func size(native: GameDisplayMode.Size) -> GameDisplayMode.Size {
        fixedSize ?? native
    }

    func label(native: GameDisplayMode.Size) -> String {
        if let fixed = fixedSize {
            return "\(fixed.width) × \(fixed.height)"
        }
        return "Native (\(native.width) × \(native.height))"
    }
}

/// Persists the selected resolution in app-private `UserDefaults`.
struct GameResolutionStore {
    static let storageKey = "tmnf.display.resolution"
    let defaults: UserDefaults
    let key: String

    init(defaults: UserDefaults = .standard, key: String = GameResolutionStore.storageKey) {
        self.defaults = defaults
        self.key = key
    }

    func load() -> GameResolutionOption {
        guard let raw = defaults.string(forKey: key) else { return .defaultOption }
        return GameResolutionOption(rawValue: raw) ?? .defaultOption
    }

    func save(_ option: GameResolutionOption) {
        defaults.set(option.rawValue, forKey: key)
    }
}
