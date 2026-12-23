import Foundation

// MARK: - Runtime

// Steam presence runtime: credentials, login flow, keep-alive, Playing
// update and retry handling. Heavy network work runs in Tasks; the status
// getter reads a small lock-protected box so any thread can call it.
//
// Safety: the password lives in memory (or the Keychain when the user asks)
// and is never logged, never written to UserDefaults, and only sent to
// Steam's HTTPS login endpoint over TLS, RSA-encrypted.

@MainActor
final class SteamPresenceRuntime {
    static let shared = SteamPresenceRuntime()

    private let auth: SteamAuthClient
    private let cm: SteamCMClient
    private let reconnect: SteamReconnectLoop
    private let statusBox = SteamPresenceStatusBox.shared
    private let defaults = UserDefaults.standard

    private static let accountKey = "tmnf.steam.accountName"
    private static let rememberKey = "tmnf.steam.rememberPassword"

    // Credentials. The password stays in memory (or the Keychain when the
    // user asks); the account name is not a secret and is saved to prefill.
    private var account = ""
    private var password = ""
    private var rememberPassword = false

    private var running = false
    private var loggedIn = false
    private var tokens: SteamTokens?
    private var gameAppID: UInt64 = 0
    private var gameName = ""
    private var playing = false
    private var guardPrompt: SteamGuardPrompt?
    private var guardContinuation: CheckedContinuation<String, Error>?
    private var loginTask: Task<Void, Never>?
    private var heartbeatTask: Task<Void, Never>?
    private var reconnectTask: Task<Void, Never>?
    private var heartbeatSeconds: Double = 30

