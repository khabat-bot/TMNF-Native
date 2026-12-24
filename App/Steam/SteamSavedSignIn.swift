import Foundation
import Security

// Saved Steam sign-in for the "stay signed in between launches" feature.
// The refresh token and account name live in the iOS Keychain (this device
// only, available when unlocked). They are never written to UserDefaults, a
// plain file or the log, and no log line ever contains the token.

/// A saved Steam refresh token and the account name it belongs to.
struct SteamSavedSignIn: Codable, Equatable {
    var accountName: String
    var refreshToken: String

    var hasToken: Bool { !refreshToken.isEmpty }
}

/// Small store seam so tests can use an in-memory implementation.
protocol SteamSavedSignInStore: AnyObject {
    func load() -> SteamSavedSignIn?
    func save(_ signIn: SteamSavedSignIn)
    /// Forget the token but keep the account name for the sign-in prefill.
    func clearToken()
    func clearAll()
}

/// Keychain-backed store: one generic password item, accessible only when
/// the device is unlocked and never synced or backed up off the device.
final class SteamKeychainSignInStore: SteamSavedSignInStore {
    static let service = "com.tmnf.steam.saved-signin"
    static let account = "default"

    private let service: String
    private let account: String

    init(
        service: String = SteamKeychainSignInStore.service,
        account: String = SteamKeychainSignInStore.account
    ) {
        self.service = service
        self.account = account
    }

    func load() -> SteamSavedSignIn? {
        let query: [CFString: Any] = [
            kSecClass: kSecClassGenericPassword,
            kSecAttrService: service,
            kSecAttrAccount: account,
            kSecReturnData: true,
            kSecMatchLimit: kSecMatchLimitOne
        ]
        var item: CFTypeRef?
        guard SecItemCopyMatching(query as CFDictionary, &item) == errSecSuccess,
              let data = item as? Data,
              let saved = try? JSONDecoder().decode(SteamSavedSignIn.self, from: data) else {
            return nil
        }
        return saved
    }

    func save(_ signIn: SteamSavedSignIn) {
        guard let data = try? JSONEncoder().encode(signIn) else { return }
        let query: [CFString: Any] = [
            kSecClass: kSecClassGenericPassword,
            kSecAttrService: service,
            kSecAttrAccount: account
        ]
        let attributes: [CFString: Any] = [
            kSecValueData: data,
            kSecAttrAccessible: kSecAttrAccessibleWhenUnlockedThisDeviceOnly
        ]
        let updated = SecItemUpdate(query as CFDictionary, attributes as CFDictionary)
        if updated == errSecItemNotFound {
            var add = query
            add[kSecValueData] = data
            add[kSecAttrAccessible] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            SecItemAdd(add as CFDictionary, nil)
        }
    }

    func clearToken() {
        guard var saved = load() else { return }
        saved.refreshToken = ""
        save(saved)
    }

    func clearAll() {
        let query: [CFString: Any] = [
            kSecClass: kSecClassGenericPassword,
            kSecAttrService: service,
            kSecAttrAccount: account
        ]
        SecItemDelete(query as CFDictionary)
    }
}