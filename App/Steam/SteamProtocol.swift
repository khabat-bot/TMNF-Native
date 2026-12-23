import Darwin
import Foundation

// Wire format, message ids and protobuf builders for the small part of the
// Steam client protocol that Steam presence needs.
//
// The flow and the field numbers follow the working SwiftSteam code used in
// the old TMNF-iOS app (Madeira SwiftSteam by Jfishin and 125hz,
// github.com/willfaust/Madeira; connection recovery adapted there from
// kuscholar/iDeck) and the presence message layout of rstreefland's
// tmnf-wasm. This file is a new, smaller implementation for this port.

enum SteamPresenceError: Error, Equatable {
    case invalidCredentials
    case rateLimited
    case accountDisabled
    case guardCodeRejected
    case authSessionExpired
    case authenticationFailed(String)
    case rsaKeyFailed
    case protobuf(String)
    case noServers
    case connectionFailed(String)
    case connectionTimeout
    case disconnected
    case logonDenied(UInt32)
    case noServerAnswered(Int)
    case cancelled

    /// Short text for the status line. Never contains credentials.
    var message: String {
        switch self {
        case .invalidCredentials: return "wrong account name or password"
        case .rateLimited: return "too many attempts, try again later"
        case .accountDisabled: return "this Steam account is disabled"
        case .guardCodeRejected: return "Steam did not accept the code. Check the code and try again."
        case .authSessionExpired: return "the sign-in request expired. Try again."
        case .authenticationFailed(let reason): return reason
        case .rsaKeyFailed: return "could not read Steam's RSA key"
        case .protobuf: return "bad message from Steam"
        case .noServers: return "no Steam connection servers available"
        case .connectionFailed(let reason): return "connection failed (\(reason))"
        case .connectionTimeout: return "Steam did not answer in time. Try again."
        case .disconnected: return "disconnected from Steam"
        case .logonDenied(let code): return "Steam refused the logon (code \(code))"
        case .noServerAnswered(let count):
            return "could not reach a Steam connection server (tried \(count)). Check your network and try again."
        case .cancelled: return "cancelled"
        }
    }

    /// Short reason for logs. Never contains credentials.
    var logReason: String {
        switch self {
        case .invalidCredentials: return "credentials"
        case .rateLimited: return "rate-limited"
        case .accountDisabled: return "disabled"
        case .guardCodeRejected: return "guard-code"
        case .authSessionExpired: return "expired"
        case .authenticationFailed: return "refused"
        case .rsaKeyFailed: return "rsa"
        case .protobuf: return "protobuf"
        case .noServers: return "no-servers"
        case .connectionFailed: return "connect"
        case .connectionTimeout: return "timeout"
        case .disconnected: return "disconnected"
        case .logonDenied(let code): return "logon-\(code)"
        case .noServerAnswered: return "no-answer"
        case .cancelled: return "cancelled"
        }
    }
}

enum SteamHex {
    static func decode(_ string: String) -> Data? {
        let hex = string.lowercased()
        guard hex.count % 2 == 0 else { return nil }
        var data = Data(capacity: hex.count / 2)
        var index = hex.startIndex
        while index < hex.endIndex {
            let next = hex.index(index, offsetBy: 2)
            guard let byte = UInt8(hex[index..<next], radix: 16) else { return nil }
            data.append(byte)
            index = next
        }
        return data
    }
}

enum SteamWireType: UInt8 {
    case varint = 0
    case fixed64 = 1
    case lengthDelimited = 2
    case fixed32 = 5
}

struct SteamProtoWriter {
    private(set) var data = Data()

    mutating func writeVarint(_ value: UInt64) {
        var v = value
        while v > 0x7F {
            data.append(UInt8(v & 0x7F) | 0x80)
            v >>= 7
        }
        data.append(UInt8(v))
    }

    private mutating func writeTag(_ field: UInt32, _ wire: SteamWireType) {
        writeVarint(UInt64(field << 3) | UInt64(wire.rawValue))
    }

    mutating func string(_ field: UInt32, _ value: String) {
        guard !value.isEmpty else { return }
        let bytes = Data(value.utf8)
        writeTag(field, .lengthDelimited)
        writeVarint(UInt64(bytes.count))
        data.append(bytes)
    }

    mutating func bytes(_ field: UInt32, _ value: Data) {
        guard !value.isEmpty else { return }
        writeTag(field, .lengthDelimited)
        writeVarint(UInt64(value.count))
        data.append(value)
    }

