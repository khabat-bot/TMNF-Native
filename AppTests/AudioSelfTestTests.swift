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
        // 0.16.7: when AVAudioEngine is running the play must be accepted by
        // the backend (not fall back to silent mode because the player was
        // disconnected from a stopped engine).
        if result.engineRunning {
            XCTAssertTrue(result.logLines.contains(where: { $0.contains("source 1 start:") }),
                          result.logLines.joined(separator: "\n"))
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("backend refused") }),
                           result.logLines.joined(separator: "\n"))
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("play failed") }),
                           result.logLines.joined(separator: "\n"))
        }
        print(result.summary)
    }
}
