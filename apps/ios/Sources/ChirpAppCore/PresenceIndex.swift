import ChirpProtos
import Foundation

/// Peer presence mirror (P4c, same semantics as the web's presence_store.ts):
/// snapshots keyed by user_id; the server does not guarantee a timeout — a
/// lost disconnect notification is backstopped by a 70s TTL at render time
/// (same as presenceFresh). Data sources: PRESENCE_NOTIFY increments +
/// GET_PRESENCE batch pulls.
public final class PresenceIndex {
    public struct Entry: Equatable {
        public let userId: String
        public let status: Chirp_Social_PresenceStatus
        public let statusMessage: String
        /// Local arrival time (ms).
        public let atMs: Int64

        public init(
            userId: String, status: Chirp_Social_PresenceStatus,
            statusMessage: String, atMs: Int64
        ) {
            self.userId = userId
            self.status = status
            self.statusMessage = statusMessage
            self.atMs = atMs
        }
    }

    /// Snapshot staleness threshold (same value as the web's
    /// PRESENCE_TTL_MS).
    public static let ttlMs: Int64 = 70_000

    private let lock = NSLock()
    private var byUser: [String: Entry] = [:]

    public init() {}

    public func set(
        _ userId: String, status: Chirp_Social_PresenceStatus,
        statusMessage: String, atMs: Int64
    ) {
        guard !userId.isEmpty else { return }
        let entry = Entry(
            userId: userId, status: status, statusMessage: statusMessage,
            atMs: atMs)
        lock.lock()
        byUser[userId] = entry
        lock.unlock()
    }

    public func entry(_ userId: String) -> Entry? {
        lock.lock()
        defer { lock.unlock() }
        return byUser[userId]
    }

    /// Snapshots older than 70s render as offline (a missed disconnect
    /// notify backstopped).
    public func isFresh(_ userId: String, nowMs: Int64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard let entry = byUser[userId] else { return false }
        return nowMs - entry.atMs < Self.ttlMs
    }

    /// Void that user's snapshot as a side effect of removing a friend (the
    /// roster no longer has this person; keeping it would just go stale).
    public func remove(_ userId: String) {
        lock.lock()
        defer { lock.unlock() }
        byUser.removeValue(forKey: userId)
    }

    public func reset() {
        lock.lock()
        defer { lock.unlock() }
        byUser = [:]
    }
}
