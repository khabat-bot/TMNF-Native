import Foundation

// Steam CM (Connection Manager) session over a WebSocket.
//
// Flow (the same as the old TMNF-iOS app):
//   1. GET the CM server list from ISteamDirectory/GetCMListForConnect
//   2. open wss://host:port/cmsocket/ with protocol "steamdataport"
//   3. send ClientHello, then ClientLogon with the refresh token as access_token
//   4. wait for ClientLogonResponse (EMsg 5515, or legacy 751)
//   5. keep alive with ClientHeartBeat and send CMsgClientGamesPlayed for presence
//   6. clear presence and send ClientLogOff before closing
//
// TLS (wss/https) carries every byte. No token, password or payload is logged.

struct SteamCMServer: Equatable {
    let host: String
    let port: UInt16

    var url: URL { URL(string: "wss://\(host):\(port)/cmsocket/")! }
}

/// Lock-protected once flag: lets only the first caller resume a continuation.
final class SteamOnce: @unchecked Sendable {
    private let lock = NSLock()
    private var done = false

    func claim() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        if done { return false }
        done = true
        return true
    }
}

@MainActor
final class SteamCMClient {
    private let http: SteamHTTPTransport
    private let sockets: SteamSocketFactory
    private let deviceName: String
    private let logonTimeoutSeconds: Double
    private let log: @MainActor (String) -> Void

    private var socket: SteamSocket?
    private var socketToken = UUID()
    private var candidates: [SteamCMServer] = []
    private var pendingLogon: (continuation: CheckedContinuation<SteamIncomingMessage, Error>, gate: SteamOnce)?

    private(set) var steamID: UInt64 = 0
    private(set) var sessionID: Int32 = 0
    private(set) var heartbeatSeconds: Int32 = 30
    private(set) var isAuthenticated = false

    /// Called on the main actor when an authenticated connection drops.
    var onDisconnect: ((Error?) -> Void)?

    init(
        http: SteamHTTPTransport = URLSessionSteamHTTPTransport(),
        sockets: SteamSocketFactory = URLSessionSteamSocketFactory(),
        deviceName: String = SteamDevice.name,
        logonTimeoutSeconds: Double = 20,
        log: @escaping @MainActor (String) -> Void = { _ in }
    ) {
        self.http = http
        self.sockets = sockets
        self.deviceName = deviceName
        self.logonTimeoutSeconds = logonTimeoutSeconds
        self.log = log
    }

    // MARK: - Server list

    func fetchServerList() async throws -> [SteamCMServer] {
        let url = URL(string: "https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0&cmtype=websockets")!
        let response: SteamHTTPResponse
        do {
            response = try await http.send(SteamHTTPRequest(method: "GET", url: url, headers: [:], body: nil))
        } catch let error as SteamPresenceError {
            log("CM: server list failed (\(error.logReason))")
            throw error
        } catch {
            log("CM: server list failed (network error)")
            throw SteamPresenceError.connectionFailed("CM directory request failed")
        }
        guard response.statusCode == 200,
              let json = try? JSONSerialization.jsonObject(with: response.body) as? [String: Any],
              let serverResponse = json["response"] as? [String: Any],
              let list = serverResponse["serverlist"] as? [[String: Any]] else {
            log("CM: server list HTTP \(response.statusCode) (no servers)")
            throw SteamPresenceError.connectionFailed("CM directory returned HTTP \(response.statusCode)")
        }
        let servers = list.compactMap { entry -> SteamCMServer? in
            guard let endpoint = entry["endpoint"] as? String else { return nil }
            let parts = endpoint.split(separator: ":")
            guard parts.count == 2, let port = UInt16(parts[1]) else { return nil }
            return SteamCMServer(host: String(parts[0]), port: port)
        }
        guard !servers.isEmpty else {
            log("CM: server list empty")
            throw SteamPresenceError.noServers
        }
        log("CM: server list HTTP 200, \(servers.count) servers")
        return servers
    }

    // MARK: - Connect and log on

    /// Connect to a CM server and log on with the refresh token.
    /// Tries up to 3 CM servers from the directory.
    func connectAndLogon(token: String, accountName: String) async throws {
        isAuthenticated = false
        if candidates.isEmpty {
            candidates = try await fetchServerList()
        }
        var lastError: Error = SteamPresenceError.noServers
        let tries = Array(candidates.prefix(3))
        for (index, server) in tries.enumerated() {
            try Task.checkCancellation()
            do {
                try await attempt(server, token: token, accountName: accountName)
                return
            } catch let error as SteamPresenceError where error == .cancelled {
                closeSocket()
                throw error
            } catch is CancellationError {
                closeSocket()
                throw CancellationError()
            } catch {
                let reason = (error as? SteamPresenceError)?.logReason ?? "error"
                log("CM: server \(index + 1) of \(tries.count) failed (\(reason))")
                lastError = error
                closeSocket()
            }
        }
        candidates.removeAll()
        throw lastError
    }

