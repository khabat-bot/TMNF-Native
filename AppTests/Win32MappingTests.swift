import XCTest
@testable import TMNFNative

// 0.16.40: Packs\stadium.pak is larger than 64 MB; CreateFileMappingW used to
// return a zeroed 64 KB mapping for it, so the campaign scene had no data.
final class Win32MappingTests: XCTestCase {
    func testMapViewOfFileMapsFilesOver64MB() {
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_mapping_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 mapping self-test PASS"), log)
        XCTAssertTrue(log.contains("bytes=68157563"), log)
        XCTAssertTrue(log.contains("head=1"), log)
        XCTAssertTrue(log.contains("tail=1"), log)
    }
}
