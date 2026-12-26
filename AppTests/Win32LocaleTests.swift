import XCTest
@testable import TMNFNative

final class Win32LocaleTests: XCTestCase {
    func testLocaleCountryCodeAndDocumentsFolderForOfflineProfile() {
        // 0.16.29: the game picks the default flag avatar from the Windows
        // locale (Skins\Avatars\Flags\<ISO 3166-1 alpha-3>.dds); returning
        // "en-US" for every LCTYPE made the avatar lookup fail.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_locale_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Locale self-test PASS"), log)
        XCTAssertTrue(log.contains("country3_ok=1"), log)
        XCTAssertTrue(log.contains("country2_ok=1"), log)
        XCTAssertTrue(log.contains("lang_ok=1"), log)
        XCTAssertTrue(log.contains("country3_a_ok=1"), log)
        XCTAssertTrue(log.contains("docs_ok=1"), log)
        XCTAssertTrue(log.contains("appdata_ok=1"), log)
        XCTAssertTrue(log.contains("docs_a_ok=1"), log)
    }
}
