import XCTest
@testable import ChirpAppCore

/// APNs receive surface (P5): payload → session-key routing and foreground presentation verdict. The payload shape is reverse-read from
/// the server's `BuildAPNsPayload` (chirp_data flattened, click_action not in the payload).
final class PushRouteTests: XCTestCase {
    /// Build an APNs userInfo: aps shell + chirp_data key table (an omitted field means absent).
    private func payload(
        type: String? = nil,
        channelId: String? = nil,
        channelType: String? = nil,
        extra: [String: String] = [:]
    ) -> [AnyHashable: Any] {
        var data = extra
        if let type { data["type"] = type }
        if let channelId { data["channel_id"] = channelId }
        if let channelType { data["channel_type"] = channelType }
        return [
            "aps": ["alert": ["title": "t", "body": "b"], "content-available": 1],
            "chirp_data": data,
        ]
    }

    // ---- Routing: positive cases ----------------------------------------------

    func testMessageAndMentionRouteToConversationKeys() {
        let dm = PushRouteParser.route(
            from: payload(type: "message", channelId: "alice|bob", channelType: "private"))
        XCTAssertEqual(dm?.kind, .message)
        XCTAssertEqual(dm?.channelKey, "p:alice|bob", "DM 键 = 'p:' + 排序对")

        let guild = PushRouteParser.route(
            from: payload(type: "message", channelId: "group_1700000000000_1", channelType: "guild"))
        XCTAssertEqual(guild?.kind, .message)
        XCTAssertEqual(guild?.channelKey, "g:group_1700000000000_1", "群键 = 'g:' + 群 id")

        // mention and message share the routing surface; only the category differs (rendering/unread policy is irrelevant to navigation).
        let mention = PushRouteParser.route(
            from: payload(type: "mention", channelId: "alice|bob", channelType: "private"))
        XCTAssertEqual(mention?.kind, .mention)
        XCTAssertEqual(mention?.channelKey, "p:alice|bob")
    }

    func testMissingChannelTypeDerivesDmFromPairMarker() {
        // The notification service's own emitters (NotifyNewMessage/NotifyMention) carry only type +
        // channel_id but no channel_type: DM keys always contain '|', so infer from that.
        let dm = PushRouteParser.route(from: payload(type: "message", channelId: "alice|bob"))
        XCTAssertEqual(dm?.channelKey, "p:alice|bob")

        // Group ids (group_<ms>_<n>) contain no '|': when uncertain, do not navigate and do not guess 'g:' from a prefix.
        let bare = PushRouteParser.route(
            from: payload(type: "message", channelId: "group_1700000000000_1"))
        XCTAssertNil(bare, "缺 channel_type 且无对拼接标记,保守不路由")
    }

    // ---- Routing: type-surface rejections -------------------------------------

    func testNonConversationTypesNotRouted() {
        // call/badge_update are not routed even with full channel fields (no session surface to open on tap);
        // badge_update is the notification service's badge sync (type+badge keys) and must never be navigated to as a message.
        let call = PushRouteParser.route(
            from: payload(type: "call", channelId: "alice|bob", channelType: "private"))
        XCTAssertNil(call, "来电推送不导航")

        let badge = PushRouteParser.route(
            from: payload(type: "badge_update", channelId: "alice|bob",
                channelType: "private", extra: ["badge": "3"]))
        XCTAssertNil(badge, "角标同步不导航")

        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "sync", channelId: "alice|bob", channelType: "private")),
            "未知类型不导航")
        XCTAssertNil(PushRouteParser.route(
            from: payload(channelId: "alice|bob", channelType: "private")),
            "缺 type 不导航")
    }

    func testUnsupportedChannelTypesNotRouted() {
        // Game-plane channels (team/world) have no session row on the companion surface; navigating there would only open an empty surface.
        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "message", channelId: "t1", channelType: "team")))
        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "message", channelId: "w1", channelType: "world")))
        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "message", channelId: "x1", channelType: "future_kind")),
            "未来新增频道类型先不放开")
    }

    func testMissingChirpDataOrChannelIdNotRouted() {
        XCTAssertNil(PushRouteParser.route(from: [:]), "空 userInfo")
        XCTAssertNil(PushRouteParser.route(from: ["aps": ["badge": 1]]), "无 chirp_data")
        XCTAssertNil(
            PushRouteParser.route(from: ["chirp_data": [String: String]()]),
            "空 chirp_data(无 type)")
        XCTAssertNil(
            PushRouteParser.route(from: payload(type: "message", channelType: "private")),
            "缺 channel_id")
        XCTAssertNil(
            PushRouteParser.route(from: payload(type: "message", channelId: "", channelType: "private")),
            "空 channel_id")
    }

    func testMalformedChannelIdNotRouted() {
        // The key shape passes the SessionChannel structural gate: three-part pairs and empty-part pairs pushed onto the navigation stack would only open an empty chat surface.
        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "message", channelId: "a|b|c", channelType: "private")),
            "三段不是对")
        XCTAssertNil(PushRouteParser.route(
            from: payload(type: "message", channelId: "|", channelType: "private")),
            "两侧全空")
    }

    func testRouteFromNestedApnsPayloadShape() {
        // A real userInfo is a nested dictionary (aps shell + chirp_data flat table); this pins cross-layer value extraction.
        let userInfo: [AnyHashable: Any] = [
            "aps": [
                "alert": ["title": "alice", "body": "hi"],
                "badge": 3,
                "content-available": 1,
            ],
            "chirp_data": [
                "type": "message",
                "from_user_id": "alice",
                "channel_id": "alice|bob",
                "channel_type": "private",
                "message_id": "m1",
            ],
        ]
        let route = PushRouteParser.route(from: userInfo)
        XCTAssertEqual(route?.kind, .message)
        XCTAssertEqual(route?.channelKey, "p:alice|bob")
    }

    // ---- Foreground presentation verdict --------------------------------------

    func testPolicySuppressesOnlyWhileViewingThatConversation() {
        // Currently viewing the session this message belongs to → suppress the banner (same as web ChatPage).
        XCTAssertFalse(PushForegroundPolicy.shouldPresent(
            activeChannelKey: "p:alice|bob", routeChannelKey: "p:alice|bob"))
        // Viewing a different session → present normally.
        XCTAssertTrue(PushForegroundPolicy.shouldPresent(
            activeChannelKey: "p:alice|carol", routeChannelKey: "p:alice|bob"))
        // Not in a session (session list / login surface) → present normally.
        XCTAssertTrue(PushForegroundPolicy.shouldPresent(
            activeChannelKey: nil, routeChannelKey: "p:alice|bob"))
        // No route (call/badge_update etc.) → present normally, just do not navigate.
        XCTAssertTrue(PushForegroundPolicy.shouldPresent(
            activeChannelKey: "p:alice|bob", routeChannelKey: nil))
        XCTAssertTrue(PushForegroundPolicy.shouldPresent(
            activeChannelKey: nil, routeChannelKey: nil))
    }
}
