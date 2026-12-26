import XCTest
@testable import TMNFNative

final class Win32FsTests: XCTestCase {
    func testCaseInsensitiveFileRoundTrip() throws {
        let fm = FileManager.default
        let root = fm.temporaryDirectory
            .appendingPathComponent("tmnf-fs-test-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }

        var buf = [CChar](repeating: 0, count: 2048)
        let ok = root.path.withCString { rootPtr in
            buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_win32_fs_self_test(rootPtr, ptr.baseAddress, ptr.count)
            }
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 fs self-test PASS"), log)
        XCTAssertTrue(log.contains("game_data_read=1"), log)
        XCTAssertTrue(log.contains("bytes=16"), log)
        XCTAssertTrue(log.contains("ci_open=1"), log)
        XCTAssertTrue(log.contains("filetime_ok=1"), log)
        XCTAssertTrue(log.contains("readonly=0x81"), log)
        XCTAssertTrue(log.contains("ro_write_blocked=1"), log)
        XCTAssertTrue(log.contains("case_open=1"), log)
        XCTAssertTrue(log.contains("config_roundtrip=19"), log)
        XCTAssertTrue(log.contains("config_time_ok=1"), log)
        XCTAssertTrue(log.contains("dir=1"), log)
        XCTAssertTrue(log.contains("find=1"), log)
        XCTAssertTrue(log.contains("wildcard_dir=1"), log)
        XCTAssertTrue(log.contains("wildcard_dds=1"), log)
        XCTAssertTrue(log.contains("temp_file=1"), log)
        XCTAssertTrue(log.contains("current_ok=1"), log)
        XCTAssertTrue(log.contains("module_ok=1"), log)
        XCTAssertTrue(log.contains("nadeo=1"), log)
        XCTAssertTrue(log.contains("doubled=1"), log)
        XCTAssertTrue(log.contains("docs_dir=1"), log)
        XCTAssertTrue(log.contains("scores_dir=1"), log)
        XCTAssertTrue(log.contains("scores_alias=1"), log)
        XCTAssertTrue(log.contains("pdata_dir=1"), log)
        XCTAssertTrue(log.contains("pdata_alias=1"), log)
        XCTAssertTrue(log.contains("pdata_wild=1"), log)
        XCTAssertTrue(log.contains("extra_wild=1"), log)
        print(log)
    }
}
