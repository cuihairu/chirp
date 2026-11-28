import Foundation

/// Client mirror of the friends roster (P4c, same semantics as the web's
/// friend_store.ts): the server is authoritative — GET_FRIEND_LIST /
/// GET_PENDING_REQUESTS at login, notify keeps it in sync; only pendingOut
/// is purely local (the server has no outgoing query yet, lost on refresh,
/// same as the web). friends/pendingOut are ordered (lexicographic);
/// pendingIn preserves server arrival order.
public final class FriendIndex {
    public struct PendingIn: Equatable {
        public let requestId: String
        public let fromUserId: String

        public init(requestId: String, fromUserId: String) {
            self.requestId = requestId
            self.fromUserId = fromUserId
        }
    }

    private let lock = NSLock()
    private var friendIds: [String] = []
    private var incoming: [PendingIn] = []
    private var outgoing: [String] = []

    public init() {}

    /// GET_FRIEND_LIST response: swap in the whole table (sorted; if the
    /// contents are identical, short-circuit without replacing the
    /// reference).
    public func replaceFriends(_ ids: [String]) {
        let sorted = ids.sorted()
        lock.lock()
        defer { lock.unlock() }
        if friendIds == sorted { return }
        friendIds = sorted
    }

    /// FRIEND_ACCEPTED_NOTIFY / local accept: idempotent insert.
    public func addFriend(_ userId: String) {
        lock.lock()
        defer { lock.unlock() }
        if friendIds.contains(userId) { return }
        friendIds.append(userId)
        friendIds.sort()
    }

    /// FRIEND_REMOVED_NOTIFY / local removal or block: idempotent delete.
    public func removeFriend(_ userId: String) {
        lock.lock()
        defer { lock.unlock() }
        friendIds.removeAll { $0 == userId }
    }

    /// GET_PENDING_REQUESTS response: swap in the whole table (arrival order
    /// preserved).
    public func replacePendingIn(_ requests: [PendingIn]) {
        lock.lock()
        defer { lock.unlock() }
        incoming = requests
    }

    /// FRIEND_REQUEST_NOTIFY: append deduped by requestId.
    public func addPendingIn(requestId: String, fromUserId: String) {
        lock.lock()
        defer { lock.unlock() }
        guard !incoming.contains(where: { $0.requestId == requestId }) else { return }
        incoming.append(PendingIn(requestId: requestId, fromUserId: fromUserId))
    }

    /// Dequeue after local accept/decline (answering the request).
    public func resolvePending(requestId: String) {
        lock.lock()
        defer { lock.unlock() }
        incoming.removeAll { $0.requestId == requestId }
    }

    /// Locally record a request we sent: no duplicates if already friends
    /// or already requested.
    public func addPendingOut(_ userId: String) {
        lock.lock()
        defer { lock.unlock() }
        if outgoing.contains(userId) || friendIds.contains(userId) { return }
        outgoing.append(userId)
        outgoing.sort()
    }

    // ---- Read surface (read directly by the shell) -------------------------------

    public func friends() -> [String] {
        lock.lock()
        defer { lock.unlock() }
        return friendIds
    }

    public func pendingIn() -> [PendingIn] {
        lock.lock()
        defer { lock.unlock() }
        return incoming
    }

    public func pendingOut() -> [String] {
        lock.lock()
        defer { lock.unlock() }
        return outgoing
    }

    /// Account switch/logout: discard the whole old account's roster.
    public func reset() {
        lock.lock()
        defer { lock.unlock() }
        friendIds = []
        incoming = []
        outgoing = []
    }
}
