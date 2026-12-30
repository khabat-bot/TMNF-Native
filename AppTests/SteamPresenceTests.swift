import XCTest
@testable import TMNFNative

// Steam presence tests. All network I/O goes through stub transports; no test
// opens a socket or talks to Steam.

// Public key of a throw-away 2048-bit RSA key generated for the tests only
// (no private key is used or kept). Modulus hex and exponent 65537.
private let testModulusHex = "B7C854293FCB0EC0CF3C39B8363E2B46E1A286615DD5D37342D49B938C743ECDD7AE9B63A646B3BB8EB461FD82E93D175494B32C97A19865B0FE98CF15994749887FA5997A34262A687D50B6649CB1A56D82A4C0F2961A557F4183946C332F3F57731C0A4C35785A47BF8ACA379CADC13CE31EE75BA929F9F15E74C56D5134E6FCB24D28B587666685DAD0C7420B38078FBF55AEFC84F4364339F5029F6EA4298A78E590AAEB66E828E52C9860546EE3AA4B6155AAE1832588C19C633A5AC3C9A7DC3643D988132BACFDACB8BD775905181C7BEE9D1F5C491F1EF7DF6AE0B546EE08F78797B7E1DF9ACEB309E9515D080A5F052BC7A6E732BB1698A0591EDD79"
private let testExponentHex = "010001"

private func rsaResponseData() -> Data {
    var w = SteamProtoWriter()
    w.string(1, testModulusHex)
    w.string(2, testExponentHex)
    w.uint64(3, 1_700_000_000)
    return w.data
}

private func beginResponseData(
    confirmations: [(UInt32, String)] = [],
    clientID: UInt64 = 4242,
    steamID: UInt64 = 76561198000000000,
    interval: Float = 1.0
) -> Data {
    var w = SteamProtoWriter()
    w.uint64(1, clientID)
    w.bytes(2, Data(repeating: 0xAB, count: 16))
    w.fixed32(3, UInt32(interval.bitPattern))
    for (type, message) in confirmations {
        var c = SteamProtoWriter()
        c.uint64(1, UInt64(type))
        c.string(2, message)
        w.submessage(4, c.data)
    }
    w.uint64(5, steamID)
    return w.data
}

private func pollResponseData(remoteInteraction: Bool = false) -> Data {
    var w = SteamProtoWriter()
    if remoteInteraction { w.bool(5, true) }
    w.string(3, "refresh-token-test")
    w.string(4, "access-token-test")
    w.string(6, "test_user")
    return w.data
}

private let directoryJSON = Data("{\"response\":{\"serverlist\":[{\"endpoint\":\"cm.example:443\"}]}}".utf8)

private func logonResponseFrame(
    steamID: UInt64 = 76561199999999999,
    sessionID: Int32 = 7,
    eresult: Int32 = 1,
    heartbeat: UInt32 = 30
) -> Data {
    var header = SteamMessageHeader()
    header.steamID = steamID
    header.sessionID = sessionID
    var body = SteamProtoWriter()
    body.uint32(1, UInt32(max(0, eresult)))
    body.uint32(3, heartbeat)
    return SteamMessageCodec.encode(eMsg: .clientLogonResponse, header: header, body: body.data)
}

private final class StubHTTPTransport: SteamHTTPTransport, @unchecked Sendable {
    private let lock = NSLock()
    private var recorded: [SteamHTTPRequest] = []
    var handler: ((SteamHTTPRequest) async throws -> SteamHTTPResponse)?

    var requests: [SteamHTTPRequest] {
        lock.lock()
        defer { lock.unlock() }
        return recorded
    }

    func send(_ request: SteamHTTPRequest) async throws -> SteamHTTPResponse {
        lock.lock()
        recorded.append(request)
        lock.unlock()
        guard let handler else {
            throw SteamPresenceError.connectionFailed("stub has no handler")
        }
        return try await handler(request)
    }
}

/// Wraps raw inner messages in a CMsgMulti (EMsg 1) frame, the way a CM
/// batches pushes (length-prefixed entries in field 2, no compression).
private func multiFrame(inner: Data) -> Data {
    var payload = Data()
    var length = UInt32(inner.count).littleEndian
    withUnsafeBytes(of: &length) { payload.append(contentsOf: $0) }
    payload.append(inner)

    var body = Data()
    body.append(contentsOf: [0x12])                       // field 2, length-delimited
    var size = UInt32(payload.count)
    var varint: [UInt8] = []
    repeat {
        var byte = UInt8(size & 0x7F)
        size >>= 7
        if size != 0 { byte |= 0x80 }
        varint.append(byte)
    } while size != 0
    body.append(contentsOf: varint)
    body.append(payload)

    var frame = Data()
    frame.append(contentsOf: [0x01, 0x00, 0x00, 0x80])    // EMsg 1 (protobuf)
    frame.append(contentsOf: [36, 0, 0, 0])                // header length
    frame.append(contentsOf: Array(repeating: 0, count: 36))
    frame.append(body)
    return frame
}

/// Legacy ClientLogonResponse (EMsg 751): eresult as the first body word.
private func legacyLogonResponseFrame(eresult: UInt32 = 1) -> Data {
    var frame = Data()
    frame.append(contentsOf: [0xEF, 0x02, 0x00, 0x00])    // EMsg 751
    frame.append(contentsOf: Array(repeating: 0xFF, count: 16))
    var value = eresult.littleEndian
    withUnsafeBytes(of: &value) { frame.append(contentsOf: $0) }
    return frame
}

private final class FakeSteamSocket: SteamSocket, @unchecked Sendable {
    private let lock = NSLock()
    private var handler: ((Result<Data, Error>) -> Void)?
    private let response: () -> Data
    private(set) var sentCount = 0
    private(set) var events: [String] = []

    init(response: @escaping () -> Data = { multiFrame(inner: logonResponseFrame()) }) {
        self.response = response
    }

    func connect(url: URL, protocols: [String]) async throws {}

