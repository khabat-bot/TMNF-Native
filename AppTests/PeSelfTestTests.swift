import XCTest
@testable import TMNFNative

final class PeSelfTestTests: XCTestCase {
    func testPeLoaderRunsSyntheticPeAndRefusesBadFile() {
        let result = PELoader.runSelfTest()
        XCTAssertTrue(result.passed, result.logText)
        XCTAssertTrue(result.loaded)
        XCTAssertTrue(result.entryReached)
        XCTAssertTrue(result.hleCalled)
        XCTAssertTrue(result.refusedBadPe)
        XCTAssertEqual(result.hleNumber, 0)
        XCTAssertEqual(result.callEax, 0x1111)
        XCTAssertEqual(result.callEbx, 0x2222)
        XCTAssertEqual(result.callEcx, 0x3333)
        XCTAssertEqual(result.callEdx, 0x4444)
        XCTAssertEqual(result.stopReason, 7)
        XCTAssertEqual(result.instructions, 5)
        XCTAssertEqual(result.sectionCount, 3)
        XCTAssertEqual(result.relocationsApplied, 1)
        XCTAssertTrue(result.logText.contains("PE parsed"))
        XCTAssertTrue(result.logText.contains("HLE call #0"))
        XCTAssertTrue(result.logText.contains("Bad PE refused: yes"))
        XCTAssertTrue(result.logText.contains("missing PE\\0\\0 signature"))
    }
}
