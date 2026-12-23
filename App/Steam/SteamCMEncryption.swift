import CommonCrypto
import Foundation
import Security

// Steam CM channel encryption (protocol facts only; the wire format follows
// SteamKit's documented handshake and netfilter cipher).
//
//   1. Server sends ChannelEncryptRequest (EMsg 1303, legacy header) with a
//      16 byte nonce.
//   2. Client makes a random 32 byte AES session key, RSA-OAEP-SHA1 encrypts
//      key || nonce with Valve's public universe key and answers
//      ChannelEncryptResponse (EMsg 1304): protocol 1, key size 128, the
//      128 byte blob, CRC32 of the blob, zero.
//   3. Server answers ChannelEncryptResult (EMsg 1305). After OK every frame
//      is AES-256-CBC with the IV carried in AES-ECB form and bound to an
//      HMAC-SHA1 of the plaintext.

/// Encrypts and decrypts frames after the channel handshake.
protocol SteamCMChannelCipher: AnyObject {
    func encrypt(_ plaintext: Data) -> Data?
    func decrypt(_ ciphertext: Data) -> Data?
}

/// Test cipher: passes frames through unchanged.
final class SteamCMIdentityCipher: SteamCMChannelCipher {
    func encrypt(_ plaintext: Data) -> Data? { plaintext }
    func decrypt(_ ciphertext: Data) -> Data? { ciphertext }
}

/// Steam's AES-256 netfilter cipher.
///
/// Encrypt: `IV = HMAC-SHA1(key[0..16], 000000 || plaintext)[0..13] + 000000`,
/// output `AES-ECB(IV) || AES-CBC(plaintext, IV, key)` with PKCS7 padding.
/// Decrypt reverses that: AES-ECB decrypt the first block to get the IV, then
/// AES-CBC decrypt the rest and strip the padding.
final class SteamCMSessionCipher: SteamCMChannelCipher {
    private let key: [UInt8]
    private let hmacKey: [UInt8]

    init(key: [UInt8]) {
        self.key = Array(key.prefix(32))
        self.hmacKey = Array(self.key.prefix(16))
    }

    func encrypt(_ plaintext: Data) -> Data? {
        guard key.count == 32 else { return nil }
        var hmacInput = Data([0, 0, 0])
        hmacInput.append(plaintext)
        guard let hmac = Self.hmacSHA1(key: hmacKey, data: hmacInput), hmac.count >= 13 else {
            return nil
        }
        var iv = Array(hmac.prefix(13))
        iv.append(contentsOf: [0, 0, 0])
        guard let encryptedIV = Self.aesECB(Data(iv), key: key, encrypt: true),
              let body = Self.aesCBC(plaintext, key: key, iv: Data(iv), encrypt: true) else {
            return nil
        }
        var output = encryptedIV
        output.append(body)
        return output
    }

    func decrypt(_ ciphertext: Data) -> Data? {
        guard key.count == 32, ciphertext.count > 16, ciphertext.count % 16 == 0 else { return nil }
        let ivBlock = ciphertext.prefix(16)
        guard let iv = Self.aesECB(Data(ivBlock), key: key, encrypt: false) else { return nil }
        return Self.aesCBC(Data(ciphertext.dropFirst(16)), key: key, iv: iv, encrypt: false)
    }

    // MARK: Crypto helpers

    private static func aesECB(_ data: Data, key: [UInt8], encrypt: Bool) -> Data? {
        var output = Data(count: data.count + kCCBlockSizeAES128)
        var moved = 0
        let status = output.withUnsafeMutableBytes { outBuf -> CCCryptorStatus in
            data.withUnsafeBytes { inBuf in
                CCCrypt(
                    CCOperation(encrypt ? kCCEncrypt : kCCDecrypt),
                    CCAlgorithm(kCCAlgorithmAES),
                    CCOptions(kCCOptionECBMode),
                    key, key.count,
                    nil,
                    inBuf.baseAddress, data.count,
                    outBuf.baseAddress, outBuf.count,
                    &moved
                )
            }
        }
        guard status == kCCSuccess else { return nil }
        output.removeSubrange(moved..<output.count)
        return output
    }