    func send(_ data: Data) async throws {
        lock.lock()
        sentCount += 1
        events.append("send")
        let message = try? SteamMessageCodec.decode(data)
        lock.unlock()
        guard let message else { return }
        switch message.rawEMsg {
        case SteamEMsg.clientHello.rawValue:
            lock.lock()
            events.append("hello")
            lock.unlock()
        case SteamEMsg.clientLogon.rawValue:
            lock.lock()
            events.append("logon")
            lock.unlock()
            deliver(.success(response()))
        default:
            break
        }
    }

    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {
        lock.lock()
        self.handler = handler
        lock.unlock()
    }

    func close() {}

    private func deliver(_ result: Result<Data, Error>) {
        lock.lock()
        let handler = self.handler
        lock.unlock()
        handler?(result)
    }
}

private final class MemorySavedSignInStore: SteamSavedSignInStore {
    var saved: SteamSavedSignIn?
    private(set) var clearTokenCalls = 0

    func load() -> SteamSavedSignIn? { saved }
    func save(_ signIn: SteamSavedSignIn) { saved = signIn }
    func clearToken() {
        clearTokenCalls += 1
        saved?.refreshToken = ""
    }
    func clearAll() { saved = nil }
}

private final class FakeSocketFactory: SteamSocketFactory {
    let socket = FakeSteamSocket()
    func open() -> SteamSocket { socket }
}

/// A CM socket that accepts the connection and never answers.
private final class SilentSteamSocket: SteamSocket, @unchecked Sendable {
    private let lock = NSLock()
    private(set) var sentCount = 0

    func connect(url: URL, protocols: [String]) async throws {}

    func send(_ data: Data) async throws {
        lock.lock()
        sentCount += 1
        lock.unlock()
    }

    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {}

    func close() {}

}

/// A CM socket whose connect fails at once, like a blocked server.
private final class RefusingSteamSocket: SteamSocket, @unchecked Sendable {
    func connect(url: URL, protocols: [String]) async throws {
        throw SteamPresenceError.disconnected
    }

    func send(_ data: Data) async throws {}
    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {}
    func close() {}

}

/// Opens a fresh socket per attempt and hands out the one `make` returns.
private final class SequenceSocketFactory: SteamSocketFactory, @unchecked Sendable {
    private let lock = NSLock()
    private var opened = 0
    private let make: (Int) -> SteamSocket

    init(_ make: @escaping (Int) -> SteamSocket) {
        self.make = make
    }

    var openCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return opened
    }

    func open() -> SteamSocket {
        lock.lock()
        let index = opened
        opened += 1
        lock.unlock()
        return make(index)
    }
}

private let sixServerDirectoryJSON = Data("""
{"response":{"serverlist":[
{"endpoint":"cmp1-fra2.steamserver.net:27018"},
{"endpoint":"cmp2-fra2.steamserver.net:27019"},
{"endpoint":"cmp1-ams1.steamserver.net:27017"},
{"endpoint":"cmp2-ams1.steamserver.net:27018"},
{"endpoint":"cmp1-lax1.steamserver.net:27019"},
{"endpoint":"cmp1-sin1.steamserver.net:27017"}]}}
""".utf8)

/// Reads the input_protobuf_encoded form field back into protobuf bytes.
private func requestProtobuf(_ request: SteamHTTPRequest) throws -> Data {
    let body = try XCTUnwrap(request.body)
    let form = try XCTUnwrap(String(data: body, encoding: .utf8))
    XCTAssertTrue(form.hasPrefix("input_protobuf_encoded="))
    let encoded = String(form.dropFirst("input_protobuf_encoded=".count))
    let base64 = encoded.removingPercentEncoding ?? encoded
    return try XCTUnwrap(Data(base64Encoded: base64))
}

/// Reads field 4 (code_type) and field 3 (code) from a guard code request.
private func guardCodeFields(_ data: Data) throws -> (code: String, codeType: UInt32) {
    var reader = SteamProtoReader(data)
    var code = ""
    var codeType: UInt32 = 0
    while let tag = try reader.readTag() {
        switch tag.field {
        case 1: _ = try reader.readVarint()
        case 2: _ = try reader.readFixed64()
        case 3: code = try reader.readString()
        case 4: codeType = UInt32(truncatingIfNeeded: try reader.readVarint())
        default: try reader.skip(tag.wire)
        }
    }
    return (code, codeType)
}

final class SteamPresenceTests: XCTestCase {

    // MARK: - Login request from a fixed user and password

