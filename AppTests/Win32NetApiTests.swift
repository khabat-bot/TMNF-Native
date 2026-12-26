import XCTest
@testable import TMNFNative

final class Win32NetApiTests: XCTestCase {
    func testNetStatisticsGetAndBufferFree() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_netapi_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("NETAPI32 self-test PASS"), log)
        XCTAssertTrue(log.contains("NetStatisticsGet=0 buf=1 zero=1 size=512"), log)
        XCTAssertTrue(log.contains("NetApiBufferFree=0 freed=1 server=1 esp_ok=1 cursor_info=1"), log)
        print(log)
    }
}
