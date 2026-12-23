import XCTest
import UIKit
@testable import TMNFNative

// FPS cap settings tests. Uses an isolated UserDefaults suite so nothing
// persists into standard defaults and no network is touched.

final class SettingsUITests: XCTestCase {
    private var suiteName: String!
    private var defaults: UserDefaults!

    override func setUp() {
        super.setUp()
        suiteName = "com.khabat.tmnf.settings.tests.\(UUID().uuidString)"
        defaults = UserDefaults(suiteName: suiteName)!
        defaults.removePersistentDomain(forName: suiteName)
    }

    override func tearDown() {
        if let suiteName {
            defaults?.removePersistentDomain(forName: suiteName)
        }
        defaults = nil
        suiteName = nil
        super.tearDown()
    }

    @MainActor
    func testDefaultCapIs60() {
        let store = FpsCapStore(defaults: defaults)
        XCTAssertEqual(store.load(), .fps60)
        XCTAssertEqual(store.load().rawValue, 60)

        let model = FpsCapSettingsModel(defaults: defaults)
        XCTAssertEqual(model.selected, .fps60)
    }

    @MainActor
    func testEveryOptionSavesAndLoadsBackIncludingUncapped() {
        let model = FpsCapSettingsModel(defaults: defaults)

        for option in FpsCap.allCases {
            model.select(option)
            XCTAssertEqual(model.selected, option)

            let reloadedStore = FpsCapStore(defaults: defaults)
            XCTAssertEqual(reloadedStore.load(), option)
            XCTAssertEqual(defaults.object(forKey: FpsCap.storageKey) as? Int, option.rawValue)

            let reloadedModel = FpsCapSettingsModel(defaults: defaults)
            XCTAssertEqual(reloadedModel.selected, option)
        }
    }

    @MainActor
    func testInvalidStoredValueFallsBackToDefault60() {
        defaults.set(999, forKey: FpsCap.storageKey)

        let store = FpsCapStore(defaults: defaults)
        XCTAssertEqual(store.load(), .fps60)

        let model = FpsCapSettingsModel(defaults: defaults)
        XCTAssertEqual(model.selected, .fps60)
    }

    func testLabelsAndFramesPerSecondValues() {
        XCTAssertEqual(FpsCap.allCases.map(\.label), ["30 FPS", "60 FPS", "90 FPS", "120 FPS", "Uncapped"])
        XCTAssertEqual(FpsCap.fps30.framesPerSecond, 30)
        XCTAssertEqual(FpsCap.fps60.framesPerSecond, 60)
        XCTAssertEqual(FpsCap.fps90.framesPerSecond, 90)
        XCTAssertEqual(FpsCap.fps120.framesPerSecond, 120)
        XCTAssertNil(FpsCap.uncapped.framesPerSecond)
    }

    @MainActor
    func testActiveCapLineShowsRealCapAndDisplayMax() {
        let model = FpsCapSettingsModel(defaults: defaults, displayMaxFramesPerSecond: 120)
        XCTAssertEqual(model.displayMaxFramesPerSecond, 120)

        model.select(.fps30)
        XCTAssertEqual(model.activeCapText, "30 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 30 Hz · Display max: 120 Hz")

        model.select(.fps60)
        XCTAssertEqual(model.activeCapText, "60 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 60 Hz · Display max: 120 Hz")

        // 90 FPS asks for 80 to 120 Hz on a ProMotion display.
        model.select(.fps90)
        XCTAssertEqual(model.activeCapText, "80-120 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 80-120 Hz · Display max: 120 Hz")

        model.select(.fps120)
        XCTAssertEqual(model.activeCapText, "120 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 120 Hz · Display max: 120 Hz")

        model.select(.uncapped)
        XCTAssertEqual(model.activeCapText, "120 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 120 Hz · Display max: 120 Hz")
    }

    @MainActor
    func testActiveCapLineShows60OnALowPowerOr60HzDisplay() {
        let model = FpsCapSettingsModel(defaults: defaults, displayMaxFramesPerSecond: 60)
        XCTAssertEqual(model.displayMaxFramesPerSecond, 60)

        model.select(.fps120)
        XCTAssertEqual(model.activeCapText, "60 Hz")
        XCTAssertEqual(model.activeSummary, "Active cap: 60 Hz · Display max: 60 Hz")

        model.select(.fps90)
        XCTAssertEqual(model.activeCapText, "60 Hz")

        model.select(.uncapped)
        XCTAssertEqual(model.activeCapText, "60 Hz")

        model.select(.fps30)
        XCTAssertEqual(model.activeCapText, "30 Hz")
    }

    @MainActor
    func testDefaultModelReadsTheDisplayMax() {
        let model = FpsCapSettingsModel(defaults: defaults)
        XCTAssertEqual(model.displayMaxFramesPerSecond, max(1, UIScreen.main.maximumFramesPerSecond))
    }

    @MainActor
    func testVersionLineIsFormattedFromBundle() {
        let model = FpsCapSettingsModel(defaults: defaults)
        let short = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        XCTAssertEqual(model.versionLine, "\(short) (\(build))")
    }
}
