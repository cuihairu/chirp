import ChirpProtos
import ChirpProtocol
import Foundation

/// Service events visible to the shell. `emit` fires on the connection /
/// scheduler thread (inside the protocol-package lock), so the shell must
/// hop to the main thread itself; it must **never** synchronously call back
/// into the connection inside emit — same contract as the receive-side hooks.
public enum ChatServiceEvent {
    case connectionStateChanged(ConnState)
    case loginSucceeded
    case loginRejected(Chirp_Common_ErrorCode)
    case kicked(reason: String)
    case messageReceived(Chirp_Chat_ChatMessage)
    case offlineQueued(content: String)
    case offlineReplayed(count: Int)
    /// Reaction counts changed (a notify or my own response; data in service.reactions).
    case reactionChanged(messageId: String)
    /// Someone started/stopped typing (data in service.typists).
    case typing(channelId: String, userId: String, isTyping: Bool)
    /// Multi-device presence changed (login list or a notify batch; data in service.devices).
    case devicesChanged
    /// Friend roster changed (full-table pull or a request/accepted/removed notify;
    /// data in service.friends).
    case friendsChanged
    /// Peer presence changed (PRESENCE_NOTIFY or a GET_PRESENCE batch pull;
    /// data in service.presence).
    case presenceChanged
    /// Group roster changed (full-table pull, group notify, or local removal on
    /// leave/kick; data in service.groups).
    case groupsChanged
    /// Group alias snapshot changed (roster-pull fold or a 2124 notify; data in
    /// service.aliases).
    case groupAliasChanged(groupId: String)
    /// A conversation was dropped (successful leave or being kicked; data plane
    /// already cleared). The shell closes any open chat surface and refreshes
    /// the list on this.
    case sessionDropped(key: String, reason: SessionDropReason)
    /// A friend request arrived (draft 04 notification-center feed; runs in
    /// parallel with .friendsChanged, which only refreshes the roster).
    case friendRequestArrived(fromUserId: String, fromUsername: String, message: String, timestampMs: Int64)
}

/// Why a conversation was dropped (the shell branches its message text on this).
public enum SessionDropReason: Equatable {
    case left
    case kicked
}

/// Terminal state of a send (offline queueing, blocking, and server rejection
/// each have a separate branch for the shell to render).
public enum SendOutcome {
    case sent
    case queuedOffline
    case blocked(String)
    case rejected(Chirp_Common_ErrorCode)
    case failed(String)
}

/// The wiring object for the minimal login + send/receive loop (blueprint:
/// MainActivity.kt, UI-free inside the package):
/// ChatConnection + ChatPipeline + MemoryMessageStore + WordFilterSync
/// (interceptor) + OfflineSendQueue + MESSAGE_ACK receipt + session index.
/// One instance per login — the shell creates a fresh one on each login and
/// discards it on failure; logout is idempotent.
public final class ChatSessionService {
    public let userId: String
    private let deviceId: String

    private let conn: ChatConnection
    private let pipeline: ChatPipeline
    private let store: MemoryMessageStore
    private let sync: WordFilterSync
    private let queue: OfflineSendQueue
    private let emit: (ChatServiceEvent) -> Void
    private let now: () -> Int64
    private let lock = NSRecursiveLock()
    private var sendSeq = 0
    private var stateBox: ConnState = .idle
    /// Unsubscribe tokens for our own subscriptions (pipeline listener / ACK /
    /// replay hook), deregistered on logout.
    private var unsubs: [() -> Void] = []

    /// Read-only display of word filtering (draft 05 profile): the number of
    /// terms delivered by the server; 0 if none was delivered.
    public var wordFilterCount: Int { sync.wordCount }

    /// For shell polling; the event stream's connectionStateChanged feeds it
    /// synchronously.
    public var connectionState: ConnState {
        lock.lock()
        defer { lock.unlock() }
        return stateBox
    }

