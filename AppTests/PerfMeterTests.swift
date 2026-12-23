import XCTest
@testable import TMNFNative

// Performance overlay meter tests with a fake clock. No Metal, no UI.

final class PerfMeterTests: XCTestCase {
    func testSteady60HzGives60FPSAndNoLateFrames() {
        var meter = PerfMeter()
        let step = 1.0 / 60.0
        for i in 0...120 {
            meter.record(at: Double(i) * step, cap: 60)
        }
        let snapshot = meter.snapshot
        XCTAssertEqual(snapshot.fps, 60)
        XCTAssertEqual(snapshot.lateFrames, 0)
        XCTAssertEqual(snapshot.capText, "60")
    }

    func test16msJitterIsNotLate() {
        var meter = PerfMeter()
        var time: TimeInterval = 0
        for _ in 0...80 {
            meter.record(at: time, cap: 60)
            time += 0.016
        }
        XCTAssertEqual(meter.snapshot.lateFrames, 0)
    }

    func test40msGapAt60CapIsLate() {
        var meter = PerfMeter()
        meter.record(at: 0, cap: 60)
        meter.record(at: 1.0 / 60.0, cap: 60)
        meter.record(at: 1.0 / 60.0 + 0.040, cap: 60)
        XCTAssertEqual(meter.snapshot.lateFrames, 1)
    }

    func testCapChangeResetsTheWindow() {
        var meter = PerfMeter()
        for i in 0...60 {
            meter.record(at: Double(i) / 60.0, cap: 60)
        }
        XCTAssertEqual(meter.snapshot.fps, 60)

        meter.record(at: 1.05, cap: 120)
        let snapshot = meter.snapshot
        XCTAssertEqual(snapshot.cap, 120)
        XCTAssertEqual(snapshot.fps, 0)
        XCTAssertEqual(snapshot.lateFrames, 0)

        for i in 1...120 {
            meter.record(at: 1.05 + Double(i) / 120.0, cap: 120)
        }
        XCTAssertEqual(meter.snapshot.fps, 120)
    }

    func testUncappedCapHasNoLateCheckAndReadsUncapped() {
        var meter = PerfMeter()
        meter.record(at: 0, cap: 0)
        meter.record(at: 0.2, cap: 0)
        XCTAssertEqual(meter.snapshot.capText, "uncapped")
        XCTAssertEqual(meter.snapshot.lateFrames, 0)
    }
}