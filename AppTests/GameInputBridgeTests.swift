import XCTest
@testable import TMNFNative

// Game input bridge tests: the on-screen events must reach the DirectInput
// state calls with the right scan codes and only while the session runs.
// A fake sink records the calls; no game run is needed.

final class GameInputBridgeTests: XCTestCase {
    private final class FakeSink: GameInputSink {
        var events: [String] = []
        var pointer = CGPoint(x: -1, y: -1)

        func setKey(dik: UInt8, down: Bool) {
            events.append("key " + String(format: "0x%02X", dik) + (down ? " down" : " up"))
        }

        func setMouseButton(_ button: TmnfMouseButton, down: Bool) {
            events.append("mouse \(button) \(down ? "down" : "up")")
        }

        func setPointer(nx: Float, ny: Float) {
            pointer = CGPoint(x: CGFloat(nx), y: CGFloat(ny))
            events.append(String(format: "pointer %.2f,%.2f", nx, ny))
        }

        func moveMouse(dx: Int32, dy: Int32) {
            events.append("move \(dx),\(dy)")
        }

        func releaseAll() {
            events.append("release all")
        }
    }

    private final class LogBox {
        var lines: [String] = []
    }

    /// Records both the DirectInput calls and the Win32 keyboard/cursor calls
    /// (0.16.24) in separate lists, so the wave of new calls can be checked.
    private final class RecordingSink: GameInputSink {
        var events: [String] = []
        var pointer = CGPoint(x: -1, y: -1)
        var win32Pointer = CGPoint(x: -1, y: -1)
        var win32Keys: [String] = []
        var chars: [UInt32] = []
        var win32Mouse: [String] = []
        var releasedWin32 = 0

        func setKey(dik: UInt8, down: Bool) {
            events.append("dik " + String(format: "0x%02X", dik) + (down ? " down" : " up"))
        }

        func setMouseButton(_ button: TmnfMouseButton, down: Bool) {
            events.append("mouse \(button) \(down ? "down" : "up")")
        }

        func setPointer(nx: Float, ny: Float) {
            pointer = CGPoint(x: CGFloat(nx), y: CGFloat(ny))
        }

        func moveMouse(dx: Int32, dy: Int32) {
            events.append("move \(dx),\(dy)")
        }

        func releaseAll() {
            events.append("release all")
        }

        func setWin32Key(vk: UInt16, dik: UInt8, extended: Bool, down: Bool) {
            win32Keys.append(
                String(format: "vk=0x%02X dik=0x%02X ext=%d ", vk, dik, extended ? 1 : 0)
                    + (down ? "down" : "up")
            )
        }

        func sendWin32Char(_ value: UInt32) {
            chars.append(value)
        }

        func setWin32Pointer(nx: Float, ny: Float) {
            win32Pointer = CGPoint(x: CGFloat(nx), y: CGFloat(ny))
        }

        func setWin32MouseButton(_ button: TmnfMouseButton, down: Bool) {
            win32Mouse.append("\(button) \(down ? "down" : "up")")
        }

        func releaseWin32Input() {
            releasedWin32 += 1
        }
    }

    @MainActor
    private func makeBridge(
        running: @escaping () -> Bool,
        logs: LogBox
    ) -> (GameInputBridge, FakeSink) {
        let sink = FakeSink()
        let bridge = GameInputBridge(
            sink: sink,
            isRunning: running,
            log: { logs.lines.append($0) }
        )
        return (bridge, sink)
    }

    @MainActor
    func testKeyDownAndUpUseScanCodesIncludingExtendedKeys() {
        let logs = LogBox()
        let (bridge, sink) = makeBridge(running: { true }, logs: logs)

        bridge.inputKeyDown(TmnfKeyCatalog.space)
        bridge.inputKeyUp(TmnfKeyCatalog.space)
        bridge.inputKeyDown(TmnfKeyCatalog.delete)

        XCTAssertEqual(sink.events, [
            "key 0x39 down",
            "key 0x39 up",
            "key 0xD3 down"
        ])
        XCTAssertTrue(logs.lines.contains("[input] key down Space dik=0x39"))
        XCTAssertTrue(logs.lines.contains("[input] key down Delete dik=0xD3"))
    }

    @MainActor
    func testEventsAreIgnoredWhileTheSessionIsNotRunning() {
        let logs = LogBox()
        var running = false
        let (bridge, sink) = makeBridge(running: { running }, logs: logs)

        bridge.inputKeyDown(TmnfKeyCatalog.space)
        bridge.inputMouseButton(.left, isDown: true)
        bridge.inputPointerMove(to: CGPoint(x: 0.5, y: 0.5))
        XCTAssertTrue(sink.events.isEmpty, "events while stopped: \(sink.events)")

        running = true
        bridge.inputKeyDown(TmnfKeyCatalog.space)
        XCTAssertEqual(sink.events, ["key 0x39 down"])
    }

