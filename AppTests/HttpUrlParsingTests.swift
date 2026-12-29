import XCTest
@testable import TMNFNative

final class HttpUrlParsingTests: XCTestCase {
    func testHttpUrlParsingHandlesQueryOnlyUrlsPortsAndRedirects() {
        var buf = [CChar](repeating: 0, count: 256)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_net_url_parse_self_test(ptr.baseAddress, ptr.count)
        }
        XCTAssertEqual(ok, 1, String(cString: buf))
        XCTAssertEqual(String(cString: buf), "TMNFNet URL parse self-test PASS")
    }
}
