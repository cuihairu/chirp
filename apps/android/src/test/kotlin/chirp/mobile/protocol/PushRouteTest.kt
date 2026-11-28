package chirp.mobile.protocol

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull
import kotlin.test.assertTrue

/**
 * FCM receive face (P5): data → session-key routing and the
 * foreground-presentation verdict. Vectors cross-check the same group as iOS
 * `PushRouteTests`; payload shapes are read back from the server's
 * `NotifyNewMessage`/`NotifyMention` (data flattened, no channel_type,
 * click_action stays out of the payload).
 */
class PushRouteTest {

    private fun data(
        type: String? = null,
        channelId: String? = null,
        channelType: String? = null,
    ): Map<String, String> {
        val map = mutableMapOf<String, String>()
        if (type != null) map["type"] = type
        if (channelId != null) map["channel_id"] = channelId
        if (channelType != null) map["channel_type"] = channelType
        return map
    }

    // ---- Routing: positive cases ---------------------------------------------

    @Test
    fun messageAndMentionRouteToConversationKeys() {
        val dm = PushRouteParser.route(
            data(type = "message", channelId = "alice|bob", channelType = "private"),
        )
        assertEquals(PushRouteParser.Kind.MESSAGE, dm?.kind)
        assertEquals("p:alice|bob", dm?.channelKey, "DM 键 = 'p:' + 排序对")

        val guild = PushRouteParser.route(
            data(type = "message", channelId = "group_1700000000000_1", channelType = "guild"),
        )
        assertEquals(PushRouteParser.Kind.MESSAGE, guild?.kind)
        assertEquals("g:group_1700000000000_1", guild?.channelKey, "群键 = 'g:' + 群 id")

        // mention shares the same routing surface as message, differing only
        // in kind (navigation is independent of the render/unread policy).
        val mention = PushRouteParser.route(
            data(type = "mention", channelId = "alice|bob", channelType = "private"),
        )
        assertEquals(PushRouteParser.Kind.MENTION, mention?.kind)
        assertEquals("p:alice|bob", mention?.channelKey)
    }

    @Test
    fun missingChannelTypeDerivesDmFromPairMarker() {
        // All server emitters (NotifyNewMessage/NotifyMention) carry only type +
        // channel_id, never channel_type: a DM key always contains '|', which
        // is the signal to reverse-derive from.
        val dm = PushRouteParser.route(data(type = "message", channelId = "alice|bob"))
        assertEquals("p:alice|bob", dm?.channelKey)

        // A group id (group_<ms>_<n>) contains no '|': when unsure, don't
        // jump, and don't guess 'g:' from a prefix.
        val bare = PushRouteParser.route(
            data(type = "message", channelId = "group_1700000000000_1"),
        )
        assertNull(bare, "缺 channel_type 且无对拼接标记，保守不路由")
    }

    @Test
    fun realServerEmitterShapeRoutesDm() {
        // The real shape of production FCM data (every NotifyNewMessage key),
        // pinning the cross-platform contract.
        val route = PushRouteParser.route(
            mapOf(
                "type" to "message",
                "from_user_id" to "alice",
                "channel_id" to "alice|bob",
            ),
        )
        assertEquals(PushRouteParser.Kind.MESSAGE, route?.kind)
        assertEquals("p:alice|bob", route?.channelKey)
    }

    // ---- Routing: rejected on the type surface --------------------------------

    @Test
    fun nonConversationTypesNotRouted() {
        // call/badge_update are not routed even with full channel fields
        // (tapping lands nowhere); badge_update is the notification service's
        // badge sync (type+badge keys) and must not be jumped to as a message.
        val call = PushRouteParser.route(
            data(type = "call", channelId = "alice|bob", channelType = "private"),
        )
        assertNull(call, "来电推送不导航")

        val badge = PushRouteParser.route(
            mapOf(
                "type" to "badge_update",
                "badge" to "3",
                "channel_id" to "alice|bob",
                "channel_type" to "private",
            ),
        )
        assertNull(badge, "角标同步不导航")

        assertNull(
            PushRouteParser.route(
                data(type = "sync", channelId = "alice|bob", channelType = "private"),
            ),
            "未知类型不导航",
        )
        assertNull(
            PushRouteParser.route(data(channelId = "alice|bob", channelType = "private")),
            "缺 type 不导航",
        )
    }

    @Test
    fun unsupportedChannelTypesNotRouted() {
        // Game-plane channels (team/world) have no session row in the
        // companion; jumping there would only open an empty surface.
        assertNull(
            PushRouteParser.route(data(type = "message", channelId = "t1", channelType = "team")),
        )
        assertNull(
            PushRouteParser.route(data(type = "message", channelId = "w1", channelType = "world")),
        )
        assertNull(
            PushRouteParser.route(
                data(type = "message", channelId = "x1", channelType = "future_kind"),
            ),
            "未来新增频道类型先不放开",
        )
    }

    @Test
    fun missingDataOrChannelIdNotRouted() {
        assertNull(PushRouteParser.route(emptyMap()), "空 data")
        assertNull(
            PushRouteParser.route(data(type = "message", channelType = "private")),
            "缺 channel_id",
        )
        assertNull(
            PushRouteParser.route(data(type = "message", channelId = "", channelType = "private")),
            "空 channel_id",
        )
    }

    @Test
    fun malformedChannelIdNotRouted() {
        // Key-shape structural gate: a three-segment pair or an empty-segment
        // pair pushed onto the nav stack would only open an empty chat screen.
        assertNull(
            PushRouteParser.route(
                data(type = "message", channelId = "a|b|c", channelType = "private"),
            ),
            "三段不是对",
        )
        assertNull(
            PushRouteParser.route(
                data(type = "message", channelId = "|", channelType = "private"),
            ),
            "两侧全空",
        )
        assertNull(
            PushRouteParser.route(
                data(type = "message", channelId = "a|", channelType = "private"),
            ),
            "一侧空段",
        )
    }

    // ---- Foreground-presentation verdict --------------------------------------

    @Test
    fun policySuppressesOnlyWhileViewingThatConversation() {
        // Viewing the session this message belongs to → suppress the banner
        // (same as web ChatPage).
        assertTrue(
            !PushForegroundPolicy.shouldPresent("p:alice|bob", "p:alice|bob"),
            "正在看该会话抑制",
        )
        // Viewing a different session → present as usual.
        assertTrue(PushForegroundPolicy.shouldPresent("p:alice|carol", "p:alice|bob"))
        // Not in any session (session list/login screen) → present as usual.
        assertTrue(PushForegroundPolicy.shouldPresent(null, "p:alice|bob"))
        // Unrouteable (call/badge_update etc.) → present as usual, just no navigation.
        assertTrue(PushForegroundPolicy.shouldPresent("p:alice|bob", null))
        assertTrue(PushForegroundPolicy.shouldPresent(null, null))
    }
}
