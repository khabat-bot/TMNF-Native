import XCTest
@testable import TMNFNative

// Game start glue tests. They use a stub runner, so no real exe is loaded.

final class GameSessionTests: XCTestCase {
    private final class Recorder: @unchecked Sendable {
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

        func add(_ state: GameSessionState) {
            lock.lock()
            storedStates.append(state)
            lock.unlock()
        }

        func add(_ line: String) {
            lock.lock()
            storedLines.append(line)
            lock.unlock()
        }
    }

    private func waitUntil(timeout: TimeInterval = 5, _ condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if condition() { return }
            Thread.sleep(forTimeInterval: 0.01)
        }
    }

    func testStartGoesStartingThenRunningLogsLinesAndStopEndsStopped() {
        let recorder = Recorder()
        let session = GameSession(runner: { emit in
            emit("first log line")
            emit("second log line")
            return GameRunResult(passed: true)
        })
        session.onStateChange = { recorder.add($0) }
        session.onLogLine = { recorder.add($0) }

        session.start()
        waitUntil { recorder.states.contains(.running) }

        XCTAssertEqual(recorder.states.first, .starting)
        XCTAssertEqual(recorder.states, [.starting, .running])
        XCTAssertEqual(recorder.lines, ["first log line", "second log line"])
        XCTAssertEqual(session.state, .running)

        session.stop()
        XCTAssertEqual(session.state, .stopped(reason: "user"))
        XCTAssertEqual(recorder.states.last, .stopped(reason: "user"))
    }

    func testFailedRunStopsWithReason() {
        let recorder = Recorder()
        let session = GameSession(runner: { emit in
            emit("startup line")
            return GameRunResult(passed: false)
        })
        session.onStateChange = { recorder.add($0) }
        session.onLogLine = { recorder.add($0) }

        session.start()
        waitUntil {
            if case .stopped = session.state { return true }
            return false
        }

        XCTAssertEqual(session.state, .stopped(reason: "startup failed"))
        XCTAssertEqual(recorder.states, [.starting, .stopped(reason: "startup failed")])
        XCTAssertEqual(recorder.lines, ["startup line"])
    }

    func testSecondStartWhileRunningIsIgnored() {
        let recorder = Recorder()
        let counter = Recorder()
        let session = GameSession(runner: { emit in
            counter.add("run")
            emit("line")
            return GameRunResult(passed: true)
        })
        session.onStateChange = { recorder.add($0) }

        session.start()
        waitUntil { session.state == .running }
        session.start()
        session.stop()

        XCTAssertEqual(recorder.states, [.starting, .running, .stopped(reason: "user")])
        XCTAssertEqual(counter.lines, ["run"])
    }

    @MainActor
    func testModelForwardsSessionLogsAndTracksStates() async throws {
        let session = GameSession(
            queue: DispatchQueue(label: "com.khabat.tmnf.tests.gamesession"),
            runner: { emit in
                emit("stub startup line")
                return GameRunResult(passed: true)
            }
        )
        let model = GameScreenModel(session: session)
        XCTAssertEqual(model.gameState, .idle)
        XCTAssertFalse(model.isGameActive)

        model.commands.start()
        let deadline = Date().addingTimeInterval(3)
        while model.gameState != .running && Date() < deadline {
            try await Task.sleep(nanoseconds: 10_000_000)
        }

        XCTAssertEqual(model.gameState, .running)
        XCTAssertEqual(model.phase, .running)
        XCTAssertTrue(model.isGameActive)
        XCTAssertFalse(model.showLog)
        XCTAssertTrue(model.logLines.contains("[startup] stub startup line"))
        XCTAssertTrue(model.logLines.contains("[game] game running"))
        XCTAssertTrue(model.logLines.contains(where: { $0.hasPrefix("[launch] Version ") }))
        XCTAssertTrue(model.statusLine.contains("game: running"))

        model.commands.stop()
        let stopDeadline = Date().addingTimeInterval(3)
        while model.gameState != .stopped(reason: "user") && Date() < stopDeadline {
            try await Task.sleep(nanoseconds: 10_000_000)
        }
        XCTAssertEqual(model.gameState, .stopped(reason: "user"))
        XCTAssertEqual(model.phase, .idle)
        XCTAssertFalse(model.isGameActive)
        XCTAssertTrue(model.logLines.contains("[game] game stopped (user)"))
        XCTAssertTrue(model.statusLine.contains("game: stopped (user)"))
    }
}
