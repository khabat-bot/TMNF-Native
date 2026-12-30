import Foundation

// MARK: - Runtime

// Steam presence runtime: credentials, login flow, keep-alive, Playing
// update and retry handling. Heavy network work runs in Tasks; the status
// getter reads a small lock-protected box so any thread can call it.
//
// Safety: the password lives in memory (or the Keychain when the user asks)
// and is never logged, never written to UserDefaults, and only sent to
// Steam's HTTPS login endpoint over TLS, RSA-encrypted. The sign-in steps
// are logged (one short line each) without the password, tokens or codes.

@MainActor
final class SteamPresenceRuntime {
    static let shared = SteamPresenceRuntime()

    private let auth: SteamAuthClient
    private let cm: SteamCMClient
    private let reconnect: SteamReconnectLoop
    private let savedSignIn: SteamSavedSignInStore
    private let statusBox = SteamPresenceStatusBox.shared
    private let defaults = UserDefaults.standard
    private let log: @MainActor (String) -> Void

    private static let accountKey = "tmnf.steam.accountName"
    private static let rememberKey = "tmnf.steam.rememberPassword"

    // Credentials. The password stays in memory (or the Keychain when the
    // user asks); the account name is not a secret and is saved to prefill.
    private var account = ""
    private var password = ""
    private var rememberPassword = false

    private var running = false
    private var loggedIn = false
    private var sessionGeneration = 0
    private var tokens: SteamTokens?
    private var gameAppID: UInt64 = 0
    private var gameName = ""
    private var playing = false
    private var guardPrompt: SteamGuardPrompt?
    private var submittingGuard = false
    private var loginTask: Task<Void, Never>?
    private var guardTask: Task<Void, Never>?
    private var heartbeatTask: Task<Void, Never>?
    private var reconnectTask: Task<Void, Never>?
    private var heartbeatSeconds: Double = 30

    init(
        http: SteamHTTPTransport = URLSessionSteamHTTPTransport(),
        sockets: SteamSocketFactory = URLSessionSteamSocketFactory(),
        sleep: @escaping (Double) async throws -> Void = { seconds in
            try await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
        },
        pollTimeoutSeconds: Double = 300,
        savedSignIn: SteamSavedSignInStore = SteamKeychainSignInStore(),
        log: @escaping @MainActor (String) -> Void = { line in
            GameScreenBridge.shared.model?.appendLog("[steam] \(line)")
        }
    ) {
        self.savedSignIn = savedSignIn
        self.log = log
        self.auth = SteamAuthClient(http: http, pollTimeoutSeconds: pollTimeoutSeconds, log: log)
        self.cm = SteamCMClient(http: http, sockets: sockets, log: log)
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
        let saved = savedSignIn.load()
        if account.isEmpty, let saved, !saved.accountName.isEmpty {
            account = saved.accountName
        }
        guard !account.isEmpty else {
            log("sign-in: account name and password are required")
            statusBox.set(state: SteamPresenceState.failed.rawValue, line: "Steam presence: account name and password are required")
            return
        }
        let useSavedToken = saved?.hasToken == true &&
            ((saved?.accountName.isEmpty ?? true) || saved?.accountName == account)
        guard useSavedToken || !password.isEmpty else {
            log("sign-in: account name and password are required")
            statusBox.set(state: SteamPresenceState.failed.rawValue, line: "Steam presence: account name and password are required")
            return
        }
        running = true
        loggedIn = false
        sessionGeneration += 1
        let session = sessionGeneration
        tokens = nil
        guardPrompt = nil
        submittingGuard = false
        reconnect.reset()
        guardTask?.cancel()
        guardTask = nil
        loginTask?.cancel()
        if useSavedToken, let saved {
            // A saved refresh token signs in without a Steam Guard code.
            statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: signing in with saved sign-in")
            log("sign-in: using saved sign-in")
            loginTask = Task { @MainActor [weak self] in
                await self?.runSavedTokenLogin(token: saved.refreshToken, session: session)
            }
            return
        }
        statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: signing in")
        log("sign-in: starting")
        loginTask = Task { @MainActor [weak self] in
            await self?.runLogin(session: session)
        }
    }

