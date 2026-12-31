import XCTest
@testable import TMNFNative

final class Win32WinInetTests: XCTestCase {
    func testWinInetRunsHttpAndKeepsTheStack() {
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_wininet_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("WININET self-test PASS"), log)
        XCTAssertTrue(log.contains("check3_ok=1"), log)
        XCTAssertTrue(log.contains("state_ok=1"), log)
        XCTAssertTrue(log.contains("attempt_ok=1"), log)
        XCTAssertTrue(log.contains("open_ok=1"), log)
        XCTAssertTrue(log.contains("setcb_ok=1"), log)
        XCTAssertTrue(log.contains("connect_ok=1"), log)
        XCTAssertTrue(log.contains("httpopen_ok=1"), log)
        XCTAssertTrue(log.contains("handle_created_ok=1"), log)
        XCTAssertTrue(log.contains("send_async_ok=1"), log)
        XCTAssertTrue(log.contains("complete_ok=1"), log)
        XCTAssertTrue(log.contains("query_ok=1"), log)
        XCTAssertTrue(log.contains("read_ok=1"), log)
        XCTAssertTrue(log.contains("close_ok=1"), log)
        XCTAssertTrue(log.contains("closing_ok=1"), log)
        XCTAssertTrue(log.contains("sync_ok=1"), log)
        XCTAssertTrue(log.contains("post_ok=1"), log)
        XCTAssertTrue(log.contains("long_ok=1"), log)
        XCTAssertTrue(log.contains("read_ex_ok=1"), log)
        XCTAssertTrue(log.contains("stack_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
    }
}
