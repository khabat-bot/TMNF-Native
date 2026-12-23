import Foundation

/// View model for the Steam presence sign-in sheet.
///
/// Safety: the password lives in memory only while the user works with the
/// sheet. It is never printed, never logged, never pasted into any log panel,
/// and never included in `statusText`.
@MainActor
final class SteamSignInModel: ObservableObject {
    @Published var accountName = ""
    @Published var password = ""
    @Published var rememberPassword = false
    @Published var guardCode = ""
    @Published private(set) var state: SteamPresenceState = .idle
    @Published private(set) var statusText = ""

    private let client: SteamPresenceClient
    private let pollIntervalNanoseconds: UInt64
    private var didEnableRememberPassword = false
    private var pollTask: Task<Void, Never>?

    init(
        client: SteamPresenceClient = LiveSteamPresenceClient(),
        pollIntervalNanoseconds: UInt64 = 400_000_000
    ) {
        self.client = client
        self.pollIntervalNanoseconds = pollIntervalNanoseconds
        refreshStatus()
    }

    // MARK: Derived UI state

    var isConnecting: Bool {
        state == .signingIn || state == .retrying
    }

    var isGuardRequired: Bool {
        state == .guardRequired
    }

    var isConnected: Bool {
        state == .online || state == .playing
    }

    var isActive: Bool {
        state != .idle && state != .failed
    }

    /// Account name, password, and Remember password controls are disabled
    /// while connecting, waiting for a Steam Guard code, or already connected.
    var fieldsDisabled: Bool {
        isConnecting || isGuardRequired || isConnected
    }

    var canConnect: Bool {
        !fieldsDisabled && !trimmedAccount.isEmpty && !password.isEmpty
    }

    var canDisconnect: Bool {
        state != .idle && state != .failed
    }

    var canSubmitGuardCode: Bool {
        isGuardRequired && !trimmedGuardCode.isEmpty
    }

    private var trimmedAccount: String {
        accountName.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private var trimmedGuardCode: String {
        guardCode.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    // MARK: Actions

    func connect() {
        guard !fieldsDisabled else { return }
        let account = trimmedAccount
        guard !account.isEmpty, !password.isEmpty else {
            statusText = "Enter account name and password."
            return
        }

        client.setCredentials(account: account, password: password)
        if rememberPassword {
            client.setRememberPassword(true)
            didEnableRememberPassword = true
        } else if didEnableRememberPassword {
            client.setRememberPassword(false)
            didEnableRememberPassword = false
        }
        client.start()
        refreshStatus()
    }

    func disconnect() {
        let previousPassword = password
        client.stop()
        guardCode = ""
        if !rememberPassword {
            password = ""
        }
        state = client.getState()
        statusText = sanitizeStatus(client.status(), secret: previousPassword)
    }

    func submitGuardCode() {
        let code = trimmedGuardCode
        guard isGuardRequired, !code.isEmpty else { return }
        client.submitGuardCode(code)
        guardCode = ""
        refreshStatus()
    }

    func refreshStatus() {
        state = client.getState()
        statusText = sanitizeStatus(client.status(), secret: password)
    }

    // MARK: Polling

    func startPolling() {
        stopPolling()
        refreshStatus()
        let interval = pollIntervalNanoseconds
        pollTask = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(nanoseconds: interval)
                guard !Task.isCancelled, let self else { break }
                self.refreshStatus()
            }
        }
    }

    func stopPolling() {
        pollTask?.cancel()
        pollTask = nil
    }

    // MARK: Safety

    /// Defense-in-depth: ensures a non-trivial password never appears in the
    /// displayed status line even if an unexpected status string contained it.
    private func sanitizeStatus(_ raw: String, secret: String) -> String {
        guard secret.count >= 6, raw.contains(secret) else {
            return raw
        }
        return raw.replacingOccurrences(of: secret, with: "[redacted]")
    }
}
