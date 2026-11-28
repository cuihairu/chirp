import ChirpProtos
import Foundation

/// Voice room mirror (P4d, same semantics as the web's voice_store.ts; no
/// media at the protocol layer): the server is authoritative but roster
/// change notifies exclude the operator (join/leave/mute all carry
/// exclude_user), so the mirror is assembled from three directions: the
/// full-table pull (GET_ROOM_INFO after join/create/restore), notifies
/// without the operator, and local echo of my own mute/deafen.
public final class VoiceIndex {
    public struct Participant: Equatable {
        public let userId: String
        /// Server-derived state (DEAFENED > MUTED > CONNECTED); notifies
        /// only change this.
        public var state: Chirp_Voice_ParticipantState
        /// Flag details only exist on the full-table pull; notifies carry
        /// only the state.
        public var muted: Bool?
        public var deafened: Bool?

        public init(
            userId: String, state: Chirp_Voice_ParticipantState,
            muted: Bool? = nil, deafened: Bool? = nil
        ) {
            self.userId = userId
            self.state = state
            self.muted = muted
            self.deafened = deafened
        }
    }

    /// Narrow copy of the server GetRoomInfoResponse (the UI rendering
    /// surface).
    public struct RoomSnapshot: Equatable {
        public let roomId: String
        public let roomName: String
        public let maxParticipants: Int32
        public var participants: [Participant]

        public init(
            roomId: String, roomName: String, maxParticipants: Int32,
            participants: [Participant]
        ) {
            self.roomId = roomId
            self.roomName = roomName
            self.maxParticipants = maxParticipants
            self.participants = participants
        }
    }

    private let lock = NSLock()
    private var roomBox: RoomSnapshot?

    public init() {}

    /// Swap in the whole roster (GET_ROOM_INFO response).
    public func apply(_ snapshot: RoomSnapshot) {
        lock.lock()
        roomBox = snapshot
        lock.unlock()
    }

    /// Leave (or a failed restore) discards everything.
    public func clear() {
        lock.lock()
        roomBox = nil
        lock.unlock()
    }

    /// PARTICIPANT_JOINED_NOTIFY (never me — the operator is excluded). The
    /// caller has already guarded roomId matching; here the old entry is
    /// replaced by the new one keyed by userId.
    public func upsert(_ participant: Participant) {
        lock.lock()
        defer { lock.unlock() }
        guard roomBox != nil else { return }
        roomBox!.participants.removeAll { $0.userId == participant.userId }
        roomBox!.participants.append(participant)
    }

    /// PARTICIPANT_LEFT_NOTIFY; a stale roomId (we already left the room)
    /// is ignored.
    public func removeParticipant(roomId: String, userId: String) {
        lock.lock()
        defer { lock.unlock() }
        guard roomBox?.roomId == roomId else { return }
        roomBox!.participants.removeAll { $0.userId == userId }
    }

    /// PARTICIPANT_STATE_CHANGED_NOTIFY; only the state changes, flag
    /// details are kept until the next full-table pull. Stale roomIds are
    /// ignored.
    public func updateState(
        roomId: String, userId: String, state: Chirp_Voice_ParticipantState
    ) {
        lock.lock()
        defer { lock.unlock() }
        guard roomBox?.roomId == roomId else { return }
        if let index = roomBox!.participants.firstIndex(where: { $0.userId == userId }) {
            roomBox!.participants[index].state = state
        }
    }

    /// Local echo of my own mute/deafen (the state broadcast excludes the
    /// operator).
    public func applySelfFlags(
        userId: String, muted: Bool? = nil, deafened: Bool? = nil
    ) {
        lock.lock()
        defer { lock.unlock() }
        guard let index = roomBox?.participants.firstIndex(where: { $0.userId == userId })
        else { return }
        if let muted = muted { roomBox!.participants[index].muted = muted }
        if let deafened = deafened { roomBox!.participants[index].deafened = deafened }
    }

    // ---- Read surface ------------------------------------------------------------

    public func room() -> RoomSnapshot? {
        lock.lock()
        defer { lock.unlock() }
        return roomBox
    }

    public func roomId() -> String? {
        lock.lock()
        defer { lock.unlock() }
        return roomBox?.roomId
    }
}
