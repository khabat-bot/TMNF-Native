import XCTest
@testable import TMNFNative

final class StartupTests: XCTestCase {
    func testSyntheticImportPeContinuesPastMissingWin32Call() {
        let result = StartupRunner.runSynthetic()
        XCTAssertTrue(result.passed, result.logText)
        XCTAssertTrue(result.usedSynthetic)
        XCTAssertTrue(result.loaded)
        XCTAssertTrue(result.entryReached)
        XCTAssertEqual(result.importsResolved, 2)
        XCTAssertEqual(result.implementedImports, 1)
        XCTAssertEqual(result.calls, 2)
        XCTAssertEqual(result.missingCalls, 1)
        XCTAssertEqual(result.stopReason, 3)
        XCTAssertTrue(result.logText.contains("import resolved: KERNEL32.dll!GetTickCount"))
        XCTAssertTrue(result.logText.contains("import resolved: MISSING.dll!MissingCall"))
        XCTAssertTrue(result.logText.contains("Win32 call #1 KERNEL32.dll!GetTickCount"))
        XCTAssertTrue(result.logText.contains("Win32 call #2 MISSING.dll!MissingCall args=(0x00002222,0x00001111"))
        XCTAssertTrue(result.logText.contains("missing Win32 call: MISSING.dll!MissingCall"))
        XCTAssertTrue(result.logText.contains("last 20 calls:"))
        XCTAssertTrue(result.logText.contains("missing Win32 call summary"))
    }
}
