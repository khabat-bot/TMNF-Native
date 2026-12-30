import Foundation

// Steam CM (Connection Manager) session over a WebSocket.
//
// Flow (the same as the old TMNF-iOS app):
//   1. GET the CM server list from ISteamDirectory/GetCMListForConnect
//   2. open wss://host:port/cmsocket/ with protocol "steamdataport"
//   3. send ClientHello, then ClientLogon with the refresh token as access_token
//      (TLS carries the encryption; a WebSocket CM needs no channel handshake)
//   4. wait for ClientLogonResponse (EMsg 5515, or legacy 751), which often
//      arrives inside a CMsgMulti (EMsg 1) batch
//   5. keep alive with ClientHeartBeat and send CMsgClientGamesPlayed for presence
//   6. clear presence and send ClientLogOff before closing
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
    private var innerLogged = 0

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
        innerLogged = 0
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
        let gate = SteamOnce()
        return try await withTaskCancellationHandler {
            let response = try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SteamIncomingMessage, Error>) in
                pendingMatch = PendingMatch(
                    match: { message in
                        message.rawEMsg == SteamEMsg.clientLogonResponse.rawValue || message.rawEMsg == 751
                    },
                    continuation: continuation,
                    gate: gate
                )
                if Task.isCancelled {
                    finishPending(.failure(SteamPresenceError.cancelled), gate: gate)
                    return
                }
                Task { @MainActor [weak self] in
                    do {
                        try await self?.sendFrame(logonData, socket: socket)
                    } catch {
                        self?.finishPending(.failure(SteamPresenceError.disconnected), gate: gate)
                    }
                }
                Task { @MainActor [weak self] in
                    let seconds = self?.logonTimeoutSeconds ?? 8
                    try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
                    self?.finishPending(.failure(SteamPresenceError.connectionTimeout), gate: gate)
                }
            }
            return response
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.finishPending(.failure(SteamPresenceError.cancelled), gate: gate)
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
        let gate = SteamOnce()
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<SteamIncomingMessage, Error>) in
                pendingMatch = PendingMatch(match: match, continuation: continuation, gate: gate)
                if Task.isCancelled {
                    finishPending(.failure(SteamPresenceError.cancelled), gate: gate)
                    return
                }
                Task { @MainActor [weak self] in
                    try? await Task.sleep(nanoseconds: UInt64(max(0.05, timeoutSeconds) * 1_000_000_000))
                    self?.finishPending(.failure(SteamPresenceError.connectionTimeout), gate: gate)
                }
            }
        } onCancel: {
            Task { @MainActor [weak self] in
                self?.finishPending(.failure(SteamPresenceError.cancelled), gate: gate)
            }
        }
    }

    /// Resumes the current wait once. A timeout, send failure or cancellation
    /// from an earlier wait carries its own gate, so a stale callback cannot
    /// fail a later attempt's wait.
    private func finishPending(_ result: Result<SteamIncomingMessage, Error>, gate: SteamOnce? = nil) {
        guard let pending = pendingMatch,
              gate == nil || pending.gate === gate,
              pending.gate.claim() else { return }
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
            handleMessageData(data)
        case .failure(let error):
            if pendingMatch != nil {
                finishPending(.failure(SteamPresenceError.disconnected))
            }
            socketClosed(error)
        }
    }

    private func handleMessageData(_ data: Data, innerOfMulti: Bool = false) {
        guard let message = try? SteamMessageCodec.decode(data) else {
            log("CM: dropped a frame that did not decode (\(data.count) bytes)")
            return
        }
        // Log the first frames: the next phone log then shows whether the
        // server answers at all, and which message came inside a Multi.
        if innerOfMulti {
            if innerLogged < 16 {
                innerLogged += 1
                log("CM: frame EMsg=1 -> inner \(message.rawEMsg) (\(data.count) bytes)")
            }
        } else if framesLogged < 8 {
            framesLogged += 1
            log("CM: frame EMsg=\(message.rawEMsg) (\(data.count) bytes)")
        }
        if message.rawEMsg == SteamMessageCodec.multiEMsg {
            do {
                let parts = try SteamMessageCodec.unpackMulti(message.body)
                log("CM: multi unpacked \(parts.count) inner message(s) (\(message.body.count) body bytes)")
                for part in parts {
                    handleMessageData(part, innerOfMulti: true)
                }
            } catch {
                let reason: String
                if let presence = error as? SteamPresenceError, case .protobuf(let detail) = presence {
                    reason = detail
                } else {
                    reason = "\(error)"
                }
                log("CM: dropped a multi frame that did not unpack: \(reason); body \(message.body.count) bytes starts \(SteamMessageCodec.hexPreview(message.body, max: 16))")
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
            // they arrive. A ChannelEncryptRequest here is logged, never
            // waited for: wss needs no channel handshake.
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

    /// Sends one frame. TLS on wss carries all encryption.
    private func sendFrame(_ data: Data, socket: SteamSocket) async throws {
        try await socket.send(data)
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
        earlyMessages.removeAll()
        finishPending(.failure(SteamPresenceError.cancelled))
    }
}
