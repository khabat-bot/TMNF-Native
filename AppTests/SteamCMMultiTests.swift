import Darwin
import XCTest
@testable import TMNFNative

// Tests for unpacking CMsgMulti frames from a Steam CM, including the big
// gzip-compressed frame a real CM sends (about 693 bytes, several inner
// messages). No test opens a socket or talks to Steam.

private let cmMultiDirectoryJSON = Data(
    "{\"response\":{\"serverlist\":[{\"endpoint\":\"cm.example:443\"}]}}".utf8
)

private final class MultiStubHTTPTransport: SteamHTTPTransport, @unchecked Sendable {
    var handler: ((SteamHTTPRequest) async throws -> SteamHTTPResponse)?

    func send(_ request: SteamHTTPRequest) async throws -> SteamHTTPResponse {
        guard let handler else {
            throw SteamPresenceError.connectionFailed("stub has no handler")
        }
        return try await handler(request)
    }
}

private final class MultiFakeSocket: SteamSocket, @unchecked Sendable {
    private let lock = NSLock()
    private var handler: ((Result<Data, Error>) -> Void)?
    private let response: () -> Data

    init(response: @escaping () -> Data) {
        self.response = response
    }

    func connect(url: URL, protocols: [String]) async throws {}

    func send(_ data: Data) async throws {
        lock.lock()
        let message = try? SteamMessageCodec.decode(data)
        lock.unlock()
        if message?.rawEMsg == SteamEMsg.clientLogon.rawValue {
            deliver(.success(response()))
        }
    }

    func receive(_ handler: @escaping (Result<Data, Error>) -> Void) {
        lock.lock()
        self.handler = handler
        lock.unlock()
    }

    func close() {}

    private func deliver(_ result: Result<Data, Error>) {
        lock.lock()
        let handler = self.handler
        lock.unlock()
        handler?(result)
    }
}

private final class MultiSocketFactory: SteamSocketFactory {
    let socket: MultiFakeSocket
    init(socket: MultiFakeSocket) { self.socket = socket }
    func open() -> SteamSocket { socket }
}

private func cmLegacyLogonResponseFrame(eresult: UInt32 = 1) -> Data {
    var frame = Data()
    frame.append(contentsOf: [0xEF, 0x02, 0x00, 0x00])    // EMsg 751
    frame.append(contentsOf: Array(repeating: 0xFF, count: 16))
    var value = eresult.littleEndian
    withUnsafeBytes(of: &value) { frame.append(contentsOf: $0) }
    return frame
}

private func cmLogonResponseFrame(
    steamID: UInt64 = 76561199999999999,
    sessionID: Int32 = 7,
    eresult: Int32 = 1,
    heartbeat: UInt32 = 30
) -> Data {
    var header = SteamMessageHeader()
    header.steamID = steamID
    header.sessionID = sessionID
    var body = SteamProtoWriter()
    body.uint32(1, UInt32(max(0, eresult)))
    body.uint32(3, heartbeat)
    return SteamMessageCodec.encode(eMsg: .clientLogonResponse, header: header, body: body.data)
}

private func cmProtobufInnerFrame(emsg: UInt32, body: Data) -> Data {
    var header = SteamMessageHeader()
    header.steamID = SteamMessageCodec.preLogonSteamID
    header.sessionID = 0
    let headerData = header.serialize()
    var frame = Data()
    var value = (emsg | SteamEMsg.protoMask).littleEndian
    withUnsafeBytes(of: &value) { frame.append(contentsOf: $0) }
    var headerLength = UInt32(headerData.count).littleEndian
    withUnsafeBytes(of: &headerLength) { frame.append(contentsOf: $0) }
    frame.append(headerData)
    frame.append(body)
    return frame
}

private func cmPseudoRandomBytes(_ count: Int, seed: UInt32) -> Data {
    var x = seed
    var data = Data(capacity: count)
    for _ in 0..<count {
        x = x &* 1103515245 &+ 12345
        data.append(UInt8((x >> 16) & 0xFF))
    }
    return data
}

private func cmVarintBytes(_ value: UInt32) -> [UInt8] {
    var size = value
    var out: [UInt8] = []
    repeat {
        var byte = UInt8(size & 0x7F)
        size >>= 7
        if size != 0 { byte |= 0x80 }
        out.append(byte)
    } while size != 0
    return out
}

private func cmMultiFrameFromBody(_ body: Data) -> Data {
    var frame = Data()
    frame.append(contentsOf: [0x01, 0x00, 0x00, 0x80])    // EMsg 1 (protobuf)
    frame.append(contentsOf: [36, 0, 0, 0])                // header length
    frame.append(contentsOf: Array(repeating: 0, count: 36))
    frame.append(body)
    return frame
}