    public init(
        userId: String,
        deviceId: String,
        chatUrl: String,
        transportFactory: @escaping (String) -> WsTransport,
        fallbackLexicon: String? = nil,
        scheduler: Scheduler = DispatchScheduler(),
        random: RandomSource = SystemRandomSource(),
        now: @escaping () -> Int64 = { Int64(Date().timeIntervalSince1970 * 1000) },
        sessionSnapshot: SessionIndex.SnapshotIO? = nil,
        emit: @escaping (ChatServiceEvent) -> Void
    ) {
        self.userId = userId
        self.deviceId = deviceId
        self.emit = emit
        self.now = now

        // Build all components as locals first (mutual references inside the
        // object graph avoid `self`, satisfying definite initialization),
        // then assign properties, and finally attach the subscriptions that
        // involve self.
        let connection = ChatConnection(
            url: chatUrl, transportFactory: transportFactory,
            random: random, scheduler: scheduler)
        let pipe = ChatPipeline(conn: connection, selfId: { userId }, deviceId: { deviceId })
        let archive = MemoryMessageStore()
        pipe.store = archive

        let filterSync = WordFilterSync(conn: connection)
        if let fallbackLexicon = fallbackLexicon {
            // No file = empty lexicon lets everything through; the server
            // still enforces its own filtering (lexicon-delivery batch
            // semantics).
            filterSync.loadLocal(text: fallbackLexicon)
        }
        filterSync.start()
        pipe.interceptor = filterSync

        // The session index has a snapshot seam (P6): construction replays
        // the previous previews / unread counts, and every change persists.
        let index = SessionIndex(selfId: userId, snapshotIO: sessionSnapshot)
        let reactionIndex = ReactionIndex()
        let typingIndex = TypingIndex()
        let deviceIndex = OnlineDeviceIndex()
        let friendIndex = FriendIndex()
        let presenceIndex = PresenceIndex()
        let groupIndex = GroupIndex()
        let aliasIndex = GroupAliasIndex()
        // Queue replay does not go through service.send(), so successful
        // bookkeeping is added here — session previews stay consistent for
        // direct sends and replays (the archive side is handled by the
        // pipeline; the index side is application state). Fold the key by
        // the options' channel shape: private uses the receiver for a 'p:'
        // key, group uses the channel id for a 'g:' key.
        let offlineQueue = OfflineSendQueue { options, content in
            pipe.send(options: options, content: content).map { response in
                if response.code == .ok {
                    if let peerId = options.receiverId, !peerId.isEmpty {
                        let channel = SessionChannel.dm(selfId: userId, peerId: peerId)
                        index.recordOutgoing(
                            key: channel.key, peerId: channel.peerId,
                            content: content, timestamp: now())
                    } else if options.channelType == .guild,
                        let groupId = options.channelId, !groupId.isEmpty
                    {
                        let channel = SessionChannel.group(groupId)
                        index.recordOutgoing(
                            key: channel.key, peerId: channel.peerId,
                            content: content, timestamp: now())
                    }
                }
                return response
            }
        }

        conn = connection
        pipeline = pipe
        store = archive
        sync = filterSync
        queue = offlineQueue
        sessions = index
        reactions = reactionIndex
        typists = typingIndex
        devices = deviceIndex
        friends = friendIndex
        presence = presenceIndex
        groups = groupIndex
        aliases = aliasIndex

        unsubs = [
            pipe.addListener(self),
            wireMessageAcks(),
            connection.onReconnected { [weak self] in self?.replayOfflineQueue() },
            wireReactionNotifies(reactions: reactionIndex, typists: typingIndex),
            wireDevicesNotifies(devices: deviceIndex),
            wireSocialNotifies(friends: friendIndex, presence: presenceIndex),
            wireGroupNotifies(),
        ]
    }

    /// start (subscribe before connect, otherwise .connecting/.connected state
    /// events are missed) → connect → pipeline login (in dev the username is
    /// the token). The terminal state is broadcast via onLoginResult; here
    /// only the code is returned.
    public func login() -> Promise<Chirp_Common_ErrorCode> {
        pipeline.start()
        return conn.connect().flatMap { [pipeline, userId] in
            pipeline.login(userId: userId)
        }
    }

    /// Disconnect and unsubscribe; idempotent, then the instance is abandoned.
    public func logout() {
        let tokens: [() -> Void] = {
            lock.lock()
            defer { lock.unlock() }
            let taken = unsubs
            unsubs = []
            return taken
        }()
        for unsubscribe in tokens { unsubscribe() }
        devices.reset()
        friends.reset()
        presence.reset()
        groups.reset()
        aliases.reset()
        pipeline.stop()
        sync.stop()
        conn.disconnect()
    }

    // ---- Send / receive -----------------------------------------------------

    /// Send a DM (the private-chat convenience facade over send(channel:)).
    public func send(peerId: String, content: String) -> Promise<SendOutcome> {
        send(channel: .dm(selfId: userId, peerId: peerId), content: content)
    }

