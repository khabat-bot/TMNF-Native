import XCTest
@testable import TMNFNative

final class JitHookTests: XCTestCase {
    func testJitHookIsCalledAndCleared() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_jit_hook_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("JIT hook self-test PASS"), log)
        XCTAssertTrue(log.contains("last_eip=0x00401000"), log)
        XCTAssertTrue(log.contains("clear_calls=1"), log)
        XCTAssertTrue(log.contains("eax=0x00005A5A"), log)
        XCTAssertTrue(log.contains("stop=3"), log)
        print(log)
    }
}