    @MainActor
    func testHoldingAKeyWhileSlidingSendsPointerAndRelativeMove() {
        let logs = LogBox()
        let (bridge, sink) = makeBridge(running: { true }, logs: logs)

        bridge.inputKeyDown(TmnfKeyCatalog.arrowLeft)
        bridge.inputPointerMove(to: CGPoint(x: 0.40, y: 0.50))
        bridge.inputPointerMove(to: CGPoint(x: 0.55, y: 0.60))
        bridge.inputKeyUp(TmnfKeyCatalog.arrowLeft)

        XCTAssertEqual(sink.events.first, "key 0xCB down")
        XCTAssertEqual(sink.events.last, "key 0xCB up")
        XCTAssertTrue(sink.events.contains("pointer 0.55,0.60"))
        XCTAssertTrue(sink.events.contains("move 150,100"), "events: \(sink.events)")
        XCTAssertEqual(Double(sink.pointer.x), 0.55, accuracy: 0.001)
        XCTAssertEqual(Double(sink.pointer.y), 0.60, accuracy: 0.001)
        XCTAssertTrue(logs.lines.contains("[input] pointer 0.55,0.60 move 150,100"))
    }

    @MainActor
    func testCursorTapSendsLeftMouseDownAndUp() {
        let logs = LogBox()
        let (bridge, sink) = makeBridge(running: { true }, logs: logs)

        bridge.inputPointerMove(to: CGPoint(x: 0.2, y: 0.8))
        bridge.inputMouseButton(.left, isDown: true)
        bridge.inputMouseButton(.left, isDown: false)

        XCTAssertTrue(sink.events.contains("mouse left down"))
        XCTAssertTrue(sink.events.contains("mouse left up"))
        XCTAssertEqual(Double(sink.pointer.x), 0.2, accuracy: 0.001)
        XCTAssertEqual(Double(sink.pointer.y), 0.8, accuracy: 0.001)
    }

    @MainActor
    func testTextSendsOneKeyPerCharacter() {
        let logs = LogBox()
        let (bridge, sink) = makeBridge(running: { true }, logs: logs)

        bridge.inputText("a 2")

        XCTAssertTrue(sink.events.contains("key 0x1E down"), "events: \(sink.events)")
        XCTAssertTrue(sink.events.contains("key 0x39 down"))
        XCTAssertTrue(sink.events.contains("key 0x03 down"))
    }

    @MainActor
    func testStopReleasesEverythingAndForgetsThePointer() {
        let logs = LogBox()
        let (bridge, sink) = makeBridge(running: { true }, logs: logs)

        bridge.inputKeyDown(TmnfKeyCatalog.space)
        bridge.inputMouseButton(.left, isDown: true)
        bridge.inputPointerMove(to: CGPoint(x: 0.4, y: 0.4))

        bridge.releaseAll()

        XCTAssertEqual(sink.events.last, "release all")
        XCTAssertTrue(logs.lines.contains("[input] released all"))
    }

    // MARK: 0.16.24: game pointer mapping and Win32 input state