    mutating func submessage(_ field: UInt32, _ value: Data) {
        guard !value.isEmpty else { return }
        bytes(field, value)
    }

    mutating func uint32(_ field: UInt32, _ value: UInt32) {
        guard value != 0 else { return }
        writeTag(field, .varint)
        writeVarint(UInt64(value))
    }

    mutating func uint64(_ field: UInt32, _ value: UInt64) {
        guard value != 0 else { return }
        writeTag(field, .varint)
        writeVarint(value)
    }

    mutating func int32Always(_ field: UInt32, _ value: Int32) {
        writeTag(field, .varint)
        writeVarint(UInt64(bitPattern: Int64(value)))
    }

    mutating func bool(_ field: UInt32, _ value: Bool) {
        guard value else { return }
        writeTag(field, .varint)
        writeVarint(1)
    }

    mutating func fixed32(_ field: UInt32, _ value: UInt32) {
        guard value != 0 else { return }
        writeTag(field, .fixed32)
        var v = value.littleEndian
        data.append(Data(bytes: &v, count: 4))
    }

    mutating func fixed64(_ field: UInt32, _ value: UInt64) {
        guard value != 0 else { return }
        writeTag(field, .fixed64)
        var v = value.littleEndian
        data.append(Data(bytes: &v, count: 8))
    }

    mutating func fixed64Always(_ field: UInt32, _ value: UInt64) {
        writeTag(field, .fixed64)
        var v = value.littleEndian
        data.append(Data(bytes: &v, count: 8))
    }
}

struct SteamProtoReader {
    let data: Data
    private(set) var offset = 0

    init(_ data: Data) {
        self.data = data
    }

    var isAtEnd: Bool { offset >= data.count }

    mutating func readVarint() throws -> UInt64 {
        var result: UInt64 = 0
        var shift: UInt64 = 0
        while offset < data.count {
            let byte = data[offset]
            offset += 1
            guard shift < 64 else { throw SteamPresenceError.protobuf("varint too long") }
            result |= UInt64(byte & 0x7F) << shift
            if byte & 0x80 == 0 { return result }
            shift += 7
        }
        throw SteamPresenceError.protobuf("varint past end")
    }

    mutating func readTag() throws -> (field: UInt32, wire: SteamWireType)? {
        guard !isAtEnd else { return nil }
        let tag = try readVarint()
        guard let wire = SteamWireType(rawValue: UInt8(tag & 0x7)) else {
            throw SteamPresenceError.protobuf("unknown wire type")
        }
        guard let field = UInt32(exactly: tag >> 3) else {
            throw SteamPresenceError.protobuf("field number out of range")
        }
        return (field, wire)
    }

    private mutating func readLength() throws -> Int {
        let length = try readVarint()
        guard length <= UInt64(data.count - offset) else {
            throw SteamPresenceError.protobuf("length past end")
        }
        return Int(length)
    }

    mutating func readBytes() throws -> Data {
        let length = try readLength()
        let bytes = data[offset..<offset + length]
        offset += length
        return Data(bytes)
    }

    mutating func readString() throws -> String {
        let bytes = try readBytes()
        guard let text = String(data: bytes, encoding: .utf8) else {
            throw SteamPresenceError.protobuf("bad UTF-8")
        }
        return text
    }

    mutating func readFixed32() throws -> UInt32 {
        guard offset + 4 <= data.count else { throw SteamPresenceError.protobuf("fixed32 past end") }
        let value = data[offset..<offset + 4].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }
        offset += 4
        return UInt32(littleEndian: value)
    }

    mutating func readFixed64() throws -> UInt64 {
        guard offset + 8 <= data.count else { throw SteamPresenceError.protobuf("fixed64 past end") }
        let value = data[offset..<offset + 8].withUnsafeBytes { $0.loadUnaligned(as: UInt64.self) }
        offset += 8
        return UInt64(littleEndian: value)
    }

    mutating func skip(_ wire: SteamWireType) throws {
        switch wire {
        case .varint:
            _ = try readVarint()
        case .fixed64:
            guard offset + 8 <= data.count else { throw SteamPresenceError.protobuf("skip past end") }
            offset += 8
        case .lengthDelimited:
            offset += try readLength()
        case .fixed32:
            guard offset + 4 <= data.count else { throw SteamPresenceError.protobuf("skip past end") }
            offset += 4
        }
    }
}