    /// Send one message to any conversation channel (the single send entry
    /// shared by DM and group). On disconnect (CLOSED) it enters the offline
    /// queue and is auto-replayed after reconnect; returns a terminal-state
    /// Promise (settles on the pipeline callback thread). A non-empty
    /// `replyToMessageId` rides up as a quoted message (message quoting P1);
    /// offline replay carries it too — the queue entry stores the options
    /// themselves. Empty string = not a quote (proto3 default).
    public func send(
        channel: SessionChannel,
        content: String,
        replyToMessageId: String = ""
    ) -> Promise<SendOutcome> {
        let options: SendOptions
        switch channel.kind {
        case .dm:
            options = SendOptions(
                channelType: .private, receiverId: channel.peerId,
                replyToMessageId: replyToMessageId)
        case .group:
            // Group sends carry only the channel; receiver stays empty
            // (chat_validation's requirement for groups).
            options = SendOptions(
                channelType: .guild, channelId: channel.channelId,
                replyToMessageId: replyToMessageId)
        }
        lock.lock()
        sendSeq += 1
        let seq = sendSeq
        lock.unlock()
        // Unique per message (monotonic within the process): the queue's
        // clientId dedupe only covers duplicate enqueues; no content hash as
        // in the blueprint (two consecutive identical messages would be
        // falsely treated as duplicates).
        let clientId = "\(userId)#\(seq)"
        return pipeline.send(options: options, content: content)
            .handle { [weak self] resp, err in
                guard let self = self else { return .failed("service released") }
                if let err = err {
                    if let requestError = err as? RequestError {
                        switch requestError.kind {
                        case .closed:
                            guard self.queue.enqueue(
                                clientId: clientId, options: options, content: content)
                            else {
                                return .failed("offline queue rejected the entry")
                            }
                            self.emit(.offlineQueued(content: content))
                            return .queuedOffline
                        case .blocked:
                            return .blocked(requestError.message ?? "blocked")
                        default:
                            return .failed(requestError.message ?? "send failed")
                        }
                    }
                    if let argumentError = err as? ChirpArgumentError {
                        return .failed(argumentError.message)
                    }
                    return .failed(String(describing: err))
                }
                guard let resp = resp else { return .failed("no response") }
                if resp.code == .ok {
                    self.sessions.recordOutgoing(
                        key: channel.key, peerId: channel.peerId,
                        content: content, timestamp: self.now())
                    return .sent
                }
                return .rejected(resp.code)
            }
    }

    /// Local history for the channel (pipeline store, newest first; includes
    /// the archive copy on the send side). A bad key (logout race / broken
    /// structure) returns empty rather than guessing a channel.
    public func history(key: String, limit: Int = 200) -> [Chirp_Chat_ChatMessage] {
        guard let channel = SessionChannel(key: key, selfId: userId) else { return [] }
        return pipeline.loadHistory(
            channelType: channel.channelType,
            channelId: channel.channelId,
            limit: limit)
    }

    /// Open the conversation: clear unread on both the store surface and the
    /// index surface. Bad key is a no-op.
    public func markRead(key: String) {
        guard let channel = SessionChannel(key: key, selfId: userId) else { return }
        pipeline.markRead(
            channelType: channel.channelType,
            channelId: channel.channelId)
        sessions.markRead(key: key)
    }

    /// Session index (data plane for the shell's list / unread).
    public let sessions: SessionIndex
    /// Data plane for quick reactions and typing state (P4a).
    public let reactions: ReactionIndex
    public let typists: TypingIndex
    /// Multi-device presence data plane (P4b): login list + DEVICES_PRESENCE_NOTIFY in the same slot.
    public let devices: OnlineDeviceIndex
    /// Friend roster data plane (P4c): server-authoritative, GET_FRIEND_LIST full table + three notifies.
    public let friends: FriendIndex
    /// Peer presence data plane (P4c): PRESENCE_NOTIFY increments + GET_PRESENCE batches.
    public let presence: PresenceIndex
    /// Group roster data plane (P4e): server-authoritative, GET_USER_GROUPS full table + group-notify re-pull.
    public let groups: GroupIndex
    /// Group alias snapshot (alias batch): whole-group rebuild from roster
    /// rows + single-point folds from 2124 notifies; rendered by both the
    /// member rows and group-chat sender names.
    public let aliases: GroupAliasIndex

    // ---- Reactions / typing / server history (P4a) ---------------------------

    /// Add a reaction to a message (the request userID must be the logged-in
    /// identity — the server's SameUser guard). On ok with an aggregate, the
    /// aggregate overwrites the local slot; failures pass the code through.
    public func addReaction(
        messageId: String, emoji: String
    ) -> Promise<Chirp_Common_ErrorCode> {
        var request = Chirp_Chat_AddReactionRequest()
        request.messageID = messageId
        request.userID = userId
        request.emoji = emoji
        return conn.request(spec: MsgSpecs.addReaction, body: request)
            .map { [weak self] resp in
                if let self = self, resp.code == .ok, resp.hasReaction {
                    self.reactions.applyAggregate(
                        messageId: messageId, reaction: resp.reaction, selfId: self.userId)
                    self.emit(.reactionChanged(messageId: messageId))
                }
                return resp.code
            }
    }

    /// Withdraw my own reaction. The RESP carries no aggregate and the notify
    /// excludes the operator — decrement locally (same as web removeReaction);
    /// failures pass the code through.
    public func removeReaction(
        messageId: String, emoji: String
    ) -> Promise<Chirp_Common_ErrorCode> {
        var request = Chirp_Chat_RemoveReactionRequest()
        request.messageID = messageId
        request.userID = userId
        request.emoji = emoji
        return conn.request(spec: MsgSpecs.removeReaction, body: request)
            .map { [weak self] resp in
                if let self = self, resp.code == .ok {
                    self.reactions.record(
                        messageId: messageId, emoji: emoji,
                        userId: self.userId, added: false, selfId: self.userId)
                    self.emit(.reactionChanged(messageId: messageId))
                }
                return resp.code
            }
    }

