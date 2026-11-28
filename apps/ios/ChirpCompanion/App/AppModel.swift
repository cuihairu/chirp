import ChirpAppCore
import ChirpProtos
import ChirpProtocol
import SwiftUI
import UIKit
import UserNotifications

/// Shell state machine (P2: real wiring). Login → conversation list → DM
/// send/receive all go through ChatSessionService; service events call back
/// on the connection thread and uniformly hop to the main thread via
/// `Task { @MainActor }` before writing to @Published.
@MainActor
final class AppModel: ObservableObject {
    @Published var draft = LoginDraft()
    @Published private(set) var phase: AppPhase = .loggedOut
    /// Connection banner: transients such as reconnect after a drop or a
    /// kick; nil = nothing.
    @Published var connectionBanner: String?
    /// Transient toast (offline enqueue/replay/send failure); cleared by the
    /// view after display.
    @Published var toast: String?
    @Published private(set) var sessionSummaries: [SessionIndex.Summary] = []
    /// Messages of the currently open conversation (old → new, render order).
    @Published private(set) var chatMessages: [Chirp_Chat_ChatMessage] = []
    /// Reaction snapshot for displayed messages (P4a: messageId → tallies;
    /// event-driven refresh).
    @Published private(set) var reactionSummaries: [String: [ReactionIndex.Tally]] = [:]
    /// Peers typing within the TTL in the current conversation (P4a; 6s
    /// expiry is backstopped by the sweep task).
    @Published private(set) var typingPeers: [String] = []
    /// Multi-device online mirror (P4b: login list + notify, one slot per
    /// platform).
    @Published private(set) var onlineDevices: [OnlineDeviceIndex.Entry] = []
    /// Registered-device list from the device plane (P4b: GET_USER_DEVICES,
    /// fetched once the plane is ready).
    @Published var registeredDevices: [Chirp_AppNotification_DeviceInfo] = []
    /// Fallback text for the device list (plane not registered / fetch
    /// failed; nil = nothing).
    @Published var devicesPanelNotice: String?
    /// Friends roster + presence (P4c: view rows derived from FriendIndex /
    /// PresenceIndex).
    @Published var socialFriends: [SocialFriendRow] = []
    /// Incoming requests awaiting my action (accumulated from
    /// FRIEND_REQUEST_NOTIFY).
    @Published var pendingRequests: [FriendIndex.PendingIn] = []
    /// Requests I sent, awaiting the peer's confirmation (local only, lost
    /// on refresh — the server has no outgoing-query API).
    @Published var pendingOutIds: [String] = []
    /// My own presence (P4c: changeable in the panel, online by default at
    /// login).
    @Published var myPresence: Chirp_Social_PresenceStatus = .online
    /// Fallback text for the social panel (roster/presence fetch failed; nil
    /// = nothing).
    @Published var socialPanelNotice: String?
    /// Party snapshot (P4d; nil = not in a party, refreshed by events).
    @Published var partySnapshot: PartyIndex.Snapshot?
    /// Incoming party invites I received (accumulated from INVITE_NOTIFY,
    /// deduped by inviteId).
    @Published var partyInvites: [PartyIndex.Invite] = []
    /// Voice room mirror (P4d; nil = not in a room).
    @Published var voiceRoom: VoiceIndex.RoomSnapshot?
    /// Game online status (P4d; nil = plane unavailable, panel degrades).
    @Published var gamePresenceState: GamePresenceIndex.State?
    /// Fallback text for the party/voice planes (login rejected/failed; nil
    /// = nothing).
    @Published var planesNotice: String?
    /// Group roster mirror (P4e: full GET_USER_GROUPS table + re-pull on
    /// group notify).
    @Published var groupRoster: [GroupIndex.Entry] = []
    /// Member list for the current group panel (P4e: pulled when the panel
    /// opens, re-pulled after actions).
    @Published var groupMembers: [Chirp_Chat_GroupMember] = []
    /// Fallback text for the group panel (member fetch failed; nil =
    /// nothing).
    @Published var groupPanelNotice: String?
    /// Group-alias snapshot revision: incremented on the main thread when
    /// .groupAliasChanged lands. The revision has no readers; it is purely a
    /// re-render signal — the @Published change fires objectWillChange, and
    /// after the shell view re-evaluates its body it reads the new
    /// attribution from the service.aliases snapshot.
    @Published private(set) var aliasRevision = 0
    /// History paging (P4e): whether the server has an earlier page / a
    /// paging request is in flight.
    @Published private(set) var chatHasMore = false
    @Published private(set) var chatHistoryLoading = false
    /// Notification center feed (draft 04): client-side real-time
    /// aggregation, starting at this login and cleared on logout. The
    /// protocol surface has no server-side notification history — the view
    /// says so plainly and does not pretend to be a stored inbox.
    @Published private(set) var notificationFeed: [NotifItem] = []
    @Published private(set) var feedUnreadCount = 0
    /// Channel key currently on display: messages landing here do not enter
    /// the feed (gray suppression).
    private var visibleChannelKey: String?
    /// IDs of party invites already in the feed (deduped by inviteId,
    /// cleared when dequeued); internal — the mirror rebuild in
    /// AppModel+Planes.swift reads and writes it.
    var feedSeenInvites: Set<String> = []
    /// Currently open conversation (key-addressed; DM and group share it,
    /// counterpart of the web activeChannelKey).
    private(set) var activeChannel: SessionChannel?
    /// Navigation request (key-addressed): set by the friends panel / new
    /// chat entry / successful group creation, cleared after SessionsView
    /// consumes it (the navigation stack belongs to that view, this layer
    /// only issues requests).
    @Published var pendingChatKey: String?
    /// Notification center deep link: friends/party panel request (draft
    /// 04), cleared after SessionsView consumes it.
    enum NotifTab: String { case friends, party }
    @Published var notifTabRequest: NotifTab?
    /// Stack-pop request (kick/leave closes the open chat surface; the chat
    /// view lives in the navigation stack and this layer cannot close the
    /// stack, so SessionsView pops it empty). Monotonically increasing,
    /// driven by onChange.
    @Published private(set) var chatDismissToken = 0

