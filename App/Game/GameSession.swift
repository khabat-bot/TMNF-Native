import Foundation

// Game start glue for the game screen.
//
// `GameSession` runs the same startup entry the app used at launch
// (`StartupRunner.runAtLaunch()`: the imported `TmForever.exe` when it is in
// the game folder, otherwise the synthetic import check) on its own
// background queue, never on the main thread. When startup reaches the first
// Present and leaves the imported game at that frame boundary, it continues
// into the C frame runner for as long as the session runs. It sends the log
// lines to the game screen's Log panel and reports its state.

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

/// Outcome of one C frame-runner step.
enum GameFrameStep: Equatable {
    case budget
    case presented
    case stopped
    case fault
}

/// A ShellExecute request from the running guest (the TMNF launcher asks for
/// TmForever.exe this way). The app stops the current image and starts this
/// executable in the same session.
struct GameLaunchRequest: Equatable {
    let exeURL: URL
    let arguments: String
}

/// Result of one startup run. `passed` is false when the startup check failed;
/// `frameReady` is true when the imported game reached its first Present and
/// the frame runner can continue it.
struct GameRunResult: Equatable {
    var passed: Bool
    var frameReady: Bool = false
}

/// Work that runs on the session queue. `emit` sends one log line. The
/// closure runs on the background queue, never on the main thread.
typealias GameRun = (_ emit: @escaping (String) -> Void) -> GameRunResult
typealias GameLaunchRun = (_ request: GameLaunchRequest,
                           _ emit: @escaping (String) -> Void) -> GameRunResult

/// Small snapshot of the frame runner state.
struct GameFrameInfoSnapshot: Equatable {
    var frames: UInt64 = 0
    var stopReason: UInt32 = 0
    var stopEIP: UInt32 = 0
    var faulted: Bool = false
    var running: Bool = false
}

/// C frame-runner bridge. Tests replace it with a stub driver.
struct GameFrameDriver: @unchecked Sendable {
    var isReady: () -> Bool
    var start: () -> Bool
    var step: (UInt32) -> GameFrameStep
    var requestStop: () -> Void
    var info: () -> GameFrameInfoSnapshot
    var logLength: () -> Int
    var drainLog: (_ offset: Int, _ emit: (String) -> Void) -> Int
    var takeLaunch: () -> GameLaunchRequest? = { nil }

    init(
        isReady: @escaping () -> Bool,
        start: @escaping () -> Bool,
        step: @escaping (UInt32) -> GameFrameStep,
        requestStop: @escaping () -> Void,
        info: @escaping () -> GameFrameInfoSnapshot,
        logLength: @escaping () -> Int,
        drainLog: @escaping (_ offset: Int, _ emit: (String) -> Void) -> Int,
        takeLaunch: @escaping () -> GameLaunchRequest? = { nil }
    ) {
        self.isReady = isReady
        self.start = start
        self.step = step
        self.requestStop = requestStop
        self.info = info
        self.logLength = logLength
        self.drainLog = drainLog
        self.takeLaunch = takeLaunch
    }

