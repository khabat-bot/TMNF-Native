import XCTest
@testable import TMNFNative

// Frame runner tests (0.16.5): the C self-test drives the resume/Present/Stop/
// fault paths with a tiny guest loop; the Swift tests use a stub driver to
// check the GameSession frame loop, log forwarding and state changes.

final class GameFrameLoopTests: XCTestCase {
    private final class FrameRecorder: @unchecked Sendable {
        private let lock = NSLock()
        private var storedStates: [GameSessionState] = []
        private var storedLines: [String] = []

        var states: [GameSessionState] {
            lock.lock()
            defer { lock.unlock() }
            return storedStates
        }

        var lines: [String] {
            lock.lock()
            defer { lock.unlock() }
            return storedLines
        }

        func add(state: GameSessionState) {
            lock.lock()
            storedStates.append(state)
            lock.unlock()
        }

        func add(line: String) {
            lock.lock()
            storedLines.append(line)
            lock.unlock()
        }
    }

    private final class FlagBox: @unchecked Sendable {
        private let lock = NSLock()
        private var value = false

        func set(_ newValue: Bool) {
            lock.lock()
            value = newValue
            lock.unlock()
        }

        var get: Bool {
            lock.lock()
            defer { lock.unlock() }
            return value
        }
    }

    private final class CounterBox: @unchecked Sendable {
        private let lock = NSLock()
        private var value = 0

        func increment() {
            lock.lock()
            value += 1
            lock.unlock()
        }

        var get: Int {
            lock.lock()
            defer { lock.unlock() }
            return value
        }
    }

