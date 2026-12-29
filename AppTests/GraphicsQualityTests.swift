import CoreGraphics
import XCTest
@testable import TMNFNative

// 0.16.57: graphics quality pass: display mode and GPU tier, anisotropic
// sampler state, occlusion queries (lights behind walls) and depth bias /
// stencil state.
final class GraphicsQualityTests: XCTestCase {
    func testDisplayModeAdapterCapsAndAnisotropy() {
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_graphics_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 graphics self-test PASS"), log)
        XCTAssertTrue(log.contains("display_ok=1"), log)
        XCTAssertTrue(log.contains("adapter_ok=1"), log)
        XCTAssertTrue(log.contains("modes_ok=1"), log)
        XCTAssertTrue(log.contains("caps_ok=1"), log)
        XCTAssertTrue(log.contains("format_ok=1"), log)
        XCTAssertTrue(log.contains("aniso_ok=1"), log)
        XCTAssertTrue(log.contains("cube_ok=1"), log)
    }

    func testOcclusionQueryHidesGeometryBehindWalls() {
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_occlusion_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 occlusion self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("visible_ok=1"), log)
        XCTAssertTrue(log.contains("hidden_ok=1"), log)
        XCTAssertTrue(log.contains("point_ok=1"), log)
        XCTAssertTrue(log.contains("pending_ok=1"), log)
        XCTAssertTrue(log.contains("flush_ok=1"), log)
        XCTAssertTrue(log.contains("lost_ok=1"), log)
    }

    func testDepthBiasDecalAndStencilMask() {
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_graphics_state_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 graphics state self-test PASS"), log)
        XCTAssertTrue(log.contains("bias_ok=1"), log)
        XCTAssertTrue(log.contains("stencil_ok=1"), log)
        XCTAssertTrue(log.contains("bias=(0,0,255,255)"), log)
        XCTAssertTrue(log.contains("left=(0,255,0,255)"), log)
        XCTAssertTrue(log.contains("right=(0,0,0,255)"), log)
    }

    func testNativeDisplayModeAndResolutionOptions() throws {
        // iPhone 15 Pro Max (portrait native bounds 1290x2796): landscape
        // native resolution with even dimensions, no forced 16:9 crop.
        let phone = GameDisplayMode.nativeSize(nativeBounds: CGSize(width: 1290, height: 2796))
        XCTAssertEqual(phone.width, 2796)
        XCTAssertEqual(phone.height, 1290)
        XCTAssertEqual(Int(phone.width) % 2, 0)
        XCTAssertEqual(Int(phone.height) % 2, 0)

        // iPad Pro 12.9 (2048x2732): keeps the 4:3 native landscape size.
        let pad = GameDisplayMode.nativeSize(nativeBounds: CGSize(width: 2048, height: 2732), isPad: true)
        XCTAssertEqual(pad.width, 2732)
        XCTAssertEqual(pad.height, 2048)
        XCTAssertEqual(Int(pad.width) % 2, 0)
        XCTAssertEqual(Int(pad.height) % 2, 0)

        // No usable screen (synthetic test): keep the old 800x600 default.
        let fallback = GameDisplayMode.nativeSize(nativeBounds: .zero)
        XCTAssertEqual(fallback.width, 800)
        XCTAssertEqual(fallback.height, 600)

        // Fixed options resolve to their exact even dimensions.
        XCTAssertEqual(GameResolutionOption.res1280x720.size(native: phone),
                       .init(width: 1280, height: 720))
        XCTAssertEqual(GameResolutionOption.res800x600.size(native: phone),
                       .init(width: 800, height: 600))
        XCTAssertEqual(GameResolutionOption.native.size(native: phone), phone)

        // Storage defaults to Native and round-trips every option.
        let suite = "com.khabat.tmnf.graphics.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let store = GameResolutionStore(defaults: defaults)
        XCTAssertEqual(store.load(), .native)
        XCTAssertEqual(GameDisplayMode.selectedSize(defaults: defaults, native: phone), phone)
        for option in GameResolutionOption.allCases {
            store.save(option)
            XCTAssertEqual(store.load(), option)
            XCTAssertEqual(GameDisplayMode.selectedSize(defaults: defaults, native: phone),
                           option.size(native: phone))
        }
        defaults.set("not-a-resolution", forKey: GameResolutionStore.storageKey)
        XCTAssertEqual(store.load(), .native)

        // 0.16.59: the app's Resolution menu is gone; prepare() always reports
        // the device's native size even if an old fixed option was stored.
        defaults.set(GameResolutionOption.res800x600.rawValue, forKey: GameResolutionStore.storageKey)
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("tmnf-display-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let metrics = GameDisplayMode.deviceMetrics()
        let expected = GameDisplayMode.nativeSize(nativeBounds: metrics.bounds, isPad: metrics.isPad)
        XCTAssertEqual(GameDisplayMode.prepare(gameRoot: root, defaults: defaults), expected)
    }

    func testGraphicsSignatureChangeInvalidatesSystemConfig() throws {
        let fm = FileManager.default
        let root = fm.temporaryDirectory.appendingPathComponent("tmnf-gfx-\(UUID().uuidString)", isDirectory: true)
        let config = root.appendingPathComponent("Config", isDirectory: true)
        try fm.createDirectory(at: config, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }
        let syscfg = config.appendingPathComponent("Default.SystemConfig.Gbx")
        try Data([1, 2, 3]).write(to: syscfg)
        let other = config.appendingPathComponent("Default.Input.Gbx")
        try Data([4, 5]).write(to: other)

        XCTAssertTrue(GameDisplayMode.invalidateSystemConfig(gameRoot: root))
        XCTAssertFalse(fm.fileExists(atPath: syscfg.path))
        XCTAssertTrue(fm.fileExists(atPath: other.path))
        XCTAssertFalse(GameDisplayMode.invalidateSystemConfig(gameRoot: root))

        // A different resolution or quality tier gives a different signature.
        let sigA = GameDisplayMode.signature(for: .init(width: 1280, height: 590))
        let sigB = GameDisplayMode.signature(for: .init(width: 1280, height: 720))
        XCTAssertNotEqual(sigA, sigB)
        XCTAssertTrue(sigA.contains("pc2"))
        XCTAssertTrue(sigA.contains("pc2:v4"))
    }

    @MainActor
    func testDisplayModeSetterAndClientSizeAgree() {
        let oldW = tmnf_d3d9_display_width()
        let oldH = tmnf_d3d9_display_height()
        defer { tmnf_d3d9_set_display_mode(oldW, oldH) }
        tmnf_d3d9_set_display_mode(1280, 591)
        XCTAssertEqual(tmnf_d3d9_display_width(), 1280)
        XCTAssertEqual(tmnf_d3d9_display_height(), 590) // rounded to even
        let bridge = GameInputBridge(sink: DirectInputSink(), isRunning: { false })
        XCTAssertEqual(bridge.clientSize.width, 1280)
        XCTAssertEqual(bridge.clientSize.height, 590)
    }
}
