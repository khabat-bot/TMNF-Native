import XCTest
import MetalKit
@testable import TMNFNative

// FPS cap apply tests: the saved cap must reach the Metal view, the D3D9
// Present pacing and the game frame pacer. Isolated UserDefaults, no network.

final class FpsCapApplyTests: XCTestCase {
    private var suiteName: String!
    private var defaults: UserDefaults!

    override func setUp() {
        super.setUp()
        suiteName = "com.khabat.tmnf.fpsapply.tests.\(UUID().uuidString)"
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

    func testMtkFramesPerSecondMapping() {
        XCTAssertEqual(FpsCap.fps30.mtkPreferredFramesPerSecond, 30)
        XCTAssertEqual(FpsCap.fps60.mtkPreferredFramesPerSecond, 60)
        XCTAssertEqual(FpsCap.fps90.mtkPreferredFramesPerSecond, 90)
        XCTAssertEqual(FpsCap.fps120.mtkPreferredFramesPerSecond, 120)
        XCTAssertEqual(FpsCap.uncapped.mtkPreferredFramesPerSecond, 0)
    }

    func testCoordinatorAppliesSavedCapWhenViewIsCreated() {
        let store = FpsCapStore(defaults: defaults)
        store.save(.fps90)
        let coordinator = GameMetalCoordinator(store: store)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)
        XCTAssertEqual(view.preferredFramesPerSecond, 90)
    }

    func testCoordinatorDefaultsTo60AndAppliesEveryOptionAtOnce() {
        let store = FpsCapStore(defaults: defaults)
        let coordinator = GameMetalCoordinator(store: store)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)
        XCTAssertEqual(view.preferredFramesPerSecond, 60)

        coordinator.apply(.fps30)
        XCTAssertEqual(view.preferredFramesPerSecond, 30)
        coordinator.apply(.fps90)
        XCTAssertEqual(view.preferredFramesPerSecond, 90)
        coordinator.apply(.fps120)
        XCTAssertEqual(view.preferredFramesPerSecond, 120)
        coordinator.apply(.uncapped)
        XCTAssertEqual(view.preferredFramesPerSecond, 0)
        coordinator.apply(.fps60)
        XCTAssertEqual(view.preferredFramesPerSecond, 60)
    }

    @MainActor
    func testPickingInTheSheetUpdatesTheLiveViewAtOnce() {
        let store = FpsCapStore(defaults: defaults)
        let coordinator = GameMetalCoordinator(store: store)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)
        let model = FpsCapSettingsModel(defaults: defaults)

        model.select(.fps120)
        XCTAssertEqual(view.preferredFramesPerSecond, 120)
        model.select(.uncapped)
        XCTAssertEqual(view.preferredFramesPerSecond, 0)
        model.select(.fps30)
        XCTAssertEqual(view.preferredFramesPerSecond, 30)
    }

    func testFramePacerFollowsTheSavedCap() {
        var now: TimeInterval = 100.0
        var slept: [TimeInterval] = []
        let store = FpsCapStore(defaults: defaults)
        let pacer = GameFramePacer(
            store: store,
            sleep: { interval in slept.append(interval); now += interval },
            clock: { now }
        )

        // Default 60: the first frame sets the baseline, then 1/60 s per frame.
        XCTAssertEqual(pacer.waitForNextFrame(), 0)
        XCTAssertEqual(pacer.waitForNextFrame(), 1.0 / 60.0, accuracy: 0.0001)
        XCTAssertEqual(pacer.waitForNextFrame(), 1.0 / 60.0, accuracy: 0.0001)

        // Change to 30: the next frame re-baselines, then 1/30 s per frame.
        store.save(.fps30)
        XCTAssertEqual(pacer.waitForNextFrame(), 0)
        XCTAssertEqual(pacer.waitForNextFrame(), 1.0 / 30.0, accuracy: 0.0001)

        // Uncapped never waits.
        store.save(.uncapped)
        slept.removeAll()
        XCTAssertEqual(pacer.waitForNextFrame(), 0)
        XCTAssertEqual(pacer.waitForNextFrame(), 0)
        XCTAssertTrue(slept.isEmpty)
    }
}
