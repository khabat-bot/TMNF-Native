import Foundation
import Security

// Steam presence support: status box, Keychain store, reconnect loop and the
// Objective-C facade.
//
// Safety: the password lives in memory (or the Keychain when the user asks)
// and is never logged, never written to UserDefaults, and only sent to
// Steam's HTTPS login endpoint over TLS, RSA-encrypted.

/// Status shared with the C getters. Safe to read from any thread.
final class SteamPresenceStatusBox: @unchecked Sendable {
    static let shared = SteamPresenceStatusBox()
    private let lock = NSLock()
    private var storedState: Int32 = 0
    private var storedLine = "Steam presence: idle"

    func set(state: Int32, line: String) {
        lock.lock()
        storedState = state
        storedLine = line
        lock.unlock()
    }

    var state: Int32 {
        lock.lock()
        defer { lock.unlock() }
        return storedState
    }

    var line: String {
        lock.lock()
        defer { lock.unlock() }
        return storedLine
    }
}

/// Values match `steam_presence_state` in SteamPresence.h.
enum SteamPresenceState: Int32 {
    case idle = 0
    case signingIn = 1
    case guardRequired = 2
    case online = 3
    case playing = 4
    case retrying = 5
    case failed = 6
}

/// Optional saved password: Keychain only, this device only, available while
/// unlocked. Used only when the user asks to remember the password.
enum SteamPasswordStore {
    private static let service = "com.khabat.tmnf.steam.password"
    private static let account = "password"

    static func save(_ password: String) {
        delete()
        guard let data = password.data(using: .utf8) else { return }
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecValueData as String: data,
            kSecAttrAccessible as String: kSecAttrAccessibleWhenUnlockedThisDeviceOnly
        ]
        SecItemAdd(query as CFDictionary, nil)
    }

    static func load() -> String? {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne
        ]
        var result: AnyObject?
        guard SecItemCopyMatching(query as CFDictionary, &result) == errSecSuccess,
              let data = result as? Data else { return nil }
        return String(data: data, encoding: .utf8)
    }

    static func delete() {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account
        ]
        SecItemDelete(query as CFDictionary)
    }
}

// MARK: - Reconnect loop

struct SteamReconnectPolicy: Equatable {
    let delaySeconds: Double
    let maxAttempts: Int

    /// One try every 30 seconds, at most 5 tries.
    static let standard = SteamReconnectPolicy(delaySeconds: 30, maxAttempts: 5)
}

/// Waits, then tries again. Used after a connection loss: one try every
/// `delaySeconds`, at most `maxAttempts` tries, then it stops.
@MainActor
final class SteamReconnectLoop {
    let policy: SteamReconnectPolicy
    private let sleep: (Double) async throws -> Void
    private(set) var attempts = 0
    private(set) var waited: [Double] = []

    init(
        policy: SteamReconnectPolicy = .standard,
        sleep: @escaping (Double) async throws -> Void = { seconds in
            try await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
        }
    ) {
        self.policy = policy
        self.sleep = sleep
    }

    /// Returns true when `attempt` succeeds. Returns false after `maxAttempts`
    /// failed tries or when the task is cancelled.
    func run(_ attempt: () async throws -> Bool) async -> Bool {
        while attempts < policy.maxAttempts {
            do {
                try await sleep(policy.delaySeconds)
            } catch {
                return false
            }
            if Task.isCancelled { return false }
            attempts += 1
            waited.append(policy.delaySeconds)
            do {
                if try await attempt() { return true }
            } catch {
            }
        }
        return false
    }

    func reset() {
        attempts = 0
        waited.removeAll()
    }
}

// MARK: - Objective-C facade for SteamPresence.h

@objc final class SteamPresenceFacade: NSObject {
    /// Runs the runtime call synchronously when already on the main thread so
    /// callers that read state right after (such as disconnect in the sign-in
    /// sheet) see the new state at once, and hops to the main actor otherwise.
    private static func onMain(_ work: @escaping @MainActor () -> Void) {
        if Thread.isMainThread {
            MainActor.assumeIsolated {
                work()
            }
        } else {
            Task { @MainActor in
                work()
            }
        }
    }

    @objc(setCredentialsWithAccount:password:)
    static func setCredentials(account: String, password: String) {
        onMain { SteamPresenceRuntime.shared.setCredentials(account: account, password: password) }
    }

    @objc(setRememberPassword:)
    static func setRememberPassword(_ remember: Bool) {
        onMain { SteamPresenceRuntime.shared.setRememberPassword(remember) }
    }

    @objc(start)
    static func start() {
        onMain { SteamPresenceRuntime.shared.start() }
    }

    @objc(stop)
    static func stop() {
        onMain { SteamPresenceRuntime.shared.stop() }
    }

    @objc(setGameWithAppID:name:playing:)
    static func setGame(appID: UInt64, name: String, playing: Bool) {
        onMain { SteamPresenceRuntime.shared.setGame(appID: appID, name: name, playing: playing) }
    }

    @objc(submitGuardCode:)
    static func submitGuardCode(_ code: String) {
        onMain { SteamPresenceRuntime.shared.submitGuardCode(code) }
    }

    @objc(forgetSavedSignIn)
    static func forgetSavedSignIn() {
        onMain { SteamPresenceRuntime.shared.forgetSavedSignIn() }
    }

    @objc(hasSavedSignIn)
    static func hasSavedSignIn() -> Bool {
        SteamKeychainSignInStore().load()?.hasToken ?? false
    }

    @objc(savedAccountName)
    static func savedAccountName() -> String {
        SteamKeychainSignInStore().load()?.accountName ?? ""
    }

    @objc(getState)
    static func getState() -> Int32 {
        SteamPresenceStatusBox.shared.state
    }

    @objc(statusLine)
    static func statusLine() -> String {
        SteamPresenceStatusBox.shared.line
    }
}