    @MainActor
    func testLoginRequestUsesFixedUserAndEncryptedPassword() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: beginResponseData())
            }
            if path.contains("PollAuthSessionStatus") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: pollResponseData())
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(path)")
        }

        let auth = SteamAuthClient(http: stub, deviceName: "TestDevice")
        let prompt = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertNil(prompt)
        let tokens = try await auth.pollForTokens()
        XCTAssertEqual(tokens.accountName, "test_user")
        XCTAssertEqual(tokens.refreshToken, "refresh-token-test")
        XCTAssertEqual(tokens.accessToken, "access-token-test")

        let requests = stub.requests
        XCTAssertEqual(requests.count, 3)
        XCTAssertEqual(requests[0].method, "GET")
        XCTAssertEqual(requests[0].url.host, "api.steampowered.com")
        XCTAssertTrue(requests[0].url.path.contains("GetPasswordRSAPublicKey"))
        XCTAssertEqual(requests[1].method, "POST")
        XCTAssertTrue(requests[1].url.path.hasSuffix("/BeginAuthSessionViaCredentials/v1"))
        XCTAssertTrue(requests[2].url.path.contains("PollAuthSessionStatus"))

        // The begin request carries the fixed account name and an encrypted
        // password, never the plain text.
        let body = try XCTUnwrap(requests[1].body)
        let form = try XCTUnwrap(String(data: body, encoding: .utf8))
        XCTAssertTrue(form.hasPrefix("input_protobuf_encoded="))
        XCTAssertNil(form.range(of: "Secret123"))
        let encoded = String(form.dropFirst("input_protobuf_encoded=".count))
        let base64 = encoded.removingPercentEncoding ?? encoded
        let protobuf = try XCTUnwrap(Data(base64Encoded: base64))
        XCTAssertNil(protobuf.range(of: Data("Secret123".utf8)))

        var reader = SteamProtoReader(protobuf)
        var accountName: String?
        var encryptedPassword: String?
        var deviceName: String?
        while let tag = try reader.readTag() {
            switch tag.field {
            case 1:
                deviceName = try reader.readString()
            case 2:
                accountName = try reader.readString()
            case 3:
                encryptedPassword = try reader.readString()
            case 4, 6, 7:
                _ = try reader.readVarint()
            case 8:
                _ = try reader.readString()
            case 9:
                _ = try reader.readBytes()
            default:
                try reader.skip(tag.wire)
            }
        }
        XCTAssertEqual(deviceName, "TestDevice")
        XCTAssertEqual(accountName, "test_user")
        let encrypted = try XCTUnwrap(encryptedPassword)
        XCTAssertFalse(encrypted.isEmpty)
        XCTAssertNotEqual(encrypted, "Secret123")
        XCTAssertFalse(encrypted.contains("Secret123"))
    }

    // MARK: - Encrypted password is not the plain text

    func testEncryptedPasswordIsNotPlainText() throws {
        let first = try SteamAuthClient.encryptPassword(
            "Secret123",
            modulusHex: testModulusHex,
            exponentHex: testExponentHex
        )
        let second = try SteamAuthClient.encryptPassword(
            "Secret123",
            modulusHex: testModulusHex,
            exponentHex: testExponentHex
        )
        XCTAssertNotEqual(first, "Secret123")
        XCTAssertFalse(first.contains("Secret123"))
        // RSA PKCS#1 v1.5 padding is random, so two runs differ.
        XCTAssertNotEqual(first, second)
        let cipher = try XCTUnwrap(Data(base64Encoded: first))
        XCTAssertEqual(cipher.count, 256)
        XCTAssertNil(cipher.range(of: Data("Secret123".utf8)))
    }

    // MARK: - Playing message

    func testPlayingMessageCarriesAppIDAndGameName() throws {
        let name = "TrackMania Nations Forever"
        let body = SteamClientMessages.gamesPlayed(appID: 11020, gameName: name)
        XCTAssertNotNil(body.range(of: Data(name.utf8)))

        var reader = SteamProtoReader(body)
        let outer = try XCTUnwrap(try reader.readTag())
        XCTAssertEqual(outer.field, 1)
        XCTAssertEqual(outer.wire, .lengthDelimited)
        let game = try reader.readBytes()

        var gameReader = SteamProtoReader(game)
        var appID: UInt64?
        var gameName: String?
        while let field = try gameReader.readTag() {
            switch field.field {
            case 2:
                appID = try gameReader.readFixed64()
            case 6:
                gameName = try gameReader.readString()
            default:
                try gameReader.skip(field.wire)
            }
        }
        XCTAssertEqual(appID, 11020)
        XCTAssertEqual(gameName, name)

        // Clearing the status sends an empty body.
        XCTAssertTrue(SteamClientMessages.gamesPlayed(appID: nil, gameName: "").isEmpty)

        // The wire frame uses EMsg 742 with the protobuf flag set.
        let frame = SteamMessageCodec.encodeClientMessage(
            eMsg: .clientGamesPlayed,
            body: body,
            steamID: 76561196000000000,
            sessionID: 7
        )
        let decoded = try SteamMessageCodec.decode(frame)
        XCTAssertEqual(decoded.rawEMsg, 742)
        XCTAssertTrue(decoded.isProtobuf)
        XCTAssertEqual(decoded.body, body)
    }

    // MARK: - Reconnect loop stops after 5 tries

    @MainActor
    func testRetryStopsAfterFiveAttempts() async {
        var waits: [Double] = []
        var tries = 0
        let loop = SteamReconnectLoop(sleep: { seconds in
            waits.append(seconds)
        })
        let ok = await loop.run {
            tries += 1
            return false
        }
        XCTAssertFalse(ok)
        XCTAssertEqual(loop.policy.delaySeconds, 30)
        XCTAssertEqual(loop.policy.maxAttempts, 5)
        XCTAssertEqual(loop.attempts, 5)
        XCTAssertEqual(tries, 5)
        XCTAssertEqual(waits, [30, 30, 30, 30, 30])
        XCTAssertEqual(loop.waited, [30, 30, 30, 30, 30])
    }

    // MARK: - Wrong password and Steam Guard

    @MainActor
    func testWrongPasswordIsReported() async {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "5"], body: Data())
        }
        let auth = SteamAuthClient(http: stub, deviceName: "TestDevice")
        do {
            _ = try await auth.begin(accountName: "test_user", password: "wrong-password")
            XCTFail("expected invalid credentials")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .invalidCredentials)
            XCTAssertEqual(error.message, "wrong account name or password")
        } catch {
            XCTFail("unexpected error: \(error)")
        }
    }

    @MainActor
    func testSteamGuardPromptIsReported() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            return SteamHTTPResponse(
                statusCode: 200,
                headers: [:],
                body: beginResponseData(confirmations: [(3, ""), (4, "")])
            )
        }
        let auth = SteamAuthClient(http: stub, deviceName: "TestDevice")
        let prompt = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertEqual(prompt?.kind, .device)
        XCTAssertEqual(prompt?.canApprove, true)
    }

    // MARK: - Guard kind and code type come from what begin offered

    @MainActor
    func testBeginOffersEmailAndAppCodeKinds() async throws {
        func makeStub(confirmations: [(UInt32, String)]) -> StubHTTPTransport {
            let stub = StubHTTPTransport()
            stub.handler = { request in
                if request.url.path.contains("GetPasswordRSAPublicKey") {
                    return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
                }
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: confirmations)
                )
            }
            return stub
        }

        var emailLogs: [String] = []
        var auth = SteamAuthClient(
            http: makeStub(confirmations: [(2, "a***@example.com")]),
            deviceName: "TestDevice",
            log: { line in emailLogs.append(line) }
        )
        let email = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertEqual(email?.kind, .email)
        XCTAssertEqual(email?.canApprove, false)
        XCTAssertEqual(email?.hint, "a***@example.com")
        XCTAssertTrue(emailLogs.contains { $0.contains("begin: confirmations=[2]") })
        XCTAssertTrue(emailLogs.contains { $0.contains("guard kind=email (2)") })
        XCTAssertFalse(emailLogs.joined().contains("Secret123"))

        var deviceLogs: [String] = []
        auth = SteamAuthClient(
            http: makeStub(confirmations: [(3, "")]),
            deviceName: "TestDevice",
            log: { line in deviceLogs.append(line) }
        )
        let device = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertEqual(device?.kind, .device)
        XCTAssertTrue(deviceLogs.contains { $0.contains("begin: confirmations=[3]") })
        XCTAssertTrue(deviceLogs.contains { $0.contains("guard kind=Steam mobile app (3)") })

        var approveLogs: [String] = []
        auth = SteamAuthClient(
            http: makeStub(confirmations: [(4, "")]),
            deviceName: "TestDevice",
            log: { line in approveLogs.append(line) }
        )
        let approve = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertNil(approve?.kind)
        XCTAssertEqual(approve?.canApprove, true)
        XCTAssertTrue(approveLogs.contains { $0.contains("begin: confirmations=[4]") })
        XCTAssertTrue(approveLogs.contains { $0.contains("guard kind=none approve=yes") })

        var bothLogs: [String] = []
        auth = SteamAuthClient(
            http: makeStub(confirmations: [(2, ""), (5, "")]),
            deviceName: "TestDevice",
            log: { line in bothLogs.append(line) }
        )
        let both = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertEqual(both?.kind, .email)
        XCTAssertEqual(both?.canApprove, true)
    }

    @MainActor
    func testSubmitGuardCodeSendsOfferedCodeType2ForEmail() async throws {
        try await assertGuardCodeRequest(confirmations: [(2, "")], expectedCodeType: 2)
    }

    @MainActor
    func testSubmitGuardCodeSendsOfferedCodeType3ForMobileApp() async throws {
        try await assertGuardCodeRequest(confirmations: [(3, "")], expectedCodeType: 3)
    }

    @MainActor
    private func assertGuardCodeRequest(
        confirmations: [(UInt32, String)],
        expectedCodeType: UInt32
    ) async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if request.url.path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: confirmations)
                )
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: Data())
        }
        let auth = SteamAuthClient(
            http: stub,
            deviceName: "TestDevice",
            log: { line in logs.append(line) }
        )
        _ = try await auth.begin(accountName: "test_user", password: "Secret123")
        try await auth.submitGuardCode(" ab12c ")

        let submitRequest = try XCTUnwrap(stub.requests.last)
        XCTAssertTrue(submitRequest.url.path.contains("UpdateAuthSessionWithSteamGuardCode"))
        let fields = try guardCodeFields(try requestProtobuf(submitRequest))
        XCTAssertEqual(fields.code, "AB12C")
        XCTAssertEqual(fields.codeType, expectedCodeType)

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("guard: sending code type=\(expectedCodeType)"))
        XCTAssertTrue(text.contains("UpdateAuthSessionWithSteamGuardCode: HTTP 200 x-eresult=1"))
        XCTAssertTrue(text.contains("guard: code accepted"))
        // The code and the password never go into the log.
        XCTAssertFalse(text.contains("AB12C"))
        XCTAssertFalse(text.contains("ab12c"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    // MARK: - Steam's real errors show right away

    @MainActor
    func testWrongGuardCodeIsReportedRightAway() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if request.url.path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(3, "")])
                )
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "65"], body: Data())
        }
        let auth = SteamAuthClient(
            http: stub,
            deviceName: "TestDevice",
            log: { line in logs.append(line) }
        )
        let prompt = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertEqual(prompt?.kind, .device)
        do {
            try await auth.submitGuardCode("WRONG")
            XCTFail("expected a rejected guard code")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .guardCodeRejected)
            XCTAssertEqual(error.message, "Steam did not accept the code. Check the code and try again.")
        } catch {
            XCTFail("unexpected error: \(error)")
        }
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("UpdateAuthSessionWithSteamGuardCode: HTTP 200 x-eresult=65"))
        XCTAssertTrue(text.contains("guard: sending code type=3 (Steam mobile app)"))
        XCTAssertFalse(text.contains("WRONG"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    @MainActor
    func testRateLimitIsReportedRightAway() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            return SteamHTTPResponse(
                statusCode: 200,
                headers: [:],
                body: beginResponseData(confirmations: [(4, "")])
            )
        }
        let auth = SteamAuthClient(http: stub, deviceName: "TestDevice")
        _ = try await auth.begin(accountName: "test_user", password: "Secret123")
        stub.handler = { request in
            if request.url.path.contains("PollAuthSessionStatus") {
                return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "84"], body: Data())
            }
            return SteamHTTPResponse(statusCode: 429, headers: [:], body: Data())
        }
        do {
            _ = try await auth.pollForTokens()
            XCTFail("expected a rate limit error")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .rateLimited)
            XCTAssertEqual(error.message, "too many attempts, try again later")
        } catch {
            XCTFail("unexpected error: \(error)")
        }

        stub.handler = { _ in SteamHTTPResponse(statusCode: 429, headers: [:], body: Data()) }
        do {
            _ = try await auth.pollForTokens()
            XCTFail("expected an HTTP 429 rate limit error")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .rateLimited)
        } catch {
            XCTFail("unexpected error: \(error)")
        }
    }

    @MainActor
    func testExpiredSessionIsReportedRightAway() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if request.url.path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(4, "")])
                )
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "27"], body: Data())
        }
        let auth = SteamAuthClient(http: stub, deviceName: "TestDevice")
        _ = try await auth.begin(accountName: "test_user", password: "Secret123")
        do {
            _ = try await auth.pollForTokens()
            XCTFail("expected an expired session error")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .authSessionExpired)
            XCTAssertEqual(error.message, "the sign-in request expired. Try again.")
        } catch {
            XCTFail("unexpected error: \(error)")
        }
    }

    // MARK: - Pending approval and poll timeout

    @MainActor
    func testPendingApprovalPollReturnsTokensWhenApproved() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        var polls = 0
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if request.url.path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(4, "")])
                )
            }
            polls += 1
            let body = polls == 1 ? Data() : pollResponseData(remoteInteraction: true)
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: body)
        }
        let auth = SteamAuthClient(
            http: stub,
            deviceName: "TestDevice",
            pollTimeoutSeconds: 5,
            log: { line in logs.append(line) }
        )
        let prompt = try await auth.begin(accountName: "test_user", password: "Secret123")
        XCTAssertNil(prompt?.kind)
        XCTAssertEqual(prompt?.canApprove, true)

        let tokens = try await auth.pollForTokens()
        XCTAssertEqual(tokens.accountName, "test_user")
        XCTAssertEqual(tokens.refreshToken, "refresh-token-test")
        XCTAssertEqual(tokens.accessToken, "access-token-test")
        XCTAssertEqual(polls, 2)

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("begin: confirmations=[4]"))
        XCTAssertTrue(text.contains("guard kind=none approve=yes"))
        XCTAssertTrue(text.contains("poll 1: no tokens yet"))
        XCTAssertTrue(text.contains("poll 2: tokens received account=test_user"))
        // Tokens never go into the log.
        XCTAssertFalse(text.contains("refresh-token-test"))
        XCTAssertFalse(text.contains("access-token-test"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    @MainActor
    func testPollTimeoutFailsWithClearLine() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        stub.handler = { request in
            if request.url.path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if request.url.path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(4, "")])
                )
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: Data())
        }
        let auth = SteamAuthClient(
            http: stub,
            deviceName: "TestDevice",
            pollTimeoutSeconds: 0.3,
            log: { line in logs.append(line) }
        )
        _ = try await auth.begin(accountName: "test_user", password: "Secret123")
        do {
            _ = try await auth.pollForTokens()
            XCTFail("expected a poll timeout")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .connectionTimeout)
            XCTAssertEqual(error.message, "Steam did not answer in time. Try again.")
        } catch {
            XCTFail("unexpected error: \(error)")
        }
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("poll 1: no tokens yet"))
        XCTAssertTrue(text.contains("poll: no tokens after 1 tries"))
        XCTAssertFalse(text.contains("refresh-token-test"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    // MARK: - Runtime sign-in flow with a fake Steam (stub HTTP + fake socket)

    @MainActor
    func testRuntimePendingApprovalShowsWaitingLineAndGoesOnline() async throws {
        let stub = StubHTTPTransport()
        let factory = FakeSocketFactory()
        var logs: [String] = []
        var polls = 0
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(4, "")])
                )
            }
            if path.contains("PollAuthSessionStatus") {
                polls += 1
                let body = polls == 1 ? Data() : pollResponseData(remoteInteraction: polls > 1)
                return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: body)
            }
            if path.contains("GetCMListForConnect") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(path)")
        }

        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: factory,
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: MemorySavedSignInStore(),
            log: { line in logs.append(line) }
        )
        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let sawWaiting = await waitUntil {
            SteamPresenceStatusBox.shared.line == "Steam presence: Waiting for approval in the Steam mobile app"
        }
        XCTAssertTrue(sawWaiting, "waiting line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(SteamPresenceStatusBox.shared.state, SteamPresenceState.signingIn.rawValue)

        let online = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.online.rawValue
        }
        XCTAssertTrue(online, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(SteamPresenceStatusBox.shared.line, "Steam presence: online as test_user")
        XCTAssertGreaterThan(polls, 1)

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("sign-in: starting"))
        XCTAssertTrue(text.contains("begin: confirmations=[4]"))
        XCTAssertTrue(text.contains("guard: waiting for approval in the Steam mobile app"))
        XCTAssertTrue(text.contains("poll 1: no tokens yet"))
        XCTAssertTrue(text.contains("poll 2: tokens received account=test_user"))
        XCTAssertTrue(text.contains("CM: server list HTTP 200"))
        XCTAssertTrue(text.contains("CM: connecting cm.example:443"))
        XCTAssertTrue(text.contains("CM: logged on as test_user"))
        XCTAssertFalse(text.contains("Secret123"))
        XCTAssertFalse(text.contains("refresh-token-test"))
        XCTAssertFalse(text.contains("access-token-test"))
    }

    @MainActor
    func testRuntimeUsesSavedSignInWithoutGuardCode() async throws {
        let stub = StubHTTPTransport()
        let factory = FakeSocketFactory()
        var logs: [String] = []
        stub.handler = { request in
            if request.url.path.contains("GetCMListForConnect") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
        }
        let store = MemorySavedSignInStore()
        store.saved = SteamSavedSignIn(accountName: "test_user", refreshToken: "refresh-token-test")
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: factory,
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: store,
            log: { line in logs.append(line) }
        )
        runtime.setCredentials(account: "test_user", password: "")
        defer { runtime.stop() }
        runtime.start()

        let online = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.online.rawValue
        }
        XCTAssertTrue(online, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(store.saved?.refreshToken, "refresh-token-test")
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("sign-in: using saved sign-in"))
        XCTAssertFalse(text.contains("sign-in: starting"))
        XCTAssertFalse(text.contains("guard: code required"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    @MainActor
    func testRuntimeRejectedSavedTokenFallsBackAndClearsIt() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        var polls = 0
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: beginResponseData(confirmations: [(4, "")]))
            }
            if path.contains("PollAuthSessionStatus") {
                polls += 1
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: ["x-eresult": "1"],
                    body: polls == 1 ? Data() : pollResponseData(remoteInteraction: true)
                )
            }
            if path.contains("GetCMListForConnect") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(path)")
        }
        let denied = FakeSteamSocket(response: { multiFrame(inner: legacyLogonResponseFrame(eresult: 5)) })
        let store = MemorySavedSignInStore()
        store.saved = SteamSavedSignIn(accountName: "test_user", refreshToken: "old-token")
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: SequenceSocketFactory { _ in denied },
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: store,
            log: { line in logs.append(line) }
        )
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let failed = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.failed.rawValue
        }
        XCTAssertTrue(failed, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(store.clearTokenCalls, 1)
        XCTAssertEqual(store.saved?.refreshToken, "")
        XCTAssertEqual(store.saved?.accountName, "test_user")
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("sign-in: saved sign-in rejected, signing in again"), text)
        XCTAssertTrue(text.contains("begin: signing in as test_user"))
        XCTAssertGreaterThan(polls, 1)
        XCTAssertFalse(text.contains("old-token"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    @MainActor
    func testRuntimeWithoutSavedSignInUsesNormalFlowAndSavesToken() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        var polls = 0
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: beginResponseData(confirmations: [(4, "")]))
            }
            if path.contains("PollAuthSessionStatus") {
                polls += 1
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: ["x-eresult": "1"],
                    body: polls == 1 ? Data() : pollResponseData(remoteInteraction: true)
                )
            }
            if path.contains("GetCMListForConnect") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(path)")
        }
        let store = MemorySavedSignInStore()
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: FakeSocketFactory(),
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: store,
            log: { line in logs.append(line) }
        )
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let online = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.online.rawValue
        }
        XCTAssertTrue(online, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(store.saved?.accountName, "test_user")
        XCTAssertEqual(store.saved?.refreshToken, "refresh-token-test")
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("sign-in: starting"))
        XCTAssertTrue(text.contains("sign-in: saved sign-in stored"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    @MainActor
    func testForgetSavedSignInDeletesTheTokenButKeepsTheAccountName() {
        let store = MemorySavedSignInStore()
        store.saved = SteamSavedSignIn(accountName: "kawarshrek", refreshToken: "secret-token")
        var logs: [String] = []
        let runtime = SteamPresenceRuntime(
            http: StubHTTPTransport(),
            sockets: FakeSocketFactory(),
            sleep: { _ in },
            pollTimeoutSeconds: 1,
            savedSignIn: store,
            log: { line in logs.append(line) }
        )

        runtime.forgetSavedSignIn()

        XCTAssertEqual(store.saved?.refreshToken, "")
        XCTAssertEqual(store.saved?.accountName, "kawarshrek")
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("sign-in: saved sign-in deleted"))
        XCTAssertFalse(text.contains("secret-token"))
    }

    func testSavedSignInStoreSaveLoadAndClear() {
        let store = MemorySavedSignInStore()
        XCTAssertNil(store.load())
        store.save(SteamSavedSignIn(accountName: "kawarshrek", refreshToken: "token-1"))
        XCTAssertEqual(store.load()?.refreshToken, "token-1")
        store.clearToken()
        XCTAssertEqual(store.load()?.refreshToken, "")
        XCTAssertEqual(store.load()?.accountName, "kawarshrek")
        store.clearAll()
        XCTAssertNil(store.load())
    }

    @MainActor
    func testRuntimeWrongGuardCodeFailsFast() async throws {
        let stub = StubHTTPTransport()
        let factory = FakeSocketFactory()
        var logs: [String] = []
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(3, "")])
                )
            }
            if path.contains("UpdateAuthSessionWithSteamGuardCode") {
                return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "65"], body: Data())
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: Data())
        }

        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: factory,
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: MemorySavedSignInStore(),
            log: { line in logs.append(line) }
        )
        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let asked = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.guardRequired.rawValue
        }
        XCTAssertTrue(asked)
        XCTAssertEqual(
            SteamPresenceStatusBox.shared.line,
            "Steam presence: Steam Guard code required (Steam mobile app)"
        )

        runtime.submitGuardCode("ABCDE")
        let failed = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.failed.rawValue
        }
        XCTAssertTrue(failed, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(
            SteamPresenceStatusBox.shared.line,
            "Steam presence: Steam did not accept the code. Check the code and try again."
        )

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("guard: code required from Steam mobile app"))
        XCTAssertTrue(text.contains("guard: submitting code"))
        XCTAssertTrue(text.contains("guard: sending code type=3 (Steam mobile app)"))
        XCTAssertTrue(text.contains("UpdateAuthSessionWithSteamGuardCode: HTTP 200 x-eresult=65"))
        XCTAssertTrue(text.contains("failed: Steam did not accept the code. Check the code and try again."))
        XCTAssertFalse(text.contains("ABCDE"))
        XCTAssertFalse(text.contains("Secret123"))
    }

    @MainActor
    func testRuntimeTimeoutFailsWithClearLine() async throws {
        let stub = StubHTTPTransport()
        let factory = FakeSocketFactory()
        var logs: [String] = []
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(
                    statusCode: 200,
                    headers: [:],
                    body: beginResponseData(confirmations: [(4, "")])
                )
            }
            return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: Data())
        }

        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: factory,
            sleep: { _ in },
            pollTimeoutSeconds: 0.3,
            savedSignIn: MemorySavedSignInStore(),
            log: { line in logs.append(line) }
        )
        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let failed = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.failed.rawValue
        }
        XCTAssertTrue(failed, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(
            SteamPresenceStatusBox.shared.line,
            "Steam presence: Steam did not answer in time. Try again."
        )

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("guard: waiting for approval in the Steam mobile app"))
        XCTAssertTrue(text.contains("poll 1: no tokens yet"))
        XCTAssertTrue(text.contains("poll: no tokens after 1 tries"))
        XCTAssertTrue(text.contains("failed: Steam did not answer in time. Try again."))
        XCTAssertFalse(text.contains("Secret123"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    // MARK: - Multi-wrapped logon responses

    @MainActor
    func testCMUnpacksLegacyLogonResponseFromMulti() async throws {
        var logs: [String] = []
        let socket = FakeSteamSocket(response: { multiFrame(inner: legacyLogonResponseFrame()) })
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
        }
        let client = SteamCMClient(
            http: stub,
            sockets: SequenceSocketFactory { _ in socket },
            deviceName: "TestDevice",
            logonTimeoutSeconds: 1,
            log: { logs.append($0) }
        )

        try await client.connectAndLogon(token: "refresh-token-test", accountName: "test_user")

        XCTAssertEqual(socket.events.filter { $0 != "send" }, ["hello", "logon"])
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 751") }, "logs: \(logs)")
        XCTAssertTrue(logs.contains("CM: logged on as test_user"))
        XCTAssertFalse(logs.joined(separator: "\n").contains("refresh-token-test"))
    }

    @MainActor
    func testCMUnpacksProtobufLogonResponseFromMulti() async throws {
        var logs: [String] = []
        let socket = FakeSteamSocket()
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
        }
        let client = SteamCMClient(
            http: stub,
            sockets: SequenceSocketFactory { _ in socket },
            deviceName: "TestDevice",
            logonTimeoutSeconds: 1,
            log: { logs.append($0) }
        )

        try await client.connectAndLogon(token: "t", accountName: "test_user")

        XCTAssertEqual(client.steamID, 76561199999999999)
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 5515") }, "logs: \(logs)")
    }

    @MainActor
    func testCMLogonDeniedInsideMultiReportsTheEresult() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
        }
        let socket = FakeSteamSocket(response: { multiFrame(inner: legacyLogonResponseFrame(eresult: 5)) })
        let client = SteamCMClient(
            http: stub,
            sockets: SequenceSocketFactory { _ in socket },
            deviceName: "TestDevice",
            logonTimeoutSeconds: 1
        )

        do {
            try await client.connectAndLogon(token: "t", accountName: "u")
            XCTFail("expected a logon denial")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .logonDenied(5))
        }
    }

    func testMultiUnpackingKeepsInnerBytes() throws {
        let inner = legacyLogonResponseFrame(eresult: 1)
        let frame = multiFrame(inner: inner)
        let message = try SteamMessageCodec.decode(frame)
        XCTAssertEqual(message.rawEMsg, 1)
        let parts = try SteamMessageCodec.unpackMulti(message.body)
        XCTAssertEqual(parts, [inner])
    }

    // MARK: - CM connect fallback
    // MARK: - CM connect fallback

    @MainActor
    func testCMTriesEveryServerThenFailsWithClearLine() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: sixServerDirectoryJSON)
        }
        var logs: [String] = []
        let factory = SequenceSocketFactory { _ in SilentSteamSocket() }
        let client = SteamCMClient(
            http: stub,
            sockets: factory,
            deviceName: "TestDevice",
            logonTimeoutSeconds: 0.05,
            log: { logs.append($0) }
        )

        do {
            try await client.connectAndLogon(token: "refresh-token-test", accountName: "test_user")
            XCTFail("expected every server to time out")
        } catch let error as SteamPresenceError {
            XCTAssertEqual(error, .noServerAnswered(6))
            XCTAssertEqual(
                error.message,
                "could not reach a Steam connection server (tried 6). Check your network and try again."
            )
            XCTAssertEqual(error.logReason, "no-answer")
        }

        XCTAssertEqual(factory.openCount, 6)
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("CM: trying up to 6 of 6 servers"))
        XCTAssertTrue(text.contains("CM: server 1 of 6 failed (timeout)"))
        XCTAssertTrue(text.contains("CM: server 6 of 6 failed (timeout)"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    @MainActor
    func testCMConnectsWhenALaterServerAnswers() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: sixServerDirectoryJSON)
        }
        var logs: [String] = []
        let factory = SequenceSocketFactory { index -> SteamSocket in
            index < 2 ? SilentSteamSocket() : FakeSteamSocket()
        }
        let client = SteamCMClient(
            http: stub,
            sockets: factory,
            deviceName: "TestDevice",
            logonTimeoutSeconds: 0.2,
            log: { logs.append($0) }
        )

        try await client.connectAndLogon(token: "refresh-token-test", accountName: "test_user")

        XCTAssertEqual(client.steamID, 76561199999999999)
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("CM: server 1 of 6 failed (timeout)"))
        XCTAssertTrue(text.contains("CM: server 2 of 6 failed (timeout)"))
        XCTAssertTrue(text.contains("CM: connected on server 3 of 6"))
        XCTAssertTrue(text.contains("CM: logged on as test_user"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    @MainActor
    func testCMOrderSpreadsAttemptsOverDatacenters() async throws {
        let stub = StubHTTPTransport()
        var connectingHosts: [String] = []
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: sixServerDirectoryJSON)
        }
        let factory = SequenceSocketFactory { _ in
            let socket = SilentSteamSocket()
            return socket
        }
        var logs: [String] = []
        let client = SteamCMClient(
            http: stub,
            sockets: factory,
            deviceName: "TestDevice",
            logonTimeoutSeconds: 0.02,
            log: { line in
                logs.append(line)
                if line.hasPrefix("CM: connecting ") {
                    connectingHosts.append(line)
                }
            }
        )
        try? await client.connectAndLogon(token: "t", accountName: "u")

        // The two fra2 servers must not both come first: spread the datacenters.
        let firstTwo = Array(connectingHosts.prefix(2))
        XCTAssertEqual(firstTwo.count, 2)
        XCTAssertTrue(firstTwo[0].contains("cmp1-fra2"), "first was \(firstTwo[0])")
        XCTAssertFalse(firstTwo[1].contains("fra2"), "first two both in fra2: \(firstTwo)")
    }

    @MainActor
    func testRuntimeCMTotalFailureShowsClearStatus() async throws {
        let stub = StubHTTPTransport()
        var logs: [String] = []
        stub.handler = { request in
            let path = request.url.path
            if path.contains("GetPasswordRSAPublicKey") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: rsaResponseData())
            }
            if path.contains("BeginAuthSessionViaCredentials") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: beginResponseData())
            }
            if path.contains("PollAuthSessionStatus") {
                return SteamHTTPResponse(statusCode: 200, headers: ["x-eresult": "1"], body: pollResponseData())
            }
            if path.contains("GetCMListForConnect") {
                return SteamHTTPResponse(statusCode: 200, headers: [:], body: sixServerDirectoryJSON)
            }
            throw SteamPresenceError.authenticationFailed("unexpected request \(path)")
        }
        let factory = SequenceSocketFactory { _ in RefusingSteamSocket() }
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: factory,
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: MemorySavedSignInStore(),
            log: { line in logs.append(line) }
        )
        runtime.setRememberPassword(false)
        runtime.setCredentials(account: "test_user", password: "Secret123")
        defer { runtime.stop() }
        runtime.start()

        let failed = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.failed.rawValue
        }
        XCTAssertTrue(failed, "final line was \(SteamPresenceStatusBox.shared.line)")
        XCTAssertEqual(
            SteamPresenceStatusBox.shared.line,
            "Steam presence: could not reach a Steam connection server (tried 6). Check your network and try again."
        )
        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("CM: server 6 of 6 failed"))
        XCTAssertFalse(text.contains("Secret123"))
        XCTAssertFalse(text.contains("refresh-token-test"))
    }

    @MainActor
    func testStartWithoutPasswordCanBeRetried() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { _ in
            SteamHTTPResponse(statusCode: 500, headers: [:], body: Data())
        }
        var logs: [String] = []
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: FakeSocketFactory(),
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: MemorySavedSignInStore(),
            log: { line in logs.append(line) }
        )
        defer { runtime.stop() }
        runtime.setCredentials(account: "test_user", password: "")
        runtime.start()
        XCTAssertEqual(SteamPresenceStatusBox.shared.state, SteamPresenceState.failed.rawValue)
        XCTAssertTrue(logs.contains("sign-in: account name and password are required"))

        // A failed validation must not leave the runtime marked as running.
        runtime.setCredentials(account: "test_user", password: "Secret123")
        runtime.start()
        let attempted = await waitUntil {
            logs.contains("begin: signing in as test_user")
        }
        XCTAssertTrue(attempted, "second start was ignored; logs: \(logs)")
    }

    @MainActor
    func testStopThenImmediateStartKeepsTheNewConnection() async throws {
        let stub = StubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: directoryJSON)
        }
        let store = MemorySavedSignInStore()
        store.saved = SteamSavedSignIn(accountName: "test_user", refreshToken: "refresh-token-test")
        var logs: [String] = []
        let runtime = SteamPresenceRuntime(
            http: stub,
            sockets: FakeSocketFactory(),
            sleep: { _ in },
            pollTimeoutSeconds: 5,
            savedSignIn: store,
            log: { line in logs.append(line) }
        )
        runtime.setCredentials(account: "test_user", password: "")
        runtime.start()
        let online = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.online.rawValue
        }
        XCTAssertTrue(online, "first sign-in: \(SteamPresenceStatusBox.shared.line)")

        runtime.stop()
        runtime.start()
        let onlineAgain = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.online.rawValue
        }
        XCTAssertTrue(onlineAgain, "second sign-in: \(SteamPresenceStatusBox.shared.line)")

        // LogoffAndClose sleeps 250 ms before closing the socket. Wait past
        // that so a stop cleanup from the first session would have closed the
        // new session's socket by now.
        try? await Task.sleep(nanoseconds: 350_000_000)
        runtime.setGame(appID: 11020, name: "TrackMania Nations Forever", playing: true)
        let playing = await waitUntil {
            SteamPresenceStatusBox.shared.state == SteamPresenceState.playing.rawValue
        }
        XCTAssertTrue(playing, "new session was closed by old stop: \(SteamPresenceStatusBox.shared.line)")
        XCTAssertFalse(logs.joined(separator: "\n").contains("refresh-token-test"))
        runtime.stop()
    }

    @MainActor
    private func waitUntil(timeoutSeconds: Double = 5, _ condition: () -> Bool) async -> Bool {
        let deadline = Date().addingTimeInterval(timeoutSeconds)
        while Date() < deadline {
            if condition() { return true }
            try? await Task.sleep(nanoseconds: 20_000_000)
        }
        return condition()
    }

    // MARK: - C status getter

    func testCStatusGetterReturnsText() {
        XCTAssertGreaterThanOrEqual(Int(steam_presence_get_state()), 0)
        XCTAssertFalse(String(cString: steam_presence_status()).isEmpty)
    }

    func testStatusPointerOnOneThreadSurvivesAnotherThreadCall() {
        let ready = DispatchSemaphore(value: 0)
        let release = DispatchSemaphore(value: 0)
        let finished = DispatchSemaphore(value: 0)
        var first = ""
        var second = ""
        let firstLine = "Steam presence: status lifetime test"
        let secondLine = "Steam presence: status lifetime test 2"
        SteamPresenceStatusBox.shared.set(state: SteamPresenceState.online.rawValue, line: firstLine)

        let thread = Thread {
            let pointer = steam_presence_status()!
            first = String(cString: pointer)
            ready.signal()
            release.wait()
            second = String(cString: pointer)
            finished.signal()
        }
        thread.start()
        ready.wait()
        SteamPresenceStatusBox.shared.set(state: SteamPresenceState.online.rawValue, line: secondLine)
        let mainLine = String(cString: steam_presence_status())
        release.signal()
        finished.wait()

        XCTAssertEqual(first, firstLine)
        XCTAssertEqual(second, firstLine)
        XCTAssertEqual(mainLine, secondLine)
        SteamPresenceStatusBox.shared.set(state: SteamPresenceState.idle.rawValue, line: "Steam presence: idle")
    }
}
