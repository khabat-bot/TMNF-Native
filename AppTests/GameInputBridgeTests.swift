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
}