    /// Typing-report throttling (same as the web ChatWindow: a start at
    /// least every 3s, auto-stop 5s after the last keystroke, stop on send,
    /// and no trigger on an empty string). Serialized on the main actor; no
    /// locks.
    private var typingLastStartAt: Date?
    private var typingStopTask: Task<Void, Never>?
    private var typingSweepTask: Task<Void, Never>?

    /// Device identity (generated once and persisted); shown on the login
    /// surface.
    let deviceId: String
    var service: ChatSessionService?
    /// Device-plane (app_gateway 5201) registration service and the host
    /// snapshot used for this login.
    var devicePlane: DevicePlaneService?
    /// Party/voice planes (P4d: party 7501 / voice 9001, each with its own
    /// connection; failures degrade silently — chat continues when the
    /// socket is unavailable).
    var partyPlane: PartyPlaneService?
    var voicePlane: VoicePlaneService?
    var loginHost: HostConfig?

    /// Staged deep link from a push tap (P5): when tapped while logged out,
    /// staged here then applied as pendingChatKey after login succeeds; a
    /// logout/kick does not swallow it (the tap was already consumed by the
    /// user, so the deep link still applies at next login — logout only
    /// clears pendingChatKey).
    private var pendingPushRoute: String?

    init() {
        // UserDefaults closures wired into DeviceIdentity (key matches web
        // and Android).
        let identity = DeviceIdentity(
            load: { UserDefaults.standard.string(forKey: Self.deviceIdKey) },
            save: { UserDefaults.standard.set($0, forKey: Self.deviceIdKey) })
        deviceId = identity.ensureDeviceId()
        // Landing point for the notification surface: foreground
        // presentation verdicts and tap deep-links cross in via the
        // AppDelegate static bridge (willPresent/didReceive read this after
        // hopping to the main thread).
        AppDelegate.model = self
    }

    // ---- Login / logout -----------------------------------------------------------

