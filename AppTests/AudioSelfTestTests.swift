import XCTest
@testable import TMNFNative

final class AudioSelfTestTests: XCTestCase {
    func testSelfTestPasses() {
        let result = AudioSelfTestRunner.run()
        XCTAssertTrue(result.passed, "audio self test failed: \(result.summary)")
        XCTAssertEqual(result.sampleRate, 44100)
        XCTAssertEqual(result.sampleCount, 11025)
        XCTAssertEqual(result.format, "MONO16")
        XCTAssertEqual(result.durationSeconds, 0.25, accuracy: 0.001)
        XCTAssertTrue(result.summary.contains("PASS"), result.summary)
        XCTAssertTrue(result.summary.contains("buffer="), result.summary)
        XCTAssertFalse(result.logLines.isEmpty, "audio log is empty")
        print(result.summary)
    }
}