    /// Report typing state (fire-and-forget; 2208 has no REQ/RESP pairing;
    /// start throttling is the shell's job — same 3s first-report interval as
    /// the web, with an extra stop when sending or clearing). The channel type
    /// is provided by the caller — group typing indicators must carry GUILD
    /// (same as web sendTyping).
    public func sendTyping(
        channelType: Chirp_Chat_ChannelType, channelId: String, isTyping: Bool
    ) {
        var indicator = Chirp_Chat_TypingIndicator()
        indicator.channelID = channelId
        indicator.channelType = channelType
        indicator.userID = userId
        // In dev there is no nickname surface, so the display name = userId
        // (same as web sendTyping).
        indicator.username = userId
        indicator.isTyping = isTyping
        indicator.timestamp = now()
        try? conn.send(msgId: .typingIndicatorNotify, body: [UInt8](indicator.serializedData()))
    }

    /// Pull the server-side channel history (the source of truth after a
    /// cross-device switch or reinstall; the store surface only holds this
    /// session's memory). Passing the timestamp of the last message of an
    /// earlier page as `beforeTimestamp` pages further back (0 = the newest
    /// page, same as web loadHistory); the shell dedupes by messageID and
    /// merges into the display list. A bad key (logout race / broken
    /// structure) fails outright rather than guessing a channel.
    public func loadServerHistory(
        key: String, limit: Int32 = 50, beforeTimestamp: Int64 = 0
    ) -> Promise<Chirp_Chat_GetHistoryResponse> {
        guard let channel = SessionChannel(key: key, selfId: userId) else {
            return Promise.failed(ChirpArgumentError("bad session key"))
        }
        var request = Chirp_Chat_GetHistoryRequest()
        request.userID = userId
        request.channelType = channel.channelType
        request.channelID = channel.channelId
        request.beforeTimestamp = beforeTimestamp
        request.limit = limit
        return conn.request(spec: MsgSpecs.getHistory, body: request)
    }

    // ---- Internal wiring ------------------------------------------------------

    /// Server notifies for reactions/typing (P4a, aligned with the web's
    /// pure-notify-driven contract — history messages are not backfilled
    /// with reactions). Bad bodies are dropped without harming the link.
    private func wireReactionNotifies(
        reactions: ReactionIndex, typists: TypingIndex
    ) -> () -> Void {
        let offAdded = conn.onNotify(msgId: .reactionAddedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Chat_ReactionAddedNotify(serializedBytes: Data(body))
            else { return }
            reactions.record(
                messageId: notify.messageID, emoji: notify.emoji,
                userId: notify.userID, added: true, selfId: self.userId)
            self.emit(.reactionChanged(messageId: notify.messageID))
        }
        let offRemoved = conn.onNotify(msgId: .reactionRemovedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Chat_ReactionRemovedNotify(serializedBytes: Data(body))
            else { return }
            reactions.record(
                messageId: notify.messageID, emoji: notify.emoji,
                userId: notify.userID, added: false, selfId: self.userId)
            self.emit(.reactionChanged(messageId: notify.messageID))
        }
        let offTyping = conn.onNotify(msgId: .typingIndicatorNotify) { [weak self] body in
            guard let self = self,
                let indicator = try? Chirp_Chat_TypingIndicator(serializedBytes: Data(body))
            else { return }
            typists.record(indicator, selfId: self.userId)
            self.emit(
                .typing(
                    channelId: indicator.channelID,
                    userId: indicator.userID,
                    isTyping: indicator.isTyping))
        }
        return {
            offAdded()
            offRemoved()
            offTyping()
        }
    }

    /// DEVICES_PRESENCE_NOTIFY → presence index (the server pushes this to
    /// the account's other online sessions; the login list is in
    /// onLoginDevices). Bad bodies are dropped without harming the link.
    private func wireDevicesNotifies(devices: OnlineDeviceIndex) -> () -> Void {
        conn.onNotify(msgId: .devicesPresenceNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Auth_DevicesPresenceNotify(serializedBytes: Data(body))
            else { return }
            devices.apply(notify.devices, nowMs: self.now())
            self.emit(.devicesChanged)
        }
    }

