import ChirpProtos
import ChirpProtocol
import XCTest
@testable import ChirpAppCore

/// Service-level vector for the P2 minimal closed loop: over a fake transport, exercise login → receive (with ack) → send →
/// disconnect-and-enqueue → reconnect-and-replay. The drive technique matches ChirpProtocolTests (synchronous open,
/// manual deliver, ManualScheduler controlling reconnect cadence).
final class ChatSessionServiceTests: XCTestCase {
    private var events: [ChatServiceEvent] = []
    private var scheduler: ManualScheduler!

    override func setUp() {
        super.setUp()
        events = []
        scheduler = ManualScheduler()
    }

    private func makeService(
        factory: @escaping (String) -> WsTransport,
        sessionSnapshot: SessionIndex.SnapshotIO? = nil
    ) -> ChatSessionService {
        ChatSessionService(
            userId: "alice",
            deviceId: "ios-test",
            chatUrl: "ws://127.0.0.1:7001",
            transportFactory: factory,
            scheduler: scheduler,
            random: FakeRandom(),
            // now is fixed at 1000 — both the ack receivedAt and the send-side archive timestamp can be asserted.
            now: { 1_000 },
            sessionSnapshot: sessionSnapshot
        ) { [weak self] in self?.events.append($0) }
    }

    /// Single-transport factory (no reconnect scenarios); the test holds t directly to read/inject frames.
    private func singleTransport() -> (FakeWsTransport, (String) -> WsTransport) {
        let t = FakeWsTransport()
        return (t, { _ in t })
    }

