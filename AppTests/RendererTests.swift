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
    }
}