    /// PRESENCE_NOTIFY / FRIEND_*_NOTIFY → the two social indexes. The server
    /// broadcasts PRESENCE_NOTIFY to friends and targets
    /// FRIEND_REQUEST/ACCEPTED/REMOVED at the parties involved; bad bodies are
    /// dropped without harming the link. ACCEPTED carries the **other** side's
    /// id (symmetric for both parties), same as the web — locally accepting
    /// relies on this notify to fill the roster, not on the response.
    private func wireSocialNotifies(
        friends: FriendIndex, presence: PresenceIndex
    ) -> () -> Void {
        let offPresence = conn.onNotify(msgId: .presenceNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Social_PresenceNotify(serializedBytes: Data(body))
            else { return }
            presence.set(
                notify.userID, status: notify.status,
                statusMessage: notify.statusMessage, atMs: self.now())
            self.emit(.presenceChanged)
        }
        let offRequest = conn.onNotify(msgId: .friendRequestNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Social_FriendRequestNotify(serializedBytes: Data(body))
            else { return }
            friends.addPendingIn(
                requestId: notify.requestID, fromUserId: notify.fromUserID)
            self.emit(.friendRequestArrived(
                fromUserId: notify.fromUserID,
                fromUsername: notify.fromUsername,
                message: notify.message,
                timestampMs: notify.timestamp))
            self.emit(.friendsChanged)
        }
        let offAccepted = conn.onNotify(msgId: .friendAcceptedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Social_FriendAcceptedNotify(serializedBytes: Data(body))
            else { return }
            friends.addFriend(notify.userID)
            self.emit(.friendsChanged)
        }
        let offRemoved = conn.onNotify(msgId: .friendRemovedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Social_FriendRemovedNotify(serializedBytes: Data(body))
            else { return }
            friends.removeFriend(notify.userID)
            // The person is gone from the roster, so their presence snapshot
            // is invalidated too (keeping it would only go stale).
            presence.remove(notify.userID)
            self.emit(.friendsChanged)
        }
        return {
            offPresence()
            offRequest()
            offAccepted()
            offRemoved()
        }
    }

    /// Server notifies for roster/member changes (P4e, aligned with the web's
    /// notify → re-pull contract: JOINED/LEFT/UPDATED re-pull the full table,
    /// and 2120 only does a local double removal when **I** am the one kicked).
    /// Issuing another request from a notify is safe — the connection lock is
    /// recursive and the response lands asynchronously, same fire-and-forget
    /// as the web notify handler. Bad bodies are dropped without harming the
    /// link.
    private func wireGroupNotifies() -> () -> Void {
        let offJoined = conn.onNotify(msgId: .groupMemberJoinedNotify) { [weak self] _ in
            _ = self?.refreshGroups()
        }
        let offLeft = conn.onNotify(msgId: .groupMemberLeftNotify) { [weak self] _ in
            _ = self?.refreshGroups()
        }
        let offUpdated = conn.onNotify(msgId: .groupUpdatedNotify) { [weak self] _ in
            _ = self?.refreshGroups()
        }
        let offKicked = conn.onNotify(msgId: .groupMemberKickedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Chat_GroupMemberKickedNotify(serializedBytes: Data(body))
            else { return }
            guard notify.userID == self.userId else {
                // Someone else was kicked: re-pull the roster (memberCount changed).
                _ = self.refreshGroups()
                return
            }
            // I was kicked: the server has authoritatively removed me, so
            // remove locally in both places and emit dropped for the shell
            // to close any open chat surface (same as web onKickedNotify).
            let key = SessionChannel.group(notify.groupID).key
            self.groups.remove(groupId: notify.groupID)
            self.aliases.remove(groupId: notify.groupID)
            self.sessions.remove(key: key)
            self.emit(.sessionDropped(key: key, reason: .kicked))
            self.emit(.groupsChanged)
        }
        // 2252 mute-state change: bad bodies are dropped without harming the
        // link; a valid one re-pulls the full table (the member row's
        // mutedUntilTs comes with the roster, same as web
        // onGroupMemberMutedUpdated).
        let offMuted = conn.onNotify(msgId: .groupMemberMutedNotify) { [weak self] body in
            guard let self = self,
                (try? Chirp_Chat_GroupMemberMutedNotify(serializedBytes: Data(body))) != nil
            else { return }
            _ = self.refreshGroups()
        }
        // 2124 group alias change: bad bodies are dropped; a valid one folds
        // the snapshot (empty string = clear), emits the event, then
        // re-pulls the full table for member rows (same dual path as web
        // onGroupMemberAliasUpdated).
        let offAlias = conn.onNotify(msgId: .groupMemberAliasUpdatedNotify) { [weak self] body in
            guard let self = self,
                let notify = try? Chirp_Chat_GroupMemberAliasUpdatedNotify(serializedBytes: Data(body))
            else { return }
            self.aliases.fold(groupId: notify.groupID, userId: notify.userID, alias: notify.alias)
            self.emit(.groupAliasChanged(groupId: notify.groupID))
            _ = self.refreshGroups()
        }
        return {
            offJoined()
            offLeft()
            offUpdated()
            offKicked()
            offMuted()
            offAlias()
        }
    }

    // ---- Friend / presence request surface (P4c, same fields as web social_api.ts) ----

