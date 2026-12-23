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

    func testSyntheticDrawStillPassesAfterTheHeapWasSpent() {
        // The game's startup run can spend the guest heap on mapped files and
        // D3D9 surfaces (0.15.1 left draws=0, cap_w=0). The self-test rewinds
        // the heap inside its own temp memory and restores the cursor after.
        let marker = tmnf_win32_heap_mark()
        defer { tmnf_win32_heap_rewind(marker) }
        let big = tmnf_win32_heap_alloc(20 * 1024 * 1024, 1)
        XCTAssertNotEqual(big, 0)
        let spent = tmnf_win32_heap_mark()
        XCTAssertGreaterThan(spent, marker)

        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 synthetic draw PASS"), log)
        // The self-test must not move the app's guest heap cursor.
        XCTAssertEqual(tmnf_win32_heap_mark(), spent)
    }
}
