import ChirpAppCore
import ChirpProtos
import ChirpProtocol
import Foundation
import SwiftProtobuf
import XCTest

/// Driver utilities for P2 service-level tests (technique aligned with ChirpProtocolTests: FakeWsTransport +
/// frame encoding/decoding + sequence-keyed responses). Connection callbacks run on the calling thread, the same as the test thread (synchronous
/// open + manual deliver), so no scheduling control is needed; heartbeat/reconnect timers are inert unless fired.

/// Recording fake transport: open succeeds immediately; the test reads request frames from `sent` and injects server frames via `deliver`
/// (same design as ChirpProtocolTests.FakeWsTransport, but this target has its own set).
final class FakeWsTransport: WsTransport {
    private(set) var sent: [[UInt8]] = []
    private(set) var closeCount = 0
    private var binaryHandler: (([UInt8]) -> Void)?
    private var closedHandler: (() -> Void)?

    func open(_ onResult: @escaping (Error?) -> Void) {
        onResult(nil)
    }

    func onBinary(_ handler: @escaping ([UInt8]) -> Void) {
        binaryHandler = handler
    }

    func onClosed(_ handler: @escaping () -> Void) {
        closedHandler = handler
    }

    func send(_ data: [UInt8]) -> Bool {
        sent.append(data)
        return true
    }

    func close() {
        closeCount += 1
        // Same semantics as dart's IoWebSocket: close notifies the downlink exactly once.
        closedHandler?()
    }

    /// Inject one server WebSocket binary frame (length prefix already included).
    func deliver(_ frame: [UInt8]) {
        binaryHandler?(frame)
    }

    /// Simulate a link drop (without close(): notify directly, no local handshake).
    func dropLink() {
        closedHandler?()
    }

    /// Inner payload of the last outbound frame (u32 length prefix stripped).
    func lastSentPayload() -> [UInt8] {
        let frame = sent.last!
        let length =
            Int(frame[0]) << 24 | Int(frame[1]) << 16 | Int(frame[2]) << 8 | Int(frame[3])
        return Array(frame[4..<(4 + length)])
    }
}

/// Build a server frame: RESP + the given sequence.
func wsResponse(
    _ msgId: Chirp_Gateway_MsgID, _ sequence: Int64, _ body: SwiftProtobuf.Message
) throws -> [UInt8] {
    var packet = Chirp_Gateway_Packet()
    packet.msgID = msgId
    packet.sequence = sequence
    packet.body = try body.serializedData()
    return try encodeFrame(payload: [UInt8](packet.serializedData()))
}

/// NOTIFY shape (seq=0, as with broadcasts).
func wsNotify(_ msgId: Chirp_Gateway_MsgID, _ body: SwiftProtobuf.Message) throws -> [UInt8] {
    try wsResponse(msgId, 0, body)
}

func sentPacket(_ of: FakeWsTransport) throws -> Chirp_Gateway_Packet {
    try Chirp_Gateway_Packet(serializedBytes: Data(of.lastSentPayload()))
}

/// Body of the last outbound request (strip the Packet envelope to get the business payload).
func lastRequestBody(_ of: FakeWsTransport) throws -> Data {
    try sentPacket(of).body
}

/// Consume the outbound request in order, assert its MsgID, and return its sequence (for the reply).
func expectRequest(
    _ transport: FakeWsTransport, _ msgId: Chirp_Gateway_MsgID,
    file: StaticString = #filePath, line: UInt = #line
) throws -> Int64 {
    let packet = try sentPacket(transport)
    XCTAssertEqual(packet.msgID, msgId, file: file, line: line)
    return packet.sequence
}

func dmText(_ sender: String, _ receiver: String, id: String, text: String, ts: Int64)
    -> Chirp_Chat_ChatMessage
{
    var message = Chirp_Chat_ChatMessage()
    message.messageID = id
    message.senderID = sender
    message.receiverID = receiver
    message.channelType = .private
    message.channelID = SessionIndex.dmChannelId(sender, receiver)
    message.msgType = .text
    message.content = Data(text.utf8)
    message.timestamp = ts
    return message
}