    func stop() {
        sessionGeneration += 1
        let logoffSession = sessionGeneration
        running = false
        loggedIn = false
        loginTask?.cancel()
        loginTask = nil
        guardTask?.cancel()
        guardTask = nil
        reconnectTask?.cancel()
        reconnectTask = nil
        stopHeartbeat()
        reconnect.reset()
        guardPrompt = nil
        submittingGuard = false
        tokens = nil
        statusBox.set(state: SteamPresenceState.idle.rawValue, line: "Steam presence: stopped")
        log("sign-in: stopped")
        let wasAuthenticated = cm.isAuthenticated
        Task { @MainActor [weak self] in
            guard let self, self.sessionGeneration == logoffSession else { return }
            if wasAuthenticated {
                try? await self.cm.sendGamesPlayed(appID: nil, gameName: "")
            }
            guard self.sessionGeneration == logoffSession else { return }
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
        let session = sessionGeneration
        Task { @MainActor [weak self] in
            guard let self, self.loggedIn, self.sessionGeneration == session else { return }
            do {
                try await self.cm.sendGamesPlayed(appID: appID, gameName: name)
                guard self.sessionGeneration == session else { return }
                self.updateOnlineStatus()
            } catch {
                guard self.sessionGeneration == session else { return }
                self.connectionLost()
            }
        }
    }

    /// Give Steam the Guard code when a code was asked for. The sign-in keeps
    /// polling while the code is sent, so approval in the Steam mobile app
    /// also finishes the sign-in.
    func submitGuardCode(_ code: String) {
        let trimmed = code.trimmingCharacters(in: .whitespacesAndNewlines)
        guard running, !trimmed.isEmpty, guardPrompt != nil, !submittingGuard else { return }
        submittingGuard = true
        let session = sessionGeneration
        guardTask?.cancel()
        statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: checking Steam Guard code")
        log("guard: submitting code")
        guardTask = Task { @MainActor [weak self] in
            guard let self else { return }
            do {
                try await self.auth.submitGuardCode(trimmed)
                guard self.running, self.sessionGeneration == session, !Task.isCancelled else { return }
                self.submittingGuard = false
                self.guardTask = nil
                self.guardPrompt = nil
                self.statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: waiting for Steam to confirm")
            } catch is CancellationError {
                if self.sessionGeneration == session {
                    self.submittingGuard = false
                }
            } catch let error as SteamPresenceError {
                guard self.sessionGeneration == session else { return }
                self.submittingGuard = false
                if error == .cancelled || !self.running || Task.isCancelled { return }
                self.fail(error)
            } catch {
                guard self.sessionGeneration == session else { return }
                self.submittingGuard = false
                if self.running && !Task.isCancelled {
                    self.fail(.connectionFailed("network error"))
                }
            }
        }
    }

    // MARK: Login flow

    private func runLogin(session: Int) async {
        do {
            let prompt = try await auth.begin(accountName: account, password: password)
            guard running, sessionGeneration == session else { return }
            guardPrompt = prompt
            if let prompt {
                if let kind = prompt.kind {
                    let label = kind == .email ? "email" : "Steam mobile app"
                    statusBox.set(state: SteamPresenceState.guardRequired.rawValue, line: "Steam presence: Steam Guard code required (\(label))")
                    let also = prompt.canApprove ? " (or approve in the Steam mobile app)" : ""
                    log("guard: code required from \(kind.label)\(also)")
                } else if prompt.canApprove {
                    statusBox.set(
                        state: SteamPresenceState.signingIn.rawValue,
                        line: "Steam presence: Waiting for approval in the Steam mobile app"
                    )
                    log("guard: waiting for approval in the Steam mobile app")
                } else {
                    statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: finishing sign-in")
                }
            }
            let newTokens = try await auth.pollForTokens()
            guard running, sessionGeneration == session else { return }
            guardPrompt = nil
            submittingGuard = false
            guardTask?.cancel()
            guardTask = nil
            tokens = newTokens
            if !newTokens.accountName.isEmpty { account = newTokens.accountName }
            defaults.set(account, forKey: Self.accountKey)
            statusBox.set(state: SteamPresenceState.signingIn.rawValue, line: "Steam presence: connecting to Steam")
            try await cm.connectAndLogon(token: newTokens.refreshToken, accountName: account)
            guard running, sessionGeneration == session else {
                if !running { await cm.logoffAndClose() }
                return
            }
            savedSignIn.save(SteamSavedSignIn(accountName: account, refreshToken: newTokens.refreshToken))
            log("sign-in: saved sign-in stored")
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
            if error == .cancelled || !running || sessionGeneration != session { return }
            fail(error)
        } catch {
            if !running || sessionGeneration != session { return }
            fail(.connectionFailed("network error"))
        }
    }

    /// Sign in with a saved refresh token (no Steam Guard). When Steam rejects
    /// the token, the saved token is deleted and the normal sign-in runs when
    /// a password is available.
    private func runSavedTokenLogin(token: String, session: Int) async {
        do {
            try await cm.connectAndLogon(token: token, accountName: account)
            guard running, sessionGeneration == session else {
                if !running { await cm.logoffAndClose() }
                return
            }
            tokens = SteamTokens(accountName: account, refreshToken: token, accessToken: "")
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
            if error == .cancelled || !running || sessionGeneration != session { return }
            if case .logonDenied = error {
                savedSignIn.clearToken()
                log("sign-in: saved sign-in rejected, signing in again")
                if !password.isEmpty {
                    await runLogin(session: session)
                } else {
                    running = false
                    log("failed: saved sign-in expired, sign in again")
                    statusBox.set(
                        state: SteamPresenceState.failed.rawValue,
                        line: "Steam presence: saved sign-in expired, sign in again"
                    )
                }
            } else {
                fail(error)
            }
        } catch {
            if running && sessionGeneration == session { fail(.connectionFailed("network error")) }
        }
    }

    /// Deletes the saved refresh token (keeps the account name for prefill)
    /// and logs off, so the next launch asks for a Steam Guard code again.
    func forgetSavedSignIn() {
        savedSignIn.clearToken()
        log("sign-in: saved sign-in deleted")
        if running {
            stop()
        } else {
            statusBox.set(state: SteamPresenceState.idle.rawValue, line: "Steam presence: saved sign-in deleted")
        }
    }

    private func fail(_ error: SteamPresenceError) {
        loggedIn = false
        running = false
        sessionGeneration += 1
        stopHeartbeat()
        guardTask?.cancel()
        guardTask = nil
        submittingGuard = false
        guardPrompt = nil
        log("failed: \(error.message)")
        statusBox.set(state: SteamPresenceState.failed.rawValue, line: "Steam presence: \(error.message)")
        loginTask?.cancel()
        loginTask = nil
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
        let session = sessionGeneration
        stopHeartbeat()
        log("CM: connection lost, retrying")
        statusBox.set(state: SteamPresenceState.retrying.rawValue, line: "Steam presence: connection lost, retrying")
        reconnectTask = Task { @MainActor [weak self] in
            guard let self else { return }
            let ok = await self.reconnect.run { [weak self] in
                guard let self, self.running, self.sessionGeneration == session,
                      let tokens = self.tokens else { return false }
                do {
                    try await self.cm.connectAndLogon(token: tokens.refreshToken, accountName: self.account)
                    guard self.running, self.sessionGeneration == session else { return false }
                    self.loggedIn = true
                    self.heartbeatSeconds = Double(max(10, self.cm.heartbeatSeconds))
                    self.startHeartbeat()
                    if self.playing && self.gameAppID != 0 {
                        try? await self.cm.sendGamesPlayed(appID: self.gameAppID, gameName: self.gameName)
                    }
                    guard self.sessionGeneration == session else { return false }
                    self.updateOnlineStatus()
                    self.log("CM: reconnected")
                    return true
                } catch {
                    return false
                }
            }
            guard self.sessionGeneration == session else { return }
            self.reconnectTask = nil
            if ok {
                self.reconnect.reset()
            } else if self.running {
                self.running = false
                self.sessionGeneration += 1
                self.log("failed: connection lost, \(self.reconnect.policy.maxAttempts) retries failed")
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
