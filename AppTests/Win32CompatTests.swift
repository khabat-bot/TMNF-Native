import XCTest
@testable import TMNFNative

final class Win32CompatTests: XCTestCase {
    func testWinmmAndDdrawCompatibility() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_compat_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 compat self-test PASS"), log)
        XCTAssertTrue(log.contains("timeGetDevCaps=0/1/1000000"), log)
        XCTAssertTrue(log.contains("timeBeginPeriod=0"), log)
        XCTAssertTrue(log.contains("timeEndPeriod=0"), log)
        XCTAssertTrue(log.contains("DirectDrawCreateEx=0x80004005 out_ex=0"), log)
        XCTAssertTrue(log.contains("DirectDrawCreate=0x80004005 out_dd=0"), log)
        print(log)
    }
}
