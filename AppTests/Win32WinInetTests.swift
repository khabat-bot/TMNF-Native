import XCTest
@testable import TMNFNative

final class Win32WinInetTests: XCTestCase {
    func testInternetCheckConnectionAHasThreeArgsAndKeepsTheStack() {
        // 0.16.6: WININET.dll!InternetCheckConnectionA takes 3 stdcall args
        // (url, flags, reserved), returns FALSE offline and leaves the
        // caller's stack intact (the old guessed 4-arg stub corrupted it).
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_wininet_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("WININET self-test PASS"), log)
        XCTAssertTrue(log.contains("check3_ok=1"), log)
        XCTAssertTrue(log.contains("state_ok=1"), log)
        XCTAssertTrue(log.contains("open_ok=1"), log)
        XCTAssertTrue(log.contains("openurl_ok=1"), log)
        XCTAssertTrue(log.contains("read_ok=1"), log)
        XCTAssertTrue(log.contains("close_ok=1"), log)
        XCTAssertTrue(log.contains("attempt_ok=1"), log)
        XCTAssertTrue(log.contains("connect_ok=1"), log)
        XCTAssertTrue(log.contains("httpopen_ok=1"), log)
        XCTAssertTrue(log.contains("send_ok=1"), log)
        XCTAssertTrue(log.contains("query_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
    }
}
