import XCTest
@testable import TMNFNative

final class Win32Ws2Tests: XCTestCase {
    func testWsaStartupFillsWsadataAndCleanupPopsNoArgs() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_ws2_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("WS2 self-test PASS"), log)
        XCTAssertTrue(log.contains("WSAStartup=0 v=0202/0202"), log)
        XCTAssertTrue(log.contains("desc=\"WinSock 2.0\""), log)
        XCTAssertTrue(log.contains("status=\"Running\""), log)
        XCTAssertTrue(log.contains("maxSockets=16 maxUdp=1472 vendor=0 cleared=1"), log)
        XCTAssertTrue(log.contains("WSACleanup=0"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertFalse(log.contains("socket=0xFFFFFFFF"), log)
        XCTAssertTrue(log.contains("lastError=0"), log)
        XCTAssertTrue(log.contains("bind=0"), log)
        XCTAssertTrue(log.contains("close=0"), log)
        XCTAssertTrue(log.contains("hostent_ok=1"), log)
        XCTAssertTrue(log.contains("hostname_ok=1"), log)
        XCTAssertTrue(log.contains("htons=0x3412 htonl=0x78563412"), log)
        print(log)
    }
}
