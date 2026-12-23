import XCTest
@testable import TMNFNative

final class D3D9DrawTests: XCTestCase {
    func testSyntheticTexturedDrawMatchesMetalPixels() {
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 synthetic draw PASS"), log)
        XCTAssertTrue(log.contains("centre(32,32)=(0,255,0,255)"), log)
        XCTAssertTrue(log.contains("tri(6,32)=(255,0,0,255)"), log)
        XCTAssertTrue(log.contains("bg(56,56)=(0,0,255,255)"), log)
    }
}
