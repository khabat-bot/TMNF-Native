import XCTest
@testable import TMNFNative

final class Win32FlsTests: XCTestCase {
    func testFlsIsSeparateFromTlsAndRoundTrips() {
        var buf = [CChar](repeating: 0, count: 512)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_fls_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Fls self-test PASS"), log)
        XCTAssertTrue(log.contains("FlsGetValue=0x06003A40"), log)
        XCTAssertTrue(log.contains("FlsGetValue(again)=0x06003A40"), log)
        XCTAssertTrue(log.contains("FlsGetValue(after TlsSetValue)=0x06003A40"), log)
        XCTAssertTrue(log.contains("FlsGetValue(after free)=0x00000000"), log)
    }
}
