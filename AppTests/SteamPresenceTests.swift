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
    steamID: UInt64 = 76561198000000000
) -> Data {
    var w = SteamProtoWriter()
    w.uint64(1, clientID)
    w.bytes(2, Data(repeating: 0xAB, count: 16))
    w.fixed32(3, UInt32(Float(1.0).bitPattern))
    for (type, message) in confirmations {
        var c = SteamProtoWriter()
        c.uint64(1, UInt64(type))
        c.string(2, message)
        w.submessage(4, c.data)
    }
    w.uint64(5, steamID)
    return w.data
}

private func pollResponseData() -> Data {
    var w = SteamProtoWriter()
    w.string(3, "refresh-token-test")
    w.string(4, "access-token-test")
    w.string(6, "test_user")
    return w.data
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

final class SteamPresenceTests: XCTestCase {

    // MARK: - Login request from a fixed user and password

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
        XCTAssertTrue(requests[1].url.path.hasSuffix("/BeginAuthSessionViaCredentials/v1/"))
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

    // MARK: - C status getter

    func testCStatusGetterReturnsText() {
        XCTAssertGreaterThanOrEqual(Int(steam_presence_get_state()), 0)
        XCTAssertFalse(String(cString: steam_presence_status()).isEmpty)
    }
}
