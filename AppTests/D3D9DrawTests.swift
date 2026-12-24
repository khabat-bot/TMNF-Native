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
        // 0.15.6: slot 49 (SetMaterial) and slot 50 (GetMaterial) are real
        // calls now, not missing-slot defaults.
        XCTAssertTrue(log.contains("vtable=ok"), log)
        XCTAssertTrue(log.contains("material=ok"), log)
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

    func testDeviceDispatchPopsArgsAndCreateQuerySetsOutPointer() {
        // 0.15.9 (freemilk 10): CreateQuery (slot 118) takes two arguments,
        // sets *ppQuery and keeps the stack balanced; the query pool does
        // not run dry after 16 queries and Release frees slots. Other
        // device slots fixed in the same step pop exact args and write
        // their out pointers.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_device_dispatch_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 device dispatch self-test PASS"), log)
        XCTAssertTrue(log.contains("query_ok=1"), log)
        XCTAssertTrue(log.contains("pool_ok=1"), log)
        XCTAssertTrue(log.contains("fail_hr=0x8007000E"), log)
        XCTAssertTrue(log.contains("fail_null=1"), log)
        XCTAssertTrue(log.contains("release_ok=1"), log)
        XCTAssertTrue(log.contains("reuse_ok=1"), log)
        XCTAssertTrue(log.contains("simple_ok=1"), log)
        XCTAssertTrue(log.contains("outs_ok=1"), log)
        XCTAssertTrue(log.contains("creates_ok=1"), log)
    }

    func testPresentLogLineHasElapsedMilliseconds() {
        // 0.16.6: the D3D9 Present log line carries elapsed_ms so the next
        // phone log shows the real time to the menu.
        var capBuf = [CChar](repeating: 0, count: 32768)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 1024)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(captured.contains("D3D9 Present #1 -> Metal:"), captured)
        XCTAssertTrue(captured.contains("elapsed_ms="), captured)
    }
}
