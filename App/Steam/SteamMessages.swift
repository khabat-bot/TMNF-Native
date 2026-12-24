import Darwin
import Foundation

// MARK: - Message ids and wire format

enum SteamEMsg: UInt32 {
    static let protoMask: UInt32 = 0x8000_0000

    case multi = 1
    case clientHeartBeat = 703
    case clientGamesPlayed = 742
    case clientHello = 4006
    case clientLogon = 5514
    case clientLogonResponse = 5515
    case clientLogOff = 5516
    case clientLoggedOff = 5517

    var masked: UInt32 { rawValue | SteamEMsg.protoMask }
}

struct SteamMessageHeader {
    var steamID: UInt64 = 0
    var sessionID: Int32 = 0
    var jobIDSource: UInt64 = UInt64.max
    var jobIDTarget: UInt64 = UInt64.max
    var targetJobName: String = ""
    var eresult: Int32 = 0

    func serialize() -> Data {
        var w = SteamProtoWriter()
        // Always send steamid and the session id: some CM servers drop a
        // message with an empty header. Field numbers from steammessages_base.proto.
        w.fixed64Always(1, steamID)        // steamid
        w.int32Always(2, sessionID)        // client_sessionid
        if jobIDSource != UInt64.max { w.fixed64(10, jobIDSource) }
        if jobIDTarget != UInt64.max { w.fixed64(11, jobIDTarget) }
        w.string(12, targetJobName)
        if eresult != 0 { w.int32Always(13, eresult) }
        return w.data
    }

    static func deserialize(from data: Data) throws -> SteamMessageHeader {
        var r = SteamProtoReader(data)
        var header = SteamMessageHeader()
        while let tag = try r.readTag() {
            switch tag.field {
            case 1: header.steamID = try r.readFixed64()
            case 2: header.sessionID = Int32(truncatingIfNeeded: try r.readVarint())
            case 10: header.jobIDSource = try r.readFixed64()
            case 11: header.jobIDTarget = try r.readFixed64()
            case 12: header.targetJobName = try r.readString()
            case 13: header.eresult = Int32(truncatingIfNeeded: try r.readVarint())
            default: try r.skip(tag.wire)
            }
        }
        return header
    }
}

struct SteamIncomingMessage {
    let rawEMsg: UInt32
    let isProtobuf: Bool
    let header: SteamMessageHeader
    let body: Data
}

enum SteamMessageCodec {
    /// CMsgMulti (EMsg 1): a batch of length-prefixed messages.
    static let multiEMsg: UInt32 = 1

