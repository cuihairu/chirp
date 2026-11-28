import ChirpProtos
import Foundation

/// Data plane of the conversation list (key-addressed from P4e on): DM and
/// group aggregated per channel (last-message preview, unread count,
/// latest timestamp), keys matching the web conversation key. The protocol
/// package's `MemoryMessageStore` only stores messages per channel and does
/// not know "which channels exist"; the conversation list is application-
/// level state — it belongs here rather than widening the protocol seam
/// (web_companion likewise maintains conversations at the application
/// layer).
public final class SessionIndex {
    public struct Summary: Equatable {
        /// Navigation key ('p:a|b' / 'g:gid').
        public let key: String
        public let kind: SessionChannel.Kind
        /// Peer user id (DM) / group id (group).
        public let peerId: String
        public let lastMessage: String
        public let lastTimestamp: Int64
        public let unread: Int

        public init(
            key: String, kind: SessionChannel.Kind, peerId: String,
            lastMessage: String, lastTimestamp: Int64, unread: Int
        ) {
            self.key = key
            self.kind = kind
            self.peerId = peerId
            self.lastMessage = lastMessage
            self.lastTimestamp = lastTimestamp
            self.unread = unread
        }
    }

    private struct Entry {
        var kind: SessionChannel.Kind
        var peerId: String
        var lastMessage: String
        var lastTimestamp: Int64
        var unread: Int
    }

    /// Snapshot seam (P6 persistence): the shell supplies byte read/write
    /// (same closure technique as DeviceIdentity), while JSON encoding and
    /// validation belong to this type. **The save callback must not
    /// re-enter this index** (changes persist directly while holding the
    /// lock).
    public struct SnapshotIO {
        public let load: () -> Data?
        public let save: (Data) -> Void

        public init(load: @escaping () -> Data?, save: @escaping (Data) -> Void) {
            self.load = load
            self.save = save
        }
    }

    /// On-disk wire format (private): a v=1 envelope. kind/peerId are not
    /// stored — the key is the identity, decoded through SessionChannel on
    /// load; format evolution only adds version bits.
    private struct Snapshot: Codable {
        var v: Int
        var rows: [Row]
    }

    private struct Row: Codable {
        var key: String
        var lastMessage: String
        var lastTimestamp: Int64
        var unread: Int
    }

    /// Login identity: DM bookkeeping folds an inbound message into a 'p:'
    /// + sorted-pair key (only this instance knows which side is me); passed
    /// in at construction.
    private let selfId: String
    /// Snapshot seam: nil = pure in-memory (unit tests / no persistence
    /// surface); non-nil rehydrates at construction and persists on every
    /// change.
    private let snapshotIO: SnapshotIO?
    private let lock = NSLock()
    private var entries: [String: Entry] = [:]

    public init(selfId: String, snapshotIO: SnapshotIO? = nil) {
        self.selfId = selfId
        self.snapshotIO = snapshotIO
        // Rehydrate at construction time (stored properties are in place,
        // method calls are legal): the preview is a rebuildable cache
        // surface, so a corrupt or foreign-version snapshot always starts
        // fresh without raising an error.
        if let data = snapshotIO?.load() {
            hydrate(from: data)
        }
    }

    private func hydrate(from data: Data) {
        guard let snap = try? JSONDecoder().decode(Snapshot.self, from: data),
            snap.v == 1
        else { return }
        for row in snap.rows {
            guard let channel = SessionChannel(key: row.key, selfId: selfId) else {
                continue  // malformed key / unknown prefix
            }
            // A DM row must contain my own side: snapshots are keyed per
            // user, and this gate blocks one more layer of cross-account
            // bleed (the selfId-empty-string test surface does not enable
            // it).
            if channel.kind == .dm, !selfId.isEmpty {
                let sides = channel.channelId.split(
                    separator: "|", omittingEmptySubsequences: false)
                guard sides.count == 2, sides.contains(where: { String($0) == selfId })
                else { continue }
            }
            entries[channel.key] = Entry(
                kind: channel.kind, peerId: channel.peerId,
                lastMessage: row.lastMessage, lastTimestamp: row.lastTimestamp,
                unread: max(0, row.unread))
        }
    }

    /// Persist after a change (called under the lock): rows are output in a
    /// stable key order, and an encode failure is silently dropped — the
    /// preview can be rebuilt from messages and server history, not worth
    /// an error.
    private func persistLocked() {
        guard let io = snapshotIO else { return }
        let snap = Snapshot(
            v: 1,
            rows: entries.sorted { $0.key < $1.key }.map {
                Row(
                    key: $0.key, lastMessage: $0.value.lastMessage,
                    lastTimestamp: $0.value.lastTimestamp, unread: $0.value.unread)
            })
        guard let data = try? JSONEncoder().encode(snap) else { return }
        io.save(data)
    }

