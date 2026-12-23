import Foundation
import Security

// Steam sign-in with account name + password over HTTPS
// (IAuthenticationService on api.steampowered.com), following the flow of the
// old TMNF-iOS app:
//   1. GetPasswordRSAPublicKey (GET) -> RSA public key + timestamp
//   2. encrypt the password with that key (RSA PKCS#1)
//   3. BeginAuthSessionViaCredentials -> client id, request id, guard options
//   4. if Steam asks: UpdateAuthSessionWithSteamGuardCode (email or device code)
//   5. PollAuthSessionStatus -> refresh token + access token
//
// Steam reports most failures as HTTP 200 with an `x-eresult` header; the
// header is checked and mapped to a specific error. Request and response
// bodies are never logged and the password is never logged.

enum SteamGuardKind: String {
    case email
    case device
}

struct SteamGuardPrompt: Equatable {
    var kind: SteamGuardKind?
    var canApprove: Bool
    var hint: String
}

struct SteamTokens: Equatable {
    var accountName: String
    var refreshToken: String
    var accessToken: String
}

final class SteamAuthClient {
    private let http: SteamHTTPTransport
    private let deviceName: String

    private(set) var accountName = ""
    private var clientID: UInt64 = 0
    private var steamID: UInt64 = 0
    private var requestID = Data()
    private var pollInterval: Double = 5
    private var guardKind: SteamGuardKind?

    init(http: SteamHTTPTransport, deviceName: String = SteamDevice.name) {
        self.http = http
        self.deviceName = deviceName
    }

    /// Start a password sign-in. Returns nil when Steam needs no further
    /// confirmation; otherwise the Steam Guard options to show. Either way,
    /// call `pollForTokens()` next.
    func begin(accountName: String, password: String) async throws -> SteamGuardPrompt? {
        self.accountName = accountName
        let rsaData = try await call(
            "GetPasswordRSAPublicKey",
            body: SteamAuthMessages.rsaRequest(accountName: accountName),
            httpMethod: "GET"
        )
        let rsa = try SteamAuthMessages.rsaResponse(from: rsaData)
        guard !rsa.modulus.isEmpty, !rsa.exponent.isEmpty else {
            throw SteamPresenceError.rsaKeyFailed
        }
        let encrypted = try SteamAuthClient.encryptPassword(
            password,
            modulusHex: rsa.modulus,
            exponentHex: rsa.exponent
        )
        let body = SteamAuthMessages.beginRequest(
            accountName: accountName,
            encryptedPassword: encrypted,
            timestamp: rsa.timestamp,
            deviceName: deviceName
        )
        let beginData = try await call("BeginAuthSessionViaCredentials", body: body)
        let begin = try SteamAuthMessages.beginResponse(from: beginData)
        guard begin.clientID != 0 else { throw SteamPresenceError.invalidCredentials }

        clientID = begin.clientID
        steamID = begin.steamID
        requestID = begin.requestID
        pollInterval = Double(begin.interval > 0 ? begin.interval : 5)

        // k_EAuthSessionGuardType: 1 none, 2 email code, 3 device code,
        // 4 device confirmation, 5 email confirmation.
        let types = Set(begin.confirmations.map { $0.type })
        if types.isEmpty || types == [1] {
            guardKind = nil
            return nil
        }
        let kind: SteamGuardKind? = types.contains(3) ? .device : (types.contains(2) ? .email : nil)
        guardKind = kind
        let hint = begin.confirmations.first(where: { $0.type == 2 })?.message ?? ""
        return SteamGuardPrompt(kind: kind, canApprove: types.contains(4) || types.contains(5), hint: hint)
    }

    /// Send a Steam Guard code (from the email or the Steam mobile app).
    func submitGuardCode(_ code: String) async throws {
        let trimmed = code.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        guard !trimmed.isEmpty else { throw SteamPresenceError.guardCodeRejected }
        let codeType: UInt32 = guardKind == .email ? 2 : 3
        let body = SteamAuthMessages.guardCodeRequest(
            clientID: clientID,
            steamID: steamID,
            code: trimmed,
            codeType: codeType
        )
        _ = try await call("UpdateAuthSessionWithSteamGuardCode", body: body)
    }

    /// Poll until Steam issues tokens (after a code, an in-app approval, or
    /// right away when no confirmation is needed). Cancel the task to stop.
    func pollForTokens() async throws -> SteamTokens {
        let deadline = Date().addingTimeInterval(5 * 60)
        while Date() < deadline {
            try Task.checkCancellation()
            let body = SteamAuthMessages.pollRequest(clientID: clientID, requestID: requestID)
            let data = try await call("PollAuthSessionStatus", body: body)
            let poll = try SteamAuthMessages.pollResponse(from: data)
            if poll.newClientID != 0 {
                clientID = poll.newClientID
            }
            if !poll.refreshToken.isEmpty && !poll.accessToken.isEmpty {
                let name = poll.accountName.isEmpty ? accountName : poll.accountName
                return SteamTokens(accountName: name, refreshToken: poll.refreshToken, accessToken: poll.accessToken)
            }
            let wait = max(1, pollInterval)
            try await Task.sleep(nanoseconds: UInt64(wait * 1_000_000_000))
        }
        throw SteamPresenceError.authSessionExpired
    }