    /// Unpacks a CMsgMulti body into the raw inner messages. The body holds
    /// size_unzipped (1) and message_body (2). When size_unzipped is set,
    /// message_body is gzip-compressed (Steam's CMsgMulti uses GZipStream);
    /// a zlib stream is accepted too. Each inner entry is u32 little-endian
    /// length + message. Throws with the sizes and first bytes on failure so
    /// a phone log alone shows what was wrong.
    static func unpackMulti(_ body: Data) throws -> [Data] {
        let bodyPreview = hexPreview(body, max: 16)
        var reader = SteamProtoReader(body)
        var sizeUnzipped: UInt32 = 0
        var payload = Data()
        while let tag = try reader.readTag() {
            switch tag.field {
            case 1: sizeUnzipped = UInt32(truncatingIfNeeded: try reader.readVarint())
            case 2: payload = try reader.readBytes()
            default: try reader.skip(tag.wire)
            }
        }
        if sizeUnzipped > 0, !payload.isEmpty {
            payload = try inflateMulti(payload, expected: Int(sizeUnzipped))
        }
        guard !payload.isEmpty else {
            throw SteamPresenceError.protobuf(
                "multi payload empty (size_unzipped=\(sizeUnzipped), body=\(body.count) bytes, starts \(bodyPreview))"
            )
        }
        var messages: [Data] = []
        var offset = 0
        while offset < payload.count {
            guard offset + 4 <= payload.count else {
                throw SteamPresenceError.protobuf(
                    "multi missing inner size at offset \(offset) of \(payload.count)-byte payload; payload starts \(hexPreview(payload, max: 16))"
                )
            }
            let raw = payload.withUnsafeBytes {
                $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self)
            }
            let length = Int(UInt32(littleEndian: raw))
            offset += 4
            guard length > 0, offset + length <= payload.count else {
                throw SteamPresenceError.protobuf(
                    "multi inner length \(length) at offset \(offset - 4) does not fit \(payload.count)-byte payload; inner sizes=\(innerSizePreview(payload)); payload starts \(hexPreview(payload, max: 16))"
                )
            }
            messages.append(payload.subdata(in: offset..<(offset + length)))
            offset += length
        }
        guard !messages.isEmpty else {
            throw SteamPresenceError.protobuf(
                "multi has no inner messages (size_unzipped=\(sizeUnzipped), payload=\(payload.count) bytes)"
            )
        }
        return messages
    }

    /// First bytes of a body as hex, for unpack failure logs.
    static func hexPreview(_ data: Data, max: Int = 24) -> String {
        data.prefix(max).map { String(format: "%02X", $0) }.joined(separator: " ")
    }

    /// Candidate inner size fields (u32 little-endian) for failure logs.
    private static func innerSizePreview(_ payload: Data) -> String {
        var sizes: [String] = []
        var offset = 0
        while offset + 4 <= payload.count && sizes.count < 4 {
            let raw = payload.withUnsafeBytes {
                $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self)
            }
            let length = Int(UInt32(littleEndian: raw))
            sizes.append(String(length))
            if length > 0, offset + 4 + length <= payload.count {
                offset += 4 + length
            } else {
                offset += 4
            }
        }
        return "[" + sizes.joined(separator: ", ") + "]"
    }

    /// Inflates a CMsgMulti body: gzip first (what Steam sends), then zlib.
    private static func inflateMulti(_ data: Data, expected: Int) throws -> Data {
        let gzip = inflateStream(data, windowBits: 15 + 16)
        if let output = gzip.data, !output.isEmpty { return output }
        let zlib = inflateStream(data, windowBits: 15)
        if let output = zlib.data, !output.isEmpty { return output }
        throw SteamPresenceError.protobuf(
            "multi inflate failed (size_unzipped=\(expected), payload=\(data.count) bytes, starts \(hexPreview(data, max: 10)), gzip status=\(gzip.status), zlib status=\(zlib.status))"
        )
    }

    /// One streaming inflate (windowBits 15+16 = gzip, 15 = zlib).
    private static func inflateStream(_ data: Data, windowBits: Int32) -> (data: Data?, status: Int32) {
        guard !data.isEmpty else { return (nil, Z_DATA_ERROR) }
        var stream = z_stream()
        let initStatus = inflateInit2_(
            &stream,
            windowBits,
            ZLIB_VERSION,
            Int32(MemoryLayout<z_stream>.size)
        )
        guard initStatus == Z_OK else { return (nil, initStatus) }
        defer { inflateEnd(&stream) }
        var output = Data()
        var chunk = [UInt8](repeating: 0, count: 16 * 1024)
        var status: Int32 = Z_OK
        data.withUnsafeBytes { inBuf in
            guard let base = inBuf.baseAddress else { return }
            stream.next_in = UnsafeMutablePointer(mutating: base.assumingMemoryBound(to: Bytef.self))
            stream.avail_in = uInt(data.count)
            repeat {
                let produced = chunk.withUnsafeMutableBufferPointer { outBuf -> Int in
                    stream.next_out = outBuf.baseAddress
                    stream.avail_out = uInt(outBuf.count)
                    status = inflate(&stream, Z_NO_FLUSH)
                    return outBuf.count - Int(stream.avail_out)
                }
                if produced > 0 {
                    output.append(contentsOf: chunk[0..<produced])
                }
                if status == Z_STREAM_END { break }
                if status != Z_OK && status != Z_BUF_ERROR { break }
                if stream.avail_in == 0 && produced == 0 { break }
            } while true
        }
        return (status == Z_STREAM_END ? output : nil, status)
    }

    /// SteamID for pre-logon messages: universe Public, type Individual,
    /// instance Desktop, account 0. Some CM servers reject raw 0.
    static let preLogonSteamID: UInt64 = 76561197960265728

    static func encode(eMsg: SteamEMsg, header: SteamMessageHeader, body: Data) -> Data {
        let headerData = header.serialize()
        var data = Data(capacity: 8 + headerData.count + body.count)
        var masked = eMsg.masked.littleEndian
        data.append(Data(bytes: &masked, count: 4))
        var length = UInt32(headerData.count).littleEndian
        data.append(Data(bytes: &length, count: 4))
        data.append(headerData)
        data.append(body)
        return data
    }

    static func encodeClientMessage(
        eMsg: SteamEMsg,
        body: Data,
        steamID: UInt64 = preLogonSteamID,
        sessionID: Int32 = 0
    ) -> Data {
        var header = SteamMessageHeader()
        header.steamID = steamID
        header.sessionID = sessionID
        return encode(eMsg: eMsg, header: header, body: body)
    }

    /// Decode one binary frame from the CM WebSocket: protobuf (EMsg has the
    /// 0x80000000 flag) or the older header layout used by ClientLogOnResponse
    /// (legacy EMsg 751).
    static func decode(_ data: Data) throws -> SteamIncomingMessage {
        guard data.count >= 4 else { throw SteamPresenceError.protobuf("message too small") }
        let raw = data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 0, as: UInt32.self) }
        let rawEMsg = UInt32(littleEndian: raw)
        let isProtobuf = (rawEMsg & SteamEMsg.protoMask) != 0
        let value = rawEMsg & ~SteamEMsg.protoMask

        if isProtobuf {
            guard data.count >= 8 else { throw SteamPresenceError.protobuf("short header") }
            let lenRaw = data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 4, as: UInt32.self) }
            let headerLength = Int(UInt32(littleEndian: lenRaw))
            guard headerLength >= 0, data.count >= 8 + headerLength else {
                throw SteamPresenceError.protobuf("bad header length")
            }
            let headerData = data.subdata(in: 8..<(8 + headerLength))
            let header = try SteamMessageHeader.deserialize(from: headerData)
            let body = data.subdata(in: (8 + headerLength)..<data.count)
            return SteamIncomingMessage(rawEMsg: value, isProtobuf: true, header: header, body: body)
        }

        // Legacy layout: MsgHdr (20 bytes) or MsgHdrExtended (36 bytes).
        guard data.count >= 5 else { throw SteamPresenceError.protobuf("short legacy message") }
        let extendedSize = Int(data[data.startIndex + 4])
        let version: UInt16 = data.count >= 7
            ? data.withUnsafeBytes { UInt16(littleEndian: $0.loadUnaligned(fromByteOffset: 5, as: UInt16.self)) }
            : 0
        let isExtended = extendedSize == 36 && version == 2
        let headerSize = isExtended ? 36 : 20
        guard data.count >= headerSize else { throw SteamPresenceError.protobuf("short legacy header") }
        var header = SteamMessageHeader()
        if isExtended {
            header.jobIDTarget = data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: 7, as: UInt64.self)) }
            header.jobIDSource = data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: 15, as: UInt64.self)) }
            header.steamID = data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: 24, as: UInt64.self)) }
            let sessionRaw = data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 32, as: UInt32.self) }
            header.sessionID = Int32(bitPattern: UInt32(littleEndian: sessionRaw))
        } else {
            header.jobIDTarget = data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: 4, as: UInt64.self)) }
            header.jobIDSource = data.withUnsafeBytes { UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: 12, as: UInt64.self)) }
        }
        let body = data.subdata(in: headerSize..<data.count)
        return SteamIncomingMessage(rawEMsg: value, isProtobuf: false, header: header, body: body)
    }
}

