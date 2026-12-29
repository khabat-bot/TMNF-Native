import XCTest
@testable import TMNFNative

final class Win32CompatTests: XCTestCase {
    func testWinmmAndDdrawCompatibility() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_compat_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 compat self-test PASS"), log)
        XCTAssertTrue(log.contains("timeGetDevCaps=0/1/1000000"), log)
        XCTAssertTrue(log.contains("timeBeginPeriod=0"), log)
        XCTAssertTrue(log.contains("timeEndPeriod=0"), log)
        XCTAssertTrue(log.contains("DirectDrawCreateEx=0x00000000 out_ex=0x000B0000"), log)
        XCTAssertTrue(log.contains("DirectDrawCreate=0x00000000 out_dd=0x000B0000"), log)
        XCTAssertTrue(log.contains("ddraw_vidmem_ok=1"), log)
        XCTAssertTrue(log.contains("show_cursor=1"), log)
        print(log)
    }

    func testGuestHeapReusesFreedBlocks() {
        // 0.16.17: HeapFree/UnmapViewOfFile and the D3D9 resource sweep return
        // guest heap blocks to a free list so the heap window is reused, and
        // every allocation comes back zeroed (a recycled block must behave
        // like the old fresh bump memory). VirtualFree MEM_DECOMMIT keeps the
        // block reserved until MEM_RELEASE.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_heap_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 heap self-test PASS"), log)
        XCTAssertTrue(log.contains("reuse_ok=1"), log)
        XCTAssertTrue(log.contains("zero_ok=1"), log)
        XCTAssertTrue(log.contains("double_free_ok=1"), log)
        XCTAssertTrue(log.contains("size_ok=1"), log)
        XCTAssertTrue(log.contains("avail_ok=1"), log)
        XCTAssertTrue(log.contains("decommit_ok=1"), log)
        XCTAssertTrue(log.contains("release_ok=1"), log)
        XCTAssertTrue(log.contains("coalesce_ok=1"), log)
        XCTAssertTrue(log.contains("nocap_ok=1"), log)
        XCTAssertTrue(log.contains("window_ok=1"), log)
    }
}
