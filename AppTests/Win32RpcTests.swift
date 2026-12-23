import XCTest
@testable import TMNFNative

final class Win32RpcTests: XCTestCase {
    func testUuidToStringAndRpcStringFree() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_rpc_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("RPCRT4 self-test PASS"), log)
        XCTAssertTrue(log.contains("UuidToStringA=0 \"12345678-9abc-def0-1234-56789abcdef0\""), log)
        XCTAssertTrue(log.contains("RpcStringFreeA=0 cleared=1"), log)
        XCTAssertTrue(log.contains("UuidFromStringA=0 bytes=1"), log)
        XCTAssertTrue(log.contains("UuidCreate=0 version=0x40 variant=0x80"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        print(log)
    }
}