    init(
        http: SteamHTTPTransport = URLSessionSteamHTTPTransport(),
        sockets: SteamSocketFactory = URLSessionSteamSocketFactory(),
        sleep: @escaping (Double) async throws -> Void = { seconds in
            try await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
        }
    ) {
        self.auth = SteamAuthClient(http: http)
        self.cm = SteamCMClient(http: http, sockets: sockets)
        self.reconnect = SteamReconnectLoop(sleep: sleep)
        self.rememberPassword = defaults.bool(forKey: Self.rememberKey)
        self.cm.onDisconnect = { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.connectionLost()
            }
        }
    }

    // MARK: Credentials

    func setCredentials(account newAccount: String, password newPassword: String) {
        account = newAccount.trimmingCharacters(in: .whitespacesAndNewlines)
        password = newPassword
        if rememberPassword {
            if password.isEmpty {
                SteamPasswordStore.delete()
            } else {
                SteamPasswordStore.save(password)
            }
        }
    }

    func setRememberPassword(_ remember: Bool) {
        rememberPassword = remember
        defaults.set(remember, forKey: Self.rememberKey)
        if remember {
            if !password.isEmpty { SteamPasswordStore.save(password) }
        } else {
            SteamPasswordStore.delete()
        }
    }

    // MARK: Start and stop

    func start() {
        guard !running else { return }
        if account.isEmpty, let saved = defaults.string(forKey: Self.accountKey), !saved.isEmpty {
            account = saved
        }
        if password.isEmpty, rememberPassword, let savedPassword = SteamPasswordStore.load() {
            password = savedPassword
        }
        guard !account.isEmpty, !password.isEmpty else {
            statusBox.set(state: SteamPresenceState.failed.rawValue, line: "Steam presence: account name and password are required")
            return
        }
        running = true
        loggedIn = false
        tokens = nil
        guardPrompt = nil
        reconnect.reset()
        statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: signing in")
        loginTask?.cancel()
        loginTask = Task { @MainActor [weak self] in
            await self?.runLogin()
        }
    }

    func stop() {
        running = false
        loggedIn = false
        loginTask?.cancel()
        loginTask = nil
        reconnectTask?.cancel()
        reconnectTask = nil
        stopHeartbeat()
        cancelGuard()
        reconnect.reset()
        guardPrompt = nil
        tokens = nil
        statusBox.set(state: SteamPresenceState.idle.rawValue, line: "Steam presence: stopped")
        let wasAuthenticated = cm.isAuthenticated
        Task { @MainActor [weak self] in
            guard let self else { return }
            if wasAuthenticated {
                try? await self.cm.sendGamesPlayed(appID: nil, gameName: "")
            }
            await self.cm.logoffAndClose()
        }
    }

    // MARK: Game presence

    func setGame(appID: UInt64, name: String, playing wantsPlaying: Bool) {
        gameAppID = appID
        gameName = name
        playing = wantsPlaying && appID != 0
        guard loggedIn else { return }
        sendPresence()
    }

    private func sendPresence() {
        let appID: UInt64? = (playing && gameAppID != 0) ? gameAppID : nil
        let name = appID == nil ? "" : gameName
        Task { @MainActor [weak self] in
            guard let self, self.loggedIn else { return }
            do {
                try await self.cm.sendGamesPlayed(appID: appID, gameName: name)
                self.updateOnlineStatus()
            } catch {
                self.connectionLost()
            }
        }
    }

    func submitGuardCode(_ code: String) {
        let trimmed = code.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, let continuation = guardContinuation else { return }
        guardContinuation = nil
        continuation.resume(returning: trimmed)
    }

    // MARK: Login flow

    private func runLogin() async {
        do {
            let prompt = try await auth.begin(accountName: account, password: password)
            guard running else { return }
            if let prompt {
                guardPrompt = prompt
                statusBox.set(state: SteamPresenceState.guardRequired.rawValue, line: "Steam presence: Steam Guard code required")
                let code = try await waitForGuardCode()
                guard running else { return }
                guardPrompt = nil
                statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: checking Steam Guard code")
                try await auth.submitGuardCode(code)
            }
            let newTokens = try await auth.pollForTokens()
            guard running else { return }
            tokens = newTokens
            if !newTokens.accountName.isEmpty { account = newTokens.accountName }
            defaults.set(account, forKey: Self.accountKey)
            try await cm.connectAndLogon(token: newTokens.refreshToken, accountName: account)
            guard running else {
                await cm.logoffAndClose()
                return
            }
            loggedIn = true
            heartbeatSeconds = Double(max(10, cm.heartbeatSeconds))
            startHeartbeat()
            if playing && gameAppID != 0 {
                try? await cm.sendGamesPlayed(appID: gameAppID, gameName: gameName)
            }
            updateOnlineStatus()
        } catch is CancellationError {
            return
        } catch let error as SteamPresenceError {
            if error == .cancelled { return }
            fail(error)
        } catch {
            fail(.connectionFailed("network error"))
        }
    }

    private func fail(_ error: SteamPresenceError) {
        loggedIn = false
        running = false
        stopHeartbeat()
        cancelGuard()
        guardPrompt = nil
        statusBox.set(state: SteamPresenceState.failed.rawValue, line: "Steam presence: \(error.message)")
    }

    private func waitForGuardCode() async throws -> String {
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<String, Error>) in
                guardContinuation = continuation
                if Task.isCancelled {
                    cancelGuard()
                }
            }
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.cancelGuard()
            }
        }
    }

    private func cancelGuard() {
        guard let continuation = guardContinuation else { return }
        guardContinuation = nil
        continuation.resume(throwing: SteamPresenceError.cancelled)
    }

    // MARK: Heartbeat and reconnect

    private func startHeartbeat() {
        heartbeatTask?.cancel()
        heartbeatTask = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                let interval = self?.heartbeatSeconds ?? 30
                try? await Task.sleep(nanoseconds: UInt64(max(5, interval) * 1_000_000_000))
                guard !Task.isCancelled, let self, self.loggedIn else { break }
                do {
                    try await self.cm.sendHeartbeat()
                } catch {
                    self.connectionLost()
                    break
                }
            }
        }
    }

    private func stopHeartbeat() {
        heartbeatTask?.cancel()
        heartbeatTask = nil
    }

    /// Connection lost while online: retry every 30 seconds, at most 5 tries.
    private func connectionLost() {
        guard running, loggedIn, reconnectTask == nil else { return }
        loggedIn = false
        stopHeartbeat()
        statusBox.set(state: SteamPresenceState.retrying.rawValue, line: "Steam presence: connection lost, retrying")
        reconnectTask = Task { @MainActor [weak self] in
            guard let self else { return }
            let ok = await self.reconnect.run { [weak self] in
                guard let self, self.running, let tokens = self.tokens else { return false }
                do {
                    try await self.cm.connectAndLogon(token: tokens.refreshToken, accountName: self.account)
                    self.loggedIn = true
                    self.heartbeatSeconds = Double(max(10, self.cm.heartbeatSeconds))
                    self.startHeartbeat()
                    if self.playing && self.gameAppID != 0 {
                        try? await self.cm.sendGamesPlayed(appID: self.gameAppID, gameName: self.gameName)
                    }
                    self.updateOnlineStatus()
                    return true
                } catch {
                    return false
                }
            }
            self.reconnectTask = nil
            if ok {
                self.reconnect.reset()
            } else if self.running {
                self.running = false
                self.statusBox.set(
                    state: SteamPresenceState.failed.rawValue,
                    line: "Steam presence: connection lost, \(self.reconnect.policy.maxAttempts) retries failed"
                )
            }
        }
    }

    private func updateOnlineStatus() {
        guard loggedIn else { return }
        if playing && gameAppID != 0 {
            statusBox.set(
                state: SteamPresenceState.playing.rawValue,
                line: "Steam presence: \(account) is playing \(gameName) (\(gameAppID))"
            )
        } else {
            statusBox.set(state: SteamPresenceState.online.rawValue, line: "Steam presence: online as \(account)")
        }
    }
}
