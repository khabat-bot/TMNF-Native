import XCTest
@testable import TMNFNative

// Game screen chrome tests: what play mode shows, the menu split, the editing
// draft/cancel flow, control positions staying put and the adaptive scroll
// rule.

final class GameScreenChromeTests: XCTestCase {
    private func spec(_ id: String, key: TmnfKey = TmnfKeyCatalog.space) -> TouchButtonSpec {
        TouchButtonSpec(
            id: id,
            label: key.label,
            keyName: key.name,
            cx: 0.2,
            cy: 0.8,
            size: 0.08,
            opacity: 0.9,
            tapOnly: false
        )
    }

    func testPlayModeShowsOnlyStatusStartStopAndMenu() {
        XCTAssertEqual(GamePlayChrome.playItems(topBarVisible: true), [.status, .startStop, .menu])
        XCTAssertEqual(GamePlayChrome.playItems(topBarVisible: false), [.menu])
    }

    func testEverySecondaryActionLivesInTheMenu() {
        let expected: Set<GamePlayChrome.MenuAction> = [
            .cursorMode, .typeKeyboard, .hideControls,
            .editControls, .frameRate, .gameFiles, .steam,
            .log, .diagnostics, .sound, .toggleTopBar
        ]
        XCTAssertEqual(Set(GamePlayChrome.menuActions), expected)
    }

    // 0.16.27: no fixed bottom input bar; Cursor, Type and Hide live in the Menu.
    func testNoBottomBarAndMenuHasCursorTypeAndHide() {
        XCTAssertFalse(GamePlayChrome.bottomInputBarVisible)
        XCTAssertTrue(GamePlayChrome.menuActions.contains(.cursorMode))
        XCTAssertTrue(GamePlayChrome.menuActions.contains(.typeKeyboard))
        XCTAssertTrue(GamePlayChrome.menuActions.contains(.hideControls))
        XCTAssertEqual(GamePlayChrome.inputMenuTitles(controlsHidden: false),
                       ["Cursor", "Type", "Hide controls"])
        XCTAssertEqual(GamePlayChrome.inputMenuTitles(controlsHidden: true),
                       ["Cursor", "Type", "Show controls"])
    }

    @MainActor
    func testEditingWorksOnACopyAndAppliesOnSave() {
        var saved: [[TouchButtonSpec]] = []
        let model = InputOverlayModel(specs: [spec("a")], persist: { saved.append($0) })
        model.setEditing(true)
        model.addKey(TmnfKeyCatalog.f2)
        XCTAssertEqual(model.specs.count, 2)
        XCTAssertTrue(saved.isEmpty, "the draft must not be saved before Save")

        model.commitEditing()
        XCTAssertFalse(model.editing)
        XCTAssertEqual(model.specs.count, 2)
        XCTAssertEqual(saved.last?.count, 2)
    }

    @MainActor
    func testCancelLeavesTheControlsUnchanged() {
        let original = [spec("a"), spec("b", key: TmnfKeyCatalog.delete)]
        var saved = 0
        let model = InputOverlayModel(specs: original, persist: { _ in saved += 1 })

        model.setEditing(true)
        model.addKey(TmnfKeyCatalog.f2)
        model.setSelectedSizePoints(60, height: 800)
        model.cancelEditing()

        XCTAssertEqual(model.specs, original)
        XCTAssertFalse(model.editing)
        XCTAssertNil(model.selectedID)
        XCTAssertEqual(saved, 0, "Cancel must not save")
    }

    @MainActor
    func testOpeningTheMenuDoesNotMoveTheControls() {
        let original = [spec("a"), spec("b", key: TmnfKeyCatalog.arrowUp)]
        let model = InputOverlayModel(specs: original, persist: { _ in })
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let chrome = GameChromeModel(defaults: defaults)

        chrome.isMenuOpen = true
        chrome.setTopBarVisible(false)
        chrome.setTopBarVisible(true)
        chrome.isMenuOpen = false

        XCTAssertEqual(model.specs, original)
        XCTAssertEqual(model.specs.map(\.id), ["a", "b"])
        XCTAssertEqual(model.specs[0].cx, 0.2)
        XCTAssertEqual(model.specs[0].cy, 0.8)
    }

    @MainActor
    func testTopBarToggleIsSavedAndDefaultsOn() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = GameChromeModel(defaults: defaults)
        XCTAssertTrue(first.topBarVisible)
        first.setTopBarVisible(false)

