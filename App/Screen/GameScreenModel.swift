import Foundation
import MetalKit
import SwiftUI
import UIKit

/// Phases of the game worker. The game layer starts and stops it through
/// `commands`; the heavy work runs on a background queue.
enum GamePhase: Equatable {
    case idle
    case starting
    case running
    case stopping
    case failed(String)
}

/// Handlers the game layer installs later. They are called on the game queue,
/// not on the main thread. The Start/Stop commands use `session`
/// (`GameSession` in `App/Game/`) instead.
struct GameScreenHandlers {
    var start: (() -> Void)?
    var stop: (() -> Void)?
}

/// Commands for the Win32/CPU layer. Safe to call from the main thread at any
/// time: the request hops to the main actor, the heavy work runs on a
/// background queue, and the UI is updated back on the main thread.
struct GameScreenCommands {
    var start: () -> Void
    var stop: () -> Void
    var isRunning: () -> Bool
}

/// Lock-protected staging buffer for log lines arriving from the game queue.
/// The first line schedules one main-actor flush; every line that arrives
/// before or during the flush joins the next batch.
private final class PendingLogBuffer: @unchecked Sendable {
    private let lock = NSLock()
    private var lines: [String] = []
    private var scheduled = false

    func append(_ line: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        lines.append(line)
        if scheduled { return false }
        scheduled = true
        return true
    }

    func take() -> [String] {
        lock.lock()
        defer { lock.unlock() }
        let batch = lines
        lines.removeAll(keepingCapacity: true)
        if batch.isEmpty { scheduled = false }
        return batch
    }
}

/// The game log kept out of `GameScreenModel`'s published state and refreshed
/// at most a few times a second, so a burst of log lines never re-renders the
/// game overlay menu (which reset its scroll and hit boxes while it was open).
@MainActor
final class GameLogStore: ObservableObject {
    static let maxLines = 20000
    @Published private(set) var lines: [String] = []
    private var allLines: [String] = []
    private var publishScheduled = false

    /// Complete in-memory log, capped at `maxLines`, available immediately to
    /// callers that copy or export it.
    var snapshot: [String] { allLines }

    func append(_ newLines: [String]) {
        guard !newLines.isEmpty else { return }
        allLines.append(contentsOf: newLines)
        if allLines.count > Self.maxLines {
            allLines.removeFirst(allLines.count - Self.maxLines)
        }
        guard !publishScheduled else { return }
        publishScheduled = true
        Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 250_000_000)
            self?.publish()
        }
    }

    private func publish() {
        publishScheduled = false
        lines = allLines
    }

    func publishNow() {
        lines = allLines
    }
}

/// Small lock-protected flag so `commands.isRunning` can be read from any
/// thread without touching the main-actor model.
final class GameScreenStateBox: @unchecked Sendable {
    private let lock = NSLock()
    private var running = false

    func setRunning(_ value: Bool) {
        lock.lock()
        running = value
        lock.unlock()
    }

    var isRunning: Bool {
        lock.lock()
        defer { lock.unlock() }
        return running
    }
}

/// Process-wide access point for the Win32/CPU layer and the game layer.
///
/// The active `GameScreenModel` publishes its `commands` here, and the model
/// itself is reachable through `model` (main-actor isolated: set its
/// `inputDelegate`, `rendererDelegate` and `handlers` from main-actor code).
final class GameScreenBridge: @unchecked Sendable {
    static let shared = GameScreenBridge()
    private let lock = NSLock()
    private var storedCommands: GameScreenCommands?
    private weak var storedModel: GameScreenModel?

    var commands: GameScreenCommands? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return storedCommands
        }
        set {
            lock.lock()
            storedCommands = newValue
            lock.unlock()
        }
    }

    /// The active screen model, or nil before the screen appears.
    var model: GameScreenModel? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return storedModel
        }
        set {
            lock.lock()
            storedModel = newValue
            lock.unlock()
        }
    }

    /// True while the game worker is running.
    var isRunning: Bool {
        commands?.isRunning() ?? false
    }
}

