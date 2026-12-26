import XCTest
@testable import TMNFNative

// 0.16.27: the Cursor, Type and Hide controls are Menu entries and catalog
// keys that can be added as normal on-screen buttons (they are not pinned in
// a bottom bar).
final class ControlsMenuTests: XCTestCase {
    @MainActor
    func testCursorTypeAndHideAreInTheKeyCatalog() {
        let names = ["Cursor", "Type", "Hide"]
        let picker = Set(TmnfKeyCatalog.all.map(\.name))
        for name in names {
            XCTAssertNotNil(TmnfKeyCatalog.key(named: name), "\(name) missing from the key catalog")
            XCTAssertTrue(picker.contains(name), "\(name) missing from the key picker list")
        }
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Cursor")?.action, TmnfKeyAction.cursorMode)
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Type")?.action, TmnfKeyAction.typeKeyboard)
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Hide")?.action, TmnfKeyAction.hideControls)
    }

    @MainActor
    func testCursorTypeHideKeysAreSavedMovedAndResizedLikeOtherKeys() {
        var saved: [[TouchButtonSpec]] = []
        let model = InputOverlayModel(specs: [], persist: { saved.append($0) })
        let keys = ["Cursor", "Type", "Hide"].compactMap { TmnfKeyCatalog.key(named: $0) }
        XCTAssertEqual(keys.count, 3)
        for key in keys {
            model.addKey(key)
        }
        XCTAssertEqual(model.specs.map(\.keyName), ["Cursor", "Type", "Hide"])
        XCTAssertEqual(saved.last?.map(\.keyName), ["Cursor", "Type", "Hide"],
                       "the added Cursor, Type and Hide keys must be saved in the layout")
        XCTAssertFalse(model.specs.contains(where: { $0.tapOnly }),
                       "the added keys hold through a sliding finger like other keys")

        model.setEditing(true)
        model.selectSpec(id: model.specs[0].id)
        model.moveSelected(to: CGPoint(x: 0.4, y: 0.6))
        model.setSelectedSizePoints(72, height: 400)
        model.setSelectedOpacity(0.5)
        XCTAssertEqual(model.specs[0].cx, 0.4, accuracy: 0.0001)
        XCTAssertEqual(model.specs[0].cy, 0.6, accuracy: 0.0001)
        XCTAssertEqual(model.selectedOpacity(), 0.5, accuracy: 0.001)
        model.commitEditing()
        XCTAssertEqual(saved.last?.first?.cx ?? -1, 0.4, accuracy: 0.0001)
    }

    @MainActor
    func testTappingCursorTypeAndHideActsOnTheInputModel() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        let router = GameInputRouter()
        router.onActionKey = model.makeActionKeyHandler()

        guard let cursor = TmnfKeyCatalog.key(named: "Cursor"),
              let type = TmnfKeyCatalog.key(named: "Type"),
              let hide = TmnfKeyCatalog.key(named: "Hide") else {
            return XCTFail("Cursor, Type and Hide must be in the catalog")
        }

        router.tap(cursor)
        XCTAssertTrue(model.cursorMode, "Cursor toggles cursor mode")
        router.tap(cursor)
        XCTAssertFalse(model.cursorMode)

        router.tap(type)
        XCTAssertTrue(model.keyboardOpen, "Type opens the keyboard")
        XCTAssertTrue(model.showsKeyboardPanel)
        router.tap(type)
        XCTAssertFalse(model.keyboardOpen, "Type closes the keyboard")

        router.tap(hide)
        XCTAssertTrue(model.controlsHidden, "Hide hides the controls")
        XCTAssertFalse(model.showsControlPad)
        XCTAssertFalse(model.showsCursorLayer)
        router.tap(hide)
        XCTAssertFalse(model.controlsHidden, "Hide brings the controls back")
        XCTAssertTrue(model.showsControlPad)
    }

    @MainActor
    func testHideFromMenuShowsTheControlsAgainEvenWithoutTheBottomBar() {
        let model = InputOverlayModel(specs: [], persist: { _ in })
        model.buttonsVisible = true
        model.toggleControls()
        XCTAssertTrue(model.controlsHidden)
        XCTAssertFalse(model.showsControlPad)
        // The menu keeps a Show controls entry while the on-screen keys are gone.
        XCTAssertEqual(GamePlayChrome.inputMenuTitles(controlsHidden: model.controlsHidden),
                       ["Cursor", "Type", "Show controls"])
        model.toggleControls()
        XCTAssertFalse(model.controlsHidden)
        XCTAssertTrue(model.showsControlPad)
    }
}
