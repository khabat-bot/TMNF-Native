import XCTest
@testable import TMNFNative

final class Win32WinmmTests: XCTestCase {
    func testMmioOpenWOpensGameFileWithThreeArgs() throws {
        // 0.16.7: WINMM.dll!mmioOpenW takes 3 stdcall args (path, MMIOINFO,
        // flags), resolves the path through the game root and opens a RIFF
        // file; mmioDescend/Ascend/Read/Seek/Close pop exact arg counts.
        let fm = FileManager.default
        let root = fm.temporaryDirectory
            .appendingPathComponent("tmnf-mmio-test-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }

        var buf = [CChar](repeating: 0, count: 2048)
        let ok = root.path.withCString { rootPtr in
            buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_win32_winmm_self_test(rootPtr, ptr.baseAddress, ptr.count)
            }
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("WINMM self-test PASS"), log)
        XCTAssertTrue(log.contains("open_ok=1"), log)
        XCTAssertTrue(log.contains("open_esp_ok=1"), log)
        XCTAssertTrue(log.contains("riff_ok=1"), log)
        XCTAssertTrue(log.contains("fmt_ok=1"), log)
        XCTAssertTrue(log.contains("ascend_esp_ok=1"), log)
        XCTAssertTrue(log.contains("data_ok=1"), log)
        XCTAssertTrue(log.contains("seek_ok=1"), log)
        XCTAssertTrue(log.contains("close_ok=1"), log)
    }
}
