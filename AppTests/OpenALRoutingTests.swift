import XCTest
@testable import TMNFNative

final class OpenALRoutingTests: XCTestCase {
    func testWin32OpenALRouting() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_openal_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("OpenAL self-test PASS"), log)
        XCTAssertTrue(log.contains("GetProcAddress=17/17"), log)
        XCTAssertTrue(log.contains("state=0x1012"), log)
        XCTAssertTrue(log.contains("version=\"1.1\""), log)
        XCTAssertTrue(log.contains("audio_log=PASS"), log)
        XCTAssertTrue(log.contains("audio PASS"), log)
        print(log)
    }
}
