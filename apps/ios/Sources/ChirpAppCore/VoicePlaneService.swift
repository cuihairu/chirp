import ChirpProtos
import ChirpProtocol
import Foundation

/// Voice room service (P4d, Swift counterpart of the web's VoiceApi): a
/// fifth WS (voice surface 9001) for room lifecycle and roster sync. The
/// boundary matches the web: signaling/roster only — SDP/ICE relay
/// (4007-4009) and SPEAKING_NOTIFY (4021) belong to the WebRTC media
/// plane, and the companion app carries no media; join sends an empty
/// sdp_offer and the room UI renders roster state.
public final class VoicePlaneService {
    public enum Event {
        /// Login + room restore complete (plane usable).
        case loggedIn
        case rejected(Chirp_Common_ErrorCode)
        case failed(String)
        /// Room mirror changed (data in service.room).
        case changed
    }

    public let userId: String
    public let roomIndex: VoiceIndex
    private let conn: ChatConnection
    private let emit: (Event) -> Void
    private let lock = NSLock()
    private var unsubs: [() -> Void] = []
    private var stateBox: ConnState = .idle

    public var connectionState: ConnState {
        lock.lock()
        defer { lock.unlock() }
        return stateBox
    }

    public init(
        userId: String,
        voiceUrl: String,
        transportFactory: @escaping (String) -> WsTransport,
        scheduler: Scheduler = DispatchScheduler(),
        random: RandomSource = SystemRandomSource(),
        emit: @escaping (Event) -> Void
    ) {
        self.userId = userId
        roomIndex = VoiceIndex()
        conn = ChatConnection(
            url: voiceUrl, transportFactory: transportFactory,
            random: random, scheduler: scheduler)
        self.emit = emit
        _ = conn.onStateChange { [weak self] state in
            guard let self = self else { return }
            self.lock.lock()
            self.stateBox = state
            self.lock.unlock()
        }
    }

    /// connect → plane login → notifies wire first → re-claim the current
    /// room state (GET_USER_ROOM).
    public func login() -> Promise<Chirp_Common_ErrorCode> {
        conn.connect().flatMap { [weak self] in
            guard let self = self else {
                return Promise<Chirp_Common_ErrorCode>.failed(
                    RequestError(.closed, message: "service released"))
            }
            var request = Chirp_Auth_LoginRequest()
            request.token = self.userId
            request.platform = "ios"
            return self.conn.request(spec: MsgSpecs.login, body: request).map { $0.code }
        }
        .flatMap { [weak self] code -> Promise<Chirp_Common_ErrorCode> in
            guard let self = self else {
                return Promise<Chirp_Common_ErrorCode>.completed(code)
            }
            guard code == .ok else {
                self.conn.disconnect()
                self.emit(.rejected(code))
                return Promise<Chirp_Common_ErrorCode>.completed(code)
            }
            self.conn.resetBackoff()
            self.roomIndex.clear()
            self.wireNotifies()
            return self.restoreRoom().map { _ in
                self.emit(.loggedIn)
                return code
            }
        }
    }

    /// Disconnect and unsubscribe; idempotent.
    public func shutdown() {
        let tokens: [() -> Void] = {
            lock.lock()
            defer { lock.unlock() }
            let taken = unsubs
            unsubs = []
            return taken
        }()
        for unsubscribe in tokens { unsubscribe() }
        conn.disconnect()
        roomIndex.clear()
    }

    // ---- Request surface (same fields as web voice_api.ts) --------------------

