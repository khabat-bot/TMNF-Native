import XCTest
@testable import TMNFNative

// 0.16.25: cursor mode as a laptop touchpad (drag moves the pointer by the
// finger delta, tap clicks at the pointer), and the one-tap hide/show of the
// whole control overlay.
final class CursorControlsTests: XCTestCase {
    private final class RecordingDelegate: GameInputDelegate {
        var events: [String] = []
        var onMouseUp: (() -> Void)?

        func inputPointerMove(to position: CGPoint) {
            events.append(String(format: "pointer %.2f,%.2f", position.x, position.y))
        }

        func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool) {
            events.append("mouse \(button) \(isDown ? "down" : "up")")
            if !isDown { onMouseUp?() }
        }
    }

    @MainActor
    func testDragMovesThePointerByItsDeltaInTheFingerDirection() {
        let router = GameInputRouter()
        router.setPointer(CGPoint(x: 0.5, y: 0.5))
        var pad = CursorTouchpad()
        let size = CGSize(width: 400, height: 800)

        pad.began(at: CGPoint(x: 100, y: 100), time: 0)
        guard let first = pad.dragDelta(to: CGPoint(x: 140, y: 80), in: size) else {
            return XCTFail("no drag delta")
        }
        router.movePointer(dx: first.x, dy: first.y)

        let expectedX = 0.5 + 40.0 / 400.0 * pad.sensitivity
        let expectedY = 0.5 - 20.0 / 800.0 * pad.sensitivity
        XCTAssertEqual(Double(router.pointerPosition.x), Double(expectedX), accuracy: 0.0001)
        XCTAssertEqual(Double(router.pointerPosition.y), Double(expectedY), accuracy: 0.0001)
        // Same direction as the finger, relative to where the pointer was; the
        // pointer did not jump to the finger point (0.25, 0.125).
        XCTAssertGreaterThan(router.pointerPosition.x, 0.5)
        XCTAssertLessThan(router.pointerPosition.y, 0.5)
        XCTAssertGreaterThan(router.pointerPosition.x, 0.4)

        // Dragging back left moves the pointer the other way.
        guard let second = pad.dragDelta(to: CGPoint(x: 120, y: 80), in: size) else {
            return XCTFail("no second drag delta")
        }
        router.movePointer(dx: second.x, dy: second.y)
        XCTAssertEqual(
            Double(router.pointerPosition.x),
            Double(expectedX - 20.0 / 400.0 * pad.sensitivity),
            accuracy: 0.0001
        )
        pad.ended()
    }

    @MainActor
    func testTapClicksTheLeftButtonAtThePointerPosition() {
        let router = GameInputRouter()
        let delegate = RecordingDelegate()
        router.delegate = delegate
        router.setPointer(CGPoint(x: 0.3, y: 0.7))

        var pad = CursorTouchpad()
        pad.began(at: CGPoint(x: 50, y: 60), time: 1.0)
        XCTAssertTrue(pad.isTap(at: CGPoint(x: 52, y: 61), time: 1.1))
        XCTAssertFalse(pad.isTap(at: CGPoint(x: 52, y: 61), time: 2.0))
        pad.ended()

        // A drag over the limit is not a tap.
        var dragged = CursorTouchpad()
        dragged.began(at: CGPoint(x: 10, y: 10), time: 0)
        _ = dragged.dragDelta(to: CGPoint(x: 60, y: 10), in: CGSize(width: 400, height: 800))
        XCTAssertFalse(dragged.isTap(at: CGPoint(x: 60, y: 10), time: 0.1))
        dragged.ended()

        let clicked = expectation(description: "left button up")
        delegate.onMouseUp = { clicked.fulfill() }
        router.click(.left, hold: 0.02)
        wait(for: [clicked], timeout: 1.0)

        XCTAssertEqual(router.pointerPosition.x, 0.3, accuracy: 0.0001)
        XCTAssertEqual(router.pointerPosition.y, 0.7, accuracy: 0.0001)
        XCTAssertEqual(delegate.events, [
            "pointer 0.30,0.70",
            "mouse left down",
            "mouse left up"
        ])
    }

    @MainActor
    func testHideShowToggleHidesAndShowsTheWholeControlOverlay() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.cursorMode = true
        model.buttonsVisible = true
        XCTAssertFalse(model.controlsHidden)
        XCTAssertTrue(model.showsControlPad)
        XCTAssertTrue(model.showsCursorLayer)

        model.toggleControls()
        XCTAssertTrue(model.controlsHidden)
        // Hidden controls leave the view tree, so they take no touches and a
        // tap on the game view still reaches the game.
        XCTAssertFalse(model.showsControlPad)
        XCTAssertFalse(model.showsCursorLayer)

        model.toggleControls()
        XCTAssertFalse(model.controlsHidden)
        XCTAssertTrue(model.showsControlPad)
        XCTAssertTrue(model.showsCursorLayer)

        // Hiding closes the on-screen keyboard too.
        model.keyboardOpen = true
        model.toggleControls()
        XCTAssertTrue(model.controlsHidden)
        XCTAssertFalse(model.keyboardOpen)
        model.toggleControls()
        XCTAssertFalse(model.controlsHidden)
    }
}