    /// Login to OK: the request frame carries token/deviceId/platform, and the terminal event is loginSucceeded.
    private func loginOk(_ service: ChatSessionService, _ transport: FakeWsTransport) throws {
        let pending = service.login()
        let seq = try expectRequest(transport, .loginReq)
        var ok = Chirp_Auth_LoginResponse()
        ok.code = .ok
        transport.deliver(try wsResponse(.loginResp, seq, ok))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)
        XCTAssertTrue(events.contains { if case .loginSucceeded = $0 { return true }; return false })
    }

    func testLoginRoundTripOk() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        let pending = service.login()
        let seq = try expectRequest(t, .loginReq)
        // Request payload: in the dev phase the username is the token; platform reports ios.
        let request = try Chirp_Auth_LoginRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.token, "alice")
        XCTAssertEqual(request.deviceID, "ios-test")
        XCTAssertEqual(request.platform, "ios")

        var ok = Chirp_Auth_LoginResponse()
        ok.code = .ok
        t.deliver(try wsResponse(.loginResp, seq, ok))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)
        XCTAssertEqual(service.connectionState, .connected)
        service.logout()
    }

    func testLoginRejectedSurfacesEvent() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        let pending = service.login()
        let seq = try expectRequest(t, .loginReq)
        var rejected = Chirp_Auth_LoginResponse()
        rejected.code = .authFailed
        t.deliver(try wsResponse(.loginResp, seq, rejected))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .authFailed)
        XCTAssertTrue(events.contains {
            if case .loginRejected(let code) = $0 { return code == .authFailed }
            return false
        })
        service.logout()
    }

    func testIncomingNotifySendsAckBeforeIndexing() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let before = t.sent.count
        t.deliver(try wsNotify(.chatMessageNotify, dmText("bob", "alice", id: "m1", text: "在吗", ts: 900)))

        // Ack: MESSAGE_ACK echoing messageId, user = self, receivedAt = injected clock.
        let ackPacket = try sentPacket(t)
        XCTAssertEqual(ackPacket.msgID, .messageAck)
        XCTAssertTrue(t.sent.count > before)
        let ack = try Chirp_Chat_MessageAck(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(ack.messageID, "m1")
        XCTAssertEqual(ack.userID, "alice")
        XCTAssertEqual(ack.receivedAt, 1_000)

        // Session index and events (inbound DMs fold into the sorted-pair key).
        XCTAssertEqual(service.sessions.summary(key: "p:alice|bob")?.unread, 1)
        XCTAssertTrue(events.contains {
            if case .messageReceived(let m) = $0 { return m.messageID == "m1" }
            return false
        })
        service.logout()
    }

    func testSendDmRoundTripAndArchive() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.send(peerId: "bob", content: "你好")
        let seq = try expectRequest(t, .sendMessageReq)
        let request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.receiverID, "bob")
        XCTAssertEqual(request.channelID, "alice|bob", "DM 频道=排序对拼接")

        var ok = Chirp_Chat_SendMessageResponse()
        ok.code = .ok
        t.deliver(try wsResponse(.sendMessageResp, seq, ok))
        guard case .sent = try pending.get(timeoutSeconds: 2) else {
            return XCTFail("expected .sent")
        }
        // Session preview (outbound does not raise unread) + archive is queryable (store's archive copy has an empty messageID).
        let summary = service.sessions.summary(key: "p:alice|bob")
        XCTAssertEqual(summary?.lastMessage, "你好")
        XCTAssertEqual(summary?.unread, 0)
        let history = service.history(key: "p:alice|bob")
        XCTAssertEqual(history.count, 1)
        XCTAssertEqual(history.first?.messageID, "")
        XCTAssertEqual(history.first?.channelID, "alice|bob")
        service.logout()
    }

    func testSendCarriesReplyIdOnDmAndGroupAndEmptyOnPlain() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        // DM quote: replyToMessageID travels on the wire.
        let reply = service.send(
            channel: .dm(selfId: "alice", peerId: "bob"), content: "回复你", replyToMessageId: "m-7")
        var seq = try expectRequest(t, .sendMessageReq)
        var request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.receiverID, "bob")
        XCTAssertEqual(request.replyToMessageID, "m-7")
        var ok = Chirp_Chat_SendMessageResponse()
        ok.code = .ok
        t.deliver(try wsResponse(.sendMessageResp, seq, ok))
        guard case .sent = try reply.get(timeoutSeconds: 2) else {
            return XCTFail("expected .sent")
        }

        // Group quote: group channels carry it too.
        let groupReply = service.send(
            channel: .group("g1"), content: "群内引用", replyToMessageId: "m-8")
        seq = try expectRequest(t, .sendMessageReq)
        request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.channelID, "g1")
        XCTAssertEqual(request.replyToMessageID, "m-8")
        t.deliver(try wsResponse(.sendMessageResp, seq, ok))
        guard case .sent = try groupReply.get(timeoutSeconds: 2) else {
            return XCTFail("expected .sent")
        }

        // Ordinary send (default parameters): an empty quote field = not a quote, existing surface unchanged.
        let plain = service.send(channel: .dm(selfId: "alice", peerId: "bob"), content: "普通")
        seq = try expectRequest(t, .sendMessageReq)
        request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.replyToMessageID, "")
        t.deliver(try wsResponse(.sendMessageResp, seq, ok))
        guard case .sent = try plain.get(timeoutSeconds: 2) else {
            return XCTFail("expected .sent")
        }
        service.logout()
    }

    func testSendWhileOfflineQueuesAndReplaysAfterReconnect() throws {
        let first = FakeWsTransport()
        var second: FakeWsTransport?
        var factoryCalls = 0
        let service = makeService { _ in
            factoryCalls += 1
            if factoryCalls == 1 { return first }  // First connection
            if second == nil { second = FakeWsTransport() }  // Reconnect with a new transport
            return second!
        }
        try loginOk(service, first)

        // Disconnect (no local close handshake): pending requests are flushed with CLOSED.
        first.dropLink()
        scheduler.advance(0)

        let pending = service.send(peerId: "bob", content: "离线消息")
        guard case .queuedOffline = try pending.get(timeoutSeconds: 2) else {
            return XCTFail("expected .queuedOffline")
        }
        XCTAssertTrue(events.contains {
            if case .offlineQueued(let content) = $0 { return content == "离线消息" }
            return false
        })

        // Auto-reconnect after the first backoff hop (base 500ms, jitter=0); the queue is replayed on the new transport.
        scheduler.advance(600)
        guard let t2 = second else { return XCTFail("no reconnect transport") }
        let seq = try expectRequest(t2, .sendMessageReq)
        var ok = Chirp_Chat_SendMessageResponse()
        ok.code = .ok
        t2.deliver(try wsResponse(.sendMessageResp, seq, ok))
        XCTAssertTrue(events.contains {
            if case .offlineReplayed(let count) = $0 { return count == 1 }
            return false
        })
        XCTAssertEqual(service.sessions.summary(key: "p:alice|bob")?.lastMessage, "离线消息")
        service.logout()
    }

    func testKickNotifiesAndBlocksAutoReconnect() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        var kick = Chirp_Auth_KickNotify()
        kick.reason = "elsewhere"
        t.deliver(try wsNotify(.kickNotify, kick))
        XCTAssertTrue(events.contains {
            if case .kicked(let reason) = $0 { return reason == "elsewhere" }
            return false
        })
        XCTAssertEqual(service.connectionState, .kicked)
        service.logout()
    }

    // ---- P4a: reactions / typing state / server history ------------------------

    func testReactionNotifyUpdatesIndexAndEmitsEvent() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        var added = Chirp_Chat_ReactionAddedNotify()
        added.messageID = "m1"
        added.channelID = "alice|bob"
        added.emoji = "👍"
        added.userID = "bob"
        added.timestamp = 1_000
        t.deliver(try wsNotify(.reactionAddedNotify, added))

        XCTAssertEqual(service.reactions.tallies(messageId: "m1").count, 1)
        XCTAssertEqual(service.reactions.tallies(messageId: "m1")[0].count, 1)
        XCTAssertFalse(service.reactions.isMine(messageId: "m1", emoji: "👍"))
        XCTAssertTrue(events.contains {
            if case .reactionChanged(let messageId) = $0 { return messageId == "m1" }
            return false
        })

        // Removal uses the same data path.
        var removed = Chirp_Chat_ReactionRemovedNotify()
        removed.messageID = "m1"
        removed.channelID = "alice|bob"
        removed.emoji = "👍"
        removed.userID = "bob"
        removed.timestamp = 1_100
        t.deliver(try wsNotify(.reactionRemovedNotify, removed))
        XCTAssertTrue(service.reactions.tallies(messageId: "m1").isEmpty)
        service.logout()
    }

    func testLoginDevicesFromLoginResponseAppliedAndEmitted() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)

        // Login response carries the initial list (the server has excluded this session) → enter the index + emit event.
        let pending = service.login()
        let seq = try expectRequest(t, .loginReq)
        var ok = Chirp_Auth_LoginResponse()
        ok.code = .ok
        var web = Chirp_Auth_DevicePresence()
        web.platform = "web"
        web.deviceID = "web-1"
        web.online = true
        ok.onlineDevices = [web]
        t.deliver(try wsResponse(.loginResp, seq, ok))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)

        XCTAssertEqual(service.devices.entries().count, 1)
        XCTAssertEqual(service.devices.entries()[0].deviceId, "web-1")
        XCTAssertTrue(events.contains { if case .devicesChanged = $0 { return true }; return false })
        service.logout()
    }

    func testDevicesPresenceNotifyUpdatesIndexAndLogoutResets() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        var notify = Chirp_Auth_DevicesPresenceNotify()
        var web = Chirp_Auth_DevicePresence()
        web.platform = "web"
        web.deviceID = "web-2"
        web.online = true
        var android = Chirp_Auth_DevicePresence()
        android.platform = "android"
        android.deviceID = "and-1"
        android.online = true
        notify.devices = [web, android]
        t.deliver(try wsNotify(.devicesPresenceNotify, notify))
        XCTAssertEqual(
            service.devices.entries().map(\.deviceId), ["and-1", "web-2"],
            "platform 字典序")

        // offline entries are retained (last-seen).
        var offline = Chirp_Auth_DevicePresence()
        offline.platform = "android"
        offline.deviceID = "and-1"
        offline.online = false
        var gone = Chirp_Auth_DevicesPresenceNotify()
        gone.devices = [offline]
        t.deliver(try wsNotify(.devicesPresenceNotify, gone))
        XCTAssertEqual(service.devices.entries().count, 2)
        XCTAssertFalse(
            service.devices.entries().first { $0.platform == "android" }!.online)

        XCTAssertEqual(
            events.filter { if case .devicesChanged = $0 { return true }; return false }.count, 2)
        // logout discards the old account's mirror.
        service.logout()
        XCTAssertTrue(service.devices.entries().isEmpty)
    }

    func testAddReactionSendsThreeFieldsAndAppliesAggregate() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.addReaction(messageId: "m1", emoji: "🎉")
        let seq = try expectRequest(t, .addReactionReq)
        let request = try Chirp_Chat_AddReactionRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.messageID, "m1")
        XCTAssertEqual(request.userID, "alice", "请求 userID=登录身份(SameUser 守卫)")
        XCTAssertEqual(request.emoji, "🎉")

        // Server aggregation overrides the local slot (the operator is not in the notify fan-out, so the response is authoritative).
        var response = Chirp_Chat_AddReactionResponse()
        response.code = .ok
        response.serverTime = 1_200
        response.reaction.messageID = "m1"
        response.reaction.emoji = "🎉"
        response.reaction.count = 3
        response.reaction.userIds = ["alice", "bob", "carol"]
        response.reaction.reactedByMe = true
        t.deliver(try wsResponse(.addReactionResp, seq, response))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)

        let tallies = service.reactions.tallies(messageId: "m1")
        XCTAssertEqual(tallies.count, 1)
        XCTAssertEqual(tallies[0].count, 3)
        XCTAssertTrue(tallies[0].isMine)
        XCTAssertTrue(events.contains {
            if case .reactionChanged(let messageId) = $0 { return messageId == "m1" }
            return false
        })
        service.logout()
    }

    func testRemoveReactionDecrementsLocallyOnOk() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        // Another user's count arrives first, then I retract — the RESP has no aggregation, so decrement locally (same as web).
        var other = Chirp_Chat_ReactionAddedNotify()
        other.messageID = "m1"
        other.channelID = "alice|bob"
        other.emoji = "👍"
        other.userID = "bob"
        other.timestamp = 1_000
        t.deliver(try wsNotify(.reactionAddedNotify, other))

        let pending = service.removeReaction(messageId: "m1", emoji: "👍")
        let seq = try expectRequest(t, .removeReactionReq)
        let request = try Chirp_Chat_RemoveReactionRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.messageID, "m1")
        XCTAssertEqual(request.userID, "alice")
        XCTAssertEqual(request.emoji, "👍")

        var response = Chirp_Chat_RemoveReactionResponse()
        response.code = .ok
        t.deliver(try wsResponse(.removeReactionResp, seq, response))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)
        XCTAssertTrue(service.reactions.tallies(messageId: "m1").isEmpty)
        service.logout()
    }

    func testTypingNotifyRecordsAndEmits() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        var indicator = Chirp_Chat_TypingIndicator()
        indicator.channelID = "alice|bob"
        indicator.channelType = .private
        indicator.userID = "bob"
        indicator.username = "bob"
        indicator.isTyping = true
        indicator.timestamp = 1_000
        t.deliver(try wsNotify(.typingIndicatorNotify, indicator))

        XCTAssertEqual(
            service.typists.typists(channelType: .private, channelId: "alice|bob", nowMs: 1_000),
            ["bob"])
        XCTAssertTrue(events.contains {
            if case .typing(let channelId, let userId, let isTyping) = $0 {
                return channelId == "alice|bob" && userId == "bob" && isTyping
            }
            return false
        })
        service.logout()
    }

    func testSendTypingSendsIndicatorBody() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let before = t.sent.count
        service.sendTyping(channelType: .private, channelId: "alice|bob", isTyping: true)
        XCTAssertEqual(t.sent.count, before + 1, "fire-and-forget 直发,无应答")
        XCTAssertEqual(try sentPacket(t).msgID, .typingIndicatorNotify)
        let body = try Chirp_Chat_TypingIndicator(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(body.channelID, "alice|bob")
        XCTAssertEqual(body.channelType, .private)
        XCTAssertEqual(body.userID, "alice")
        XCTAssertEqual(body.username, "alice", "展示名=userId(web 同款)")
        XCTAssertTrue(body.isTyping)
        XCTAssertEqual(body.timestamp, 1_000, "now 固定 1000")
        service.logout()
    }

    func testLoadServerHistoryRoundTrip() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.loadServerHistory(key: "p:alice|bob", limit: 50)
        let seq = try expectRequest(t, .getHistoryReq)
        let request = try Chirp_Chat_GetHistoryRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.userID, "alice")
        XCTAssertEqual(request.channelType, .private)
        XCTAssertEqual(request.channelID, "alice|bob")
        XCTAssertEqual(request.limit, 50)
        XCTAssertEqual(request.beforeTimestamp, 0, "0=取最新一页")

        var response = Chirp_Chat_GetHistoryResponse()
        response.code = .ok
        response.messages = [
            dmText("bob", "alice", id: "m1", text: "早", ts: 900),
            dmText("alice", "bob", id: "m2", text: "早", ts: 901),
        ]
        response.hasMore_p = true
        t.deliver(try wsResponse(.getHistoryResp, seq, response))
        let resp = try pending.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.code, .ok)
        XCTAssertEqual(resp.messages.map(\.messageID), ["m1", "m2"])
        XCTAssertTrue(resp.hasMore_p)
        service.logout()
    }

    // ---- P4e: group surface ---------------------------------------------------

    /// Answer the latest GET_USER_GROUPS (the bootstrap frame after loginOk or an explicit re-pull),
    /// injecting a group list.
    private func deliverGroups(
        _ t: FakeWsTransport, _ groups: [Chirp_Chat_GroupInfo]
    ) throws {
        let seq = try expectRequest(t, .getUserGroupsReq)
        var response = Chirp_Chat_GetUserGroupsResponse()
        response.code = .ok
        response.groups = groups
        t.deliver(try wsResponse(.getUserGroupsResp, seq, response))
    }

    func testGroupIncomingAcksAndBucketsSession() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        t.deliver(try wsNotify(
            .chatMessageNotify, groupText("bob", groupId: "g1", id: "m1", text: "群内早", ts: 900)))

        // Group messages are acked the same way.
        XCTAssertEqual(try sentPacket(t).msgID, .messageAck)
        // The index folds into the 'g:' bucket, not a DM row for the sender.
        XCTAssertEqual(service.sessions.summary(key: "g:g1")?.unread, 1)
        XCTAssertEqual(service.sessions.summary(key: "g:g1")?.kind, .group)
        XCTAssertNil(service.sessions.summary(key: "p:alice|bob"))
        XCTAssertTrue(events.contains {
            if case .messageReceived(let m) = $0 { return m.messageID == "m1" }
            return false
        })
        service.logout()
    }

    func testGroupSendWireShapeAndSessionPreview() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.send(channel: .group("g1"), content: "群内早")
        let seq = try expectRequest(t, .sendMessageReq)
        let request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.channelType, .guild)
        XCTAssertEqual(request.channelID, "g1")
        XCTAssertEqual(request.receiverID, "", "群发送 receiver 留空(chat_validation)")

        var ok = Chirp_Chat_SendMessageResponse()
        ok.code = .ok
        t.deliver(try wsResponse(.sendMessageResp, seq, ok))
        guard case .sent = try pending.get(timeoutSeconds: 2) else {
            return XCTFail("expected .sent")
        }
        let summary = service.sessions.summary(key: "g:g1")
        XCTAssertEqual(summary?.lastMessage, "群内早")
        XCTAssertEqual(summary?.unread, 0, "发出侧不涨未读")
        service.logout()
    }

    /// The login bootstrap frame consumes the list: swap in the whole table + one empty session row per group + groupsChanged;
    /// an explicit re-pull's request body carries 0 = no-pagination contract.
    func testRefreshGroupsRoundTripBootstrapsRows() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        try deliverGroups(t, [groupInfo("g2", name: "二号", owner: "bob"),
                              groupInfo("g1", name: "一号", owner: "alice")])

        XCTAssertEqual(service.groups.entries().map(\.groupId), ["g1", "g2"])
        XCTAssertEqual(service.groups.name(groupId: "g1"), "一号")
        let bootstrapped = service.sessions.summary(key: "g:g1")
        XCTAssertEqual(bootstrapped?.kind, .group)
        XCTAssertEqual(bootstrapped?.lastMessage, "", "空行:预览由消息记账填")
        XCTAssertTrue(events.contains { if case .groupsChanged = $0 { return true }; return false })

        // Explicit re-pull: request-body fields + whole-table swap take effect (one fewer group = one fewer row).
        let pending = service.refreshGroups()
        let seq = try expectRequest(t, .getUserGroupsReq)
        let request = try Chirp_Chat_GetUserGroupsRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.userID, "alice")
        XCTAssertEqual(request.limit, 0, "0=不分页(web 同款)")
        XCTAssertEqual(request.offset, 0)
        var response = Chirp_Chat_GetUserGroupsResponse()
        response.code = .ok
        response.groups = [groupInfo("g1", name: "一号", owner: "alice")]
        t.deliver(try wsResponse(.getUserGroupsResp, seq, response))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)
        XCTAssertEqual(service.groups.entries().map(\.groupId), ["g1"])
        XCTAssertNil(service.sessions.summary(key: "g:g2"), "整表换入不保留旧群行")
        service.logout()
    }

    func testCreateGroupReturnsGroupIdAndChainsRefresh() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        // Answer the bootstrap frame first, so it does not occupy the latest slot.
        try deliverGroups(t, [])

        let pending = service.createGroup(name: "研发群")
        let seq = try expectRequest(t, .createGroupReq)
        let request = try Chirp_Chat_CreateGroupRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.creatorID, "alice")
        XCTAssertEqual(request.groupName, "研发群")

        var response = Chirp_Chat_CreateGroupResponse()
        response.code = .ok
        response.groupID = "g9"
        t.deliver(try wsResponse(.createGroupResp, seq, response))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), "g9")
        // The success chain re-pulls the list once (same order as web createGroup).
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)

        // Empty-name short circuit: no frame is sent, failure with empty string returned directly (whitespace trimming is the shell's job; the service only blocks empty strings).
        let frames = t.sent.count
        XCTAssertEqual(try service.createGroup(name: "").get(timeoutSeconds: 2), "")
        XCTAssertEqual(t.sent.count, frames)
        service.logout()
    }

    func testInviteAndKickSendFieldShapesAndChainRefresh() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [groupInfo("g1", name: "一号", owner: "alice")])

        let invite = service.inviteToGroup(groupId: "g1", targetUserId: "bob")
        let inviteSeq = try expectRequest(t, .inviteToGroupReq)
        let inviteBody = try Chirp_Chat_InviteToGroupRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(inviteBody.inviterID, "alice")
        XCTAssertEqual(inviteBody.groupID, "g1")
        XCTAssertEqual(inviteBody.targetUserID, "bob")
        var inviteResp = Chirp_Chat_InviteToGroupResponse()
        inviteResp.code = .ok
        t.deliver(try wsResponse(.inviteToGroupResp, inviteSeq, inviteResp))
        XCTAssertEqual(try invite.get(timeoutSeconds: 2), .ok)
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq, "成功刷名单")

        let kick = service.kickMember(groupId: "g1", targetUserId: "bob")
        let kickSeq = try expectRequest(t, .kickMemberReq)
        let kickBody = try Chirp_Chat_KickMemberRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(kickBody.requesterID, "alice")
        XCTAssertEqual(kickBody.groupID, "g1")
        XCTAssertEqual(kickBody.targetUserID, "bob")
        var kickResp = Chirp_Chat_KickMemberResponse()
        kickResp.code = .ok
        t.deliver(try wsResponse(.kickMemberResp, kickSeq, kickResp))
        XCTAssertEqual(try kick.get(timeoutSeconds: 2), .ok)
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq, "成功刷名单")
        service.logout()
    }

    /// Leaving a group: the server sends no notify to the actor; on success, delete locally in both places and emit
    /// sessionDropped(.left) — no re-pull frame is sent (same local cleanup as web leaveGroup).
    func testLeaveGroupLocalDoubleDeleteWithoutRefetch() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [groupInfo("g1", name: "一号", owner: "bob")])
        t.deliver(try wsNotify(
            .chatMessageNotify, groupText("bob", groupId: "g1", id: "m1", text: "早", ts: 900)))
        XCTAssertEqual(service.sessions.summary(key: "g:g1")?.unread, 1)

        let pending = service.leaveGroup(groupId: "g1")
        let seq = try expectRequest(t, .leaveGroupReq)
        let request = try Chirp_Chat_LeaveGroupRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.userID, "alice")
        XCTAssertEqual(request.groupID, "g1")

        let framesBeforeResponse = t.sent.count
        var response = Chirp_Chat_LeaveGroupResponse()
        response.code = .ok
        t.deliver(try wsResponse(.leaveGroupResp, seq, response))
        XCTAssertEqual(try pending.get(timeoutSeconds: 2), .ok)
        XCTAssertEqual(t.sent.count, framesBeforeResponse, "本地清,不重拉名单")
        XCTAssertNil(service.groups.entry(groupId: "g1"))
        XCTAssertNil(service.sessions.summary(key: "g:g1"), "未读随行一并丢弃")
        XCTAssertTrue(events.contains {
            if case .sessionDropped(let key, let reason) = $0 {
                return key == "g:g1" && reason == .left
            }
            return false
        })
        XCTAssertTrue(events.contains { if case .groupsChanged = $0 { return true }; return false })
        service.logout()
    }

    /// 2120 when I am the one kicked: delete locally in both places + sessionDropped(.kicked), no re-pull.
    func testKickedSelfNotifyDropsLocallyWithoutRefetch() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [groupInfo("g1", name: "一号", owner: "bob")])

        var notify = Chirp_Chat_GroupMemberKickedNotify()
        notify.groupID = "g1"
        notify.userID = "alice"
        notify.kickedBy = "bob"
        notify.timestamp = 1_000
        let frames = t.sent.count
        t.deliver(try wsNotify(.groupMemberKickedNotify, notify))
        XCTAssertEqual(t.sent.count, frames, "自己被踢走本地清,不重拉")
        XCTAssertNil(service.groups.entry(groupId: "g1"))
        XCTAssertNil(service.sessions.summary(key: "g:g1"))
        XCTAssertTrue(events.contains {
            if case .sessionDropped(let key, let reason) = $0 {
                return key == "g:g1" && reason == .kicked
            }
            return false
        })
        service.logout()
    }

    /// Others kicked / JOINED / LEFT / UPDATED: re-pull the whole table with one GET_USER_GROUPS.
    func testKickedOtherAndRosterNotifiesTriggerRefresh() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [])

        var other = Chirp_Chat_GroupMemberKickedNotify()
        other.groupID = "g1"
        other.userID = "carol"
        other.kickedBy = "alice"
        t.deliver(try wsNotify(.groupMemberKickedNotify, other))
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)

        // These three paths ignore the body (fan-out re-pull), so even an empty body does not harm the link.
        for msgId in [Chirp_Gateway_MsgID.groupMemberJoinedNotify,
                      .groupMemberLeftNotify,
                      .groupUpdatedNotify] {
            t.deliver(try wsNotify(msgId, Chirp_Chat_GroupMemberKickedNotify()))
            XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)
        }
        service.logout()
    }

    /// 2250 mute request: field shape + raw response pass-through; no re-pull here on success —
    /// member-row badge refresh goes through the 2252 notify (the operator is in the fan-out too), same as web.
    func testSetGroupMuteSendsFieldShapeAndPassesResponseThrough() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [groupInfo("g1", name: "一号", owner: "alice")])

        let pending = service.setGroupMute(groupId: "g1", targetUserId: "bob", seconds: 600)
        let seq = try expectRequest(t, .setGroupMuteReq)
        let body = try Chirp_Chat_SetGroupMuteRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(body.groupID, "g1")
        XCTAssertEqual(body.targetUserID, "bob")
        XCTAssertEqual(body.durationSec, 600)

        var response = Chirp_Chat_SetGroupMuteResponse()
        response.code = .ok
        response.groupID = "g1"
        response.userID = "bob"
        response.mutedUntilTs = 2_600
        let frames = t.sent.count
        t.deliver(try wsResponse(.setGroupMuteResp, seq, response))
        let resp = try pending.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.code, .ok)
        XCTAssertEqual(resp.mutedUntilTs, 2_600)
        XCTAssertEqual(t.sent.count, frames, "成功不在此重拉,刷新走 2252 notify")
        service.logout()
    }

    /// 2252 mute-state change: valid notify → whole-table re-pull; a bad body is silently dropped with no frame sent
    /// (same as web onGroupMemberMutedUpdated).
    func testGroupMemberMutedNotifyRefreshesAndIgnoresGarbage() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [])

        var muted = Chirp_Chat_GroupMemberMutedNotify()
        muted.groupID = "g1"
        muted.userID = "bob"
        muted.mutedUntilTs = 2_000
        muted.operatorID = "alice"
        muted.timestamp = 1_500
        t.deliver(try wsNotify(.groupMemberMutedNotify, muted))
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)

        let frames = t.sent.count
        var garbage = Chirp_Gateway_Packet()
        garbage.msgID = .groupMemberMutedNotify
        garbage.body = Data([0xff, 0x00, 0x7f])  // wire type 7 does not exist; protobuf must reject it
        t.deliver(try encodeFrame(payload: [UInt8](garbage.serializedData())))
        XCTAssertEqual(t.sent.count, frames, "坏 body 丢弃,不重拉")
        service.logout()
    }

    /// 2122 group-nickname request: field shape + raw response pass-through; on success the snapshot is not changed locally —
    /// refresh goes through the 2124 notify (the operator is in the fan-out too), same as web setMemberAlias.
    func testSetMemberAliasSendsFieldShapeAndPassesThrough() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [groupInfo("g1", name: "一号", owner: "alice")])

        let pending = service.setMemberAlias(groupId: "g1", targetUserId: "bob", alias: "包大人")
        let seq = try expectRequest(t, .setMemberAliasReq)
        let body = try Chirp_Chat_SetMemberAliasRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(body.groupID, "g1")
        XCTAssertEqual(body.targetUserID, "bob")
        XCTAssertEqual(body.alias, "包大人")

        var response = Chirp_Chat_SetMemberAliasResponse()
        response.code = .ok
        response.groupID = "g1"
        response.userID = "bob"
        response.alias = "包大人"
        t.deliver(try wsResponse(.setMemberAliasResp, seq, response))
        let resp = try pending.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.code, .ok)
        XCTAssertEqual(resp.alias, "包大人")
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g1", userId: "bob"), "",
                       "快照等 2124 notify 折叠,请求面不本地改")
        service.logout()
    }

    /// 2124 group-nickname change: fold into the snapshot (empty string = clear), emit event, then re-pull the whole table; groups whose roster was not
    /// loaded ignore the fold; a bad body is silently dropped (same as web onGroupMemberAliasUpdated).
    func testAliasUpdatedNotifyFoldsSnapshotAndRefreshes() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)
        try deliverGroups(t, [])

        // Roster not loaded: 2124 arrives first, no snapshot entry but member rows are still re-pulled.
        var early = Chirp_Chat_GroupMemberAliasUpdatedNotify()
        early.groupID = "g9"
        early.userID = "bob"
        early.alias = "九爷"
        t.deliver(try wsNotify(.groupMemberAliasUpdatedNotify, early))
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g9", userId: "bob"), "")

        // Group with a loaded roster: fold takes effect + event + re-pull.
        service.aliases.replace(groupId: "g1", members: [("bob", "老包")])
        var updated = Chirp_Chat_GroupMemberAliasUpdatedNotify()
        updated.groupID = "g1"
        updated.userID = "bob"
        updated.alias = "包大人"
        t.deliver(try wsNotify(.groupMemberAliasUpdatedNotify, updated))
        XCTAssertEqual(try sentPacket(t).msgID, .getUserGroupsReq)
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g1", userId: "bob"), "包大人")
        XCTAssertTrue(events.contains {
            if case .groupAliasChanged(let groupId) = $0 { return groupId == "g1" }
            return false
        })

        // Empty string = clear, fall back to the real name; a bad body causes no fold and no re-pull.
        var cleared = Chirp_Chat_GroupMemberAliasUpdatedNotify()
        cleared.groupID = "g1"
        cleared.userID = "bob"
        t.deliver(try wsNotify(.groupMemberAliasUpdatedNotify, cleared))
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g1", userId: "bob"), "")

        let frames = t.sent.count
        var garbage = Chirp_Gateway_Packet()
        garbage.msgID = .groupMemberAliasUpdatedNotify
        garbage.body = Data([0x0f, 0x70])  // wire type 7 does not exist; protobuf must reject it
        t.deliver(try encodeFrame(payload: [UInt8](garbage.serializedData())))
        XCTAssertEqual(t.sent.count, frames, "坏 body 丢弃,不重拉")
        service.logout()
    }

    /// 2248 message search: field shape (default values) + raw response pass-through; empty keyword short-circuits to
    /// INVALID_PARAM with no frame sent (same as web searchMessages).
    func testSearchMessagesSendsFieldShapeAndShortCircuitsEmptyKeyword() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.searchMessages(keyword: "副本")
        let seq = try expectRequest(t, .searchMessageReq)
        let body = try Chirp_Chat_SearchMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(body.keyword, "副本")
        XCTAssertEqual(body.channelID, "", "空 = 请求者全可见面")
        XCTAssertTrue(body.contentTypes.isEmpty)
        XCTAssertEqual(body.beforeTimestamp, 0)
        XCTAssertEqual(body.beforeMessageID, "")
        XCTAssertEqual(body.limit, 20, "缺省 20,服务端钳 [1,50]")

        // All-parameter shape is passed through field by field.
        let scoped = service.searchMessages(
            keyword: "loot", channelId: "g:g1", contentTypes: [1, 3],
            beforeTimestamp: 5_000, beforeMessageId: "m42", limit: 7)
        let seq2 = try expectRequest(t, .searchMessageReq)
        let full = try Chirp_Chat_SearchMessageRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(full.keyword, "loot")
        XCTAssertEqual(full.channelID, "g:g1")
        XCTAssertEqual(full.contentTypes, [1, 3])
        XCTAssertEqual(full.beforeTimestamp, 5_000)
        XCTAssertEqual(full.beforeMessageID, "m42")
        XCTAssertEqual(full.limit, 7)

        var response = Chirp_Chat_SearchMessageResponse()
        response.code = .ok
        response.hasMore_p = true
        t.deliver(try wsResponse(.searchMessageResp, seq2, response))
        let resp = try scoped.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.code, .ok)
        XCTAssertTrue(resp.hasMore_p)

        // Empty keyword: short-circuit to INVALID_PARAM, no frame sent.
        let frames = t.sent.count
        let rejected = try service.searchMessages(keyword: "").get(timeoutSeconds: 2)
        XCTAssertEqual(rejected.code, .invalidParam)
        XCTAssertEqual(t.sent.count, frames, "空关键词不发帧")
        service.logout()
    }

    func testLoadGroupMembersRoundTrip() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let pending = service.loadGroupMembers(groupId: "g1")
        let seq = try expectRequest(t, .getGroupMembersReq)
        let request = try Chirp_Chat_GetGroupMembersRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.groupID, "g1")
        XCTAssertEqual(request.limit, 0, "0=不分页(web 同款)")
        XCTAssertEqual(request.offset, 0)

        var owner = Chirp_Chat_GroupMember()
        owner.userID = "alice"
        owner.username = "alice"
        owner.alias = "群主大人"
        owner.role = .moderator
        var member = Chirp_Chat_GroupMember()
        member.userID = "bob"
        member.username = "bob"
        var response = Chirp_Chat_GetGroupMembersResponse()
        response.code = .ok
        response.members = [owner, member]
        response.totalCount = 2
        t.deliver(try wsResponse(.getGroupMembersResp, seq, response))

        let resp = try pending.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.code, .ok)
        XCTAssertEqual(resp.members.map(\.userID), ["alice", "bob"])
        XCTAssertEqual(resp.members[0].role, .moderator)
        XCTAssertEqual(resp.totalCount, 2)
        // Roster rows also rebuild that group's nickname snapshot: non-empty rows land, empty rows do not (same as web).
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g1", userId: "alice"), "群主大人")
        XCTAssertEqual(service.aliases.aliasOf(groupId: "g1", userId: "bob"), "")
        XCTAssertTrue(events.contains {
            if case .groupAliasChanged(let groupId) = $0 { return groupId == "g1" }
            return false
        })
        service.logout()
    }

    /// Group messages enqueue on disconnect and, after a successful replay on reconnect, land in a 'g:' session row (the offline-queue closure applies to groups).
    func testGroupOfflineReplayRecordsGroupSession() throws {
        let first = FakeWsTransport()
        var second: FakeWsTransport?
        var factoryCalls = 0
        let service = makeService { _ in
            factoryCalls += 1
            if factoryCalls == 1 { return first }
            if second == nil { second = FakeWsTransport() }
            return second!
        }
        try loginOk(service, first)

        first.dropLink()
        scheduler.advance(0)

        let pending = service.send(channel: .group("g1"), content: "离线群消息")
        guard case .queuedOffline = try pending.get(timeoutSeconds: 2) else {
            return XCTFail("expected .queuedOffline")
        }

        scheduler.advance(600)
        guard let t2 = second else { return XCTFail("no reconnect transport") }
        let seq = try expectRequest(t2, .sendMessageReq)
        let request = try Chirp_Chat_SendMessageRequest(serializedBytes: lastRequestBody(t2))
        XCTAssertEqual(request.channelType, .guild, "重放保真:仍是群帧")
        XCTAssertEqual(request.channelID, "g1")
        var ok = Chirp_Chat_SendMessageResponse()
        ok.code = .ok
        t2.deliver(try wsResponse(.sendMessageResp, seq, ok))
        XCTAssertTrue(events.contains {
            if case .offlineReplayed(let count) = $0 { return count == 1 }
            return false
        })
        XCTAssertEqual(service.sessions.summary(key: "g:g1")?.lastMessage, "离线群消息")
        service.logout()
    }

    func testLoadServerHistoryGuildPaginationShape() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        // beforeTimestamp = pagination cursor (timestamp of the earliest message on the previous page).
        let pending = service.loadServerHistory(key: "g:g1", limit: 30, beforeTimestamp: 900)
        let seq = try expectRequest(t, .getHistoryReq)
        let request = try Chirp_Chat_GetHistoryRequest(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(request.userID, "alice")
        XCTAssertEqual(request.channelType, .guild, "'g:' 键折 GUILD 频道")
        XCTAssertEqual(request.channelID, "g1")
        XCTAssertEqual(request.limit, 30)
        XCTAssertEqual(request.beforeTimestamp, 900)

        var response = Chirp_Chat_GetHistoryResponse()
        response.code = .ok
        response.messages = [groupText("bob", groupId: "g1", id: "m0", text: "昨天", ts: 800)]
        response.hasMore_p = false
        t.deliver(try wsResponse(.getHistoryResp, seq, response))
        let resp = try pending.get(timeoutSeconds: 2)
        XCTAssertEqual(resp.messages.map(\.messageID), ["m0"])
        XCTAssertFalse(resp.hasMore_p)
        service.logout()
    }

    func testSendTypingGuildVariant() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        service.sendTyping(channelType: .guild, channelId: "g1", isTyping: true)
        XCTAssertEqual(try sentPacket(t).msgID, .typingIndicatorNotify)
        let body = try Chirp_Chat_TypingIndicator(serializedBytes: lastRequestBody(t))
        XCTAssertEqual(body.channelID, "g1")
        XCTAssertEqual(body.channelType, .guild)
        XCTAssertTrue(body.isTyping)
        service.logout()
    }

    /// Bad key (logout race / structural corruption): history queries return empty and server pulls fail outright; no channel guessing.
    func testBadSessionKeyFailsClosed() throws {
        let (t, factory) = singleTransport()
        let service = makeService(factory: factory)
        try loginOk(service, t)

        let frames = t.sent.count
        XCTAssertEqual(service.history(key: "garbage"), [])
        service.markRead(key: "garbage")  // no-op, no frame sent
        XCTAssertThrowsError(try service.loadServerHistory(key: "garbage").get(timeoutSeconds: 2))
        XCTAssertEqual(t.sent.count, frames, "坏键在本地挡下,不上线")
        service.logout()
    }

    /// P6 wiring: inbound messages are accounted on the real path → persisted; constructing a new instance (restart semantics) replays immediately,
    /// so previews and unread counts survive across instances.
    func testSessionSnapshotPersistsAcrossServiceInstances() throws {
        let mem = MemorySnapshotIO()
        let (t1, f1) = singleTransport()
        let first = makeService(factory: f1, sessionSnapshot: mem.io())
        try loginOk(first, t1)
        t1.deliver(try wsNotify(
            .chatMessageNotify, dmText("bob", "alice", id: "m1", text: "在吗", ts: 900)))
        XCTAssertEqual(mem.saves, 1, "入站记账即落盘(登录面不动会话索引)")

        let second = makeService(
            factory: { _ in FakeWsTransport() }, sessionSnapshot: mem.io())
        let summary = second.sessions.summary(key: "p:alice|bob")
        XCTAssertEqual(summary?.lastMessage, "在吗")
        XCTAssertEqual(summary?.unread, 1, "未读跨实例存活")
        first.logout()
    }
}
