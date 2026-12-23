import Foundation

// Steam CM (Connection Manager) session over a WebSocket.
//
// Flow (the same as the old TMNF-iOS app):
//   1. GET the CM server list from ISteamDirectory/GetCMListForConnect
//   2. open wss://host:port/cmsocket/ with protocol "steamdataport"
//   3. answer the server's ChannelEncryptRequest (EMsg 1303) with a session
//      key (ChannelEncryptResponse, EMsg 1304), wait for ChannelEncryptResult
//   4. from then on every frame is AES encrypted; send ClientHello, then
//      ClientLogon with the refresh token as access_token
//   5. wait for ClientLogonResponse (EMsg 5515, or legacy 751)
//   6. keep alive with ClientHeartBeat and send CMsgClientGamesPlayed for presence
//   7. clear presence and send ClientLogOff before closing
//
// TLS (wss/https) carries every byte. No token, password or payload is logged.

struct SteamCMServer: Equatable {
    let host: String
    let port: UInt16

    var url: URL { URL(string: "wss://\(host):\(port)/cmsocket/")! }

    /// Datacenter tag of the endpoint (the part after the first dash, for
    /// example "fra2" in "cmp2-fra2.steamserver.net"). Used to spread the
    /// attempts over several datacenters instead of retrying one.
    var datacenterKey: String {
        guard let name = host.split(separator: ".").first,
              let dash = name.firstIndex(of: "-") else { return host }
        return String(name[name.index(after: dash)...])
    }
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
    private let maxServers: Int
    private let log: @MainActor (String) -> Void

    private struct PendingMatch {
        let match: (SteamIncomingMessage) -> Bool
        let continuation: CheckedContinuation<SteamIncomingMessage, Error>
        let gate: SteamOnce
    }

