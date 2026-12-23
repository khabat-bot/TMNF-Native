import XCTest
@testable import TMNFNative

final class Win32ThreadTests: XCTestCase {
    func testCreateThreadRunsSecondGuestContext() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_thread_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 thread self-test PASS"), log)
        XCTAssertTrue(log.contains("marker=0x12345678"), log)
        XCTAssertTrue(log.contains("before_marker=0x00000000"), log)
        XCTAssertTrue(log.contains("before_code=259"), log)
        XCTAssertTrue(log.contains("after_code=2"), log)
        XCTAssertTrue(log.contains("wait_ret=0"), log)
        XCTAssertTrue(log.contains("resume_ret=1"), log)
        XCTAssertTrue(log.contains("eax=0x0000600D"), log)
        XCTAssertTrue(log.contains("stop=3"), log)
        print(log)
    }
}