    /// Re-claim the current room (reconnect / login race recovery); clear
    /// the mirror when not in a room.
    @discardableResult
    public func restoreRoom() -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Voice_GetUserRoomRequest.with { $0.userID = userId }
        return conn.request(spec: MsgSpecs.getUserRoom, body: request)
            .flatMap { [weak self] resp -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self else {
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                guard resp.code == .ok, !resp.roomID.isEmpty else {
                    self.roomIndex.clear()
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                return self.refreshRoom(roomId: resp.roomID)
            }
    }

    @discardableResult
    public func createRoom(
        roomName: String = "", maxParticipants: Int32 = 0
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Voice_CreateRoomRequest.with {
            $0.userID = userId
            $0.roomType = .group
            $0.roomName = roomName
            $0.maxParticipants = maxParticipants
        }
        return conn.request(spec: MsgSpecs.createRoom, body: request)
            .flatMap { [weak self] resp -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self, resp.code == .ok else {
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                return self.refreshRoom(roomId: resp.roomID)
            }
    }

    /// An empty sdp_offer is echoed back as-is; media negotiation is out of
    /// scope for this plane.
    @discardableResult
    public func joinRoom(roomId: String) -> Promise<Chirp_Common_ErrorCode> {
        guard !roomId.isEmpty else {
            return Promise<Chirp_Common_ErrorCode>.completed(.invalidParam)
        }
        let request = Chirp_Voice_JoinRoomRequest.with {
            $0.userID = userId
            $0.roomID = roomId
            $0.sdpOffer = ""
        }
        return conn.request(spec: MsgSpecs.joinRoom, body: request)
            .flatMap { [weak self] resp -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self, resp.code == .ok else {
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                // JOIN_ROOM_RESP only carries the id; roster details come
                // from the full-table pull.
                return self.refreshRoom(roomId: roomId)
            }
    }

    public func leaveRoom() -> Promise<Bool> {
        guard let roomId = roomIndex.roomId(), !roomId.isEmpty else {
            return Promise<Bool>.completed(false)
        }
        let request = Chirp_Voice_LeaveRoomRequest.with {
            $0.userID = userId
            $0.roomID = roomId
        }
        return conn.request(spec: MsgSpecs.leaveRoom, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return false }
                self.roomIndex.clear()
                self.emit(.changed)
                return true
            }
    }

    /// Local echo after an ok response — the state broadcast excludes the
    /// operator (same as the web), so flag details can only be self-applied.
    @discardableResult
    public func setMute(_ muted: Bool) -> Promise<Chirp_Common_ErrorCode> {
        guard let roomId = roomIndex.roomId(), !roomId.isEmpty else {
            return Promise<Chirp_Common_ErrorCode>.completed(.invalidParam)
        }
        let request = Chirp_Voice_SetMuteRequest.with {
            $0.userID = userId
            $0.roomID = roomId
            $0.muted = muted
        }
        return conn.request(spec: MsgSpecs.setMute, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp else {
                    return resp?.code ?? .internalError
                }
                if resp.code == .ok {
                    self.roomIndex.applySelfFlags(userId: self.userId, muted: muted)
                    self.emit(.changed)
                }
                return resp.code
            }
    }

    @discardableResult
    public func setDeafen(_ deafened: Bool) -> Promise<Chirp_Common_ErrorCode> {
        guard let roomId = roomIndex.roomId(), !roomId.isEmpty else {
            return Promise<Chirp_Common_ErrorCode>.completed(.invalidParam)
        }
        let request = Chirp_Voice_SetDeafenRequest.with {
            $0.userID = userId
            $0.roomID = roomId
            $0.deafened = deafened
        }
        return conn.request(spec: MsgSpecs.setDeafen, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp else {
                    return resp?.code ?? .internalError
                }
                if resp.code == .ok {
                    self.roomIndex.applySelfFlags(userId: self.userId, deafened: deafened)
                    self.emit(.changed)
                }
                return resp.code
            }
    }

    /// Full roster pull; the only source of muted/deafened details.
    @discardableResult
    public func refreshRoom(roomId: String) -> Promise<Chirp_Common_ErrorCode> {
        guard !roomId.isEmpty else {
            return Promise<Chirp_Common_ErrorCode>.completed(.invalidParam)
        }
        let request = Chirp_Voice_GetRoomInfoRequest.with { $0.roomID = roomId }
        return conn.request(spec: MsgSpecs.getRoomInfo, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp else {
                    return Chirp_Common_ErrorCode.internalError
                }
                if resp.code == .ok {
                    self.roomIndex.apply(
                        VoiceIndex.RoomSnapshot(
                            roomId: resp.roomID,
                            roomName: resp.roomName,
                            maxParticipants: resp.maxParticipants,
                            participants: resp.participants.map {
                                .init(
                                    userId: $0.userID, state: $0.state,
                                    muted: $0.muted, deafened: $0.deafened)
                            }))
                    self.emit(.changed)
                }
                return resp.code
            }
    }

    // ---- Internals ----------------------------------------------------------------

    private func wireNotifies() {
        let tokens = [
            conn.onNotify(msgId: .participantJoinedNotify) { [weak self] body in
                guard let self = self,
                    let notify = try? Chirp_Voice_ParticipantJoinedNotify(
                        serializedBytes: Data(body)),
                    notify.roomID == self.roomIndex.roomId(),
                    notify.hasParticipant
                else { return }
                self.roomIndex.upsert(
                    .init(
                        userId: notify.participant.userID,
                        state: notify.participant.state,
                        muted: notify.participant.muted,
                        deafened: notify.participant.deafened))
                self.emit(.changed)
            },
            conn.onNotify(msgId: .participantLeftNotify) { [weak self] body in
                guard let self = self,
                    let notify = try? Chirp_Voice_ParticipantLeftNotify(
                        serializedBytes: Data(body))
                else { return }
                self.roomIndex.removeParticipant(
                    roomId: notify.roomID, userId: notify.userID)
                self.emit(.changed)
            },
            conn.onNotify(msgId: .participantStateChangedNotify) { [weak self] body in
                guard let self = self,
                    let notify = try? Chirp_Voice_ParticipantStateChangedNotify(
                        serializedBytes: Data(body))
                else { return }
                self.roomIndex.updateState(
                    roomId: notify.roomID, userId: notify.userID,
                    state: notify.state)
                self.emit(.changed)
            },
            // SPEAKING_NOTIFY / ICE_CANDIDATE / SDP_OFFER / SDP_ANSWER
            // belong to the media plane (see the class comment): none of
            // these arriving frames are subscribed to.
        ]
        lock.lock()
        unsubs = tokens
        lock.unlock()
    }
}
