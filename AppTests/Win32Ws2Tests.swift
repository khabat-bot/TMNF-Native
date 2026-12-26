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
        XCTAssertTrue(log.contains("listen=0"), log)
        XCTAssertTrue(log.contains("accept=0xFFFFFFFF"), log)
        XCTAssertTrue(log.contains("accept_err=10035"), log)
        XCTAssertTrue(log.contains("htons=0x3412 htonl=0x78563412"), log)
        XCTAssertTrue(log.contains("offline_dns_ok=1"), log)
        XCTAssertTrue(log.contains("offline_connect_ok=1"), log)
        XCTAssertTrue(log.contains("offline_connect_err=10051"), log)
        print(log)
    }

    func testAcceptWouldBlockIsLoggedOnce() {
        // 0.16.8: the game polls accept() thousands of times per second; a
        // WSAEWOULDBLOCK result is normal and must be logged once per throttle
        // window instead of flooding the app log.
        var capBuf = [CChar](repeating: 0, count: 65536)
        var ok: Int32 = 0
        var summary = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 4096)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_win32_ws2_self_test(ptr.baseAddress, ptr.count)
            }
            summary = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, summary)
        let acceptLines = captured.components(separatedBy: "WS2_32 accept(").count - 1
        XCTAssertEqual(acceptLines, 1, captured)
        XCTAssertTrue(captured.contains("err=10035"), captured)
    }
}
