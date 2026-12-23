import Foundation

/// Frame timing meter for the performance overlay.
///
/// It keeps a one second window of display-link tick times and the applied
/// FPS cap, and reports the measured FPS and the number of late frames. A
/// frame is late when it arrives more than 1.5x the cap interval after the
/// previous one. It has no Metal or UI dependency, so tests can feed a fake
/// clock.
struct PerfMeter {
    struct Snapshot: Equatable {
        let fps: Int
        let cap: Int
        let lateFrames: Int
        var capText: String { cap > 0 ? "\(cap)" : "uncapped" }
    }

    /// Length of the measurement window.
    var windowSeconds: TimeInterval = 1.0

    private var ticks: [TimeInterval] = []
    private var lateTicks: [TimeInterval] = []
    private var lastTick: TimeInterval?
    private var cap = 0

    /// Records one display-link tick at `time` (seconds, monotonic).
    mutating func record(at time: TimeInterval, cap newCap: Int) {
        let newCap = max(0, newCap)
        if newCap != cap {
            reset(cap: newCap)
        }
        if let last = lastTick, cap > 0 {
            let interval = 1.0 / Double(cap)
            if time - last > interval * 1.5 {
                lateTicks.append(time)
            }
        }
        lastTick = time
        ticks.append(time)
        let cutoff = time - windowSeconds
        while let first = ticks.first, first < cutoff {
            ticks.removeFirst()
        }
        while let first = lateTicks.first, first < cutoff {
            lateTicks.removeFirst()
        }
    }

    /// Current window values. FPS is the average of the tick intervals in the
    /// window, rounded; it is 0 until there are two ticks.
    var snapshot: Snapshot {
        var fps = 0
        if ticks.count >= 2, let first = ticks.first, let last = ticks.last, last > first {
            let average = (last - first) / Double(ticks.count - 1)
            fps = average > 0 ? Int((1.0 / average).rounded()) : 0
        }
        return Snapshot(fps: fps, cap: cap, lateFrames: lateTicks.count)
    }

    /// Clears the window (cap change or a new game run).
    mutating func reset(cap newCap: Int? = nil) {
        ticks.removeAll()
        lateTicks.removeAll()
        lastTick = nil
        if let newCap {
            cap = max(0, newCap)
        }
    }
}