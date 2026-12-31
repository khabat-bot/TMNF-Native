import XCTest
@testable import TMNFNative

// Steam sign-in sheet model tests. Uses a fake SteamPresenceClient so no
// network or Keychain calls happen.

private enum SteamClientCall: Equatable {
    case setCredentials(account: String, password: String)
    case setRememberPassword(Bool)
    case start
    case stop
    case submitGuardCode(String)
    case forgetSavedSignIn
}

private final class FakeSteamPresenceClient: SteamPresenceClient {
    var calls: [SteamClientCall] = []
    var state: SteamPresenceState = .idle
    var statusText = "Steam presence: idle"
    var savedSignInAvailable = false
    var savedAccount = ""

    var onStart: (() -> Void)?
    var onStop: (() -> Void)?
    var onSubmitGuardCode: ((String) -> Void)?

    func setCredentials(account: String, password: String) {
        calls.append(.setCredentials(account: account, password: password))
    }

    func setRememberPassword(_ remember: Bool) {
        calls.append(.setRememberPassword(remember))
    }

    func start() {
        calls.append(.start)
        onStart?()
    }

    func stop() {
        calls.append(.stop)
        onStop?()
    }

    func submitGuardCode(_ code: String) {
        calls.append(.submitGuardCode(code))
        onSubmitGuardCode?(code)
    }

    func forgetSavedSignIn() {
        calls.append(.forgetSavedSignIn)
    }

    func hasSavedSignIn() -> Bool {
        savedSignInAvailable
    }

    func savedAccountName() -> String {
        savedAccount
    }

    func getState() -> SteamPresenceState {
        state
    }

    func status() -> String {
        statusText
    }
}

final class SteamSignInTests: XCTestCase {

    @MainActor
    func testSavedAccountNamePrefillsAndSavedTokenRequiresMatchingAccount() {
        let fake = FakeSteamPresenceClient()
        fake.savedSignInAvailable = true
        fake.savedAccount = "kawarshrek"
        let model = SteamSignInModel(client: fake, pollIntervalNanoseconds: 1_000_000_000)

        XCTAssertEqual(model.accountName, "kawarshrek")
        XCTAssertTrue(model.canConnect)

        model.accountName = "other_account"
        XCTAssertFalse(model.canConnect)
        model.refreshStatus()
        XCTAssertFalse(model.canConnect)

        model.password = "SuperSecretPass!99"
        XCTAssertTrue(model.canConnect)
    }

    @MainActor
    func testSavedAccountNamePrefillsWithoutTokenButNeedsPassword() {
        let fake = FakeSteamPresenceClient()
        fake.savedSignInAvailable = false
        fake.savedAccount = "kawarshrek"
        let model = SteamSignInModel(client: fake, pollIntervalNanoseconds: 1_000_000_000)

        XCTAssertEqual(model.accountName, "kawarshrek")
        XCTAssertFalse(model.canConnect)
        model.password = "SuperSecretPass!99"
        XCTAssertTrue(model.canConnect)
    }

    @MainActor
    func testResumeSavedSignInStartsWithoutAPassword() {
        let fake = FakeSteamPresenceClient()
        fake.savedSignInAvailable = true
        fake.savedAccount = "kawarshrek"
        let model = SteamSignInModel(client: fake, pollIntervalNanoseconds: 1_000_000_000)

        model.resumeSavedSignInIfAvailable()

        XCTAssertEqual(model.accountName, "kawarshrek")
        XCTAssertEqual(fake.calls.first, .setCredentials(account: "kawarshrek", password: ""))
        XCTAssertTrue(fake.calls.contains(.start))
    }

    @MainActor
    func testForgetSavedSignInCallsTheClientAndClearsTheGuardCode() {
        let fake = FakeSteamPresenceClient()
        fake.state = .online
        fake.statusText = "Steam presence: online as kawarshrek"
        let model = SteamSignInModel(client: fake, pollIntervalNanoseconds: 1_000_000_000)
        model.guardCode = "ABCD"
        model.refreshStatus()

        model.forgetSavedSignIn()

        XCTAssertEqual(fake.calls, [.forgetSavedSignIn])
        XCTAssertEqual(model.guardCode, "")
        XCTAssertEqual(model.state, .online)
    }

    @MainActor
    func testDefaultsHaveRememberPasswordOff() {
        let fake = FakeSteamPresenceClient()
        let model = SteamSignInModel(client: fake)

        XCTAssertEqual(model.accountName, "")
        XCTAssertEqual(model.password, "")
        XCTAssertFalse(model.rememberPassword)
        XCTAssertEqual(model.guardCode, "")
        XCTAssertEqual(model.state, .idle)
        XCTAssertEqual(model.statusText, "Steam presence: idle")
        XCTAssertFalse(model.fieldsDisabled)
        XCTAssertFalse(model.isConnecting)
        XCTAssertFalse(model.isGuardRequired)
        XCTAssertFalse(model.canConnect)
        XCTAssertFalse(model.canDisconnect)
        XCTAssertFalse(model.canSubmitGuardCode)
        XCTAssertTrue(fake.calls.isEmpty)
    }

