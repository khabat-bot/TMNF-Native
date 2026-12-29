import XCTest
@testable import TMNFNative

final class RendererTests: XCTestCase {
    func testSyntheticTexturedTriangleReadsBackGreen() {
        let result = MetalRenderer.runSelfTest()
        XCTAssertTrue(result.passed, result.logText)
        XCTAssertTrue(result.shaderOk)
        XCTAssertTrue(result.pipelineOk)
        XCTAssertTrue(result.drawOk)
        XCTAssertLessThanOrEqual(result.centerR, 5)
        XCTAssertGreaterThanOrEqual(result.centerG, 250)
        XCTAssertLessThanOrEqual(result.centerB, 5)
        XCTAssertGreaterThanOrEqual(result.centerA, 250)
        XCTAssertTrue(result.logText.contains("Metal shadow/reflection test PASS"), result.logText)
        XCTAssertTrue(result.logText.contains("Metal depth shader variant PASS"), result.logText)
    }

    func testLatestRenderedSceneIsKeptForTheMetalViewPresent() {
        // 0.16.5: the scene rendered by D3D9 Present stays available as the
        // latest frame until the next one replaces it or the game restarts.
        let result = MetalRenderer.runSelfTest()
        XCTAssertTrue(result.passed, result.logText)
        XCTAssertEqual(tmnf_metal_has_latest(), 1)
        tmnf_metal_clear_latest()
        XCTAssertEqual(tmnf_metal_has_latest(), 0)
    }
}
