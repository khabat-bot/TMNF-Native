import XCTest
@testable import TMNFNative

// 0.16.24: the Win32 input state the touch overlay feeds: client cursor,
// keyboard state (GetAsyncKeyState / GetKeyState / GetKeyboardState) and the
// queued input messages (WM_KEYDOWN/UP, WM_CHAR, WM_MOUSEMOVE, WM_LBUTTON*).
final class Win32InputTests: XCTestCase {
    func testInputStateCursorKeysAndMessages() {
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_input_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("Win32 input self-test PASS"), log)
        XCTAssertTrue(log.contains("cursor_ok=1"), log)
        XCTAssertTrue(log.contains("keys_ok=1"), log)
        XCTAssertTrue(log.contains("msg_ok=1"), log)
        XCTAssertTrue(log.contains("release_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        print(log)
    }
}