    static let native = GameFrameDriver(
        isReady: { tmnf_game_frame_ready() != 0 },
        start: { tmnf_game_frame_start() != 0 },
        step: { budget in
            switch tmnf_game_frame_step(budget) {
            case 1: return .presented   // TMNF_FRAME_RESULT_PRESENT
            case 0: return .budget      // TMNF_FRAME_RESULT_BUDGET
            case 3: return .fault       // TMNF_FRAME_RESULT_FAULT
            default: return .stopped    // TMNF_FRAME_RESULT_STOPPED
            }
        },
        requestStop: { tmnf_game_frame_request_stop() },
        info: {
            var raw = TmnfFrameInfo()
            tmnf_game_frame_get_info(&raw)
            return GameFrameInfoSnapshot(
                frames: raw.frames,
                stopReason: raw.stop_reason,
                stopEIP: raw.stop_eip,
                faulted: raw.faulted != 0,
                running: raw.running != 0
            )
        },
        logLength: { Int(tmnf_game_log_length()) },
        drainLog: { offset, emit in
            var cursor = offset
            var buf = [CChar](repeating: 0, count: 4096)
            while true {
                var next = cursor
                let got = buf.withUnsafeMutableBufferPointer { ptr in
                    tmnf_game_log_next_line(cursor, ptr.baseAddress, ptr.count, &next)
                }
                if got == 0 { break }
                cursor = next
                emit(String(cString: buf))
            }
            return cursor
        },
        takeLaunch: {
            var exe = [CChar](repeating: 0, count: 1024)
            var args = [CChar](repeating: 0, count: 1024)
            let got = exe.withUnsafeMutableBufferPointer { eb in
                args.withUnsafeMutableBufferPointer { ab in
                    tmnf_win32_take_launch_request(eb.baseAddress!, eb.count,
                                                   ab.baseAddress!, ab.count)
                }
            }
            guard got != 0 else { return nil }
            let path = String(cString: exe)
            guard !path.isEmpty else { return nil }
            return GameLaunchRequest(exeURL: URL(fileURLWithPath: path),
                                     arguments: String(cString: args))
        }
    )
}

/// Owns the background queue and one game run. Safe to call from any thread.
/// The state and log callbacks run on the caller's thread or on the session
/// queue; hop to the main actor before touching UI.
final class GameSession: @unchecked Sendable {
    let queue: DispatchQueue
    private let runner: GameRun
    private let launchRunner: GameLaunchRun
    private let frameDriver: GameFrameDriver
    private let lock = NSLock()
    private var storedState: GameSessionState = .idle
    private var generation = 0
    private var frameStopRequest: (() -> Void)?

    /// Called when the state changes.
    var onStateChange: ((GameSessionState) -> Void)?
    /// Called for each log line, on the session queue.
    var onLogLine: ((String) -> Void)?

    /// Per-step instruction budget while the frame loop runs. It only yields
    /// back to the app; there is no total or wall-clock cap during play.
    static let frameBudget: UInt32 = 2_000_000

    init(
        queue: DispatchQueue = DispatchQueue(
            label: "com.khabat.tmnf.native.gamesession",
            qos: .userInitiated
        ),
        runner: @escaping GameRun = GameSession.startupRun,
        launchRunner: @escaping GameLaunchRun = GameSession.launchRun,
        frameDriver: GameFrameDriver = .native
    ) {
        self.queue = queue
        self.runner = runner
        self.launchRunner = launchRunner
        self.frameDriver = frameDriver
    }

    /// Default run: the same entry the app calls at launch. With the imported
    /// `TmForever.exe` in the game folder it runs `tmnf_startup_run_file`,
    /// otherwise `tmnf_startup_run_synthetic`. After the first Present the
    /// frame runner can continue the imported game.
    static let startupRun: GameRun = { emit in
        let result = StartupRunner.runAtLaunch()
        emit(result.summaryLine)
        emit(result.detailLine)
        for line in result.logLines where line != result.summaryLine && line != result.detailLine {
            emit(line)
        }
        let ready = result.passed && tmnf_game_frame_ready() != 0
        return GameRunResult(passed: result.passed, frameReady: ready)
    }

