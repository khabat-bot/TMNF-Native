import Foundation

// Game start glue for the game screen.
//
// `GameSession` runs the same startup entry the app used at launch
// (`StartupRunner.runAtLaunch()`: the imported `TmForever.exe` when it is in
// the game folder, otherwise the synthetic import check) on its own
// background queue, never on the main thread. It sends the log lines to the
// game screen's Log panel and reports its state.
//
// It does not change the Win32/CPU layer. A full game loop comes later.

/// State of a game run.
enum GameSessionState: Equatable {
    case idle
    case starting
    case running
    case stopped(reason: String)

    /// Short text for the status pill and the log.
    var text: String {
        switch self {
        case .idle: return "idle"
        case .starting: return "starting"
        case .running: return "running"
        case .stopped(let reason): return "stopped (\(reason))"
        }
    }
}

/// Result of one run. `passed` is false when the startup check failed.
struct GameRunResult: Equatable {
    var passed: Bool
}

/// Work that runs on the session queue. `emit` sends one log line. The
/// closure runs on the background queue, never on the main thread.
typealias GameRun = (_ emit: @escaping (String) -> Void) -> GameRunResult

/// Owns the background queue and one game run. Safe to call from any thread.
/// The state and log callbacks run on the caller's thread or on the session
/// queue; hop to the main actor before touching UI.
final class GameSession: @unchecked Sendable {
    let queue: DispatchQueue
    private let runner: GameRun
    private let lock = NSLock()
    private var storedState: GameSessionState = .idle
    private var generation = 0

    /// Called when the state changes.
    var onStateChange: ((GameSessionState) -> Void)?
    /// Called for each log line, on the session queue.
    var onLogLine: ((String) -> Void)?

    init(
        queue: DispatchQueue = DispatchQueue(
            label: "com.khabat.tmnf.native.gamesession",
            qos: .userInitiated
        ),
        runner: @escaping GameRun = GameSession.startupRun
    ) {
        self.queue = queue
        self.runner = runner
    }

    /// Default run: the same entry the app calls at launch. With the imported
    /// `TmForever.exe` in the game folder it runs `tmnf_startup_run_file`,
    /// otherwise `tmnf_startup_run_synthetic`.
    static let startupRun: GameRun = { emit in
        let result = StartupRunner.runAtLaunch()
        emit(result.summaryLine)
        emit(result.detailLine)
        for line in result.logLines where line != result.summaryLine && line != result.detailLine {
            emit(line)
        }
        return GameRunResult(passed: result.passed)
    }

    var state: GameSessionState {
        lock.lock()
        defer { lock.unlock() }
        return storedState
    }

    /// Start a run on the background queue. Does nothing while a run is
    /// already starting or running.
    func start() {
        lock.lock()
        switch storedState {
        case .starting, .running:
            lock.unlock()
            return
        case .idle, .stopped:
            break
        }
        generation += 1
        let token = generation
        storedState = .starting
        lock.unlock()
        onStateChange?(.starting)

        queue.async { [weak self] in
            guard let self, self.isCurrent(token) else { return }
            let emit: (String) -> Void = { [weak self] line in
                guard let self, self.isCurrent(token) else { return }
                self.onLogLine?(line)
            }
            let result = self.runner(emit)
            guard self.isCurrent(token) else { return }
            let next: GameSessionState = result.passed
                ? .running
                : .stopped(reason: "startup failed")
            guard self.move(from: .starting, to: next, token: token) else { return }
            self.onStateChange?(next)
        }
    }

    /// Stop the run. The state becomes `.stopped(reason:)` (default `user`).
    /// A run that is in flight cannot be cut in the middle of the C call; its
    /// late log lines and state change are dropped.
    func stop(reason: String = "user") {
        lock.lock()
        if case .stopped = storedState {
            lock.unlock()
            return
        }
        if case .idle = storedState {
            lock.unlock()
            return
        }
        generation += 1
        storedState = .stopped(reason: reason)
        lock.unlock()
        onStateChange?(.stopped(reason: reason))
    }

    private func isCurrent(_ token: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return generation == token
    }

    private func move(from expected: GameSessionState, to next: GameSessionState, token: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard generation == token, storedState == expected else { return false }
        storedState = next
        return true
    }
}
