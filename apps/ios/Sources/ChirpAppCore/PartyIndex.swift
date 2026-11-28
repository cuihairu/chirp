import Foundation

/// Client mirror of the party plane (P4d, same semantics as the web's
/// party_store.ts): the server is authoritative and syncs by snapshot —
/// PARTY_STATE_CHANGED carries the full PartyInfo to every member
/// (including the actor), and the mirror only applies snapshots; kick/
/// disband clears it. Invites mirror the incoming queue (the server has no
/// outgoing query, so invites I send are not tracked — same contract as the
/// web).
public final class PartyIndex {
    public struct Member: Equatable {
        public let userId: String
        public let ready: Bool

        public init(userId: String, ready: Bool) {
            self.userId = userId
            self.ready = ready
        }
    }

    /// Narrow copy of the server PartyInfo (the UI rendering surface).
    public struct Snapshot: Equatable {
        public let partyId: String
        public let leaderId: String
        public let maxMembers: Int32
        public let members: [Member]

        public init(
            partyId: String, leaderId: String, maxMembers: Int32, members: [Member]
        ) {
            self.partyId = partyId
            self.leaderId = leaderId
            self.maxMembers = maxMembers
            self.members = members
        }
    }

    public struct Invite: Equatable {
        public let inviteId: String
        public let fromUserId: String
        public let partyId: String

        public init(inviteId: String, fromUserId: String, partyId: String) {
            self.inviteId = inviteId
            self.fromUserId = fromUserId
            self.partyId = partyId
        }
    }

    private let lock = NSLock()
    private var partyBox: Snapshot?
    private var inviteList: [Invite] = []

    public init() {}

    /// Swap in a whole snapshot (STATE_CHANGED / create / accept-invite
    /// responses).
    public func apply(_ snapshot: Snapshot) {
        lock.lock()
        partyBox = snapshot
        lock.unlock()
    }

    /// Leave/kicked/dissolved all land here.
    public func clear() {
        lock.lock()
        partyBox = nil
        lock.unlock()
    }

    /// INVITE_NOTIFY: append deduped by inviteId.
    public func addInvite(_ invite: Invite) {
        lock.lock()
        defer { lock.unlock() }
        guard !inviteList.contains(where: { $0.inviteId == invite.inviteId }) else { return }
        inviteList.append(invite)
    }

    /// Dequeue after accept/decline.
    public func removeInvite(inviteId: String) {
        lock.lock()
        defer { lock.unlock() }
        inviteList.removeAll { $0.inviteId == inviteId }
    }

    /// An account switch/re-login must not leak the previous account's
    /// invites.
    public func resetInvites() {
        lock.lock()
        inviteList = []
        lock.unlock()
    }

    // ---- Read surface (read directly by the shell) -------------------------------

    public func party() -> Snapshot? {
        lock.lock()
        defer { lock.unlock() }
        return partyBox
    }

    public func invites() -> [Invite] {
        lock.lock()
        defer { lock.unlock() }
        return inviteList
    }

    /// Whether the leader in the current snapshot is me.
    public func isLeader(userId: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return partyBox?.leaderId == userId
    }

    /// My own member row (nil when not in a party).
    public func selfMember(userId: String) -> Member? {
        lock.lock()
        defer { lock.unlock() }
        return partyBox?.members.first { $0.userId == userId }
    }
}