// MARK: - IAuthenticationService messages (HTTPS login)

enum SteamAuthMessages {
    struct RSAResponse {
        let modulus: String
        let exponent: String
        let timestamp: UInt64
    }

    struct Confirmation {
        let type: UInt32
        let message: String
    }

    struct BeginResponse {
        let clientID: UInt64
        let requestID: Data
        let interval: Float
        let confirmations: [Confirmation]
        let steamID: UInt64
    }

    struct PollResponse {
        let newClientID: UInt64
        let refreshToken: String
        let accessToken: String
        let accountName: String
        let hadRemoteInteraction: Bool
    }

    static func rsaRequest(accountName: String) -> Data {
        var w = SteamProtoWriter()
        w.string(1, accountName)
        return w.data
    }

    static func rsaResponse(from data: Data) throws -> RSAResponse {
        var r = SteamProtoReader(data)
        var modulus = ""
        var exponent = ""
        var timestamp: UInt64 = 0
        while let tag = try r.readTag() {
            switch tag.field {
            case 1: modulus = try r.readString()
            case 2: exponent = try r.readString()
            case 3: timestamp = try r.readVarint()
            default: try r.skip(tag.wire)
            }
        }
        return RSAResponse(modulus: modulus, exponent: exponent, timestamp: timestamp)
    }