    private var socket: SteamSocket?
    private var socketToken = UUID()
    private var candidates: [SteamCMServer] = []
    private var framesLogged = 0
    private var pendingMatch: PendingMatch?
    private var earlyMessages: [SteamIncomingMessage] = []
    private var cipher: SteamCMChannelCipher?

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
        logonTimeoutSeconds: Double = 8,
        maxServers: Int = 8,
        log: @escaping @MainActor (String) -> Void = { _ in }
    ) {
        self.http = http
        self.sockets = sockets
        self.deviceName = deviceName
        self.logonTimeoutSeconds = logonTimeoutSeconds
        self.maxServers = max(1, maxServers)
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
    /// Tries several CM servers from the directory (spread over datacenters)
    /// with a short per-server logon timeout, so one slow or dead datacenter
    /// cannot keep the status on "connecting to Steam".
    func connectAndLogon(token: String, accountName: String) async throws {
        isAuthenticated = false
        if candidates.isEmpty {
            candidates = try await fetchServerList()
        }
        let tries = orderedServers(candidates, limit: maxServers)
        var lastError: SteamPresenceError = .connectionTimeout
        guard !tries.isEmpty else {
            candidates.removeAll()
            throw SteamPresenceError.noServers
        }
        log("CM: trying up to \(tries.count) of \(candidates.count) servers")
        for (index, server) in tries.enumerated() {
            try Task.checkCancellation()
            do {
                try await attempt(server, token: token, accountName: accountName)
                log("CM: connected on server \(index + 1) of \(tries.count)")
                return
            } catch let error as SteamPresenceError where error == .cancelled {
                closeSocket()
                throw error
            } catch is CancellationError {
                closeSocket()
                throw CancellationError()
            } catch {
                let failure = (error as? SteamPresenceError) ?? .disconnected
                log("CM: server \(index + 1) of \(tries.count) failed (\(failure.logReason))")
                lastError = failure
                closeSocket()
            }
        }
        candidates.removeAll()
        // Keep a real Steam answer (a refused logon) when there was one;
        // otherwise the summary is "no server answered".
        switch lastError {
        case .connectionTimeout, .disconnected, .cancelled:
            throw SteamPresenceError.noServerAnswered(tries.count)
        default:
            throw lastError
        }
    }

    /// Interleave the directory list by datacenter, so the first attempts do
    /// not all land on the same (possibly broken) datacenter. Keeps the
    /// directory order inside one datacenter.
    private func orderedServers(_ servers: [SteamCMServer], limit: Int) -> [SteamCMServer] {
        var groups: [String: [SteamCMServer]] = [:]
        var order: [String] = []
        for server in servers {
            let key = server.datacenterKey
            if groups[key] == nil { order.append(key) }
            groups[key, default: []].append(server)
        }
        var result: [SteamCMServer] = []
        var depth = 0
        while result.count < limit {
            var added = false
            for key in order where result.count < limit {
                if let list = groups[key], depth < list.count {
                    result.append(list[depth])
                    added = true
                }
            }
            if !added { break }
            depth += 1
        }
        return result
    }

    private func attempt(_ server: SteamCMServer, token: String, accountName: String) async throws {
        closeSocket()
        framesLogged = 0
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

        // Channel encryption handshake first: a CM does not accept Steam
        // messages until the encrypted channel is up.
        let request = try await waitForMessage(
            timeoutSeconds: logonTimeoutSeconds,
            match: { $0.rawEMsg == SteamCMHandshake.requestEMsg }
        )
        guard let nonce = SteamCMHandshake.nonce(fromRequestBody: request.body),
              let handshake = SteamCMHandshake.responseFrame(nonce: nonce) else {
            throw SteamPresenceError.connectionFailed("bad channel encrypt request")
        }
        log("CM: channel encrypt request, sending session key")
        try await socket.send(handshake.frame)
        let result = try await waitForMessage(
            timeoutSeconds: logonTimeoutSeconds,
            match: { $0.rawEMsg == SteamCMHandshake.resultEMsg }
        )
        let encryptResult = result.body.count >= 4
            ? result.body.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 0, as: UInt32.self) }.littleEndian
            : 0
        guard encryptResult == 1 else {
            throw SteamPresenceError.connectionFailed("channel encrypt result \(encryptResult)")
        }
        cipher = socket.makeChannelCipher(sessionKey: Array(handshake.sessionKey))
        log("CM: channel encrypted")

        let hello = SteamMessageCodec.encodeClientMessage(eMsg: .clientHello, body: SteamClientMessages.hello())
        try await sendFrame(hello, socket: socket)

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
        try await withTaskCancellationHandler {
            let response = try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SteamIncomingMessage, Error>) in
                pendingMatch = PendingMatch(
                    match: { message in
                        message.rawEMsg == SteamEMsg.clientLogonResponse.rawValue || message.rawEMsg == 751
                    },
                    continuation: continuation,
                    gate: SteamOnce()
                )
                if Task.isCancelled {
                    finishPending(.failure(SteamPresenceError.cancelled))
                    return
                }
                Task { @MainActor [weak self] in
                    do {
                        try await self?.sendFrame(logonData, socket: socket)
                    } catch {
                        self?.finishPending(.failure(SteamPresenceError.disconnected))
                    }
                }
                Task { @MainActor [weak self] in
                    let seconds = self?.logonTimeoutSeconds ?? 8
                    try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
                    self?.finishPending(.failure(SteamPresenceError.connectionTimeout))
                }
            }
            return response
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.finishPending(.failure(SteamPresenceError.cancelled))
            }
        }
    }

    /// Waits for the next message that matches, using a message that arrived
    /// earlier if one is buffered. Times out with `.connectionTimeout`.
    private func waitForMessage(
        timeoutSeconds: Double,
        match: @escaping (SteamIncomingMessage) -> Bool
    ) async throws -> SteamIncomingMessage {
        if let index = earlyMessages.firstIndex(where: match) {
            return earlyMessages.remove(at: index)
        }
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SteamIncomingMessage, Error>) in
                pendingMatch = PendingMatch(match: match, continuation: continuation, gate: SteamOnce())
                if Task.isCancelled {
                    finishPending(.failure(SteamPresenceError.cancelled))
                    return
                }
                Task { @MainActor [weak self] in
                    try? await Task.sleep(nanoseconds: UInt64(max(0.05, timeoutSeconds) * 1_000_000_000))
                    self?.finishPending(.failure(SteamPresenceError.connectionTimeout))
                }
            }
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.finishPending(.failure(SteamPresenceError.cancelled))
            }
        }
    }

    private func finishPending(_ result: Result<SteamIncomingMessage, Error>) {
        guard let pending = pendingMatch, pending.gate.claim() else { return }
        pendingMatch = nil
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
            if let cipher {
                guard let plaintext = cipher.decrypt(data) else {
                    log("CM: dropped a frame that did not decrypt (\(data.count) bytes)")
                    return
                }
                handleMessageData(plaintext)
            } else {
                handleMessageData(data)
            }
        case .failure(let error):
            if pendingMatch != nil {
                finishPending(.failure(SteamPresenceError.disconnected))
            }
            socketClosed(error)
        }
    }

    private func handleMessageData(_ data: Data) {
        guard var message = try? SteamMessageCodec.decode(data) else {
            log("CM: dropped a frame that did not decode (\(data.count) bytes)")
            return
        }
        // Log the first few message ids: the next phone log then shows
        // whether the server answers at all, or only with other messages.
        if framesLogged < 8 {
            framesLogged += 1
            log("CM: frame EMsg=\(message.rawEMsg) (\(data.count) bytes)")
        }
        if let coerced = SteamCMHandshake.coerceHandshakeEMsg(message) {
            message = coerced
        }
        if message.rawEMsg == SteamMessageCodec.multiEMsg {
            if let parts = try? SteamMessageCodec.unpackMulti(message.body) {
                for part in parts {
                    handleMessageData(part)
                }
            } else {
                log("CM: dropped a multi frame that did not unpack")
            }
            return
        }
        if let pending = pendingMatch, pending.match(message) {
            finishPending(.success(message))
            return
        }
        switch message.rawEMsg {
        case SteamEMsg.clientLoggedOff.rawValue:
            socketClosed(nil)
        default:
            // Keep a few unmatched pushes in case a wait starts just after
            // they arrive (for example ChannelEncryptRequest right at open).
            if earlyMessages.count < 16 {
                earlyMessages.append(message)
            }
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

    /// Sends one frame, encrypting it when the channel cipher is active.
    private func sendFrame(_ data: Data, socket: SteamSocket) async throws {
        if let cipher {
            guard let encrypted = cipher.encrypt(data) else {
                throw SteamPresenceError.connectionFailed("could not encrypt a CM frame")
            }
            try await socket.send(encrypted)
        } else {
            try await socket.send(data)
        }
    }

    func sendHeartbeat() async throws {
        let data = SteamMessageCodec.encodeClientMessage(
            eMsg: .clientHeartBeat,
            body: Data(),
            steamID: steamID,
            sessionID: sessionID
        )
        try await sendFrame(data, socket: requireSocket())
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
        try await sendFrame(data, socket: requireSocket())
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
                try? await sendFrame(data, socket: socket)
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
        cipher = nil
        earlyMessages.removeAll()
        finishPending(.failure(SteamPresenceError.cancelled))
    }
}