    @MainActor
    func testConnectWithoutRememberDoesNotCallSetRememberPassword() {
        let fake = FakeSteamPresenceClient()
        let secret = "SuperSecretPass!99"
        fake.onStart = {
            fake.state = .signingIn
            fake.statusText = "Steam presence: signing in"
        }

        let model = SteamSignInModel(client: fake)
        model.accountName = "  alt_account  "
        model.password = secret
        XCTAssertFalse(model.rememberPassword)
        XCTAssertTrue(model.canConnect)

        model.connect()

        XCTAssertEqual(fake.calls, [
            .setCredentials(account: "alt_account", password: secret),
            .start
        ])
        XCTAssertEqual(model.state, .signingIn)
        XCTAssertEqual(model.statusText, "Steam presence: signing in")
        XCTAssertFalse(model.statusText.contains(secret))
        XCTAssertTrue(model.isConnecting)
        XCTAssertTrue(model.fieldsDisabled)
        XCTAssertFalse(model.canConnect)
        XCTAssertTrue(model.canDisconnect)
    }

    @MainActor
    func testConnectWithRememberCallsSetRememberPasswordTrueInOrder() {
        let fake = FakeSteamPresenceClient()
        let secret = "AnotherSecret#42"
        fake.onStart = {
            fake.state = .signingIn
            fake.statusText = "Steam presence: signing in"
        }

        let model = SteamSignInModel(client: fake)
        model.accountName = "alt_account"
        model.password = secret
        model.rememberPassword = true

        model.connect()

        XCTAssertEqual(fake.calls, [
            .setCredentials(account: "alt_account", password: secret),
            .setRememberPassword(true),
            .start
        ])
        XCTAssertFalse(model.statusText.contains(secret))
    }

    @MainActor
    func testTurningRememberOffAfterEnablingCallsSetRememberPasswordFalse() {
        let fake = FakeSteamPresenceClient()
        let secret = "ThirdSecret!77"
        fake.onStart = {
            fake.state = .online
            fake.statusText = "Steam presence: online as alt_account"
        }
        fake.onStop = {
            fake.state = .idle
            fake.statusText = "Steam presence: stopped"
        }

        let model = SteamSignInModel(client: fake)
        model.accountName = "alt_account"
        model.password = secret
        model.rememberPassword = true
        model.connect()
        model.disconnect()

        fake.calls.removeAll()
        model.rememberPassword = false
        model.connect()

        XCTAssertEqual(fake.calls, [
            .setCredentials(account: "alt_account", password: secret),
            .setRememberPassword(false),
            .start
        ])
    }

    @MainActor
    func testConnectRejectsMissingAccountOrPassword() {
        let fake = FakeSteamPresenceClient()
        let model = SteamSignInModel(client: fake)

        model.accountName = "   "
        model.password = "SuperSecretPass!99"
        model.connect()
        XCTAssertTrue(fake.calls.isEmpty)
        XCTAssertEqual(model.statusText, "Enter account name and password.")
        XCTAssertFalse(model.statusText.contains("SuperSecretPass!99"))

        model.accountName = "alt_account"
        model.password = ""
        model.connect()
        XCTAssertTrue(fake.calls.isEmpty)
        XCTAssertEqual(model.statusText, "Enter account name and password.")
    }

    @MainActor
    func testFieldsDisabledStates() {
        let fake = FakeSteamPresenceClient()
        let model = SteamSignInModel(client: fake)
        model.accountName = "alt_account"
        model.password = "SuperSecretPass!99"

        let cases: [(SteamPresenceState, Bool, Bool, Bool)] = [
            (.idle, false, true, false),
            (.signingIn, true, false, true),
            (.guardRequired, true, false, true),
            (.online, true, false, true),
            (.playing, true, false, true),
            (.retrying, true, false, true),
            (.failed, false, true, false)
        ]

        for (state, expectDisabled, expectCanConnect, expectCanDisconnect) in cases {
            fake.state = state
            model.refreshStatus()
            XCTAssertEqual(model.fieldsDisabled, expectDisabled, "fieldsDisabled for \(state)")
            XCTAssertEqual(model.canConnect, expectCanConnect, "canConnect for \(state)")
            XCTAssertEqual(model.canDisconnect, expectCanDisconnect, "canDisconnect for \(state)")
        }
    }