    static func beginRequest(
        accountName: String,
        encryptedPassword: String,
        timestamp: UInt64,
        deviceName: String,
        platformType: UInt32 = 1,
        persistence: UInt32 = 1
    ) -> Data {
        // Field numbers from steammessages_auth.steamclient.proto:
        // 1 device_friendly_name, 2 account_name, 3 encrypted_password,
        // 4 encryption_timestamp, 6 platform_type, 7 persistence,
        // 8 website_id, 9 device_details.
        var w = SteamProtoWriter()
        w.string(1, deviceName)
        w.string(2, accountName)
        w.string(3, encryptedPassword)
        w.uint64(4, timestamp)
        w.uint32(6, platformType)
        w.uint32(7, persistence)
        w.string(8, "Client")
        var device = SteamProtoWriter()
        device.string(1, deviceName)
        device.uint32(2, platformType)
        w.submessage(9, device.data)
        return w.data
    }

    static func beginResponse(from data: Data) throws -> BeginResponse {
        var r = SteamProtoReader(data)
        var clientID: UInt64 = 0
        var requestID = Data()
        var interval: Float = 5
        var confirmations: [Confirmation] = []
        var steamID: UInt64 = 0
        while let tag = try r.readTag() {
            switch tag.field {
            case 1: clientID = try r.readVarint()
            case 2: requestID = try r.readBytes()
            case 3:
                let bits = try r.readFixed32()
                interval = Float(bitPattern: bits)
            case 4:
                let sub = try r.readBytes()
                var sr = SteamProtoReader(sub)
                var type: UInt32 = 0
                var message = ""
                while let subTag = try sr.readTag() {
                    switch subTag.field {
                    case 1: type = UInt32(truncatingIfNeeded: try sr.readVarint())
                    case 2: message = try sr.readString()
                    default: try sr.skip(subTag.wire)
                    }
                }
                confirmations.append(Confirmation(type: type, message: message))
            case 5:
                if tag.wire == .fixed64 {
                    steamID = try r.readFixed64()
                } else {
                    steamID = try r.readVarint()
                }
            default: try r.skip(tag.wire)
            }
        }
        return BeginResponse(clientID: clientID, requestID: requestID, interval: interval, confirmations: confirmations, steamID: steamID)
    }

    static func guardCodeRequest(clientID: UInt64, steamID: UInt64, code: String, codeType: UInt32) -> Data {
        var w = SteamProtoWriter()
        w.uint64(1, clientID)
        w.fixed64(2, steamID)      // fixed64 steamid = 2 in the proto
        w.string(3, code)
        w.uint32(4, codeType)      // 1 none, 2 email code, 3 device code
        return w.data
    }

    static func pollRequest(clientID: UInt64, requestID: Data) -> Data {
        var w = SteamProtoWriter()
        w.uint64(1, clientID)
        w.bytes(2, requestID)
        return w.data
    }

    static func pollResponse(from data: Data) throws -> PollResponse {
        var r = SteamProtoReader(data)
        var newClientID: UInt64 = 0
        var refresh = ""
        var access = ""
        var account = ""
        var hadRemoteInteraction = false
        while let tag = try r.readTag() {
            switch tag.field {
            case 1: newClientID = try r.readVarint()
            case 3: refresh = try r.readString()
            case 4: access = try r.readString()
            case 5: hadRemoteInteraction = try r.readVarint() != 0
            case 6: account = try r.readString()
            default: try r.skip(tag.wire)
            }
        }
        return PollResponse(
            newClientID: newClientID,
            refreshToken: refresh,
            accessToken: access,
            accountName: account,
            hadRemoteInteraction: hadRemoteInteraction
        )
    }
}

// MARK: - Client messages (CM WebSocket)

enum SteamClientMessages {
    static let protocolVersion: UInt32 = 65580