/// State and hooks of the game screen shell.
///
/// The shell owns the input router, the input overlay model, the Metal
/// coordinator, the log lines and the status line. The game layer only needs
/// the pointers and closures on this object:
///
/// * `inputDelegate` — the `GameInputDelegate` sink (goes to `router.delegate`),
/// * `rendererDelegate` — the `MTKViewDelegate` passthrough for the real
///   Metal renderer,
/// * `handlers` — `start` / `stop` closures, called on the game queue,
/// * `commands` — `start`, `stop`, `isRunning` for the Win32/CPU layer.
@MainActor
final class GameScreenModel: ObservableObject {
    @Published private(set) var phase: GamePhase = .idle
    @Published private(set) var gameState: GameSessionState = .idle
    let log = GameLogStore()
    @Published var showLog = false
    @Published private(set) var startupLine: String?
    /// Launcher panel snapshot while the TMNF launcher's dialog is open.
    @Published private(set) var launcher: LauncherSnapshot?
    /// Complete log lines, read synchronously by tests and diagnostics.
    var logLines: [String] { log.snapshot }

    /// JIT on/off, persisted; applied when the game starts (diagnostics toggle).
    @Published var jitEnabled: Bool = {
        let defaults = UserDefaults.standard
        if defaults.object(forKey: "tmnf.jit.enabled") == nil { return true }
        return defaults.bool(forKey: "tmnf.jit.enabled")
    }() {
        didSet {
            UserDefaults.standard.set(jitEnabled, forKey: "tmnf.jit.enabled")
            x86_jit_arm64_set_enabled(jitEnabled ? 1 : 0)
        }
    }
    let versionLine: String
    let router: GameInputRouter
    let inputModel: InputOverlayModel
    let metal = GameMetalCoordinator()

    /// Game layer hooks, called on the game queue (not the main thread).
    var handlers = GameScreenHandlers()
    /// Decoded launcher image bitmaps, keyed by control handle; cleared when
    /// the launcher panel closes or a run starts/stops.
    private var launcherImageCache: [UInt32: UIImage] = [:]

    /// Input sink: set to replace the built-in `GameInputBridge`. The bridge
    /// is the default delegate, so the on-screen controls reach the game.
    weak var inputDelegate: GameInputDelegate? {
        get { router.delegate }
        set { router.delegate = newValue }
    }

    /// Renderer passthrough: the game layer sets the real `MTKViewDelegate`.
    weak var rendererDelegate: MTKViewDelegate? {
        get { metal.renderer }
        set { metal.renderer = newValue }
    }

    /// Commands for the Win32/CPU layer (`start`, `stop`, `isRunning`).
    private(set) var commands: GameScreenCommands!

    private let gameQueue = DispatchQueue(label: "com.khabat.tmnf.native.game", qos: .userInitiated)
    private let stateBox: GameScreenStateBox
    private var startupRequested = false
    /// Log lines from the game queue are coalesced into batches on the main
    /// actor so a burst of startup/level lines does not create one Task and
    /// one @Published update per line.
    private let logBuffer = PendingLogBuffer()

    /// Game start glue (`App/Game/GameSession.swift`). It runs the startup
    /// entry on `gameQueue` (the same queue as the launch check, so the two
    /// can never run at once) and reports its state and log lines back here.
    let session: GameSession

    /// Turns on-screen key, text, cursor and mouse events into the DirectInput
    /// state the game reads (`App/Game/GameInputBridge.swift`).
    let inputBridge: GameInputBridge

    /// Full-screen size of the input layer, reported by the game screen so the
    /// bridge maps taps through the aspect-fit game frame to the 800x600 client.
    func setInputViewSize(_ size: CGSize) {
        inputBridge.viewSize = size
    }

