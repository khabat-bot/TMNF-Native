import XCTest
@testable import TMNFNative

final class Win32BinkTests: XCTestCase {
    func testBinkHandlersAndAtNArgCounts() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_bink_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("BINK self-test PASS"), log)
        XCTAssertTrue(log.contains("BinkSetSoundSystem=1 esp=0x10000C"), log)
        XCTAssertTrue(log.contains("UnknownThing@12=0 esp=0x100010"), log)
        XCTAssertTrue(log.contains("underscore=1 esp=0x10000C"), log)
        XCTAssertTrue(log.contains("BinkOpen=0 esp=0x10000C"), log)
        XCTAssertTrue(log.contains("plain_guess=0 esp=0x100014"), log)
        XCTAssertTrue(log.contains("stack_ok=1"), log)
        print(log)
    }
}
