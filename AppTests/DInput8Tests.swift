import XCTest
@testable import TMNFNative

final class DInput8Tests: XCTestCase {
    func testGetDeviceStateReturnsInput() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_dinput8_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("DInput8 self-test PASS"), log)
        XCTAssertTrue(log.contains("DIK_A=0x80"), log)
        XCTAssertTrue(log.contains("DIK_W=0x80"), log)
        XCTAssertTrue(log.contains("DIK_ESCAPE=0x80"), log)
        XCTAssertTrue(log.contains("mouse_buttons=0x80,0x00,0x80"), log)
        XCTAssertTrue(log.contains("lX=12"), log)
        XCTAssertTrue(log.contains("lY=-5"), log)
        XCTAssertTrue(log.contains("second_lX=0"), log)
        XCTAssertTrue(log.contains("pointer=0.25,0.75"), log)
        XCTAssertTrue(log.contains("released_A=0x00"), log)
        XCTAssertTrue(log.contains("data_ok=1"), log)
        XCTAssertTrue(log.contains("enum_ok=1"), log)
        XCTAssertTrue(log.contains("objinfo_ok=1"), log)
        print(log)
    }
}
