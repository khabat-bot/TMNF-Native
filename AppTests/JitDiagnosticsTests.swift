import XCTest
@testable import TMNFNative

final class JitDiagnosticsTests: XCTestCase {
    func testJitStateIsOnOnlyWhenAvailableAndEnabled() {
        XCTAssertEqual(JitDiagnostics.stateText(available: true, enabled: true), "On")
        XCTAssertEqual(JitDiagnostics.stateText(available: true, enabled: false), "Off")
        XCTAssertEqual(JitDiagnostics.stateText(available: false, enabled: true), "Off")
        XCTAssertEqual(JitDiagnostics.stateText(available: false, enabled: false), "Off")
    }

    func testStartupLogLineIsClear() {
        XCTAssertTrue(JitDiagnostics.startupLogLine(available: true, enabled: true).contains("JIT: on"))
        XCTAssertTrue(JitDiagnostics.startupLogLine(available: true, enabled: false).contains("JIT: off"))
        XCTAssertTrue(JitDiagnostics.startupLogLine(available: false, enabled: false).contains("JIT: off"))
    }

    func testStartupResultLogCarriesTheJitLine() {
        let lines = StartupResult.failedRead().logLines
        XCTAssertTrue(lines.contains { $0.hasPrefix("JIT: ") }, "lines: \(lines)")
    }
}
