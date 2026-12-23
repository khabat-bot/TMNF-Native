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

    func testFrameRangeMappingOnProMotionDisplay() {
        // iPhone ProMotion supports 24, 30, 40, 48, 60, 80 and 120 Hz.
        XCTAssertEqual(
            FpsCap.fps30.frameRange(displayMax: 120),
            FpsFrameRange(minimum: 30, maximum: 30, preferred: 30)
        )
        XCTAssertEqual(
            FpsCap.fps60.frameRange(displayMax: 120),
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
        // 90 is not a ProMotion rate: ask for 80 to 120 so it lands on 120 or 80.
        XCTAssertEqual(
            FpsCap.fps90.frameRange(displayMax: 120),
            FpsFrameRange(minimum: 80, maximum: 120, preferred: 90)
        )
        XCTAssertEqual(
            FpsCap.fps120.frameRange(displayMax: 120),
            FpsFrameRange(minimum: 120, maximum: 120, preferred: 120)
        )
        // Uncapped asks for the display maximum (120 Hz here).
        XCTAssertEqual(
            FpsCap.uncapped.frameRange(displayMax: 120),
            FpsFrameRange(minimum: 120, maximum: 120, preferred: 120)
        )

        XCTAssertEqual(FpsCap.fps30.activeDescription(displayMax: 120), "30 Hz")
        XCTAssertEqual(FpsCap.fps60.activeDescription(displayMax: 120), "60 Hz")
        XCTAssertEqual(FpsCap.fps90.activeDescription(displayMax: 120), "80-120 Hz")
        XCTAssertEqual(FpsCap.fps120.activeDescription(displayMax: 120), "120 Hz")
        XCTAssertEqual(FpsCap.uncapped.activeDescription(displayMax: 120), "120 Hz")
    }

    func testFrameRangeClampsToDisplayMaxAndLowPowerMode() {
        // 60 Hz display (or Low Power Mode): rates above 60 are clamped to 60.
        for cap in FpsCap.allCases {
            let range = cap.frameRange(displayMax: 60)
            XCTAssertLessThanOrEqual(range.maximum, 60, "maximum for \(cap)")
            XCTAssertLessThanOrEqual(range.minimum, range.maximum, "minimum for \(cap)")
            XCTAssertGreaterThanOrEqual(range.preferred, range.minimum, "preferred for \(cap)")
            XCTAssertLessThanOrEqual(range.preferred, range.maximum, "preferred for \(cap)")
        }
        XCTAssertEqual(
            FpsCap.fps30.frameRange(displayMax: 60),
            FpsFrameRange(minimum: 30, maximum: 30, preferred: 30)
        )
        XCTAssertEqual(
            FpsCap.fps60.frameRange(displayMax: 60),
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
        XCTAssertEqual(
            FpsCap.fps90.frameRange(displayMax: 60),
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
        XCTAssertEqual(
            FpsCap.fps120.frameRange(displayMax: 60),
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
        XCTAssertEqual(
            FpsCap.uncapped.frameRange(displayMax: 60),
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
        XCTAssertEqual(FpsCap.fps30.activeDescription(displayMax: 60), "30 Hz")
        XCTAssertEqual(FpsCap.fps60.activeDescription(displayMax: 60), "60 Hz")
        XCTAssertEqual(FpsCap.fps90.activeDescription(displayMax: 60), "60 Hz")
        XCTAssertEqual(FpsCap.fps120.activeDescription(displayMax: 60), "60 Hz")
        XCTAssertEqual(FpsCap.uncapped.activeDescription(displayMax: 60), "60 Hz")
    }

    func testCoordinatorAppliesSavedCapWhenViewIsCreated() {
        let store = FpsCapStore(defaults: defaults)
        store.save(.fps90)
        let coordinator = GameMetalCoordinator(store: store)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)
        XCTAssertEqual(view.preferredFramesPerSecond, 90)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsCap.fps90.frameRange(displayMax: coordinator.appliedDisplayMax)
        )
        XCTAssertGreaterThanOrEqual(coordinator.appliedDisplayMax, 60)
    }

    func testCoordinatorAppliesDisplayLinkRangeForEveryOption() {
        let store = FpsCapStore(defaults: defaults)
        let coordinator = GameMetalCoordinator(store: store, displayMaxFramesPerSecond: 120)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)

        coordinator.apply(.fps30)
        XCTAssertEqual(view.preferredFramesPerSecond, 30)
        XCTAssertEqual(coordinator.appliedDisplayMax, 120)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 30, maximum: 30, preferred: 30)
        )

        coordinator.apply(.fps60)
        XCTAssertEqual(view.preferredFramesPerSecond, 60)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )

        coordinator.apply(.fps90)
        XCTAssertEqual(view.preferredFramesPerSecond, 90)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 80, maximum: 120, preferred: 90)
        )

        coordinator.apply(.fps120)
        XCTAssertEqual(view.preferredFramesPerSecond, 120)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 120, maximum: 120, preferred: 120)
        )

        coordinator.apply(.uncapped)
        XCTAssertEqual(view.preferredFramesPerSecond, 0)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 120, maximum: 120, preferred: 120)
        )
    }

    func testCoordinatorClampsToLowPowerMode60() {
        let store = FpsCapStore(defaults: defaults)
        let coordinator = GameMetalCoordinator(store: store, displayMaxFramesPerSecond: 60)
        let view = MTKView(frame: .zero, device: coordinator.device)
        coordinator.attach(view: view)

        coordinator.apply(.fps120)
        XCTAssertEqual(coordinator.appliedDisplayMax, 60)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )

        coordinator.apply(.uncapped)
        XCTAssertEqual(
            coordinator.appliedRange,
            FpsFrameRange(minimum: 60, maximum: 60, preferred: 60)
        )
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
