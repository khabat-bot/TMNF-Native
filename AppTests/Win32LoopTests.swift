import XCTest
@testable import TMNFNative

final class Win32LoopTests: XCTestCase {
    func testMessagePumpLoopRunsFastAndTickAdvances() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_loop_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 loop self-test PASS"), log)
        XCTAssertTrue(log.contains("iterations=1000"), log)
        XCTAssertTrue(log.contains("peek_remove=0"), log)
        XCTAssertTrue(log.contains("get_ret=1"), log)
        XCTAssertTrue(log.contains("get_kind=0x0000"), log)
        XCTAssertTrue(log.contains("kill=1"), log)
        XCTAssertTrue(log.contains("kill_again=0"), log)
        XCTAssertTrue(log.contains("quit_peek=1"), log)
        XCTAssertTrue(log.contains("quit_get=0"), log)
        print(log)
    }
}