    // MARK: - HTTPS call

    private func call(_ method: String, body: Data, httpMethod: String = "POST") async throws -> Data {
        let base = "https://api.steampowered.com/IAuthenticationService/\(method)/v1/"
        // Base64 has +, / and =; percent-encode them for both the form body and the GET query.
        let base64 = body.base64EncodedString()
        let encoded = base64.addingPercentEncoding(withAllowedCharacters: .alphanumerics) ?? base64
        let url: URL
        var headers: [String: String] = [:]
        var payload: Data?
        if httpMethod == "GET" {
            url = URL(string: "\(base)?input_protobuf_encoded=\(encoded)")!
        } else {
            url = URL(string: base)!
            headers["Content-Type"] = "application/x-www-form-urlencoded"
            payload = Data("input_protobuf_encoded=\(encoded)".utf8)
        }
        let request = SteamHTTPRequest(method: httpMethod, url: url, headers: headers, body: payload)
        let response: SteamHTTPResponse
        do {
            response = try await http.send(request)
        } catch let error as SteamPresenceError {
            throw error
        } catch {
            throw SteamPresenceError.connectionFailed("network error")
        }
        if response.statusCode == 429 { throw SteamPresenceError.rateLimited }
        guard response.statusCode == 200 else {
            throw SteamPresenceError.authenticationFailed("Steam sign-in is unavailable right now (HTTP \(response.statusCode)).")
        }
        if let text = response.headers["x-eresult"], let code = UInt32(text), code != 1 {
            throw SteamAuthClient.authError(eresult: code)
        }
        return response.body
    }

    /// EResult values that the authentication service returns.
    static func authError(eresult code: UInt32) -> SteamPresenceError {
        switch code {
        case 5, 18: return .invalidCredentials               // InvalidPassword, AccountNotFound
        case 65, 88: return .guardCodeRejected               // InvalidLoginAuthCode, TwoFactorCodeMismatch
        case 84, 87: return .rateLimited                     // RateLimitExceeded, AccountLoginDeniedThrottle
        case 17: return .accountDisabled                     // Banned
        case 9, 27: return .authSessionExpired               // FileNotFound (expired session), Expired
        default: return .authenticationFailed("Steam refused the sign-in (code \(code)).")
        }
    }

    // MARK: - RSA password encryption

    /// Encrypt the password with Steam's RSA public key (PKCS#1 v1.5) and
    /// return it as base64. This is the only form the password takes when it
    /// leaves the device; it goes over HTTPS to Steam's login endpoint only.
    static func encryptPassword(_ password: String, modulusHex: String, exponentHex: String) throws -> String {
        guard let modulus = SteamHex.decode(modulusHex),
              let exponent = SteamHex.decode(exponentHex),
              !modulus.isEmpty, !exponent.isEmpty else {
            throw SteamPresenceError.rsaKeyFailed
        }
        let der = rsaPublicKeyDER(modulus: modulus, exponent: exponent)
        let attributes: [String: Any] = [
            kSecAttrKeyType as String: kSecAttrKeyTypeRSA,
            kSecAttrKeyClass as String: kSecAttrKeyClassPublic,
            kSecAttrKeySizeInBits as String: modulus.count * 8
        ]
        var error: Unmanaged<CFError>?
        guard let key = SecKeyCreateWithData(der as CFData, attributes as CFDictionary, &error) else {
            throw SteamPresenceError.rsaKeyFailed
        }
        guard let encrypted = SecKeyCreateEncryptedData(key, .rsaEncryptionPKCS1, Data(password.utf8) as CFData, &error) else {
            throw SteamPresenceError.rsaKeyFailed
        }
        return (encrypted as Data).base64EncodedString()
    }

    /// DER for SubjectPublicKeyInfo-less RSAPublicKey: SEQUENCE { INTEGER n, INTEGER e }.
    static func rsaPublicKeyDER(modulus: Data, exponent: Data) -> Data {
        let modulusField = derInteger(modulus)
        let exponentField = derInteger(exponent)
        var body = Data([0x30])
        body.append(derLength(modulusField.count + exponentField.count))
        body.append(modulusField)
        body.append(exponentField)
        return body
    }

    private static func derInteger(_ bytes: Data) -> Data {
        var payload = bytes
        if let first = payload.first, first & 0x80 != 0 {
            payload.insert(0x00, at: 0)
        }
        var field = Data([0x02])
        field.append(derLength(payload.count))
        field.append(payload)
        return field
    }

    private static func derLength(_ length: Int) -> Data {
        if length < 128 {
            return Data([UInt8(length)])
        } else if length < 256 {
            return Data([0x81, UInt8(length)])
        } else {
            return Data([0x82, UInt8(length >> 8), UInt8(length & 0xFF)])
        }
    }
}