/// Build a group message (channel = group id, type GUILD; the peer is the group, not the sender).
func groupText(_ sender: String, groupId: String, id: String, text: String, ts: Int64)
    -> Chirp_Chat_ChatMessage
{
    var message = Chirp_Chat_ChatMessage()
    message.messageID = id
    message.senderID = sender
    message.channelType = .guild
    message.channelID = groupId
    message.msgType = .text
    message.content = Data(text.utf8)
    message.timestamp = ts
    return message
}

/// A group entry in a GET_USER_GROUPS response.
func groupInfo(_ groupId: String, name: String, owner: String, members: Int32 = 2)
    -> Chirp_Chat_GroupInfo
{
    var info = Chirp_Chat_GroupInfo()
    info.groupID = groupId
    info.groupName = name
    info.ownerID = owner
    info.memberCount = members
    return info
}

/// Virtual clock (same semantics as ChirpProtocolTests.ManualScheduler, but this target has its own set):
/// advance runs due tasks in the calling thread in expiry order; tasks newly queued within the window and still due in it also fire.
/// Not thread-safe (test-only).
final class ManualScheduler: Scheduler {
    private final class Task {
        let dueMs: Int64
        let seq: Int64
        let body: () -> Void
        init(dueMs: Int64, seq: Int64, body: @escaping () -> Void) {
            self.dueMs = dueMs
            self.seq = seq
            self.body = body
        }
    }

    private var queue: [Task] = []
    private var cancelled = Set<Int64>()
    private var clock: Int64
    private var ids: Int64 = 0
    private var running = false

    init(startMs: Int64 = 0) {
        clock = startMs
    }

    func nowMs() -> Int64 { clock }

    private func post0(delayMs: Int64, task: @escaping () -> Void) -> Cancellable {
        ids += 1
        let id = ids
        queue.append(Task(dueMs: clock + delayMs, seq: id, body: task))
        return FakeCancellable { [weak self] in self?.cancelled.insert(id) }
    }

    func post(delayMs: Int64, _ task: @escaping () -> Void) -> Cancellable {
        post0(delayMs: delayMs, task: task)
    }

    func postPeriodic(intervalMs: Int64, _ task: @escaping () -> Void) -> Cancellable {
        post0(delayMs: intervalMs) { [weak self] in
            self?.step(intervalMs: intervalMs, task: task)
        }
    }

    private func step(intervalMs: Int64, task: @escaping () -> Void) {
        task()
        _ = post0(delayMs: intervalMs) { [weak self] in
            self?.step(intervalMs: intervalMs, task: task)
        }
    }

    func advance(_ ms: Int64) {
        precondition(!running, "advance() is not reentrant")
        running = true
        defer { running = false }
        let target = clock + ms
        while true {
            guard let earliest = queue.min(by: { ($0.dueMs, $0.seq) < ($1.dueMs, $1.seq) })
            else { break }
            if earliest.dueMs > target { break }
            queue.removeAll { $0.seq == earliest.seq }
            if cancelled.contains(earliest.seq) { continue }
            clock = earliest.dueMs
            earliest.body()
        }
        clock = target
    }

    private final class FakeCancellable: Cancellable {
        private let body: () -> Void
        init(_ body: @escaping () -> Void) { self.body = body }
        func cancel() { body() }
    }
}

/// Always zero jitter (first reconnect backoff hop = base, deterministic).
final class FakeRandom: RandomSource {
    func nextLong(until bound: Int64) -> Int64 { 0 }
}

/// In-memory snapshot surface (P6): test double for the SessionIndex persistence seam — load returns the current bytes,
/// save records the last write and a count (no-op writes are asserted via the count); data can be fed wire-format bytes directly.
final class MemorySnapshotIO {
    var data: Data?
    private(set) var saves = 0

    func io() -> SessionIndex.SnapshotIO {
        SessionIndex.SnapshotIO(
            load: { self.data },
            save: {
                self.data = $0
                self.saves += 1
            })
    }
}
