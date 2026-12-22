import XCTest
@testable import TMNFNative

final class SelfTestTests: XCTestCase {
    func testNativeX86SelfTestPasses() {
        let result = NativeCore.runSelfTest()
        XCTAssertTrue(result.passed, result.logLine)
        XCTAssertTrue(result.hleCalled)
        XCTAssertEqual(result.eax, 7)
        XCTAssertEqual(result.ebx, 4)
        XCTAssertEqual(result.ecx, 0x600D)
        XCTAssertEqual(result.edx, 0x5A5A5A5A)
        XCTAssertEqual(result.instructions, 8)
        XCTAssertEqual(result.codeBytes, 32)
    }
}