private func cmGzipCompress(_ input: Data) -> Data {
    var stream = z_stream()
    let initStatus = deflateInit2_(
        &stream,
        Z_DEFAULT_COMPRESSION,
        Z_DEFLATED,
        15 + 16,                    // gzip wrapper
        8,
        Z_DEFAULT_STRATEGY,
        ZLIB_VERSION,
        Int32(MemoryLayout<z_stream>.size)
    )
    guard initStatus == Z_OK else { return Data() }
    defer { deflateEnd(&stream) }
    var output = Data()
    var chunk = [UInt8](repeating: 0, count: 4096)
    input.withUnsafeBytes { inBuf in
        guard let base = inBuf.baseAddress else { return }
        stream.next_in = UnsafeMutablePointer(mutating: base.assumingMemoryBound(to: Bytef.self))
        stream.avail_in = uInt(input.count)
        var status: Int32 = Z_OK
        repeat {
            let produced = chunk.withUnsafeMutableBufferPointer { outBuf -> Int in
                stream.next_out = outBuf.baseAddress
                stream.avail_out = uInt(outBuf.count)
                status = deflate(&stream, Z_FINISH)
                return outBuf.count - Int(stream.avail_out)
            }
            if produced > 0 { output.append(contentsOf: chunk[0..<produced]) }
        } while status == Z_OK
    }
    return output
}

/// Multi frame whose field 2 is gzip-compressed (what Steam sends for big batches).
private func cmGzipMultiFrame(inner: [Data]) -> Data {
    var payload = Data()
    for message in inner {
        var length = UInt32(message.count).littleEndian
        withUnsafeBytes(of: &length) { payload.append(contentsOf: $0) }
        payload.append(message)
    }
    let compressed = cmGzipCompress(payload)
    var body = Data([0x08]) // field 1: size_unzipped
    body.append(contentsOf: cmVarintBytes(UInt32(payload.count)))
    body.append(contentsOf: [0x12]) // field 2: message_body (gzip)
    body.append(contentsOf: cmVarintBytes(UInt32(compressed.count)))
    body.append(compressed)
    return cmMultiFrameFromBody(body)
}

private func cmBigMultiInnerMessages() -> [Data] {
    [
        cmProtobufInnerFrame(emsg: 5501, body: cmPseudoRandomBytes(437, seed: 0x12345678)),
        cmLegacyLogonResponseFrame(eresult: 1),
        cmProtobufInnerFrame(emsg: 146, body: cmPseudoRandomBytes(60, seed: 99)),
        cmProtobufInnerFrame(emsg: 5553, body: cmPseudoRandomBytes(20, seed: 77)),
        cmProtobufInnerFrame(emsg: 5430, body: cmPseudoRandomBytes(20, seed: 55))
    ]
}

private func cmFailureDetail(_ error: Error) -> String {
    if let presence = error as? SteamPresenceError, case .protobuf(let detail) = presence {
        return detail
    }
    return "\(error)"
}

final class SteamCMMultiTests: XCTestCase {

    // MARK: - Unpacking

    func testBigGzipMultiFrameUnpacksIntoInnerMessages() throws {
        let inner = cmBigMultiInnerMessages()
        let frame = cmGzipMultiFrame(inner: inner)
        // About the size of the real 693-byte Multi frame from a CM.
        XCTAssertGreaterThanOrEqual(frame.count, 684, "frame was \(frame.count) bytes")
        XCTAssertLessThanOrEqual(frame.count, 702, "frame was \(frame.count) bytes")
        let message = try SteamMessageCodec.decode(frame)
        XCTAssertEqual(message.rawEMsg, 1)
        let parts = try SteamMessageCodec.unpackMulti(message.body)
        XCTAssertEqual(parts, inner)
        XCTAssertEqual(parts.count, 5)
        XCTAssertEqual(try SteamMessageCodec.decode(parts[0]).rawEMsg, 5501)
        XCTAssertEqual(try SteamMessageCodec.decode(parts[4]).rawEMsg, 5430)
    }

    func testCorruptGzipMultiReportsBodyAndSizes() throws {
        var body = Data([0x08, 0xE8, 0x03]) // size_unzipped = 488
        body.append(contentsOf: [0x12, 0x10])
        body.append(contentsOf: Array(repeating: 0x55, count: 16))
        XCTAssertThrowsError(try SteamMessageCodec.unpackMulti(body)) { error in
            let message = cmFailureDetail(error)
            XCTAssertTrue(message.contains("multi inflate failed"), message)
            XCTAssertTrue(message.contains("size_unzipped=488"), message)
            XCTAssertTrue(message.contains("starts 55 55"), message)
            XCTAssertTrue(message.contains("gzip status="), message)
        }
    }