    private func waitUntil(timeout: TimeInterval = 5, _ condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if condition() { return }
            Thread.sleep(forTimeInterval: 0.01)
        }
    }

    func testFrameRunnerResumesPresentsCountsStopsAndReportsFault() {
        guard let raw = tmnf_frame_runner_self_test() else {
            XCTFail("no frame runner self-test result")
            return
        }
        let r = raw.pointee
        XCTAssertEqual(r.passed, 1)
        XCTAssertEqual(r.resume_reached_present, 1)
        XCTAssertEqual(r.frames_increased, 1)
        XCTAssertEqual(r.periodic_logged, 1)
        XCTAssertEqual(r.stop_ended_loop, 1)
        XCTAssertEqual(r.fault_stopped, 1)
        XCTAssertEqual(r.fault_reported, 1)
        XCTAssertEqual(r.log_has_start, 1)
        XCTAssertEqual(r.log_has_stop, 1)
        XCTAssertEqual(r.frames, 60)
        XCTAssertEqual(r.fault_stop_reason, 4)

        guard let logPtr = tmnf_startup_last_log() else {
            XCTFail("no game log")
            return
        }
        let log = String(cString: logPtr)
        XCTAssertTrue(log.contains("[game] frame loop start: eip=0x00401000"), log)
        XCTAssertTrue(log.contains("elapsed_ms="), log)
        XCTAssertTrue(log.contains("[game] frame 60: draws="), log)
        XCTAssertTrue(log.contains("[game] frame loop stop: reason=user"), log)
        XCTAssertTrue(log.contains("[game] stop: stop=4 (fault) eip=0x00401000"), log)
        XCTAssertTrue(log.contains("[game] regs:"), log)
        XCTAssertTrue(log.contains("[game] code at eip=0x00401000: A1 F0 FF FF FF"), log)
        XCTAssertTrue(log.contains("[game] frame loop stop: reason=fault"), log)
        XCTAssertTrue(log.contains("Frame runner self-test PASS"), log)

        // Incremental log read used by the Swift frame loop.
        var lines: [String] = []
        var offset = 0
        var buf = [CChar](repeating: 0, count: 4096)
        while lines.count < 1000 {
            var next = offset
            let got = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_game_log_next_line(offset, ptr.baseAddress, ptr.count, &next)
            }
            if got == 0 { break }
            lines.append(String(cString: buf))
            offset = next
        }
        XCTAssertTrue(lines.contains { $0.hasPrefix("[game] frame loop start:") })
        XCTAssertTrue(lines.contains { $0.hasPrefix("[game] frame 60:") })
        XCTAssertTrue(lines.contains { $0.hasPrefix("[game] frame loop stop: reason=user") })
        XCTAssertTrue(lines.contains { $0.hasPrefix("[game] frame loop stop: reason=fault") })
    }

    func testSessionFrameLoopPresentsForwardsLogsAndStopsOnRequest() {
        let recorder = FrameRecorder()
        let stopRequested = FlagBox()
        let loopExited = FlagBox()
        let frames = CounterBox()
        let logReady = FlagBox()

        let driver = GameFrameDriver(
            isReady: { true },
            start: { true },
            step: { _ in
                if stopRequested.get {
                    loopExited.set(true)
                    return .stopped
                }
                frames.increment()
                logReady.set(true)
                return .presented
            },
            requestStop: { stopRequested.set(true) },
            info: {
                GameFrameInfoSnapshot(
                    frames: UInt64(frames.get),
                    stopReason: 0,
                    stopEIP: 0,
                    faulted: false,
                    running: !loopExited.get
                )
            },
            logLength: { logReady.get ? 1 : 0 },
            drainLog: { offset, emit in
                if offset == 0 && logReady.get {
                    emit("frame line")
                    return 1
                }
                return offset
            }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.frameloop.present"),
            runner: { emit in
                emit("startup line")
                return GameRunResult(passed: true, frameReady: true)
            },
            frameDriver: driver
        )
        session.onStateChange = { recorder.add(state: $0) }
        session.onLogLine = { recorder.add(line: $0) }

        session.start()
        waitUntil { session.state == .running && frames.get >= 3 && logReady.get }
        XCTAssertEqual(session.state, .running)
        XCTAssertEqual(recorder.states, [.starting, .running])
        XCTAssertTrue(recorder.lines.contains("startup line"))
        XCTAssertTrue(recorder.lines.contains("frame line"))

        session.stop()
        waitUntil { loopExited.get }
        XCTAssertTrue(loopExited.get)
        XCTAssertTrue(stopRequested.get)
        XCTAssertEqual(session.state, .stopped(reason: "user"))
        XCTAssertEqual(recorder.states, [.starting, .running, .stopped(reason: "user")])
    }

    func testSessionFrameLoopLaunchesExecutableRequestedByGuest() {
        let recorder = FrameRecorder()
        let stopRequested = FlagBox()
        let loopExited = FlagBox()
        let started = CounterBox()
        let steps = CounterBox()
        let launches = CounterBox()
        let didRequest = FlagBox()
        let request = GameLaunchRequest(
            exeURL: URL(fileURLWithPath: "/tmp/TmForever.exe"),
            arguments: ""
        )

        let driver = GameFrameDriver(
            isReady: { true },
            start: {
                started.increment()
                return true
            },
            step: { _ in
                if stopRequested.get {
                    loopExited.set(true)
                    return .stopped
                }
                steps.increment()
                return .presented
            },
            requestStop: { stopRequested.set(true) },
            info: {
                GameFrameInfoSnapshot(
                    frames: UInt64(steps.get),
                    stopReason: 0,
                    stopEIP: 0,
                    faulted: false,
                    running: !loopExited.get
                )
            },
            logLength: { 0 },
            drainLog: { offset, _ in offset },
            takeLaunch: {
                if steps.get >= 1 && !didRequest.get {
                    didRequest.set(true)
                    return request
                }
                return nil
            }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.frameloop.launch"),
            runner: { _ in GameRunResult(passed: true, frameReady: true) },
            launchRunner: { req, emit in
                launches.increment()
                emit("launching \(req.exeURL.lastPathComponent)")
                return GameRunResult(passed: true, frameReady: true)
            },
            frameDriver: driver
        )
        session.onStateChange = { recorder.add(state: $0) }
        session.onLogLine = { recorder.add(line: $0) }

        session.start()
        waitUntil { launches.get >= 1 && started.get >= 2 }
        XCTAssertEqual(launches.get, 1)
        XCTAssertEqual(started.get, 2)
        XCTAssertTrue(recorder.lines.contains("launching TmForever.exe"))
        XCTAssertEqual(session.state, .running)

        session.stop()
        waitUntil { loopExited.get }
        XCTAssertTrue(loopExited.get)
    }

    func testSessionLaunchesPendingRequestWhenStartupHasNoFrame() {
        let recorder = FrameRecorder()
        let stopRequested = FlagBox()
        let loopExited = FlagBox()
        let started = CounterBox()
        let launches = CounterBox()
        let consumed = FlagBox()
        let request = GameLaunchRequest(
            exeURL: URL(fileURLWithPath: "/tmp/TmForever.exe"),
            arguments: "/bench"
        )

        let driver = GameFrameDriver(
            isReady: { true },
            start: {
                started.increment()
                return true
            },
            step: { _ in
                if stopRequested.get {
                    loopExited.set(true)
                    return .stopped
                }
                return .presented
            },
            requestStop: { stopRequested.set(true) },
            info: {
                GameFrameInfoSnapshot(
                    frames: 0,
                    stopReason: 0,
                    stopEIP: 0,
                    faulted: false,
                    running: !loopExited.get
                )
            },
            logLength: { 0 },
            drainLog: { offset, _ in offset },
            takeLaunch: {
                if !consumed.get {
                    consumed.set(true)
                    return request
                }
                return nil
            }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.frameloop.launchnoframe"),
            runner: { _ in GameRunResult(passed: true, frameReady: false) },
            launchRunner: { req, emit in
                launches.increment()
                emit("launching \(req.exeURL.lastPathComponent)\(req.arguments)")
                return GameRunResult(passed: true, frameReady: true)
            },
            frameDriver: driver
        )
        session.onStateChange = { recorder.add(state: $0) }
        session.onLogLine = { recorder.add(line: $0) }

        session.start()
        waitUntil { launches.get >= 1 && started.get >= 1 }
        XCTAssertEqual(launches.get, 1)
        XCTAssertTrue(recorder.lines.contains("launching TmForever.exe/bench"))
        XCTAssertEqual(session.state, .running)

        session.stop()
        waitUntil { loopExited.get }
        XCTAssertTrue(loopExited.get)
        XCTAssertEqual(session.state, .stopped(reason: "user"))
        XCTAssertEqual(recorder.states, [.starting, .running, .stopped(reason: "user")])
    }

    func testSessionFrameLoopStopsWhenLaunchedExecutableExitsWithoutFrame() {
        let recorder = FrameRecorder()
        let stopRequested = FlagBox()
        let loopExited = FlagBox()
        let started = CounterBox()
        let steps = CounterBox()
        let launches = CounterBox()
        let didRequest = FlagBox()
        let request = GameLaunchRequest(
            exeURL: URL(fileURLWithPath: "/tmp/TmForever.exe"),
            arguments: ""
        )

        let driver = GameFrameDriver(
            isReady: { true },
            start: {
                started.increment()
                return true
            },
            step: { _ in
                if stopRequested.get {
                    loopExited.set(true)
                    return .stopped
                }
                steps.increment()
                return .presented
            },
            requestStop: { stopRequested.set(true) },
            info: {
                GameFrameInfoSnapshot(
                    frames: UInt64(steps.get),
                    stopReason: 0,
                    stopEIP: 0,
                    faulted: false,
                    running: !loopExited.get
                )
            },
            logLength: { 0 },
            drainLog: { offset, _ in offset },
            takeLaunch: {
                if steps.get >= 1 && !didRequest.get {
                    didRequest.set(true)
                    return request
                }
                return nil
            }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.frameloop.launchnofframe"),
            runner: { _ in GameRunResult(passed: true, frameReady: true) },
            launchRunner: { req, emit in
                launches.increment()
                emit("launching \(req.exeURL.lastPathComponent)")
                return GameRunResult(passed: true, frameReady: false)
            },
            frameDriver: driver
        )
        session.onStateChange = { recorder.add(state: $0) }
        session.onLogLine = { recorder.add(line: $0) }

        session.start()
        waitUntil {
            if case .stopped = session.state { return true }
            return false
        }
        XCTAssertEqual(launches.get, 1)
        XCTAssertEqual(started.get, 1)
        XCTAssertEqual(session.state, .stopped(reason: "game exited"))
        XCTAssertEqual(recorder.states, [.starting, .running, .stopped(reason: "game exited")])
        XCTAssertTrue(recorder.lines.contains("launching TmForever.exe"))
    }

    func testSessionFrameLoopFaultStopsAndReportsReason() {
        let recorder = FrameRecorder()
        let logReady = FlagBox()

        let driver = GameFrameDriver(
            isReady: { true },
            start: { true },
            step: { _ in
                logReady.set(true)
                return .fault
            },
            requestStop: {},
            info: {
                GameFrameInfoSnapshot(
                    frames: 0,
                    stopReason: 4,
                    stopEIP: 0x00401000,
                    faulted: true,
                    running: false
                )
            },
            logLength: { logReady.get ? 1 : 0 },
            drainLog: { offset, emit in
                if offset == 0 && logReady.get {
                    emit("fault line")
                    return 1
                }
                return offset
            }
        )
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.frameloop.fault"),
            runner: { emit in
                emit("startup line")
                return GameRunResult(passed: true, frameReady: true)
            },
            frameDriver: driver
        )
        session.onStateChange = { recorder.add(state: $0) }
        session.onLogLine = { recorder.add(line: $0) }

        session.start()
        waitUntil {
            if case .stopped = session.state { return true }
            return false
        }
        XCTAssertEqual(session.state, .stopped(reason: "fault"))
        XCTAssertEqual(recorder.states, [.starting, .running, .stopped(reason: "fault")])
        XCTAssertTrue(recorder.lines.contains("fault line"))
    }
}