    private func attempt(_ server: SteamCMServer, token: String, accountName: String) async throws {
        closeSocket()
        log("CM: connecting \(server.host):\(server.port)")
        let socket = sockets.open()
        self.socket = socket
        let frameToken = UUID()
        socketToken = frameToken
        try await socket.connect(url: server.url, protocols: ["steamdataport"])
        log("CM: socket open \(server.host):\(server.port)")
        socket.receive { [weak self] result in
            Task { @MainActor [weak self] in
                self?.handleFrame(result, token: frameToken)
            }
        }

        let hello = SteamMessageCodec.encodeClientMessage(eMsg: .clientHello, body: SteamClientMessages.hello())
        try await socket.send(hello)

        let logon = SteamClientMessages.logon(accountName: accountName, accessToken: token, machineName: deviceName)
        let logonData = SteamMessageCodec.encodeClientMessage(eMsg: .clientLogon, body: logon)
        let response = try await waitForLogon(socket: socket, logonData: logonData)

        let eresult: Int32
        let heartbeat: Int32
        if response.isProtobuf {
            let parsed = try SteamClientMessages.logonResponse(from: response.body)
            eresult = parsed.eresult
            heartbeat = parsed.heartbeatSeconds
        } else {
            // Legacy EMsg 751: body starts with a 4-byte EResult.
            guard response.body.count >= 4 else { throw SteamPresenceError.protobuf("short logon response") }
            let raw = response.body.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 0, as: UInt32.self) }
            eresult = Int32(bitPattern: UInt32(littleEndian: raw))
            heartbeat = 30
        }
        log("CM: logon answer eresult=\(eresult) heartbeat=\(heartbeat > 0 ? heartbeat : 30)s")
        if eresult == 48 { throw SteamPresenceError.connectionFailed("TryAnotherCM") }
        guard eresult == 1 else { throw SteamPresenceError.logonDenied(UInt32(bitPattern: eresult)) }

        steamID = response.header.steamID
        sessionID = response.header.sessionID
        heartbeatSeconds = heartbeat > 0 ? heartbeat : 30
        isAuthenticated = true
        log("CM: logged on as \(accountName)")
    }

    private func waitForLogon(socket: SteamSocket, logonData: Data) async throws -> SteamIncomingMessage {
        let gate = SteamOnce()
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SteamIncomingMessage, Error>) in
                pendingLogon = (continuation, gate)
                if Task.isCancelled {
                    finishLogon(.failure(SteamPresenceError.cancelled))
                    return
                }
                Task { @MainActor [weak self] in
                    do {
                        try await socket.send(logonData)
                    } catch {
                        self?.finishLogon(.failure(SteamPresenceError.disconnected))
                    }
                }
                Task { @MainActor [weak self] in
                    let seconds = self?.logonTimeoutSeconds ?? 20
                    try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
                    self?.finishLogon(.failure(SteamPresenceError.connectionTimeout))
                }
            }
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.finishLogon(.failure(SteamPresenceError.cancelled))
            }
        }
    }

    private func finishLogon(_ result: Result<SteamIncomingMessage, Error>) {
        guard let pending = pendingLogon, pending.gate.claim() else { return }
        pendingLogon = nil
        switch result {
        case .success(let message):
            pending.continuation.resume(returning: message)
        case .failure(let error):
            pending.continuation.resume(throwing: error)
        }
    }

    // MARK: - Incoming frames

    private func handleFrame(_ result: Result<Data, Error>, token: UUID) {
        guard token == socketToken else { return }
        switch result {
        case .success(let data):
            guard let message = try? SteamMessageCodec.decode(data) else { return }
            switch message.rawEMsg {
            case SteamEMsg.clientLogonResponse.rawValue, 751:
                finishLogon(.success(message))
            case SteamEMsg.clientLoggedOff.rawValue:
                if pendingLogon != nil {
                    finishLogon(.failure(SteamPresenceError.logonDenied(0)))
                } else {
                    socketClosed(nil)
                }
            default:
                break
            }
        case .failure(let error):
            if pendingLogon != nil {
                finishLogon(.failure(SteamPresenceError.disconnected))
            }
            socketClosed(error)
        }
    }

    private func socketClosed(_ error: Error?) {
        let wasAuthenticated = isAuthenticated
        closeSocket()
        if wasAuthenticated {
            onDisconnect?(error)
        }
    }

    // MARK: - Sending

    private func requireSocket() throws -> SteamSocket {
        guard isAuthenticated, let socket else { throw SteamPresenceError.disconnected }
        return socket
    }

    func sendHeartbeat() async throws {
        let data = SteamMessageCodec.encodeClientMessage(
            eMsg: .clientHeartBeat,
            body: Data(),
            steamID: steamID,
            sessionID: sessionID
        )
        try await requireSocket().send(data)
    }

    /// Tell Steam the account is playing `appID` (or clear the status when nil).
    func sendGamesPlayed(appID: UInt64?, gameName: String) async throws {
        let body = SteamClientMessages.gamesPlayed(appID: appID, gameName: gameName)
        let data = SteamMessageCodec.encodeClientMessage(
            eMsg: .clientGamesPlayed,
            body: body,
            steamID: steamID,
            sessionID: sessionID
        )
        try await requireSocket().send(data)
    }

    /// Send ClientLogOff and close the socket.
    func logoffAndClose() async {
        if isAuthenticated {
            log("CM: logging off")
            let data = SteamMessageCodec.encodeClientMessage(
                eMsg: .clientLogOff,
                body: Data(),
                steamID: steamID,
                sessionID: sessionID
            )
            if let socket {
                try? await socket.send(data)
            }
            try? await Task.sleep(nanoseconds: 250_000_000)
        }
        closeSocket()
        steamID = 0
        sessionID = 0
    }

    /// Close the socket at once.
    func disconnect() {
        closeSocket()
        steamID = 0
        sessionID = 0
    }

    private func closeSocket() {
        socketToken = UUID()
        socket?.close()
        socket = nil
        isAuthenticated = false
        finishLogon(.failure(SteamPresenceError.cancelled))
    }
}