    func loginTapped() {
        guard phase == .loggedOut, draft.isValid,
            let host = HostConfig.resolve(draft.host)
        else { return }
        let userId = draft.normalizedUserId
        loginHost = host
        connectionBanner = "连接中…"
        // One service instance per login (same as the blueprint: discarded on
        // failure, a new one on next login).
        let service = ChatSessionService(
            userId: userId,
            deviceId: deviceId,
            chatUrl: host.chatUrl.absoluteString,
            transportFactory: { DarwinWsTransport(url: $0) },
            sessionSnapshot: Self.sessionSnapshotIO(for: userId),
            emit: { [weak self] event in
                Task { @MainActor in self?.handle(event) }
            })
        self.service = service
        service.login().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self, self.service === service else { return }
                // The normal terminal path lands via .loginSucceeded /
                // .loginRejected events; this only backs up a
                // connection-layer failure (open failure/timeout, etc.).
                if case .failure(let err) = outcome {
                    self.tearDownService()
                    self.connectionBanner = nil
                    self.toast = "连接失败:\(err.localizedDescription)"
                }
            }
        }
    }

    func logoutTapped() {
        tearDownService()
    }

    private func tearDownService() {
        service?.logout()
        service = nil
        devicePlane?.shutdown()
        devicePlane = nil
        partyPlane?.shutdown()
        partyPlane = nil
        voicePlane?.shutdown()
        voicePlane = nil
        AppDelegate.tokenSink = nil
        phase = .loggedOut
        activeChannel = nil
        pendingChatKey = nil
        chatMessages = []
        sessionSummaries = []
        reactionSummaries = [:]
        onlineDevices = []
        registeredDevices = []
        devicesPanelNotice = nil
        socialFriends = []
        pendingRequests = []
        pendingOutIds = []
        myPresence = .online
        socialPanelNotice = nil
        partySnapshot = nil
        partyInvites = []
        voiceRoom = nil
        gamePresenceState = nil
        planesNotice = nil
        groupRoster = []
        groupMembers = []
        groupPanelNotice = nil
        chatHasMore = false
        chatHistoryLoading = false
        notificationFeed = []
        feedUnreadCount = 0
        visibleChannelKey = nil
        clearTypingState()
        connectionBanner = nil
    }

    // ---- Event handling ------------------------------------------------------------

    private func handle(_ event: ChatServiceEvent) {
        switch event {
        case .connectionStateChanged(let state):
            switch state {
            case .waitingReconnect:
                connectionBanner = "连接断开,重连中…"
            case .connected:
                if phase.isloggedIn { connectionBanner = nil }
            case .kicked:
                break
            default:
                break
            }
        case .loginSucceeded:
            phase = .loggedIn(userId: service?.userId ?? "")
            connectionBanner = nil
            // Staged push-tap deep link (P5, taps during login land here):
            // set pendingChatKey — consumed by either the onChange or
            // onAppear path before/after SessionsView mounts.
            if let route = pendingPushRoute {
                pendingPushRoute = nil
                pendingChatKey = route
            }
            refreshSessions()
            refreshGroupsRoster()
            startDeviceRegistration()
            startAuxiliaryPlanes()
            // Online to the world at login (friends can only then receive
            // PRESENCE_NOTIFY); a rejection is silent — the server does not
            // broadcast to non-friends, and chat is unaffected.
            setMyPresence(.online)
            rebuildSocial()
        case .loginRejected(let code):
            toast = "登录被拒:\(codeName(code))"
            tearDownService()
        case .kicked(let reason):
            toast = "已在别处登录,被踢下线(\(reason))"
            tearDownService()
        case .messageReceived(let message):
            refreshSessions()
            // Route by channel: group messages go to the 'g:' conversation,
            // DMs fold into a 'p:' key by sender — only those landing in the
            // currently open conversation are appended to the render; the
            // rest only update the list preview/unread.
            let channel: SessionChannel?
            switch message.channelType {
            case .guild:
                channel = message.channelID.isEmpty ? nil : .group(message.channelID)
            default:
                channel = message.senderID.isEmpty
                    ? nil : .dm(selfId: currentUserId, peerId: message.senderID)
            }
            if let channel, channel == activeChannel {
                chatMessages.append(message)
                service?.markRead(key: channel.key)
                refreshSessions()
            } else {
                feedFromMessage(message, channel: channel)
            }
        case .offlineQueued(let content):
            toast = "离线入队,重连后自动重放:\(content)"
        case .offlineReplayed(let count):
            toast = "离线重放 \(count) 条"
            refreshSessions()
        case .reactionChanged(let messageId):
            reactionSummaries[messageId] = service?.reactions.tallies(messageId: messageId) ?? []
        case .typing:
            // Scheduled sweep backstop (when the server's stop notification
            // is lost, TTL expiry still extinguishes the banner).
            scheduleTypingSweep()
            refreshTyping()
        case .friendRequestArrived(let fromUserId, let fromUsername, let message, let timestampMs):
            addFeed(
                NotifItem(
                    kind: .friend,
                    title: "好友申请 · \(fromUsername.isEmpty ? fromUserId : fromUsername)",
                    body: message.isEmpty ? "请求添加你为好友" : message,
                    timeMs: timestampMs > 0 ? timestampMs : Int64(Date().timeIntervalSince1970 * 1000)))
        case .devicesChanged:
            onlineDevices = service?.devices.entries() ?? []
        case .friendsChanged, .presenceChanged:
            rebuildSocial()
        case .groupsChanged:
            refreshSessions()
            refreshGroupsRoster()
        case .groupAliasChanged:
            // Snapshot folding and member-row re-pull already happen in the
            // service layer (2124 dual path); the shell's alias rendering
            // (attribution lines / quote summaries / member rows) reads the
            // service.aliases snapshot, so incrementing the revision here
            // triggers a re-render via objectWillChange and attribution
            // changes take effect immediately.
            aliasRevision += 1
        case .sessionDropped(let key, let reason):
            // Left a group / kicked: the data plane already cleared it in
            // the service, so refresh the mirrors here; if that conversation
            // is open, pop the stack back to the list (a kick shows one
            // toast, leaving a group goes through the action receipt).
            refreshSessions()
            refreshGroupsRoster()
            if activeChannel?.key == key {
                chatDismissToken += 1
                closeChat()
                if reason == .kicked { toast = "你已被移出该群组" }
            }
        }
    }

    // ---- Conversations / chat surface ------------------------------------------

    /// Request a hop to a peer's DM chat window (new chat / friends panel
    /// entry).
    func requestChat(peerId: String) {
        let peer = peerId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !peer.isEmpty, !currentUserId.isEmpty else { return }
        pendingChatKey = SessionChannel.dm(selfId: currentUserId, peerId: peer).key
    }

    /// Request a hop to a group's chat window (entry after successful group
    /// creation). The key lands directly in 'g:' form.
    func requestGroupChat(groupId: String) {
        guard !groupId.isEmpty else { return }
        pendingChatKey = SessionChannel.group(groupId).key
    }

    // ---- Notification center feed (draft 04) ----------------------------------

    /// Mark all as read (the notification center's "mark all read"): clear
    /// the unread count and keep the rows (there is no server history, so
    /// these rows are this session's record — deleting them deletes them for
    /// real).
    func markFeedRead() {
        feedUnreadCount = 0
    }

    func addFeed(_ item: NotifItem) {
        notificationFeed.insert(item, at: 0)
        if notificationFeed.count > Self.feedMax {
            notificationFeed.removeLast(notificationFeed.count - Self.feedMax)
        }
        feedUnreadCount += 1
    }

    /// Message → feed row (self / the currently open channel do not enter,
    /// same gate as Android's visibleChannel); when the session index has no
    /// such key (first DM) the title falls back to the peer id.
    private func feedFromMessage(
        _ message: Chirp_Chat_ChatMessage, channel: SessionChannel?
    ) {
        guard !message.senderID.isEmpty,
            message.senderID != currentUserId,
            let channel
        else { return }
        guard channel.key != visibleChannelKey else { return }
        let summary = sessionSummaries.first { $0.key == channel.key }
        let title: String
        switch channel.kind {
        case .group:
            title = summary.map(sessionTitle) ?? groupName(channel.channelId)
        case .dm:
            title = summary.map(sessionTitle) ?? channel.peerId
        }
        let body = String(data: message.content, encoding: .utf8) ?? ""
        addFeed(
            NotifItem(
                kind: .message,
                title: title,
                body: body.isEmpty ? "[无文本内容]" : body,
                timeMs: message.timestamp,
                channelKey: channel.key))
    }

    /// Conversation-row deletion (P6, swipe-to-delete on a list row): remove
    /// the row from the data plane and persist the snapshot in sync. Only
    /// the list row is removed, not the history (store/server both keep it),
    /// so a new message makes it reappear; group rows are not deletable —
    /// the roster bootstrap (ensureGroup) would rebuild them on the next
    /// refresh, so group removal goes through leave/kick.
    func deleteSessionTapped(key: String) {
        guard let service = service else { return }
        service.sessions.remove(key: key)
        refreshSessions()
    }

    /// Push-tap deep link (P5, arriving via AppDelegate.didReceive on the
    /// main thread): when logged in, set pendingChatKey directly
    /// (SessionsView consumes it for navigation); when logged out, stage it
    /// and apply after login succeeds. The key's shape has already passed
    /// PushRouteParser's structural gate, so only login state is branched
    /// here.
    func handlePushTap(channelKey: String) {
        if phase.isloggedIn {
            pendingChatKey = channelKey
        } else {
            pendingPushRoute = channelKey
        }
    }

    /// Open a conversation (key-addressed; DM and group share it). A bad key
    /// (logout race) is ignored.
    func openChat(key: String) {
        guard let channel = SessionChannel(key: key, selfId: currentUserId) else { return }
        activeChannel = channel
        visibleChannelKey = key
        chatHasMore = false
        chatHistoryLoading = false
        // The store surface (this session's memory) is newest-first → render
        // old-to-new; server history is merged asynchronously.
        chatMessages = (service?.history(key: key) ?? []).reversed()
        service?.markRead(key: key)
        refreshSessions()
        rebuildReactionSummaries()
        refreshTyping()
        loadServerHistory(key: key)
    }

    func closeChat() {
        activeChannel = nil
        visibleChannelKey = nil
        chatMessages = []
        reactionSummaries = [:]
        chatHasMore = false
        chatHistoryLoading = false
        clearTypingState()
    }

    /// Server channel history (the cross-device/reinstall source of truth,
    /// shared by DM/group) is merged with dedupe by messageID — the server
    /// version wins (truth with an id), while local id-less sender archive
    /// copies are kept. The first-page pull also carries hasMore (truth
    /// about the existence of an earlier page).
    private func loadServerHistory(key: String, beforeTimestamp: Int64 = 0) {
        guard let service = service else { return }
        if beforeTimestamp == 0 { chatHistoryLoading = true }
        service.loadServerHistory(key: key, beforeTimestamp: beforeTimestamp)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self, self.activeChannel?.key == key,
                        case .success(let resp) = outcome, resp.code == .ok
                    else {
                        // Failure / switched away: reset the in-flight flag
                        // (opening a new conversation resets it, this backstops
                        // a stuck button after a failed page).
                        self?.chatHistoryLoading = false
                        return
                    }
                    self.chatMessages = Self.mergedMessages(
                        local: self.chatMessages, server: resp.messages)
                    self.chatHasMore = resp.hasMore_p
                    self.chatHistoryLoading = false
                    self.rebuildReactionSummaries()
                }
            }
    }

    /// "Load earlier messages": page with the timestamp of the oldest
    /// displayed message as the cursor (same as the web loadEarlier).
    /// In-flight re-entry is handled by the button's disabled/loading
    /// states.
    func loadEarlierTapped() {
        guard let key = activeChannel?.key, !chatHistoryLoading, let oldest = chatMessages.first
        else { return }
        chatHistoryLoading = true
        loadServerHistory(key: key, beforeTimestamp: oldest.timestamp)
    }

    /// Dedupe merge: same id keeps the server version, local empty-id
    /// archive copies are kept, sorted ascending by timestamp.
    static func mergedMessages(
        local: [Chirp_Chat_ChatMessage], server: [Chirp_Chat_ChatMessage]
    ) -> [Chirp_Chat_ChatMessage] {
        var seen = Set<String>()
        var out: [Chirp_Chat_ChatMessage] = []
        for message in server where !message.messageID.isEmpty {
            if seen.insert(message.messageID).inserted { out.append(message) }
        }
        for message in local {
            if message.messageID.isEmpty || seen.insert(message.messageID).inserted {
                out.append(message)
            }
        }
        return out.sorted { $0.timestamp < $1.timestamp }
    }

    private func rebuildReactionSummaries() {
        guard let service = service else {
            reactionSummaries = [:]
            return
        }
        var next: [String: [ReactionIndex.Tally]] = [:]
        for message in chatMessages where !message.messageID.isEmpty {
            let tallies = service.reactions.tallies(messageId: message.messageID)
            if !tallies.isEmpty { next[message.messageID] = tallies }
        }
        reactionSummaries = next
    }

    func sendTapped(content: String, replyToMessageId: String = "") {
        guard let channel = activeChannel, let service = service,
            phase.isloggedIn, !content.isEmpty
        else { return }
        service.send(
            channel: channel, content: content, replyToMessageId: replyToMessageId
        ).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(.sent):
                    // Stop typing on send (same as the web send: clear the
                    // timer + send an extra stop).
                    self.stopTypingIndicator()
                    // The archive copy is already in the pipeline (save
                    // precedes the response), so just add a local render.
                    var message = Chirp_Chat_ChatMessage()
                    message.senderID = service.userId
                    message.channelType = channel.channelType
                    message.channelID = channel.channelId
                    if channel.kind == .dm { message.receiverID = channel.peerId }
                    message.content = Data(content.utf8)
                    message.timestamp = Int64(Date().timeIntervalSince1970 * 1000)
                    // The quote renders with the local copy (same value after
                    // server validation backfills it).
                    if !replyToMessageId.isEmpty { message.replyToMessageID = replyToMessageId }
                    if self.activeChannel == channel { self.chatMessages.append(message) }
                    self.refreshSessions()
                case .success(.queuedOffline):
                    break // the offline enqueue already has a toast event
                case .success(.blocked(let reason)):
                    self.toast = "已拦截:\(reason)"
                case .success(.rejected(let code)):
                    self.toast = "服务端拒绝:\(self.codeName(code))"
                case .success(.failed(let reason)):
                    self.toast = "发送失败:\(reason)"
                case .failure(let err):
                    self.toast = "发送失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Rebuild the conversation-list mirror (shared with the extension files
    /// after the split).
    func refreshSessions() {
        sessionSummaries = service?.sessions.summaries() ?? []
    }

    // ---- Typing reports / display (P4a) -----------------------------------------

    /// Input text changed (driven by ChatView onChange; an empty string does
    /// not trigger — the web semantics). Channel type follows the current
    /// conversation: DMs report PRIVATE, groups report GUILD (same as the
    /// web).
    func draftChanged(_ text: String) {
        guard !text.isEmpty, let channel = activeChannel, let service = service,
            phase.isloggedIn
        else { return }
        let channelType = channel.channelType
        let channelId = channel.channelId
        let at = Date()
        if let lastStart = typingLastStartAt,
            at.timeIntervalSince(lastStart) < Self.typingStartInterval
        {
            // No repeat report within 3s (the server also cools down
            // duplicate starts anyway).
        } else {
            typingLastStartAt = at
            service.sendTyping(channelType: channelType, channelId: channelId, isTyping: true)
        }
        // Auto-stop 5s after the last keystroke.
        typingStopTask?.cancel()
        typingStopTask = Task { [weak self, channelType, channelId] in
            try? await Task.sleep(nanoseconds: 5_000_000_000)
            guard !Task.isCancelled else { return }
            await MainActor.run {
                self?.typingLastStartAt = nil
                self?.service?.sendTyping(
                    channelType: channelType, channelId: channelId, isTyping: false)
            }
        }
    }

    /// Immediate stop on the send/logout path (clear the timer + send an
    /// extra stop).
    private func stopTypingIndicator() {
        typingStopTask?.cancel()
        typingStopTask = nil
        typingLastStartAt = nil
        if let channel = activeChannel, let service = service, phase.isloggedIn {
            service.sendTyping(
                channelType: channel.channelType,
                channelId: channel.channelId,
                isTyping: false)
        }
    }

    /// TTL-expiry sweep: extinguishes the banner after 6s when the stop
    /// notification is lost (0.5s of headroom ensures the expiry check
    /// holds; reset on every start/stop event and re-check the snapshot when
    /// it fires).
    private func scheduleTypingSweep() {
        typingSweepTask?.cancel()
        typingSweepTask = Task { [weak self] in
            try? await Task.sleep(nanoseconds: 6_500_000_000)
            guard !Task.isCancelled else { return }
            await MainActor.run { self?.refreshTyping() }
        }
    }

    private func refreshTyping() {
        guard let channel = activeChannel, let service = service else {
            typingPeers = []
            return
        }
        let nowMs = Int64(Date().timeIntervalSince1970 * 1000)
        typingPeers = service.typists.typists(
            channelType: channel.channelType, channelId: channel.channelId, nowMs: nowMs)
    }

    private func clearTypingState() {
        typingStopTask?.cancel()
        typingStopTask = nil
        typingSweepTask?.cancel()
        typingSweepTask = nil
        typingLastStartAt = nil
        typingPeers = []
    }

    /// Reaction-toggle entry (mine → remove; otherwise add). Successful-path
    /// snapshot updates go through the .reactionChanged event; this only
    /// backs up a connection-layer failure.
    func toggleReaction(messageId: String, emoji: String) {
        guard let service = service else { return }
        let mine = service.reactions.isMine(messageId: messageId, emoji: emoji)
        let promise = mine
            ? service.removeReaction(messageId: messageId, emoji: emoji)
            : service.addReaction(messageId: messageId, emoji: emoji)
        promise.onComplete { [weak self] outcome in
            Task { @MainActor in
                if case .failure(let err) = outcome {
                    self?.toast = "反应失败:\(err.localizedDescription)"
                }
            }
        }
    }

    private static let typingStartInterval: TimeInterval = 3

    func codeName(_ code: Chirp_Common_ErrorCode) -> String {
        "\(code)"
    }

    /// Currently logged-in user (used to decide bubble side); empty when
    /// logged out.
    var currentUserId: String {
        if case .loggedIn(let id) = phase { return id }
        return ""
    }

    /// Byte surface of the conversation-list snapshot (P6): UserDefaults
    /// keyed per user (small payload, low write frequency), with
    /// encoding/validation inside SessionIndex — the same closure seam as
    /// DeviceIdentity.
    private static func sessionSnapshotIO(for userId: String) -> SessionIndex.SnapshotIO {
        let key = "chirp.sessions.\(userId)"
        return SessionIndex.SnapshotIO(
            load: { UserDefaults.standard.data(forKey: key) },
            save: { UserDefaults.standard.set($0, forKey: key) })
    }

    private static let deviceIdKey = "chirp.device_id"
    /// Notification feed capacity (same value as Android FEED_MAX): drop the
    /// oldest row when full.
    private static let feedMax = 50
}