    /// Pull the friend roster (swap in the whole table) and, along the way,
    /// pending requests; returns the roster's code. Failure on the pending
    /// path is silent — a usable roster makes the panel usable, and requests
    /// come through a separate .friendsChanged.
    @discardableResult
    public func refreshFriends() -> Promise<Chirp_Common_ErrorCode> {
        let pending = Chirp_Social_GetPendingRequestsRequest.with { $0.userID = userId }
        _ = conn.request(spec: MsgSpecs.getPendingRequests, body: pending)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return false }
                self.friends.replacePendingIn(
                    resp.requests.map {
                        .init(requestId: $0.requestID, fromUserId: $0.fromUserID)
                    })
                self.emit(.friendsChanged)
                return true
            }

        let list = Chirp_Social_GetFriendListRequest.with {
            $0.userID = userId
            $0.limit = 0  // 0 = unpaged; the demo stack takes everything at once
            $0.offset = 0
        }
        return conn.request(spec: MsgSpecs.getFriendList, body: list)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return Chirp_Common_ErrorCode.internalError }
                self.friends.replaceFriends(resp.friends.map(\.userID))
                self.emit(.friendsChanged)
                return resp.code
            }
    }

    /// Batch-pull peer presence (called when the roster / session list enters
    /// the panel); an empty id list returns ok immediately with no frame sent.
    @discardableResult
    public func pullPresence(of userIds: [String]) -> Promise<Chirp_Common_ErrorCode> {
        let ids = userIds.filter { !$0.isEmpty && $0 != userId }
        guard !ids.isEmpty else {
            return Promise<Chirp_Common_ErrorCode>.completed(.ok)
        }
        let request = Chirp_Social_GetPresenceRequest.with { $0.userIds = ids }
        return conn.request(spec: MsgSpecs.getPresence, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return Chirp_Common_ErrorCode.internalError }
                let atMs = self.now()
                for info in resp.presences {
                    self.presence.set(
                        info.userID, status: info.status,
                        statusMessage: info.statusMessage, atMs: atMs)
                }
                self.emit(.presenceChanged)
                return resp.code
            }
    }

    /// Change my own presence (broadcast to friends). An empty statusMessage
    /// clears it.
    @discardableResult
    public func setPresence(
        _ status: Chirp_Social_PresenceStatus, statusMessage: String = ""
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Social_SetPresenceRequest.with {
            $0.userID = userId
            $0.status = status
            $0.statusMessage = statusMessage
        }
        return conn.request(spec: MsgSpecs.setPresence, body: request)
            .map { resp in resp.code }
    }

    /// Send a friend request. Success only records the local outgoing entry
    /// (whether the other side receives it is decided by the server's notify),
    /// same as the web.
    @discardableResult
    public func addFriend(
        targetUserId: String, message: String = ""
    ) -> Promise<Chirp_Common_ErrorCode> {
        guard !targetUserId.isEmpty, targetUserId != userId else {
            return Promise<Chirp_Common_ErrorCode>.completed(.invalidParam)
        }
        let request = Chirp_Social_AddFriendRequest.with {
            $0.userID = userId
            $0.targetUserID = targetUserId
            $0.message = message
        }
        return conn.request(spec: MsgSpecs.addFriend, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                self.friends.addPendingOut(targetUserId)
                self.emit(.friendsChanged)
                return resp.code
            }
    }

    /// Accept / decline an incoming request. On a successful response it is
    /// dequeued; the roster is filled in by the ACCEPTED notify.
    @discardableResult
    public func respondToRequest(
        requestId: String, accept: Bool
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Social_FriendRequestAction.with {
            $0.userID = userId
            $0.requestID = requestId
            $0.accept = accept
        }
        return conn.request(spec: MsgSpecs.friendRequestAction, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                self.friends.resolvePending(requestId: requestId)
                self.emit(.friendsChanged)
                return resp.code
            }
    }

    /// Remove a friend (symmetric and idempotent on the server); remove
    /// locally in step, and the peer is notified via notify.
    @discardableResult
    public func removeFriend(
        targetUserId: String
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Social_RemoveFriendRequest.with {
            $0.userID = userId
            $0.friendUserID = targetUserId
        }
        return conn.request(spec: MsgSpecs.removeFriend, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                self.friends.removeFriend(targetUserId)
                self.emit(.friendsChanged)
                return resp.code
            }
    }

    // ---- Group request surface (P4e, same fields as web chat_api.ts) ---------

    /// Pull the group roster (swap in the whole table) and create a
    /// preview-less session row for each group; returns the roster code.
    /// Same as web refreshGroups: the roster arrives first, and previews are
    /// filled in by message bookkeeping.
    @discardableResult
    public func refreshGroups() -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Chat_GetUserGroupsRequest.with {
            $0.userID = userId
            $0.limit = 0  // 0 = unpaged; the demo stack takes everything at once
            $0.offset = 0
        }
        return conn.request(spec: MsgSpecs.getUserGroups, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return Chirp_Common_ErrorCode.internalError }
                let entries = resp.groups.map { GroupIndex.Entry(info: $0) }
                self.groups.replace(entries)
                for entry in entries { self.sessions.ensureGroup(groupId: entry.groupId) }
                // After swapping in the whole table, prune group rows no
                // longer in the roster — rows follow the roster (the web
                // derives session rows from the group store the same way):
                // groups removed from or dissolved leave no ghost rows
                // (unread counts included).
                let liveGroupIds = Set(entries.map(\.groupId))
                for summary in self.sessions.summaries()
                where summary.kind == .group && !liveGroupIds.contains(summary.peerId) {
                    self.sessions.remove(key: summary.key)
                }
                self.emit(.groupsChanged)
                return resp.code
            }
    }

    /// Create a group; on success refresh the roster once more (same order as
    /// web createGroup). Returns the group id — failure (including a server
    /// rejection) returns an empty string, from which the shell renders its
    /// group-creation-failed text.
    public func createGroup(name: String, description: String = "") -> Promise<String> {
        guard !name.isEmpty else { return Promise.completed("") }
        let request = Chirp_Chat_CreateGroupRequest.with {
            $0.creatorID = userId
            $0.groupName = name
            $0.description_p = description
        }
        return conn.request(spec: MsgSpecs.createGroup, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else { return "" }
                _ = self.refreshGroups()
                return resp.groupID
            }
    }

    /// Invite someone to a group; on success refresh the roster (member count
    /// and roster arrive via both the notify and re-pull paths, same as web).
    @discardableResult
    public func inviteToGroup(
        groupId: String, targetUserId: String
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Chat_InviteToGroupRequest.with {
            $0.inviterID = userId
            $0.groupID = groupId
            $0.targetUserID = targetUserId
        }
        return conn.request(spec: MsgSpecs.inviteToGroup, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                _ = self.refreshGroups()
                return resp.code
            }
    }

    /// Owner removes a member (the server validates ownership); on success
    /// refresh the roster. Removing oneself is not done here — that goes
    /// through the 2120 kick notify path.
    @discardableResult
    public func kickMember(
        groupId: String, targetUserId: String
    ) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Chat_KickMemberRequest.with {
            $0.requesterID = userId
            $0.groupID = groupId
            $0.targetUserID = targetUserId
        }
        return conn.request(spec: MsgSpecs.kickMember, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                _ = self.refreshGroups()
                return resp.code
            }
    }

    /// Leave a group. The server sends no MEMBER_LEFT notify to the actor
    /// (the operator knows), so on success remove locally in both places:
    /// the roster and the session row, and emit sessionDropped(.left) for the
    /// shell to close any open chat surface (same local clear as web
    /// leaveGroup).
    @discardableResult
    public func leaveGroup(groupId: String) -> Promise<Chirp_Common_ErrorCode> {
        let request = Chirp_Chat_LeaveGroupRequest.with {
            $0.userID = userId
            $0.groupID = groupId
        }
        return conn.request(spec: MsgSpecs.leaveGroup, body: request)
            .handle { [weak self] resp, err in
                guard let self = self, err == nil, let resp = resp, resp.code == .ok
                else {
                    return err == nil
                        ? (resp?.code ?? Chirp_Common_ErrorCode.internalError)
                        : Chirp_Common_ErrorCode.internalError
                }
                let key = SessionChannel.group(groupId).key
                self.groups.remove(groupId: groupId)
                self.aliases.remove(groupId: groupId)
                self.sessions.remove(key: key)
                self.emit(.sessionDropped(key: key, reason: .left))
                self.emit(.groupsChanged)
                return resp.code
            }
    }

    /// Group mute (MODERATOR+, 2250/2251): seconds=0 unmutes; the server
    /// enforces the 30-day cap. Returns the raw response — the shell branches
    /// its text on the code (same as loadGroupMembers); on success the
    /// member row's mutedUntilTs badge refreshes via the 2252 notify → re-pull
    /// path, and since the operator is excluded from the fan-out there is no
    /// re-pull here (same as web setGroupMute).
    public func setGroupMute(
        groupId: String, targetUserId: String, seconds: Int64
    ) -> Promise<Chirp_Chat_SetGroupMuteResponse> {
        let request = Chirp_Chat_SetGroupMuteRequest.with {
            $0.groupID = groupId
            $0.targetUserID = targetUserId
            $0.durationSec = seconds
        }
        return conn.request(spec: MsgSpecs.setGroupMute, body: request)
    }

    /// Group member list (for the panel; 0 = unpaged, same as web). Returns
    /// the raw response — the shell branches its text on the code. The ok
    /// response also rebuilds the group alias snapshot with the roster as the
    /// authority and emits the event (same fold as web loadGroupMembers;
    /// sender-name mapping data comes from here).
    public func loadGroupMembers(
        groupId: String
    ) -> Promise<Chirp_Chat_GetGroupMembersResponse> {
        let request = Chirp_Chat_GetGroupMembersRequest.with {
            $0.groupID = groupId
            $0.limit = 0
            $0.offset = 0
        }
        return conn.request(spec: MsgSpecs.getGroupMembers, body: request).map { [weak self] resp in
            if resp.code == .ok {
                self?.aliases.replace(
                    groupId: groupId,
                    members: resp.members.map { ($0.userID, $0.alias) })
                self?.emit(.groupAliasChanged(groupId: groupId))
            }
            return resp
        }
    }

    /// Set a group alias (2122/2123): the operator sets the target's in-group
    /// display alias; an empty string clears it. Returns the raw response —
    /// on success the snapshot refreshes via the 2124 notify fold (the
    /// operator is in the fan-out exclusion, so no local change here, same as
    /// web setMemberAlias).
    public func setMemberAlias(
        groupId: String, targetUserId: String, alias: String
    ) -> Promise<Chirp_Chat_SetMemberAliasResponse> {
        let request = Chirp_Chat_SetMemberAliasRequest.with {
            $0.groupID = groupId
            $0.targetUserID = targetUserId
            $0.alias = alias
        }
        return conn.request(spec: MsgSpecs.setMemberAlias, body: request)
    }

    /// Message search (2248/2249): keyword is required (an empty string
    /// short-circuits to INVALID_PARAM with no frame sent, same as web);
    /// an empty channelId = everything visible to the requester; limit 0 /
    /// omitted = 20, server-clamped to [1,50]. Returns the raw response
    /// (matches/hasMore for the shell's paged rendering).
    public func searchMessages(
        keyword: String,
        channelId: String = "",
        contentTypes: [Int32] = [],
        beforeTimestamp: Int64 = 0,
        beforeMessageId: String = "",
        limit: Int32 = 20
    ) -> Promise<Chirp_Chat_SearchMessageResponse> {
        guard !keyword.isEmpty else {
            var rejected = Chirp_Chat_SearchMessageResponse()
            rejected.code = .invalidParam
            return Promise.completed(rejected)
        }
        let request = Chirp_Chat_SearchMessageRequest.with {
            $0.keyword = keyword
            $0.channelID = channelId
            $0.contentTypes = contentTypes
            $0.beforeTimestamp = beforeTimestamp
            $0.beforeMessageID = beforeMessageId
            $0.limit = limit
        }
        return conn.request(spec: MsgSpecs.searchMessages, body: request)
    }

    /// CHAT_MESSAGE_NOTIFY → MESSAGE_ACK (if the server gets no receipt
    /// within 10s it rolls the delivery back into offline hold). This
    /// subscription is registered before the pipeline's rendering
    /// subscription, so the receipt lands before rendering — same order as
    /// the blueprint's wireMessageAcks. Bad bodies are dropped without
    /// harming the link.
    private func wireMessageAcks() -> () -> Void {
        conn.onNotify(msgId: .chatMessageNotify) { [weak self] body in
            guard let self = self else { return }
            guard let message = try? Chirp_Chat_ChatMessage(serializedBytes: Data(body))
            else { return }
            var ack = Chirp_Chat_MessageAck()
            ack.messageID = message.messageID
            ack.userID = self.userId
            ack.receivedAt = self.now()
            try? self.conn.send(msgId: .messageAck, body: [UInt8](ack.serializedData()))
        }
    }

    private func replayOfflineQueue() {
        guard queue.size() > 0 else { return }
        queue.flush().onComplete { [weak self] outcome in
            if case .success(let confirmed) = outcome, confirmed > 0 {
                self?.emit(.offlineReplayed(count: confirmed))
            }
        }
    }
}

