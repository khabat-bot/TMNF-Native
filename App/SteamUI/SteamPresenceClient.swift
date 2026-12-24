import Foundation

/// Thin abstraction over the C API in `App/Steam/SteamPresence.h` so the
/// sign-in sheet model can be tested with a fake client and no network.
protocol SteamPresenceClient {
    func setCredentials(account: String, password: String)
    func setRememberPassword(_ remember: Bool)
    func start()
    func stop()
    func submitGuardCode(_ code: String)
    func forgetSavedSignIn()
    func hasSavedSignIn() -> Bool
    func savedAccountName() -> String
    func getState() -> SteamPresenceState
    func status() -> String
}

/// Live client backed by the C functions in `App/Steam/SteamPresence.h`.
struct LiveSteamPresenceClient: SteamPresenceClient {
    func setCredentials(account: String, password: String) {
        account.withCString { accountPtr in
            password.withCString { passwordPtr in
                steam_presence_set_credentials(accountPtr, passwordPtr)
            }
        }
    }

    func setRememberPassword(_ remember: Bool) {
        steam_presence_set_remember_password(remember ? 1 : 0)
    }

    func start() {
        steam_presence_start()
    }

    func stop() {
        steam_presence_stop()
    }

    func submitGuardCode(_ code: String) {
        code.withCString { codePtr in
            steam_presence_submit_guard_code(codePtr)
        }
    }

    func forgetSavedSignIn() {
        steam_presence_forget_saved_sign_in()
    }

    func hasSavedSignIn() -> Bool {
        steam_presence_has_saved_sign_in() != 0
    }

    func savedAccountName() -> String {
        guard let ptr = steam_presence_saved_account_name() else { return "" }
        return String(cString: ptr)
    }

    func getState() -> SteamPresenceState {
        SteamPresenceState(rawValue: steam_presence_get_state()) ?? .idle
    }

    func status() -> String {
        guard let ptr = steam_presence_status() else {
            return ""
        }
        return String(cString: ptr)
    }
}
