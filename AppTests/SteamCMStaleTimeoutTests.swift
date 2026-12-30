import XCTest
@testable import TMNFNative

// Steam CM logon retry tests: a timeout (or send failure/cancellation) from an
// earlier server attempt must not finish the wait of the next attempt.

private let staleTimeoutDirectoryJSON = Data(
    "{\"response\":{\"serverlist\":[{\"endpoint\":\"cm1.example:443\"},{\"endpoint\":\"cm2.example:443\"}]}}".utf8
)

private final class DelayedLogonHTTPTransport: SteamHTTPTransport, @unchecked Sendable {
    func send(_ request: SteamHTTPRequest) async throws -> SteamHTTPResponse {
        guard request.url.path.contains("GetCMListForConnect") else {
            throw SteamPresenceError.authenticationFailed("unexpected request \(request.url.path)")
        }
        return SteamHTTPResponse(statusCode: 200, headers: [:], body: staleTimeoutDirectoryJSON)
    }
}

private func staleTimeoutLogonFrame(eresult: Int32) -> Data {
    var header = SteamMessageHeader()
    header.steamID = 76561199999999999
    header.sessionID = 7
    var body = SteamProtoWriter()
    body.uint32(1, UInt32(max(0, eresult)))
    body.uint32(3, 30)
    return SteamMessageCodec.encode(eMsg: .clientLogonResponse, header: header, body: body.data)
}

private final class DelayedLogonSocket: SteamSocket, @unchecked Sendable {
    private let lock = NSLock()
    private var handler: ((Result<Data, Error>) -> Void)?
    private let delay: TimeInterval
    private let response: Data

    init(delay: TimeInterval, response: Data) {
        self.delay = delay
        self.response = response
    }

    func connect(url: URL, protocols: [String]) async throws {}

    func send(_ data: Data) async throws {
        guard let message = try? SteamMessageCodec.decode(data),
              message.rawEMsg == SteamEMsg.clientLogon.rawValue else { return }
        if delay > 0 {
            try? await Task.sleep(nanoseconds: UInt64(delay * 1_000_000_000))
        }
        deliver(.success(response))
    }

    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {
        lock.lock()
        self.handler = handler
        lock.unlock()
    }

    func close() {}

    private func deliver(_ result: Result<Data, Error>) {
        lock.lock()
        let current = handler
        lock.unlock()
        current?(result)
    }
}

private final class DelayedLogonSocketFactory: SteamSocketFactory, @unchecked Sendable {
    private let lock = NSLock()
    private var opened = 0
    private let make: (Int) -> SteamSocket

    init(make: @escaping (Int) -> SteamSocket) {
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

final class SteamCMStaleTimeoutTests: XCTestCase {

    @MainActor
    func testStaleTimeoutFromEarlierServerDoesNotCancelLaterServerResponse() async throws {
        let factory = DelayedLogonSocketFactory { index in
            if index == 0 {
                // First server answers with a refusal after 0.45 s; its logon
                // timeout is still armed for 0.8 s from the start of the attempt.
                return DelayedLogonSocket(delay: 0.45, response: staleTimeoutLogonFrame(eresult: 5))
            }
            // Second server answers successfully after 0.5 s from its attempt
            // start (~0.95 s total), after the first server's stale 0.8 s timeout
            // but before the second attempt's own 1.25 s timeout.
            return DelayedLogonSocket(delay: 0.5, response: staleTimeoutLogonFrame(eresult: 1))
        }
        let client = SteamCMClient(
            http: DelayedLogonHTTPTransport(),
            sockets: factory,
            deviceName: "TestDevice",
            logonTimeoutSeconds: 0.8
        )

        try await client.connectAndLogon(token: "refresh-token-test", accountName: "test_user")

        XCTAssertEqual(factory.openCount, 2)
        XCTAssertEqual(client.steamID, 76561199999999999)
        XCTAssertTrue(client.isAuthenticated)
    }
}