extension ChatSessionService: ChatEventListener {
    public func onConnectionStateChanged(_ state: ConnState) throws {
        lock.lock()
        stateBox = state
        lock.unlock()
        emit(.connectionStateChanged(state))
    }

    public func onLoginResult(_ code: Chirp_Common_ErrorCode, userId: String) throws {
        if code == .ok {
            // Lexicon delivery: fetch once right after a successful login;
            // failure is silent, the fallback lexicon stays in effect, and
            // later hot updates arrive via UPDATE_NOTIFY (sync already started).
            _ = sync.fetch()
            // Friend roster + presence: pull the full table once on login
            // (same as web friend_store). The roster arrives first, then
            // presence is batch-pulled per the roster; failures on both
            // paths are silent — an unavailable panel must not affect the
            // login terminal state, and notifies will catch up later.
            _ = refreshFriends().flatMap { [weak self] _ -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self else { return Promise.completed(.ok) }
                return self.pullPresence(of: self.friends.friends())
            }
            // Group roster bootstrap: pull the full table once on login —
            // otherwise a re-login loses the groups (same as the web ChatPage
            // mount; relying only on create/invite notifies would miss some).
            // Failure is silent, notifies will catch up later.
            _ = refreshGroups()
            emit(.loginSucceeded)
        } else {
            emit(.loginRejected(code))
        }
    }

    public func onKicked(reason: String) throws {
        emit(.kicked(reason: reason))
    }

    public func onMessageReceived(_ message: Chirp_Chat_ChatMessage) throws {
        sessions.recordIncoming(message)
        emit(.messageReceived(message))
    }

    /// The login response's initial device list (the server already excluded
    /// this session): into the index, same slot as a notify.
    public func onLoginDevices(_ devices: [Chirp_Auth_DevicePresence]) throws {
        guard !devices.isEmpty else { return }
        self.devices.apply(devices, nowMs: now())
        emit(.devicesChanged)
    }
}
