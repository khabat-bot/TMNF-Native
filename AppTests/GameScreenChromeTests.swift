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
