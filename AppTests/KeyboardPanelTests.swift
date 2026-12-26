import XCTest
@testable import TMNFNative

// 0.16.26: the on-screen keyboard is reachable from the game screen and its
// Close / Done controls clear the open state.
final class KeyboardPanelTests: XCTestCase {
    @MainActor
    func testKeyboardOpenShowsThePanelAndCloseClearsIt() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        XCTAssertFalse(model.showsKeyboardPanel)

        model.toggleKeyboard()
        XCTAssertTrue(model.keyboardOpen)
        XCTAssertTrue(model.showsKeyboardPanel, "the open state must show the keyboard panel")
        XCTAssertFalse(model.showsControlPad, "the on-screen keys step aside while typing")

        model.closeKeyboard()
        XCTAssertFalse(model.keyboardOpen)
        XCTAssertFalse(model.showsKeyboardPanel)
    }

    @MainActor
    func testTypeButtonClosesTheKeyboardAgain() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.toggleKeyboard()
        XCTAssertTrue(model.showsKeyboardPanel)
        model.toggleKeyboard()
        XCTAssertFalse(model.keyboardOpen)
        XCTAssertFalse(model.showsKeyboardPanel)
    }

    @MainActor
    func testHiddenControlsHideTheKeyboardPanel() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.toggleKeyboard()
        XCTAssertTrue(model.showsKeyboardPanel)
        model.toggleControls()
        XCTAssertTrue(model.controlsHidden)
        XCTAssertFalse(model.keyboardOpen)
        XCTAssertFalse(model.showsKeyboardPanel)
    }
}
