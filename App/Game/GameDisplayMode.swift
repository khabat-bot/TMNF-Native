import CoreGraphics
import Foundation
import UIKit

/// 0.16.57: the display mode the emulated Direct3D device advertises.
///
/// The game used to boot at a fixed 800x600 4:3 mode and with an all-zero
/// adapter identifier, which made TmForever.exe pick its lowest quality tier
/// and low-resolution textures. We now report a landscape mode matching the
/// device screen (capped at 1280 px on phones and 1600 px on iPads, even
/// dimensions as Direct3D 9 requires) plus a PC2 High GPU in the emulator,
/// and delete the game's generated Default.SystemConfig.Gbx when that
/// signature changes so the game regenerates its config for the new display
/// mode and texture/shader quality (the same approach as the browser port).
enum GameDisplayMode {
    static let signatureKey = "tmnf.graphics.signature"
    static let signatureSuffix = "pc2:v2"

    struct Size: Equatable {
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

    /// Landscape game resolution for a device screen. Keeps the screen's
    /// aspect ratio up to 16:9 (wider phone screens letterbox the sides
    /// instead of spreading the game's menus and 3D view much wider than
    /// 16:9), caps the long side so the emulated guest and GPU fill cost
    /// stay bounded, and uses even dimensions as Direct3D 9 requires. Falls
    /// back to 800x600 when the bounds are unusable (for example in a
    /// synthetic test run with no screen).
    static func idealSize(nativeBounds: CGSize, isPad: Bool) -> Size {
        let longSide = max(nativeBounds.width, nativeBounds.height)
        let shortSide = min(nativeBounds.width, nativeBounds.height)
        guard longSide >= 640, shortSide >= 360 else { return Size(width: 800, height: 600) }
        let maxLong: CGFloat = isPad ? 1600 : 1280
        let aspect = min(longSide / shortSide, 16.0 / 9.0)
        var width = min(maxLong, longSide)
        var height = width / aspect
        if height < 480 {
            height = 480
            width = height * aspect
        }
        var w = UInt32(max(320, (width.rounded(.toNearestOrAwayFromZero)))) & ~1
        var h = UInt32(max(200, (height.rounded(.toNearestOrAwayFromZero)))) & ~1
        if w < 320 { w = 320 }
        if h < 200 { h = 200 }
        return Size(width: w, height: h)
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
    /// game's graphics config when the resolution or GPU tier changed.
    @discardableResult
    static func prepare(gameRoot: URL, defaults: UserDefaults = .standard) -> Size {
        let metrics = deviceMetrics()
        let size = idealSize(nativeBounds: metrics.bounds, isPad: metrics.isPad)
        tmnf_d3d9_set_display_mode(size.width, size.height)
        let sig = signature(for: size)
        if defaults.string(forKey: signatureKey) != sig {
            invalidateSystemConfig(gameRoot: gameRoot)
            defaults.set(sig, forKey: signatureKey)
        }
        return size
    }
}