    private static func aesCBC(_ data: Data, key: [UInt8], iv: Data, encrypt: Bool) -> Data? {
        var output = Data(count: data.count + kCCBlockSizeAES128)
        var moved = 0
        let status = output.withUnsafeMutableBytes { outBuf -> CCCryptorStatus in
            data.withUnsafeBytes { inBuf in
                iv.withUnsafeBytes { ivBuf in
                    CCCrypt(
                        CCOperation(encrypt ? kCCEncrypt : kCCDecrypt),
                        CCAlgorithm(kCCAlgorithmAES),
                        CCOptions(kCCOptionPKCS7Padding),
                        key, key.count,
                        ivBuf.baseAddress,
                        inBuf.baseAddress, data.count,
                        outBuf.baseAddress, outBuf.count,
                        &moved
                    )
                }
            }
        }
        guard status == kCCSuccess else { return nil }
        output.removeSubrange(moved..<output.count)
        return output
    }

    private static func hmacSHA1(key: [UInt8], data: Data) -> Data? {
        var digest = Data(count: Int(CC_SHA1_DIGEST_LENGTH))
        digest.withUnsafeMutableBytes { macBuf in
            data.withUnsafeBytes { dataBuf in
                CCHmac(
                    CCHmacAlgorithm(kCCHmacAlgSHA1),
                    key, key.count,
                    dataBuf.baseAddress, data.count,
                    macBuf.baseAddress
                )
            }
        }
        return digest
    }
}

// MARK: - Handshake

enum SteamCMHandshake {
    static let requestEMsg: UInt32 = 1303
    static let responseEMsg: UInt32 = 1304
    static let resultEMsg: UInt32 = 1305
    static let protocolVersion: UInt32 = 1
    static let publicUniverse: UInt32 = 1
    static let sessionKeySize = 32
    static let encryptedKeySize = 128

    /// Valve's Steam public universe RSA key (SubjectPublicKeyInfo DER). This
    /// is a public key served by Steam's client, not a secret.
    static let publicKeyDER: [UInt8] = [
        0x30, 0x81, 0x9D, 0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01,
        0x05, 0x00, 0x03, 0x81, 0x8B, 0x00, 0x30, 0x81, 0x87, 0x02, 0x81, 0x81, 0x00, 0xDF, 0xEC, 0x1A,
        0xD6, 0x2C, 0x10, 0x66, 0x2C, 0x17, 0x35, 0x3A, 0x14, 0xB0, 0x7C, 0x59, 0x11, 0x7F, 0x9D, 0xD3,
        0xD8, 0x2B, 0x7A, 0xE3, 0xE0, 0x15, 0xCD, 0x19, 0x1E, 0x46, 0xE8, 0x7B, 0x87, 0x74, 0xA2, 0x18,
        0x46, 0x31, 0xA9, 0x03, 0x14, 0x79, 0x82, 0x8E, 0xE9, 0x45, 0xA2, 0x49, 0x12, 0xA9, 0x23, 0x68,
        0x73, 0x89, 0xCF, 0x69, 0xA1, 0xB1, 0x61, 0x46, 0xBD, 0xC1, 0xBE, 0xBF, 0xD6, 0x01, 0x1B, 0xD8,
        0x81, 0xD4, 0xDC, 0x90, 0xFB, 0xFE, 0x4F, 0x52, 0x73, 0x66, 0xCB, 0x95, 0x70, 0xD7, 0xC5, 0x8E,
        0xBA, 0x1C, 0x7A, 0x33, 0x75, 0xA1, 0x62, 0x34, 0x46, 0xBB, 0x60, 0xB7, 0x80, 0x68, 0xFA, 0x13,
        0xA7, 0x7A, 0x8A, 0x37, 0x4B, 0x9E, 0xC6, 0xF4, 0x5D, 0x5F, 0x3A, 0x99, 0xF9, 0x9E, 0xC4, 0x3A,
        0xE9, 0x63, 0xA2, 0xBB, 0x88, 0x19, 0x28, 0xE0, 0xE7, 0x14, 0xC0, 0x42, 0x89, 0x02, 0x01, 0x11
    ]

