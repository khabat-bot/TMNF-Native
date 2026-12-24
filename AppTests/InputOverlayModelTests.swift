import XCTest
@testable import TMNFNative

// Input overlay UI model tests: keyboard close, edit/type exclusivity and the
// control size settings. No UI or touch events needed.

final class InputOverlayModelTests: XCTestCase {
    @MainActor
    func testCloseKeyboardEndsTypeMode() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.keyboardOpen = true
        model.closeKeyboard()
        XCTAssertFalse(model.keyboardOpen)
    }

    @MainActor
    func testEnteringEditClosesTheKeyboard() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.keyboardOpen = true
        model.setEditing(true)
        XCTAssertTrue(model.editing)
        XCTAssertFalse(model.keyboardOpen)
    }

    @MainActor
    func testControlSizeAndOpacityStayInsideTheirLimits() {
        let spec = TouchButtonSpec(
            id: "test-key",
            label: "Space",
            keyName: "Space",
            cx: 0.5,
            cy: 0.5,
            size: 0.08,
            opacity: 1,
            tapOnly: false
        )
        let model = InputOverlayModel(specs: [spec], persist: { _ in })
        model.selectedID = spec.id

        model.setSelectedSizePoints(80, height: 800)
        XCTAssertEqual(model.selectedSizePoints(height: 800), 80, accuracy: 0.01)

        model.setSelectedSizePoints(999, height: 800)
        XCTAssertEqual(model.selectedSizePoints(height: 800), Double(TouchControlLimits.maxSide), accuracy: 0.01)

        model.setSelectedOpacity(0.5)
        XCTAssertEqual(model.selectedOpacity(), 0.5, accuracy: 0.001)
    }
}