    @MainActor
    func testGuardCodeFlowSubmitsAndClearsField() {
        let fake = FakeSteamPresenceClient()
        fake.state = .guardRequired
        fake.statusText = "Steam presence: Steam Guard code required"
        fake.onSubmitGuardCode = { _ in
            fake.state = .signingIn
            fake.statusText = "Steam presence: checking Steam Guard code"
        }

        let model = SteamSignInModel(client: fake)
        XCTAssertTrue(model.isGuardRequired)
        XCTAssertFalse(model.canSubmitGuardCode)

        // Blank code is ignored.
        model.guardCode = "   "
        model.submitGuardCode()
        XCTAssertTrue(fake.calls.isEmpty)

        model.guardCode = " AB12C "
        XCTAssertTrue(model.canSubmitGuardCode)
        model.submitGuardCode()

        XCTAssertEqual(fake.calls, [.submitGuardCode("AB12C")])
        XCTAssertEqual(model.guardCode, "")
        XCTAssertEqual(model.state, .signingIn)
        XCTAssertEqual(model.statusText, "Steam presence: checking Steam Guard code")
    }

    @MainActor
    func testWaitingForApprovalShowsConnectingWithoutGuardField() {
        let fake = FakeSteamPresenceClient()
        fake.state = .signingIn
        fake.statusText = "Steam presence: Waiting for approval in the Steam mobile app"

        let model = SteamSignInModel(client: fake)
        XCTAssertEqual(model.statusText, "Steam presence: Waiting for approval in the Steam mobile app")
        XCTAssertTrue(model.isConnecting)
        XCTAssertFalse(model.isGuardRequired)
        XCTAssertFalse(model.canSubmitGuardCode)
        XCTAssertTrue(model.fieldsDisabled)
        XCTAssertTrue(model.canDisconnect)
        XCTAssertFalse(model.canConnect)
    }

    @MainActor
    func testDisconnectCallsStopAndClearsPasswordWhenNotRemembered() {
        let fake = FakeSteamPresenceClient()
        let secret = "SuperSecretPass!99"
        fake.state = .online
        fake.statusText = "Steam presence: online as alt_account"
        fake.onStop = {
            fake.state = .idle
            fake.statusText = "Steam presence: stopped"
        }

        let model = SteamSignInModel(client: fake)
        model.accountName = "alt_account"
        model.password = secret
        model.guardCode = "12345"
        model.disconnect()

        XCTAssertEqual(fake.calls, [.stop])
        XCTAssertEqual(model.state, .idle)
        XCTAssertEqual(model.statusText, "Steam presence: stopped")
        XCTAssertEqual(model.guardCode, "")
        XCTAssertEqual(model.password, "")
        XCTAssertEqual(model.accountName, "alt_account")
    }

    @MainActor
    func testPasswordNeverAppearsInStatusTextEvenIfEchoedByClient() {
        let fake = FakeSteamPresenceClient()
        let secret = "NeverShowThisPassword!123"
        fake.onStart = {
            fake.state = .failed
            fake.statusText = "Steam presence: error with \(secret)"
        }
        fake.onStop = {
            fake.state = .idle
            fake.statusText = "Stopped for \(secret)"
        }

        let model = SteamSignInModel(client: fake)
        model.accountName = "alt_account"
        model.password = secret
        model.connect()

        XCTAssertFalse(model.statusText.contains(secret))
        XCTAssertTrue(model.statusText.contains("[redacted]"))

        model.disconnect()
        XCTAssertFalse(model.statusText.contains(secret))
        XCTAssertTrue(model.statusText.contains("[redacted]"))
    }

    @MainActor
    func testShortPasswordDoesNotMangleNormalStatusText() {
        let fake = FakeSteamPresenceClient()
        fake.state = .signingIn
        fake.statusText = "Steam presence: signing in"

        let model = SteamSignInModel(client: fake)
        model.password = "in"
        model.refreshStatus()

        XCTAssertEqual(model.statusText, "Steam presence: signing in")
    }

    @MainActor
    func testLiveFacadeStopUpdatesStateSynchronouslyOnMainThread() {
        SteamPresenceFacade.stop()

        XCTAssertEqual(SteamPresenceFacade.getState(), SteamPresenceState.idle.rawValue)
        XCTAssertEqual(SteamPresenceFacade.statusLine(), "Steam presence: stopped")
    }

    @MainActor
    func testRememberedPasswordSurvivesSavedTokenCredentialsWithoutPassword() {
        let runtime = SteamPresenceRuntime(
            log: { _ in }
        )
        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "Secret123")
        runtime.setRememberPassword(true)
        XCTAssertEqual(SteamPasswordStore.load(), "Secret123")

        runtime.setCredentials(account: "test_user", password: "")
        XCTAssertEqual(SteamPasswordStore.load(), "Secret123")

        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "")
        XCTAssertNil(SteamPasswordStore.load())
    }
}