    func testBadInnerLengthReportsSizeFields() throws {
        let payload = Data([0xFF, 0xFF, 0x00, 0x00]) + Data(repeating: 0xAA, count: 8)
        let body = Data([0x12]) + Data(cmVarintBytes(UInt32(payload.count))) + payload
        let message = try SteamMessageCodec.decode(cmMultiFrameFromBody(body))
        XCTAssertThrowsError(try SteamMessageCodec.unpackMulti(message.body)) { error in
            let text = cmFailureDetail(error)
            XCTAssertTrue(text.contains("multi inner length"), text)
            XCTAssertTrue(text.contains("inner sizes=[65535"), text)
        }
    }

    // MARK: - Client logging and logon

    @MainActor
    func testCMBigGzipMultiLogsInnerEMsgIdsAndSizesAndLogsOn() async throws {
        var logs: [String] = []
        let inner = cmBigMultiInnerMessages()
        let frame = cmGzipMultiFrame(inner: inner)
        let socket = MultiFakeSocket(response: { frame })
        let stub = MultiStubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: cmMultiDirectoryJSON)
        }
        let client = SteamCMClient(
            http: stub,
            sockets: MultiSocketFactory(socket: socket),
            deviceName: "TestDevice",
            logonTimeoutSeconds: 1,
            log: { logs.append($0) }
        )

        try await client.connectAndLogon(token: "refresh-token-test", accountName: "kawarshrek")

        XCTAssertEqual(client.steamID, 76561199999999999)
        XCTAssertTrue(logs.contains("CM: logged on as kawarshrek"), "logs: \(logs)")
        XCTAssertTrue(logs.contains { $0.contains("multi unpacked 5 inner message(s)") }, "logs: \(logs)")
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 5501 (\(inner[0].count) bytes)") }, "logs: \(logs)")
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 751 (\(inner[1].count) bytes)") }, "logs: \(logs)")
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 5430 (\(inner[4].count) bytes)") }, "logs: \(logs)")
        XCTAssertFalse(logs.joined(separator: "\n").contains("refresh-token-test"))
    }

    @MainActor
    func testCMUnpacksProtobufLogonResponseFromGzipMulti() async throws {
        var logs: [String] = []
        let inner = [cmLogonResponseFrame()]
        let frame = cmGzipMultiFrame(inner: inner)
        let socket = MultiFakeSocket(response: { frame })
        let stub = MultiStubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: cmMultiDirectoryJSON)
        }
        let client = SteamCMClient(
            http: stub,
            sockets: MultiSocketFactory(socket: socket),
            deviceName: "TestDevice",
            logonTimeoutSeconds: 1,
            log: { logs.append($0) }
        )

        try await client.connectAndLogon(token: "t", accountName: "test_user")

        XCTAssertEqual(client.steamID, 76561199999999999)
        XCTAssertTrue(logs.contains { $0.hasPrefix("CM: frame EMsg=1 -> inner 5515") }, "logs: \(logs)")
    }

    @MainActor
    func testCMFailedMultiUnpackLogsReasonAndBodyBytes() async throws {
        var logs: [String] = []
        var corruptBody = Data([0x08, 0xE8, 0x03, 0x12, 0x10]) // size_unzipped = 488
        corruptBody.append(contentsOf: Array(repeating: 0x55, count: 16))
        let frame = cmMultiFrameFromBody(corruptBody)
        let socket = MultiFakeSocket(response: { frame })
        let stub = MultiStubHTTPTransport()
        stub.handler = { request in
            guard request.url.path.contains("GetCMListForConnect") else {
                throw SteamPresenceError.authenticationFailed("unexpected")
            }
            return SteamHTTPResponse(statusCode: 200, headers: [:], body: cmMultiDirectoryJSON)
        }
        let client = SteamCMClient(
            http: stub,
            sockets: MultiSocketFactory(socket: socket),
            deviceName: "TestDevice",
            logonTimeoutSeconds: 0.05,
            log: { logs.append($0) }
        )

        do {
            try await client.connectAndLogon(token: "refresh-token-test", accountName: "kawarshrek")
            XCTFail("expected the logon to time out after the bad Multi")
        } catch {
            // The timeout is expected: no logon response could be unpacked.
        }

        let text = logs.joined(separator: "\n")
        XCTAssertTrue(text.contains("CM: dropped a multi frame that did not unpack"), text)
        XCTAssertTrue(text.contains("multi inflate failed"), text)
        XCTAssertTrue(text.contains("size_unzipped=488"), text)
        XCTAssertTrue(text.contains("starts 08 E8 03 12 10 55 55"), text)
        XCTAssertFalse(text.contains("refresh-token-test"))
    }
}