/// View model for a friend row (P4c): roster id + snapshot status. A missing
/// snapshot or expired TTL is always `.offline` (PresenceIndex.isFresh has
/// already decided), so the shell does not re-check age.
struct SocialFriendRow: Identifiable, Equatable {
    let userId: String
    let status: Chirp_Social_PresenceStatus
    let statusMessage: String

    var id: String { userId }

    /// Status dot color: only true online goes bright green; the rest use
    /// semantic colors.
    var dotColor: PresenceTone {
        switch status {
        case .online: return .online
        case .away: return .away
        case .dnd: return .busy
        case .inGame, .inBattle: return .inGame
        case .offline: return .offline
        default: return .offline
        }
    }

    var statusText: String {
        switch status {
        case .online: return "在线"
        case .away: return "离开"
        case .dnd: return "勿扰"
        case .inGame: return "游戏中"
        case .inBattle: return "战斗中"
        case .offline: return "离线"
        default: return "未知"
        }
    }
}

/// Semantic color tiers for the friend status dot (draft 03). Kept separate
/// from Theme's PresenceDot view to avoid a name collision — the view is
/// never instantiated; the semantic enum is the data plane's existing
/// symbol.
enum PresenceTone {
    case online
    case away
    case busy
    case inGame
    case offline
}

/// One notification center row (draft 04, same contract as Android's
/// NotifItem): the protocol surface has no server-side notification history,
/// so the feed is this client's real-time traffic record since login — it
/// dies with the session.
struct NotifItem: Identifiable, Equatable {
    enum Kind { case message, friend, party, system }
    let id = UUID()
    let kind: Kind
    let title: String
    let body: String
    /// epoch milliseconds (same source as message timestamps; friend/party
    /// rows use the arrival time).
    let timeMs: Int64
    /// Key deep-linking a MESSAGE row to the chat window; nil otherwise.
    let channelKey: String?

    init(
        kind: Kind, title: String, body: String, timeMs: Int64,
        channelKey: String? = nil
    ) {
        self.kind = kind
        self.title = title
        self.body = body
        self.timeMs = timeMs
        self.channelKey = channelKey
    }

    static func == (lhs: NotifItem, rhs: NotifItem) -> Bool {
        lhs.id == rhs.id
    }
}

