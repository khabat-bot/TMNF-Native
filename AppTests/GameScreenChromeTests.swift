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
            .editControls, .frameRate, .gameFiles, .steam,
            .log, .diagnostics, .sound, .toggleTopBar
        ]
        XCTAssertEqual(Set(GamePlayChrome.menuActions), expected)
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

    @MainActor
    func testEditorViewsCanBeMovedAndTheirPositionsAreSaved() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = GameChromeModel(defaults: defaults)
        XCTAssertEqual(first.editorChrome, .defaultLayout)
        first.moveEditorHeader(to: NormalizedPoint(x: 0.2, y: 0.3))
        first.moveEditorPanel(to: NormalizedPoint(x: 0.8, y: 0.7))

        let second = GameChromeModel(defaults: defaults)
        XCTAssertEqual(second.editorChrome.headerCenter.x, 0.2, accuracy: 0.001)
        XCTAssertEqual(second.editorChrome.headerCenter.y, 0.3, accuracy: 0.001)
        XCTAssertEqual(second.editorChrome.panelCenter.x, 0.8, accuracy: 0.001)
        XCTAssertEqual(second.editorChrome.panelCenter.y, 0.7, accuracy: 0.001)
    }

    @MainActor
    func testMovingAnEditorViewFreesTheControlUnderItsOldPlace() {
        let area = CGSize(width: 400, height: 800)
        let headerSize = EditorChromeMetrics.headerSize
        let oldPoint = CGPoint(x: 200, y: 56)
        let defaultCenter = EditorChromeLayout.defaultLayout.headerCenter
        XCTAssertTrue(
            EditorChromeMetrics.covers(point: oldPoint, center: defaultCenter, size: headerSize, in: area),
            "the default header should cover the top-center point"
        )

        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let chrome = GameChromeModel(defaults: defaults)
        chrome.beginEditing()
        chrome.moveEditorHeader(to: NormalizedPoint(x: 0.5, y: 0.5))
        chrome.commitEditing()

        XCTAssertFalse(
            EditorChromeMetrics.covers(
                point: oldPoint,
                center: chrome.editorChrome.headerCenter,
                size: headerSize,
                in: area
            )
        )

        let model = InputOverlayModel(specs: [spec("blocked")], persist: { _ in })
        model.setEditing(true)
        model.selectSpec(id: "blocked")
        model.moveSelected(to: CGPoint(x: oldPoint.x / area.width, y: oldPoint.y / area.height))
        XCTAssertEqual(model.specs.first?.cx ?? -1, 0.5, accuracy: 0.001)
        XCTAssertEqual(model.specs.first?.cy ?? -1, 0.07, accuracy: 0.001)
    }

    func testEditorChromeViewsAreSmallAndCompact() {
        XCTAssertTrue(EditorChromeMetrics.isSmall(EditorChromeMetrics.headerSize))
        XCTAssertTrue(EditorChromeMetrics.isSmall(EditorChromeMetrics.panelSize))
        XCTAssertLessThanOrEqual(EditorChromeMetrics.headerSize.height, 44)
        XCTAssertLessThanOrEqual(EditorChromeMetrics.headerSize.width, 240)
        XCTAssertLessThanOrEqual(EditorChromeMetrics.panelSize.width, 320)
        XCTAssertLessThanOrEqual(EditorChromeMetrics.panelSize.height, 200)
        XCTAssertLessThanOrEqual(EditorChromeMetrics.collapsedSize.width, 120)
        XCTAssertLessThanOrEqual(EditorChromeMetrics.collapsedSize.height, 40)
    }

    @MainActor
    func testEditorChromeDraftRestoresOnCancel() {
        let suite = "com.khabat.tmnf.chrome.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let chrome = GameChromeModel(defaults: defaults)

        chrome.beginEditing()
        chrome.moveEditorHeader(to: NormalizedPoint(x: 0.1, y: 0.1))
        chrome.moveEditorPanel(to: NormalizedPoint(x: 0.9, y: 0.9))
        chrome.cancelEditing()

        XCTAssertEqual(chrome.editorChrome, .defaultLayout)
        XCTAssertEqual(GameChromeModel(defaults: defaults).editorChrome, .defaultLayout)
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