    @MainActor
    func testClientPointMapsThroughAspectFitGameFrame() {
        let client = CGSize(width: 800, height: 600)
        let landscape = CGSize(width: 844, height: 390)
        // The 800x600 game frame is 520 wide and centered in the 844x390 view.
        let center = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 0.5, y: 0.5), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(center.x), 400, accuracy: 0.01)
        XCTAssertEqual(Double(center.y), 300, accuracy: 0.01)
        let top = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 0.5, y: 0.1), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(top.x), 400, accuracy: 0.01)
        XCTAssertEqual(Double(top.y), 60, accuracy: 0.01)
        let bottom = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 0.5, y: 0.9), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(bottom.x), 400, accuracy: 0.01)
        XCTAssertEqual(Double(bottom.y), 540, accuracy: 0.01)
        // Quarter across the game frame: frame starts at x=162, width 520.
        let quarter = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 292.0 / 844.0, y: 0.5), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(quarter.x), 200, accuracy: 0.01)
        XCTAssertEqual(Double(quarter.y), 300, accuracy: 0.01)
        // Taps in the dark side bars clamp to the client edge.
        let leftBar = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 0.05, y: 0.5), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(leftBar.x), 0, accuracy: 0.01)
        let rightBar = GameInputBridge.clientPoint(
            viewPoint: CGPoint(x: 0.95, y: 0.5), viewSize: landscape, clientSize: client)
        XCTAssertEqual(Double(rightBar.x), 800, accuracy: 0.01)
    }

    @MainActor
    func testTapOnGameViewMovesPointerAndClicksLeftButton() {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })
        bridge.viewSize = CGSize(width: 844, height: 390)

        // Tap at 10% from the top, centered in the view: the game client point
        // is 400,60, i.e. 0.5,0.1 of the 800x600 client.
        bridge.inputPointerMove(to: CGPoint(x: 0.5, y: 0.1))
        bridge.inputMouseButton(.left, isDown: true)
        bridge.inputMouseButton(.left, isDown: false)

        XCTAssertEqual(Double(sink.pointer.x), 0.5, accuracy: 0.001)
        XCTAssertEqual(Double(sink.pointer.y), 0.1, accuracy: 0.001)
        XCTAssertEqual(Double(sink.win32Pointer.x), 0.5, accuracy: 0.001)
        XCTAssertEqual(Double(sink.win32Pointer.y), 0.1, accuracy: 0.001)
        XCTAssertTrue(sink.events.contains("mouse left down"), "events: \(sink.events)")
        XCTAssertTrue(sink.events.contains("mouse left up"), "events: \(sink.events)")
        XCTAssertEqual(sink.win32Mouse, ["left down", "left up"])
    }

    @MainActor
    func testOnScreenKeySetsDirectInputAndWin32KeyState() {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })
        let keyA = TmnfKeyCatalog.key(named: "A")!

        bridge.inputKeyDown(TmnfKeyCatalog.enter)
        bridge.inputKeyUp(TmnfKeyCatalog.enter)
        bridge.inputKeyDown(keyA)
        bridge.inputKeyUp(keyA)

        XCTAssertEqual(sink.events, [
            "dik 0x1C down",
            "dik 0x1C up",
            "dik 0x1E down",
            "dik 0x1E up"
        ])
        XCTAssertEqual(sink.win32Keys, [
            "vk=0x0D dik=0x1C ext=0 down",
            "vk=0x0D dik=0x1C ext=0 up",
            "vk=0x41 dik=0x1E ext=0 down",
            "vk=0x41 dik=0x1E ext=0 up"
        ])
        // The letter key also posts its character for text boxes; Enter does not.
        XCTAssertEqual(sink.chars, [0x41])
    }

    @MainActor
    func testArrowKeyKeepsExtendedScanCodeAndVirtualKey() {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })

        bridge.inputKeyDown(TmnfKeyCatalog.arrowLeft)
        bridge.inputKeyUp(TmnfKeyCatalog.arrowLeft)

        XCTAssertEqual(sink.events, ["dik 0xCB down", "dik 0xCB up"])
        XCTAssertEqual(sink.win32Keys, [
            "vk=0x25 dik=0xCB ext=1 down",
            "vk=0x25 dik=0xCB ext=1 up"
        ])
    }

    @MainActor
    func testTypedTextSendsWin32CharactersAndKeys() {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })

        bridge.inputText("a 2\n")

        XCTAssertEqual(sink.chars, [0x61, 0x20, 0x32, 0x0D])
        XCTAssertTrue(sink.events.contains("dik 0x1E down"))
        XCTAssertTrue(sink.events.contains("dik 0x39 down"))
        XCTAssertTrue(sink.events.contains("dik 0x03 down"))
        XCTAssertTrue(sink.events.contains("dik 0x1C down"))
    }

    @MainActor
    func testReleaseAllAlsoReleasesWin32Input() {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })

        bridge.inputKeyDown(TmnfKeyCatalog.space)
        bridge.inputMouseButton(.left, isDown: true)
        bridge.releaseAll()

        XCTAssertEqual(sink.releasedWin32, 1)
        XCTAssertEqual(sink.events.last, "release all")
    }

    @MainActor
    func testTypedCharacterDoesNotReleaseAKeyHeldOnScreen() async {
        let sink = RecordingSink()
        let bridge = GameInputBridge(sink: sink, isRunning: { true }, log: { _ in })
        let keyA = TmnfKeyCatalog.key(named: "A")!

        bridge.inputKeyDown(keyA)
        bridge.inputText("a")
        try? await Task.sleep(nanoseconds: 200_000_000)

        XCTAssertFalse(sink.events.contains("dik 0x1E up"), "events: \(sink.events)")
        XCTAssertFalse(sink.win32Keys.contains("vk=0x41 dik=0x1E ext=0 up"))

        bridge.inputKeyUp(keyA)
        XCTAssertEqual(sink.events.last, "dik 0x1E up")
    }
}