    init(session: GameSession? = nil, inputSink: GameInputSink? = nil) {
        PersistentLogFile.reset()
        x86_jit_arm64_set_log { message in
            guard let message else { return }
            PersistentLogFile.append("[jit] \(String(cString: message))")
        }
        let box = GameScreenStateBox()
        self.stateBox = box
        self.router = GameInputRouter()
        self.inputModel = InputOverlayModel()
        let short = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        self.versionLine = "\(short) (\(build))"
        let queue = gameQueue
        let session = session ?? GameSession(queue: queue)
        self.session = session
        let bridge = GameInputBridge(
            sink: inputSink ?? DirectInputSink(),
            isRunning: { box.isRunning },
            log: { line in
                GameScreenBridge.shared.model?.appendLog(line)
            }
        )
        self.inputBridge = bridge
        self.router.delegate = bridge
        self.router.onActionKey = inputModel.makeActionKeyHandler()
        self.commands = GameScreenCommands(
            start: { [weak self] in
                Task { @MainActor in self?.requestStart() }
            },
            stop: { [weak self] in
                Task { @MainActor in self?.requestStop() }
            },
            isRunning: { box.isRunning }
        )
        GameScreenBridge.shared.commands = commands
        GameScreenBridge.shared.model = self
        session.onStateChange = { [weak self] state in
            Task { @MainActor [weak self] in self?.apply(state: state) }
        }
        let pendingLogs = logBuffer
        session.onLogLine = { [weak self] line in
            if pendingLogs.append("[startup] \(line)") {
                Task { @MainActor [weak self] in
                    self?.flushPendingSessionLogs()
                }
            }
        }
        session.onLauncherSnapshot = { [weak self] json in
            Task { @MainActor [weak self] in
                self?.applyLauncher(json)
            }
        }
        appendLog("[screen] game screen ready, version \(versionLine)")
    }

    // MARK: Status

    var statusLine: String {
        let game = "game: \(gameState.text)"
        if let startupLine, !startupLine.isEmpty {
            return "v\(versionLine) · \(game) · \(startupLine)"
        }
        return "v\(versionLine) · \(game) · startup: not run"
    }

    /// True while a game run is starting or running.
    var isGameActive: Bool {
        switch gameState {
        case .starting, .running: return true
        case .idle, .stopped: return false
        }
    }