    static func hello() -> Data {
        var w = SteamProtoWriter()
        w.uint32(1, protocolVersion)
        return w.data
    }

    struct LogonResponse {
        let eresult: Int32
        let heartbeatSeconds: Int32
        let cellID: UInt32
    }

    static func logon(accountName: String, accessToken: String, machineName: String) -> Data {
        var w = SteamProtoWriter()
        // Field numbers from steammessages_clientserver_login.proto.
        w.uint32(1, protocolVersion)
        // obfuscated_private_ip = 11 (CMsgIPAddress with fixed32 field 1).
        // The old app sends the LAN IPv4 XOR 0xBAADF00D; some CMs ignore a logon without it.
        var ip = SteamProtoWriter()
        ip.fixed32(1, SteamLocalNetwork.ipv4() ^ 0xBAADF00D)
        w.submessage(11, ip.data)
        w.uint32(5, 1771)             // client_package_version
        w.string(6, "english")        // client_language
        w.uint32(7, 0xFFFF_FF9A)      // client_os_type: -102, the value the old app sends
        w.bool(8, true)               // should_remember_password
        w.string(50, accountName)     // account_name
        w.string(96, machineName)     // machine_name
        w.bool(102, true)             // supports_rate_limit_response
        w.string(108, accessToken)    // access_token: the refresh token works for CM logon
        return w.data
    }

    static func logonResponse(from data: Data) throws -> LogonResponse {
        var r = SteamProtoReader(data)
        var eresult: Int32 = 0
        var heartbeat: Int32 = 30
        var cell: UInt32 = 0
        while let tag = try r.readTag() {
            switch tag.field {
            case 1: eresult = Int32(truncatingIfNeeded: try r.readVarint())
            case 3: heartbeat = Int32(truncatingIfNeeded: try r.readVarint())
            case 7: cell = UInt32(truncatingIfNeeded: try r.readVarint())
            default: try r.skip(tag.wire)
            }
        }
        return LogonResponse(eresult: eresult, heartbeatSeconds: heartbeat > 0 ? heartbeat : 30, cellID: cell)
    }

    /// CMsgClientGamesPlayed (EMsg 742): tells Steam which game the account is
    /// playing. An empty body clears the playing status.
    ///   CMsgClientGamesPlayed { repeated GamePlayed games_played = 1; }
    ///   GamePlayed { fixed64 game_id = 2; string game_extra_info = 6; }
    /// game_id uses the layout the old app uses for app 11020. The game name
    /// goes in the extra info field; Steam shows the store name for the app.
    static func gamesPlayed(appID: UInt64?, gameName: String) -> Data {
        var body = SteamProtoWriter()
        if let appID, appID != 0 {
            var game = SteamProtoWriter()
            game.fixed64(2, appID)
            game.string(6, gameName)
            body.submessage(1, game.data)
        }
        return body.data
    }
}

/// Local IPv4 address in host byte order (a<<24 | b<<16 | c<<8 | d), Wi-Fi
/// first. Used only for the logon obfuscation field.
enum SteamLocalNetwork {
    static func ipv4() -> UInt32 {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0, let first = list else { return 0 }
        defer { freeifaddrs(list) }
        var best: (ip: UInt32, rank: Int)?
        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let ifa = cursor {
            cursor = ifa.pointee.ifa_next
            guard let address = ifa.pointee.ifa_addr,
                  address.pointee.sa_family == sa_family_t(AF_INET) else { continue }
            let name = String(cString: ifa.pointee.ifa_name)
            if name.hasPrefix("lo") { continue }
            let raw = address.withMemoryRebound(to: sockaddr_in.self, capacity: 1) {
                $0.pointee.sin_addr.s_addr
            }
            let ip = UInt32(bigEndian: raw)
            if ip >> 16 == 0xA9FE { continue }
            let rank: Int
            if name == "en0" {
                rank = 0
            } else if name.hasPrefix("en") {
                rank = 1
            } else if name.hasPrefix("pdp_ip") || name.hasPrefix("utun") || name.hasPrefix("ipsec") {
                rank = 3
            } else {
                rank = 2
            }
            if best == nil || rank < best!.rank { best = (ip, rank) }
        }
        return best?.ip ?? 0
    }
}