    /// Runs an executable requested by the guest's ShellExecute (for example
    /// the TMNF launcher asking for TmForever.exe).
    static let launchRun: GameLaunchRun = { request, emit in
        emit("launching \(request.exeURL.lastPathComponent)\(request.arguments.isEmpty ? "" : " " + request.arguments)")
        let result = StartupRunner.runImported(exeURL: request.exeURL,
                                               gameRoot: GameFileStore.gameDirectory,
                                               arguments: request.arguments)
        emit(result.summaryLine)
        emit(result.detailLine)
        for line in result.logLines where line != result.summaryLine && line != result.detailLine {
            emit(line)
        }
        let ready = result.passed && tmnf_game_frame_ready() != 0
        return GameRunResult(passed: result.passed, frameReady: ready)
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
            guard result.passed else {
                let next = GameSessionState.stopped(reason: "startup failed")
                guard self.move(from: .starting, to: next, token: token) else { return }
                self.onStateChange?(next)
                return
            }
            guard self.move(from: .starting, to: .running, token: token) else { return }
            self.onStateChange?(.running)
            if result.frameReady {
                self.runFrameLoop(token: token, emit: emit)
            } else if let pending = self.frameDriver.takeLaunch() {
                // A guest can stage a ShellExecute hand-off and exit before its
                // first Present (the TMNF launcher does); start that executable.
                self.runFrameLoop(token: token, emit: emit, pendingLaunch: pending)
            }
        }
    }

    /// Stop the run. The state becomes `.stopped(reason:)` (default `user`).
    /// A startup that is in flight cannot be cut in the middle of the C call;
    /// its late log lines and state change are dropped. A running frame loop
    /// is asked to stop and ends at the next frame boundary.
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
        let stopHook = frameStopRequest
        frameStopRequest = nil
        lock.unlock()
        stopHook?()
        onStateChange?(.stopped(reason: reason))
    }

    /// Drives the C frame runner until Stop, a fault, or the game exiting.
    /// Log lines appended by the runner are forwarded through `emit`.
    private func runFrameLoop(token: Int, emit: @escaping (String) -> Void,
                              pendingLaunch: GameLaunchRequest? = nil) {
        let driver = frameDriver
        lock.lock()
        guard generation == token, storedState == .running else {
            lock.unlock()
            return
        }
        frameStopRequest = { driver.requestStop() }
        lock.unlock()
        defer {
            lock.lock()
            frameStopRequest = nil
            lock.unlock()
        }
        var logOffset = driver.logLength()
        if let request = pendingLaunch ?? driver.takeLaunch() {
            guard launchAndStart(request, token: token, emit: emit) else { return }
            logOffset = driver.logLength()
        } else {
            guard driver.isReady(), driver.start() else {
                finishFrameLoop(reason: "frame loop failed", token: token)
                return
            }
        }
        while true {
            let step = driver.step(GameSession.frameBudget)
            if driver.logLength() > logOffset {
                logOffset = driver.drainLog(logOffset, emit)
            }
            if let request = driver.takeLaunch() {
                guard launchAndStart(request, token: token, emit: emit) else { return }
                logOffset = driver.logLength()
                continue
            }
            switch step {
            case .budget, .presented:
                continue
            case .fault:
                finishFrameLoop(reason: "fault", token: token)
                return
            case .stopped:
                let info = driver.info()
                finishFrameLoop(reason: info.faulted ? "fault" : "game exited", token: token)
                return
            }
        }
    }

    /// Stops feeding the current guest image, starts the executable the guest
    /// requested through ShellExecute, and restarts the frame loop for it.
    private func launchAndStart(_ request: GameLaunchRequest, token: Int,
                                emit: @escaping (String) -> Void) -> Bool {
        guard isCurrent(token) else { return false }
        let result = launchRunner(request, emit)
        guard isCurrent(token) else { return false }
        guard result.passed else {
            finishFrameLoop(reason: "launch failed", token: token)
            return false
        }
        guard result.frameReady else { return false }
        guard frameDriver.isReady(), frameDriver.start() else {
            finishFrameLoop(reason: "frame loop failed", token: token)
            return false
        }
        return true
    }

    private func finishFrameLoop(reason: String, token: Int) {
        lock.lock()
        guard generation == token, storedState == .running else {
            lock.unlock()
            return
        }
        let next = GameSessionState.stopped(reason: reason)
        storedState = next
        lock.unlock()
        onStateChange?(next)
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
