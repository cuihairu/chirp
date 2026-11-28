import ChirpProtos
import Foundation

/// Client mirror of the group roster (P4e, counterpart of the web
/// conversation's group-side metadata): the server is authoritative —
/// GET_USER_GROUPS swaps in the whole table, notify triggers a re-pull;
/// leave/kick removes locally. Preview and unread are not here (they belong
/// to SessionIndex); this holds only the metadata the panel and titles need.
public final class GroupIndex {
    public struct Entry: Equatable {
        public let groupId: String
        public let name: String
        public let ownerId: String
        public let memberCount: Int32

        public init(groupId: String, name: String, ownerId: String, memberCount: Int32) {
            self.groupId = groupId
            self.name = name
            self.ownerId = ownerId
            self.memberCount = memberCount
        }

        public init(info: Chirp_Chat_GroupInfo) {
            self.init(
                groupId: info.groupID, name: info.groupName,
                ownerId: info.ownerID, memberCount: info.memberCount)
        }
    }

    private let lock = NSLock()
    private var byId: [String: Entry] = [:]

    public init() {}

    /// GET_USER_GROUPS response: swap in the whole table (lexicographic by
    /// groupId; identical contents short-circuit without replacing the
    /// reference — same as FriendIndex.replaceFriends).
    public func replace(_ entries: [Entry]) {
        var next: [String: Entry] = [:]
        for entry in entries where !entry.groupId.isEmpty {
            next[entry.groupId] = entry
        }
        lock.lock()
        defer { lock.unlock() }
        if next == byId { return }
        byId = next
    }

    /// Leave/kick: remove the group locally. An unknown id is a no-op.
    public func remove(groupId: String) {
        lock.lock()
        defer { lock.unlock() }
        byId.removeValue(forKey: groupId)
    }

    // ---- Read surface (read directly by the shell) -------------------------------

    public func entries() -> [Entry] {
        lock.lock()
        defer { lock.unlock() }
        return byId.values.sorted { $0.groupId < $1.groupId }
    }

    public func entry(groupId: String) -> Entry? {
        lock.lock()
        defer { lock.unlock() }
        return byId[groupId]
    }

    /// Title surface: use the name if the roster has one, otherwise fall
    /// back to the group id (same fallback as the web for an empty
    /// groupName).
    public func name(groupId: String) -> String {
        guard let entry = entry(groupId: groupId), !entry.name.isEmpty else {
            return groupId
        }
        return entry.name
    }

    /// Account switch/logout: discard the whole old account's roster.
    public func reset() {
        lock.lock()
        defer { lock.unlock() }
        byId = [:]
    }
}