        let second = GameChromeModel(defaults: defaults)
        XCTAssertFalse(second.topBarVisible)
        second.setTopBarVisible(true)
        XCTAssertTrue(GameChromeModel(defaults: defaults).topBarVisible)
    }

    func testPanelThatFitsDoesNotScroll() {
        XCTAssertFalse(TMNFScrollPolicy.needsScroll(content: 300, available: 400))
        XCTAssertFalse(TMNFScrollPolicy.needsScroll(content: 400, available: 400))
        XCTAssertTrue(TMNFScrollPolicy.needsScroll(content: 520, available: 400))
    }

    @MainActor
    func testEveryControlCanBePickedAndMovedInTheEditor() {
        let original = [
            spec("a"),
            spec("b", key: TmnfKeyCatalog.f2),
            spec("c", key: TmnfKeyCatalog.delete)
        ]
        let model = InputOverlayModel(specs: original, persist: { _ in })
        model.setEditing(true)

        for (index, item) in original.enumerated() {
            model.selectSpec(id: item.id)
            XCTAssertEqual(model.selectedID, item.id, "could not pick \(item.id)")
            let target = CGPoint(x: 0.15 + 0.1 * CGFloat(index), y: 0.25 + 0.05 * CGFloat(index))
            model.moveSelected(to: target)
            let moved = model.specs.first { $0.id == item.id }
            XCTAssertEqual(moved?.cx ?? -1, target.x, accuracy: 0.0001)
            XCTAssertEqual(moved?.cy ?? -1, target.y, accuracy: 0.0001)
        }
    }

    @MainActor
    func testEditorChromeDoesNotBlockControls() {
        XCTAssertFalse(ControlEditorChrome.chromeBlocksControls)
        let model = InputOverlayModel(specs: [spec("a")], persist: { _ in })
        model.setEditing(true)
        model.editorChromeCollapsed = true
        model.selectSpec(id: "a")
        model.moveSelected(to: CGPoint(x: 0.5, y: 0.5))
        XCTAssertEqual(model.specs.first?.cx, 0.5)
        XCTAssertEqual(model.specs.first?.cy, 0.5)
    }

    @MainActor
    func testMenuLayoutIsSavedAndRestored() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = GameChromeModel(defaults: defaults)
        first.moveMenu(to: NormalizedPoint(x: 0.25, y: 0.75))
        first.setMenuSize(0.18)
        first.setMenuOpacity(0.6)

        let second = GameChromeModel(defaults: defaults)
        XCTAssertEqual(second.menuLayout.center.x, 0.25, accuracy: 0.001)
        XCTAssertEqual(second.menuLayout.center.y, 0.75, accuracy: 0.001)
        XCTAssertEqual(second.menuLayout.size, 0.18, accuracy: 0.001)
        XCTAssertEqual(second.menuLayout.opacity, 0.6, accuracy: 0.001)
    }

    @MainActor
    func testTopBarPositionIsSavedWhenEnabled() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = GameChromeModel(defaults: defaults)
        XCTAssertTrue(first.topBarVisible)
        first.moveTopBar(to: NormalizedPoint(x: 0.5, y: 0.9))

        let second = GameChromeModel(defaults: defaults)
        XCTAssertEqual(second.topBarLayout.center.x, 0.5, accuracy: 0.001)
        XCTAssertEqual(second.topBarLayout.center.y, 0.9, accuracy: 0.001)
    }

    @MainActor
    func testMovingMenuOrTopBarNeverMovesOtherControls() {
        let original = [spec("a"), spec("b", key: TmnfKeyCatalog.arrowLeft)]
        let model = InputOverlayModel(specs: original, persist: { _ in })
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let chrome = GameChromeModel(defaults: defaults)

        chrome.moveMenu(to: NormalizedPoint(x: 0.1, y: 0.5))
        chrome.setMenuSize(0.2)
        chrome.moveTopBar(to: NormalizedPoint(x: 0.8, y: 0.2))

        XCTAssertEqual(model.specs, original)
    }

    @MainActor
    func testChromeEditingIsDraftUntilSaveAndCancelRestores() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let chrome = GameChromeModel(defaults: defaults)
        let savedMenu = chrome.menuLayout
        let savedTopBar = chrome.topBarLayout

        chrome.beginEditing()
        chrome.moveMenu(to: NormalizedPoint(x: 0.4, y: 0.6))
        chrome.moveTopBar(to: NormalizedPoint(x: 0.2, y: 0.2))
        chrome.cancelEditing()
        XCTAssertEqual(chrome.menuLayout, savedMenu)
        XCTAssertEqual(chrome.topBarLayout, savedTopBar)
        XCTAssertEqual(GameChromeModel(defaults: defaults).menuLayout, savedMenu)

        chrome.beginEditing()
        chrome.moveMenu(to: NormalizedPoint(x: 0.3, y: 0.7))
        chrome.commitEditing()
        XCTAssertEqual(GameChromeModel(defaults: defaults).menuLayout.center.x, 0.3, accuracy: 0.001)
    }

    func testEditorHasOnePanel() {
        XCTAssertEqual(EditorPanelMetrics.viewCount, 1)
    }

    func testDraggingPanelFollowsTheFingerWithoutJumping() {
        let area = CGSize(width: 400, height: 800)
        let start = NormalizedPoint(x: 0.5, y: 0.8)

        let atStart = EditorDrag.center(start: start, translation: .zero, in: area)
        XCTAssertEqual(atStart, start, "zero drag must not move or jump")

        let moved = EditorDrag.center(start: start, translation: CGSize(width: 40, height: -80), in: area)
        XCTAssertEqual(moved.x, 0.6, accuracy: 0.0001)
        XCTAssertEqual(moved.y, 0.7, accuracy: 0.0001)

        let otherStart = NormalizedPoint(x: 0.2, y: 0.3)
        let other = EditorDrag.center(start: otherStart, translation: CGSize(width: 40, height: -80), in: area)
        XCTAssertEqual(other.x - otherStart.x, moved.x - start.x, accuracy: 0.0001)
        XCTAssertEqual(other.y - otherStart.y, moved.y - start.y, accuracy: 0.0001)
    }

    @MainActor
    func testEditorPanelPositionIsSavedRestoredAndDraftCancelled() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = GameChromeModel(defaults: defaults)
        first.moveEditorPanel(to: NormalizedPoint(x: 0.3, y: 0.5))
        let second = GameChromeModel(defaults: defaults)
        XCTAssertEqual(second.editorPanelCenter.x, 0.3, accuracy: 0.001)
        XCTAssertEqual(second.editorPanelCenter.y, 0.5, accuracy: 0.001)

        second.beginEditing()
        second.moveEditorPanel(to: NormalizedPoint(x: 0.9, y: 0.1))
        second.cancelEditing()
        XCTAssertEqual(second.editorPanelCenter.x, 0.3, accuracy: 0.001)
        XCTAssertEqual(second.editorPanelCenter.y, 0.5, accuracy: 0.001)
        XCTAssertEqual(GameChromeModel(defaults: defaults).editorPanelCenter.x, 0.3, accuracy: 0.001)
    }

    @MainActor
    func testSizeSliderReachesLargeSizesAndSavedSizeRestores() {
        XCTAssertGreaterThanOrEqual(TouchControlLimits.maxSide, 300)
        var saved: [[TouchButtonSpec]] = []
        let model = InputOverlayModel(specs: [spec("big")], persist: { saved.append($0) })
        model.setEditing(true)
        model.selectSpec(id: "big")
        model.setSelectedSizePoints(300, height: 800)

        XCTAssertEqual(model.selectedSizePoints(height: 800), 300, accuracy: 0.01)
        XCTAssertEqual(model.specs.first?.size ?? -1, 300.0 / 800.0, accuracy: 0.001)
        model.commitEditing()

        let restored = InputOverlayModel(specs: saved.last ?? [], persist: { _ in })
        restored.selectSpec(id: "big")
        XCTAssertEqual(restored.selectedSizePoints(height: 800), 300, accuracy: 0.01)
    }

    @MainActor
    func testResetExitAndSaveWaitForConfirmation() {
        let model = InputOverlayModel(specs: [spec("a"), spec("b")], persist: { _ in })
        let gate = EditorActionGate()
        model.setEditing(true)

        gate.request(.exit)
        XCTAssertEqual(gate.pending, .exit)
        gate.cancel()
        XCTAssertNil(gate.pending)
        XCTAssertTrue(model.editing, "cancelling the confirm must keep the editor open")

        gate.request(.save)
        XCTAssertEqual(gate.pending, .save)
        XCTAssertTrue(model.editing, "nothing happens before confirm")
        XCTAssertEqual(gate.confirm(), .save)

        gate.request(.reset)
        XCTAssertEqual(gate.pending, .reset)
        gate.cancel()
        XCTAssertEqual(model.specs.count, 2, "cancelled Reset must not touch the layout")

        gate.request(.reset)
        XCTAssertEqual(gate.confirm(), .reset)
        model.resetLayout()
        XCTAssertEqual(model.specs, TouchButtonSpec.defaults())
        XCTAssertTrue(model.editing, "Reset stays in the editor")
    }

    @MainActor
    func testPerfReadoutPositionIsSaved() {
        let suite = "com.khabat.tmnf.perf.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = PerfOverlaySettingsModel(defaults: defaults)
        XCTAssertEqual(first.position, .topLeft)
        first.setPosition(.bottomRight)
        let second = PerfOverlaySettingsModel(defaults: defaults)
        XCTAssertEqual(second.position, .bottomRight)
    }
}