    /// Runs the launch startup check on the game queue and keeps its whole
    /// log, the same lines the old launch screen showed: the version line,
    /// the import lines, every Win32 call, the stop line with reason/eip,
    /// the last 20 calls, the missing summary, and the Metal lines. The log
    /// stays in memory after the run so it can be copied or exported. The
    /// version always comes from the app bundle.
    func prepareStartupLineIfNeeded() {
        guard !startupRequested else { return }
        startupRequested = true
        appendLog("[launch] Version \(versionLine)")
        appendLog("[startup] running launch check...")
        gameQueue.async { [weak self] in
            let result = StartupRunner.runAtLaunch()
            let lines = result.logLines.map { "[startup] \($0)" }
            let line = result.summaryLine
            let render = MetalRenderer.runSelfTest()
            let metalLines = render.logLines.map { "[metal] \($0)" }
            // The Metal self-test renders its own test scene; do not leave
            // that as the latest frame before the game starts. Clear it here,
            // before the queue can run a Start that renders a real frame.
            tmnf_metal_clear_latest()
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.startupLine = line
                self.appendLogBatch(lines + metalLines)
            }
        }
    }

    // MARK: Log and sound test

    func appendLog(_ line: String) {
        appendLogBatch([line])
    }

    private func appendLogBatch(_ lines: [String]) {
        guard !lines.isEmpty else { return }
        log.append(lines)
        PersistentLogFile.append(lines)
    }

    /// Drains the staging buffer on the main actor. Lines arriving while a
    /// batch is applied stay in the buffer and are taken by this same loop.
    @MainActor
    private func flushPendingSessionLogs() {
        while true {
            let batch = logBuffer.take()
            if batch.isEmpty { return }
            appendLogBatch(batch)
        }
    }

    func toggleLog() {
        showLog.toggle()
    }

    /// Whole log as text (oldest first, newest last), kept in memory after
    /// the run so it can be copied at any time.
    var logText: String {
        log.snapshot.joined(separator: "\n") + "\n"
    }

    /// Copies the whole log to the clipboard.
    func copyLog() {
        UIPasteboard.general.string = logText
        appendLog("[export] Log copied to clipboard.")
    }

    /// Writes the whole log to `TMNF-Native-log.txt` and opens the share
    /// sheet with the file.
    func exportLog() {
        guard let url = LogFileExporter.write(log.snapshot) else {
            appendLog("[export] FAILED: could not write log file")
            return
        }
        LogSharePresenter.present(fileURL: url)
    }

    /// Runs the 440 Hz self test from `App/Audio/` and prints its result line
    /// and the audio log lines into the log panel.
    func runSoundTest() {
        let result = AudioSelfTestRunner.run()
        appendLog(result.summary)
        for line in result.logLines where line != result.summary {
            appendLog(line)
        }
        showLog = true
    }

    // MARK: Game start / stop

    private func requestStart() {
        guard !isGameActive else { return }
        x86_jit_arm64_set_enabled(jitEnabled ? 1 : 0)
        appendLog("[launch] Version \(versionLine)")
        if let exe = GameFileStore.launchExecutable() {
            appendLog("[game] launch executable: Game/\(GameFileStore.relativePath(for: exe))")
        }
        appendLog("[game] start requested")
        session.start()
    }

    private func requestStop() {
        guard isGameActive else { return }
        appendLog("[game] stop requested")
        session.stop()
    }

    // MARK: Launcher panel

    private func applyLauncher(_ json: String?) {
        guard let json, let data = json.data(using: .utf8),
              let snapshot = try? JSONDecoder().decode(LauncherSnapshot.self, from: data),
              snapshot.activeDialog != nil else {
            launcher = nil
            launcherImageCache.removeAll()
            return
        }
        launcher = snapshot
    }

    func launcherClick(_ control: LauncherControl) {
        guard control.isEnabled else { return }
        session.performLauncherAction(.click(control.hwnd))
    }

    func launcherSelect(_ control: LauncherControl, index: Int) {
        guard control.isEnabled else { return }
        session.performLauncherAction(.select(control.hwnd, index))
    }

    func launcherSetText(_ control: LauncherControl, text: String) {
        guard control.isEnabled else { return }
        session.performLauncherAction(.setText(control.hwnd, text))
    }

    func launcherSetTrack(_ control: LauncherControl, value: Int) {
        guard control.isEnabled else { return }
        session.performLauncherAction(.setTrack(control.hwnd, value))
    }

    /// Decoded image for a launcher image control (the launcher's own bitmap
    /// resource), cached per control handle.
    func launcherImage(_ control: LauncherControl) -> UIImage? {
        guard launcher != nil else { return nil }
        if let cached = launcherImageCache[control.hwnd] { return cached }
        guard let cg = session.launcherImage(control.hwnd) else { return nil }
        let image = UIImage(cgImage: cg)
        launcherImageCache[control.hwnd] = image
        return image
    }

    /// Applies a `GameSession` state on the main actor: updates the phase,
    /// the running flag and the log panel.
    private func apply(state: GameSessionState) {
        flushPendingSessionLogs()
        gameState = state
        switch state {
        case .idle:
            phase = .idle
            stateBox.setRunning(false)
            inputBridge.releaseAll()
            launcher = nil
            launcherImageCache.removeAll()
        case .starting:
            phase = .starting
            stateBox.setRunning(false)
            appendLog("[game] starting")
            launcher = nil
            launcherImageCache.removeAll()
        case .running:
            phase = .running
            stateBox.setRunning(true)
            appendLog("[game] game running")
        case .stopped(let reason):
            phase = .idle
            stateBox.setRunning(false)
            inputBridge.releaseAll()
            launcher = nil
            launcherImageCache.removeAll()
            appendLog("[game] game stopped (\(reason))")
        }
    }
}