    /// DM channel id, assembled the same way as the pipeline: sorted pair
    /// `a|b`, both sides land in the same bucket.
    public static func dmChannelId(_ a: String, _ b: String) -> String {
        [a, b].sorted().joined(separator: "|")
    }

    /// A message was received (called on the CHAT_MESSAGE_NOTIFY render
    /// path). DMs with an empty senderId are dropped; group messages go to
    /// the 'g:' bucket by message.channelID — **no longer** folded into a
    /// DM conversation by sender (a group message's peer is the group, not
    /// the sender).
    public func recordIncoming(_ message: Chirp_Chat_ChatMessage) {
        let text = String(data: message.content, encoding: .utf8) ?? ""
        let channel: SessionChannel
        switch message.channelType {
        case .guild:
            guard !message.channelID.isEmpty else { return }
            channel = .group(message.channelID)
        default:
            // .private goes to a DM; other channel types (team/world…)
            // are unused on the companion surface, keeping the existing DM
            // contract of bucketing by sender.
            let peer = message.senderID
            guard !peer.isEmpty else { return }
            channel = .dm(selfId: selfId, peerId: peer)
        }
        lock.lock()
        defer { lock.unlock() }
        var entry =
            entries[channel.key]
            ?? Entry(
                kind: channel.kind, peerId: channel.peerId,
                lastMessage: "", lastTimestamp: 0, unread: 0)
        entry.lastMessage = text
        entry.lastTimestamp = message.timestamp
        entry.unread += 1
        entries[channel.key] = entry
        persistLocked()
    }

    /// One of my own messages that the server has accepted (unread
    /// unchanged).
    public func recordOutgoing(
        key: String, peerId: String, content: String, timestamp: Int64
    ) {
        lock.lock()
        defer { lock.unlock() }
        var entry =
            entries[key]
            ?? Entry(
                kind: key.hasPrefix("g:") ? .group : .dm, peerId: peerId,
                lastMessage: "", lastTimestamp: 0, unread: 0)
        entry.lastMessage = content
        entry.lastTimestamp = timestamp
        entries[key] = entry
        persistLocked()
    }

    /// Group-roster bootstrap (called per group from GET_USER_GROUPS): a
    /// group with no preview gets a placeholder row — the empty row is in
    /// the list before any message arrives (same semantics as the web
    /// refreshGroups upsert); existing entries keep their preview untouched.
    public func ensureGroup(groupId: String) {
        guard !groupId.isEmpty else { return }
        let key = SessionChannel.group(groupId).key
        lock.lock()
        defer { lock.unlock() }
        if entries[key] == nil {
            entries[key] = Entry(
                kind: .group, peerId: groupId,
                lastMessage: "", lastTimestamp: 0, unread: 0)
            persistLocked()
        }
    }

    /// Leaving a group / kicked / deleted from the list: discard the
    /// conversation (preview and unread together). An unknown key is a
    /// no-op (and does not persist).
    public func remove(key: String) {
        lock.lock()
        defer { lock.unlock() }
        if entries.removeValue(forKey: key) != nil {
            persistLocked()
        }
    }

    /// Opening a conversation zeroes its unread (the store's markRead owns
    /// the persistent side, this owns the UI side). Unknown keys / already
    /// zero do not persist.
    public func markRead(key: String) {
        lock.lock()
        defer { lock.unlock() }
        guard var entry = entries[key], entry.unread != 0 else { return }
        entry.unread = 0
        entries[key] = entry
        persistLocked()
    }

    /// Newest first (descending timestamp, stable by key on ties).
    public func summaries() -> [Summary] {
        lock.lock()
        defer { lock.unlock() }
        return entries
            .map {
                Summary(
                    key: $0.key, kind: $0.value.kind, peerId: $0.value.peerId,
                    lastMessage: $0.value.lastMessage,
                    lastTimestamp: $0.value.lastTimestamp, unread: $0.value.unread)
            }
            .sorted { ($0.lastTimestamp, $0.key) > ($1.lastTimestamp, $1.key) }
    }

    public func summary(key: String) -> Summary? {
        lock.lock()
        defer { lock.unlock() }
        guard let e = entries[key] else { return nil }
        return Summary(
            key: key, kind: e.kind, peerId: e.peerId,
            lastMessage: e.lastMessage, lastTimestamp: e.lastTimestamp, unread: e.unread)
    }

    public func unreadTotal() -> Int {
        lock.lock()
        defer { lock.unlock() }
        return entries.values.reduce(0) { $0 + $1.unread }
    }
}
