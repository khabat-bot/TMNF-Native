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

    func testFaultReportReachesExportedLog() {
        // 0.15.8: a guest data read outside guest memory (mov eax,
        // [0xFFFFFFF0]) must leave the stop, regs and code-bytes lines in
        // the log text the app exports (tmnf_startup_last_log), after the
        // D3D9 and Win32 summaries are appended.
        guard let raw = tmnf_startup_fault_self_test() else {
            XCTFail("no fault self-test result")
            return
        }
        XCTAssertEqual(raw.pointee.passed, 1)
        XCTAssertEqual(raw.pointee.stop_reason, 4)
        guard let logPtr = tmnf_startup_last_log() else {
            XCTFail("no startup log")
            return
        }
        let log = String(cString: logPtr)
        XCTAssertTrue(log.contains("[game] stop: stop=4 (fault) eip=0x00401000"), log)
        XCTAssertTrue(log.contains("fault_kind=data fault_addr=0xFFFFFFF0 instructions=1"), log)
        // The faulting mov eax, [0xFFFFFFF0] leaves eax = 0; the other registers
        // keep their values.
        XCTAssertTrue(log.contains("[game] regs: eax=0x00000000 ebx=0xBBBBBBBB ecx=0xCCCCCCCC edx=0xDDDDDDDD esp=0x003FF000"), log)
        XCTAssertTrue(log.contains("[game] code at eip=0x00401000: A1 F0 FF FF FF C3"), log)
        XCTAssertTrue(log.contains("[game] fault: module=TmForever.exe base=0x00400000 offset=0x00001000"), log)
        XCTAssertTrue(log.contains("[game] fault: esp=0x003FF000 dwords=5A5A0000 5A5A0001 5A5A0002 5A5A0003 5A5A0004 5A5A0005 5A5A0006 5A5A0007"), log)
        XCTAssertTrue(log.contains("[game] calls: none before the fault"), log)
        XCTAssertTrue(log.contains("Fault self-test PASS"), log)
        guard let faultRange = log.range(of: "[game] code at eip=0x00401000"),
              let d3d9Range = log.range(of: "missing D3D9 method summary"),
              let win32Range = log.range(of: "missing Win32 call summary") else {
            XCTFail("missing parts of the log: \(log)")
            return
        }
        XCTAssertLessThan(faultRange.lowerBound, d3d9Range.lowerBound, log)
        XCTAssertLessThan(d3d9Range.lowerBound, win32Range.lowerBound, log)
    }

    func testFaultCallsKeepOnlyLastFourWithRetAddresses() {
        // 0.15.8: the fault report keeps the last 4 Win32 or D3D9 calls,
        // oldest first, each with the guest ret address.
        tmnf_win32_reset(nil)
        tmnf_win32_note_hle_call("D3D9 IDirect3DDevice9 slot=1 ret=0x00401001")
        tmnf_win32_note_hle_call("Win32 #2 KERNEL32.dll!GetTickCount ret=0x00401202")
        tmnf_win32_note_hle_call("D3D9 IDirect3DDevice9 slot=3 ret=0x00401303")
        tmnf_win32_note_hle_call("Win32 #4 KERNEL32.dll!HeapAlloc ret=0x00401404")
        tmnf_win32_note_hle_call("D3D9 IDirect3DDevice9 slot=5 ret=0x00401505")
        var out = [CChar](repeating: 0, count: 1024)
        let n = out.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_fault_calls(ptr.baseAddress, ptr.count)
        }
        tmnf_win32_reset(nil)
        let text = String(cString: out)
        XCTAssertEqual(n, 4, text)
        XCTAssertFalse(text.contains("slot=1"), text)
        XCTAssertTrue(text.contains("  Win32 #2 KERNEL32.dll!GetTickCount ret=0x00401202\n"), text)
        XCTAssertTrue(text.contains("  D3D9 IDirect3DDevice9 slot=3 ret=0x00401303\n"), text)
        XCTAssertTrue(text.contains("  Win32 #4 KERNEL32.dll!HeapAlloc ret=0x00401404\n"), text)
        XCTAssertTrue(text.contains("  D3D9 IDirect3DDevice9 slot=5 ret=0x00401505\n"), text)
    }

    func testCopyLoopFaultFromBadPointerIsReported() {
        // 0.15.9: the game's copy loop (8A 46 03 = mov al, [esi+3]) read
        // from the bad pointer 0x9F47C4CC after ID3DXBuffer returned a wrong
        // pointer. Run the same snippet through the fault report.
        guard let raw = tmnf_startup_copy_fault_self_test() else {
            XCTFail("no copy fault self-test result")
            return
        }
        XCTAssertEqual(raw.pointee.passed, 1)
        XCTAssertEqual(raw.pointee.stop_reason, 4)
        guard let logPtr = tmnf_startup_last_log() else {
            XCTFail("no startup log")
            return
        }
        let log = String(cString: logPtr)
        XCTAssertTrue(log.contains("[game] stop: stop=4 (fault) eip=0x00401000"), log)
        XCTAssertTrue(log.contains("fault_kind=data fault_addr=0x9F47C4CC instructions=1"), log)
        XCTAssertTrue(log.contains("[game] regs: eax=0x00000000 ebx=0x06DB0600 ecx=0x9F47C4CC edx=0x00000003 esp=0x003FE85C ebp=0x003FE864 esi=0x9F47C4C9 edi=0xA682C829 eflags=0x00200286"), log)
        XCTAssertTrue(log.contains("[game] code at eip=0x00401000: 8A 46 03 88 47 03 83 EE 01 C3"), log)
        XCTAssertTrue(log.contains("Copy fault self-test PASS"), log)
    }

    func testExportedLogKeepsEarlyLinesWithoutTruncation() {
        // 0.16.1: the exported startup log no longer cuts early lines with
        // "earlier startup lines truncated to keep the summary".
        guard let raw = tmnf_startup_log_full_self_test() else {
            XCTFail("no log full self-test result")
            return
        }
        XCTAssertEqual(raw.pointee.passed, 1)
        guard let logPtr = tmnf_startup_last_log() else {
            XCTFail("no startup log")
            return
        }
        let log = String(cString: logPtr)
        XCTAssertTrue(log.contains("[logtest] first early line"), log)
        XCTAssertTrue(log.contains("[logtest] last line after filler"), log)
        XCTAssertFalse(log.contains("earlier startup lines truncated"), log)
        XCTAssertTrue(log.contains("Log full self-test PASS"), log)
        XCTAssertGreaterThan(log.utf8.count, 262144)
    }
}
