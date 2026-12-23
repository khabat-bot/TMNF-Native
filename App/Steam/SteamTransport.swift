import Foundation
#if canImport(UIKit)
import UIKit
#endif

// Small transport layer for Steam presence. The tests replace these two
// protocols with stubs, so no test ever opens a socket.

struct SteamHTTPRequest {
    let method: String
    let url: URL
    let headers: [String: String]
    let body: Data?
}

struct SteamHTTPResponse {
    let statusCode: Int
    let headers: [String: String]
    let body: Data
}

protocol SteamHTTPTransport {
    func send(_ request: SteamHTTPRequest) async throws -> SteamHTTPResponse
}

/// HTTPS transport for api.steampowered.com (login and CM directory).
final class URLSessionSteamHTTPTransport: SteamHTTPTransport {
    private let session: URLSession

    init() {
        let config = URLSessionConfiguration.default
        config.timeoutIntervalForRequest = 20
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        self.session = URLSession(configuration: config)
    }

    func send(_ request: SteamHTTPRequest) async throws -> SteamHTTPResponse {
        var urlRequest = URLRequest(url: request.url)
        urlRequest.httpMethod = request.method
        urlRequest.timeoutInterval = 20
        urlRequest.cachePolicy = .reloadIgnoringLocalCacheData
        for (name, value) in request.headers {
            urlRequest.setValue(value, forHTTPHeaderField: name)
        }
        urlRequest.httpBody = request.body
        let (data, response) = try await session.data(for: urlRequest)
        guard let http = response as? HTTPURLResponse else {
            throw SteamPresenceError.connectionFailed("no HTTP response")
        }
        var headers: [String: String] = [:]
        for (name, value) in http.allHeaderFields {
            if let name = name as? String, let value = value as? String {
                headers[name.lowercased()] = value
            }
        }
        return SteamHTTPResponse(statusCode: http.statusCode, headers: headers, body: data)
    }
}

/// One WebSocket connection to a Steam CM server (wss:// carries TLS).
protocol SteamSocket: AnyObject {
    func connect(url: URL, protocols: [String]) async throws
    func send(_ data: Data) async throws
    func receive(_ handler: @escaping (Result<Data, Error>) -> Void)
    func close()
    /// Cipher for the frames after the channel handshake. Tests return a
    /// pass-through cipher so fake servers can speak plaintext.
    func makeChannelCipher(sessionKey: [UInt8]) -> SteamCMChannelCipher
}

protocol SteamSocketFactory {
    func open() -> SteamSocket
}

struct URLSessionSteamSocketFactory: SteamSocketFactory {
    func open() -> SteamSocket { URLSessionSteamSocket() }
}

/// URLSession WebSocket task. Each binary frame is one complete Steam message.
final class URLSessionSteamSocket: SteamSocket, @unchecked Sendable {
    private let lock = NSLock()
    private var session: URLSession?
    private var task: URLSessionWebSocketTask?
    private var handler: ((Result<Data, Error>) -> Void)?

    func connect(url: URL, protocols: [String]) async throws {
        let config = URLSessionConfiguration.ephemeral
        config.httpCookieStorage = nil
        // Bound the WebSocket handshake: a CM that accepts TCP but never
        // completes the upgrade must not hang an attempt forever.
        config.timeoutIntervalForRequest = 10
        config.timeoutIntervalForResource = 15
        let session = URLSession(configuration: config)
        // "steamdataport" must be passed here: CM servers accept a WebSocket
        // without it but do not start a Steam session handler.
        let task = session.webSocketTask(with: url, protocols: protocols)
        task.maximumMessageSize = 8 << 20
        lock.lock()
        self.session = session
        self.task = task
        lock.unlock()
        task.resume()
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
                task.sendPing { error in
                    if let error {
                        continuation.resume(throwing: error)
                    } else {
                        continuation.resume()
                    }
                }
            }
        } onCancel: {
            task.cancel(with: .goingAway, reason: nil)
        }
    }

    func send(_ data: Data) async throws {
        lock.lock()
        let task = self.task
        lock.unlock()
        guard let task, task.state == .running else { throw SteamPresenceError.disconnected }
        try await task.send(.data(data))
    }

    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {
        lock.lock()
        self.handler = handler
        let task = self.task
        lock.unlock()
        guard let task else { return }
        listen(on: task)
    }

    private func listen(on task: URLSessionWebSocketTask) {
        task.receive { [weak self] result in
            guard let self else { return }
            switch result {
            case .success(let message):
                switch message {
                case .data(let data):
                    self.deliver(.success(data))
                case .string(let text):
                    self.deliver(.success(Data(text.utf8)))
                @unknown default:
                    break
                }
                self.listen(on: task)
            case .failure(let error):
                self.deliver(.failure(error))
            }
        }
    }

    private func deliver(_ result: Result<Data, Error>) {
        lock.lock()
        let handler = self.handler
        lock.unlock()
        handler?(result)
    }

    func close() {
        lock.lock()
        handler = nil
        task?.cancel(with: .goingAway, reason: nil)
        session?.invalidateAndCancel()
        task = nil
        session = nil
        lock.unlock()
    }

    func makeChannelCipher(sessionKey: [UInt8]) -> SteamCMChannelCipher {
        SteamCMSessionCipher(key: sessionKey)
    }
}

/// Device name sent in the logon message and device details.
enum SteamDevice {
    static var name: String {
        #if canImport(UIKit)
        return UIDevice.current.name
        #else
        return "TMNF-Native"
        #endif
    }
}