    /// Some phone logs show the handshake with the bare message ids 1 and 3
    /// (the frames are Multi batches, but a bare legacy request would use
    /// those ids). Returns the message relabelled as 1303/1305 when the body
    /// looks like a handshake payload.
    static func coerceHandshakeEMsg(_ message: SteamIncomingMessage) -> SteamIncomingMessage? {
        switch message.rawEMsg {
        case 1 where message.body.count >= 24:
            let version = message.body.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 0, as: UInt32.self) }.littleEndian
            let universe = message.body.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 4, as: UInt32.self) }.littleEndian
            guard version == 1, universe >= 1, universe <= 3 else { return nil }
            return SteamIncomingMessage(rawEMsg: requestEMsg, isProtobuf: message.isProtobuf, header: message.header, body: message.body)
        case 3 where message.body.count >= 4:
            return SteamIncomingMessage(rawEMsg: resultEMsg, isProtobuf: message.isProtobuf, header: message.header, body: message.body)
        default:
            return nil
        }
    }

    /// Nonce at the end of a ChannelEncryptRequest body:
    /// u32 protocol, u32 universe, 16 byte nonce.
    static func nonce(fromRequestBody body: Data) -> Data? {
        guard body.count >= 24 else { return nil }
        return body.subdata(in: 8..<24)
    }

    static func universe(fromRequestBody body: Data) -> UInt32? {
        guard body.count >= 8 else { return nil }
        return body.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 4, as: UInt32.self) }.littleEndian
    }

    /// Full ChannelEncryptResponse frame (legacy 20 byte MsgHdr + body) and
    /// the session key that the frame carries.
    static func responseFrame(nonce: Data) -> (frame: Data, sessionKey: Data)? {
        guard nonce.count == 16 else { return nil }
        var sessionKey = Data(count: sessionKeySize)
        let randomStatus = sessionKey.withUnsafeMutableBytes {
            SecRandomCopyBytes(kSecRandomDefault, sessionKeySize, $0.baseAddress!)
        }
        guard randomStatus == errSecSuccess else { return nil }
        var blob = sessionKey
        blob.append(nonce)
        guard let encrypted = rsaEncrypt(blob) else { return nil }
        let crc = Self.crc32(encrypted)

        var body = Data()
        body.append(littleEndian: protocolVersion)
        body.append(littleEndian: UInt32(encrypted.count))
        body.append(encrypted)
        body.append(littleEndian: crc)
        body.append(littleEndian: UInt32(0))

        var frame = Data()
        frame.append(littleEndian: responseEMsg)
        frame.append(littleEndian: UInt64.max)
        frame.append(littleEndian: UInt64.max)
        frame.append(body)
        return (frame, sessionKey)
    }

    private static func rsaEncrypt(_ data: Data) -> Data? {
        // The Security key data is PKCS#1 RSAPublicKey DER; skip the 22 byte
        // SubjectPublicKeyInfo wrapper of the embedded key.
        let pkcs1 = Data(publicKeyDER.dropFirst(22))
        let attributes: [CFString: Any] = [
            kSecAttrKeyType: kSecAttrKeyTypeRSA,
            kSecAttrKeyClass: kSecAttrKeyClassPublic
        ]
        guard let key = SecKeyCreateWithData(pkcs1 as CFData, attributes as CFDictionary, nil) else {
            return nil
        }
        return SecKeyCreateEncryptedData(key, .rsaEncryptionOAEPSHA1, data as CFData, nil) as Data?
    }

    /// CRC32 (IEEE, as Steam's key CRC).
    static func crc32(_ data: Data) -> UInt32 {
        var crc: UInt32 = 0xFFFF_FFFF
        for byte in data {
            crc ^= UInt32(byte)
            for _ in 0..<8 {
                crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xEDB8_8320 : crc >> 1
            }
        }
        return crc ^ 0xFFFF_FFFF
    }
}

private extension Data {
    mutating func append(littleEndian value: UInt32) {
        var v = value.littleEndian
        Swift.withUnsafeBytes(of: &v) { append(contentsOf: $0) }
    }

    mutating func append(littleEndian value: UInt64) {
        var v = value.littleEndian
        Swift.withUnsafeBytes(of: &v) { append(contentsOf: $0) }
    }
}