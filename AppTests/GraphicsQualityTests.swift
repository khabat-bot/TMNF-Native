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

    func testIdealDisplayModeCapsAspectTo16by9AndLongSide() {
        // iPhone 15 Pro Max (portrait native bounds 1290x2796): landscape,
        // wider than 16:9 so it is capped to 16:9 at 1280x720 with even
        // dimensions instead of stretching the menus across the phone.
        let phone = GameDisplayMode.idealSize(nativeBounds: CGSize(width: 1290, height: 2796), isPad: false)
        XCTAssertEqual(phone.width, 1280)
        XCTAssertEqual(phone.height, 720)
        XCTAssertEqual(Int(phone.width) % 2, 0)
        XCTAssertEqual(Int(phone.height) % 2, 0)
        let phoneAspect = Double(phone.width) / Double(phone.height)
        XCTAssertEqual(phoneAspect, 16.0 / 9.0, accuracy: 0.01)

        // iPad Pro 12.9 (2048x2732): capped at 1600 long side, 4:3 kept.
        let pad = GameDisplayMode.idealSize(nativeBounds: CGSize(width: 2048, height: 2732), isPad: true)
        XCTAssertEqual(pad.width, 1600)
        XCTAssertEqual(Int(pad.width) % 2, 0)
        XCTAssertEqual(Int(pad.height) % 2, 0)
        let padAspect = Double(pad.width) / Double(pad.height)
        let padScreenAspect = 2732.0 / 2048.0
        XCTAssertEqual(padAspect, padScreenAspect, accuracy: 0.02)

        // No usable screen (synthetic test): keep the old 800x600 default.
        let fallback = GameDisplayMode.idealSize(nativeBounds: .zero, isPad: false)
        XCTAssertEqual(fallback.width, 800)
        XCTAssertEqual(fallback.height, 600)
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
