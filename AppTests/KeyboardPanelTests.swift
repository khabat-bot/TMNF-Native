import XCTest
import UIKit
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

    // MARK: 0.16.26: keyboard keys as customizable catalog keys

    private final class RecordingKeyDelegate: GameInputDelegate {
        var down: [String] = []
        var up: [String] = []
        var texts: [String] = []
        var onKeyUp: (() -> Void)?

        func inputKeyDown(_ key: TmnfKey) { down.append(key.name) }
        func inputKeyUp(_ key: TmnfKey) {
            up.append(key.name)
            onKeyUp?()
        }
        func inputText(_ text: String) { texts.append(text) }
    }

    func testKeyboardKeysAreInTheKeyCatalog() {
        let keyboardKeys = ["Paste", "Tab", "Enter", "Backspace", "Done"]
        let pickerNames = Set(TmnfKeyCatalog.all.map(\.name))
        for name in keyboardKeys {
            XCTAssertNotNil(TmnfKeyCatalog.key(named: name), "\(name) missing from the key catalog")
            XCTAssertTrue(pickerNames.contains(name), "\(name) missing from the key picker list")
        }
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Paste")?.action, TmnfKeyAction.paste)
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Done")?.action, TmnfKeyAction.done)
        XCTAssertEqual(TmnfKeyCatalog.key(named: "Tab")?.action, TmnfKeyAction.gameKey)
    }

    @MainActor
    func testAddedKeyboardKeyIsSavedInLayoutAndSendsItsKeyOnTap() {
        var saved: [[TouchButtonSpec]] = []
        let model = InputOverlayModel(specs: [], persist: { saved.append($0) })
        model.addKey(TmnfKeyCatalog.tab)

        XCTAssertEqual(model.specs.count, 1)
        XCTAssertEqual(model.specs.first?.keyName, "Tab")
        XCTAssertEqual(saved.last?.first?.keyName, "Tab",
                       "the added keyboard key must be saved in the control layout")

        // The added key can be moved, resized and faded like every other key.
        model.setEditing(true)
        model.selectSpec(id: model.specs[0].id)
        model.moveSelected(to: CGPoint(x: 0.4, y: 0.6))
        model.setSelectedSizePoints(72, height: 400)
        model.setSelectedOpacity(0.5)
        XCTAssertEqual(model.specs[0].cx, 0.4, accuracy: 0.0001)
        XCTAssertEqual(model.specs[0].cy, 0.6, accuracy: 0.0001)
        XCTAssertEqual(model.selectedOpacity(), 0.5, accuracy: 0.001)
        model.commitEditing()
        XCTAssertEqual(saved.last?.first?.keyName, "Tab")
        XCTAssertEqual(saved.last?.first?.cx ?? -1, 0.4, accuracy: 0.0001)

        // Tapping the added key sends its key event.
        let router = GameInputRouter()
        let delegate = RecordingKeyDelegate()
        router.delegate = delegate
        guard let key = model.specs[0].key else { return XCTFail("added spec has no key") }
        let up = expectation(description: "key up")
        delegate.onKeyUp = { up.fulfill() }
        router.tap(key, hold: 0.01)
        XCTAssertEqual(delegate.down, ["Tab"])
        wait(for: [up], timeout: 1.0)
        XCTAssertEqual(delegate.up, ["Tab"])
        XCTAssertEqual(key.scanCode, 0x0F)
    }

    @MainActor
    func testDoneKeyClosesTheKeyboardAndPasteSendsClipboardText() {
        let router = GameInputRouter()
        let delegate = RecordingKeyDelegate()
        router.delegate = delegate

        UIPasteboard.general.string = "hello\nworld"
        router.tap(TmnfKeyCatalog.paste)
        XCTAssertEqual(delegate.texts, ["hello world"])

        let done = expectation(forNotification: .onScreenKeyboardDone, object: nil, handler: nil)
        router.tap(TmnfKeyCatalog.done)
        wait(for: [done], timeout: 1.0)
    }

    // MARK: 0.16.27: movable keyboard panel with a saved position

    func testKeyboardPanelPositionIsSavedAndRestored() {
        let suite = "com.khabat.tmnf.keyboard.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        XCTAssertEqual(KeyboardPanelStore.load(defaults: defaults), KeyboardPanelPosition.defaultPosition)
        let moved = KeyboardPanelPosition(x: 0.25, y: 0.75)
        KeyboardPanelStore.save(moved, defaults: defaults)
        XCTAssertEqual(KeyboardPanelStore.load(defaults: defaults), moved)

        // Out-of-range values clamp so Close and Done stay reachable.
        KeyboardPanelStore.save(KeyboardPanelPosition(x: 2, y: -1), defaults: defaults)
        XCTAssertEqual(KeyboardPanelStore.load(defaults: defaults),
                       KeyboardPanelPosition(x: 1, y: 0))
    }

    @MainActor
    func testMovingTheKeyboardPanelPersistsTheClampedPosition() {
        var saved: [KeyboardPanelPosition] = []
        let model = InputOverlayModel(
            specs: [],
            persist: { _ in },
            keyboardPanelCenter: .defaultPosition,
            persistKeyboardPanel: { saved.append($0) }
        )
        XCTAssertEqual(model.keyboardPanelCenter, KeyboardPanelPosition.defaultPosition)

        model.moveKeyboardPanel(to: KeyboardPanelPosition(x: 0.3, y: 0.8))
        XCTAssertEqual(model.keyboardPanelCenter, KeyboardPanelPosition(x: 0.3, y: 0.8))
        XCTAssertEqual(saved.last, KeyboardPanelPosition(x: 0.3, y: 0.8))

        model.moveKeyboardPanel(to: KeyboardPanelPosition(x: -1, y: 5))
        XCTAssertEqual(model.keyboardPanelCenter, KeyboardPanelPosition(x: 0, y: 1))
        XCTAssertEqual(saved.last, KeyboardPanelPosition(x: 0, y: 1))
    }
}
